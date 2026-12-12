// Copyright 2023 Victor Smirnov
// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <memoria/reactor/hrpc/tcp.hpp>
#include <memoria/reactor/hrpc/session.hpp>
#include <memoria/reactor/hrpc/hrpc.hpp>

#include <memoria/reactor/timer.hpp>

#include <memoria/fibers/fiber.hpp>

#include <algorithm>

namespace memoria::reactor::hrpc {

namespace {

U8String tcp_peer(const reactor::IPAddress& address, uint16_t port) {
    return format_u8("tcp {}:{}", address.to_string(), port);
}

Expected<reactor::IPAddress> parse_host(const U8String& host)
{
    MEMORIA_TRY_CONTEXT(auto address, reactor::parse_ipv4(host), "HRPC: the host '{}'", host);
    return address;
}

}

Expected<PoolSharedPtr<st::Session>> open_tcp_session(
    const TCPClientSocketConfig& cfg,
    const PoolSharedPtr<st::EndpointRepository>& endpoints
)
{
    static thread_local auto pool =
            boost::make_local_shared<pool::SimpleObjectPool<ReactorHRPCSession>>();

    LOGOS_TRY(auto conn, ReactorTCPClientMessageProvider::make_instance(cfg));
    return PoolSharedPtr<st::Session>(pool->allocate_shared(endpoints, conn, cfg, SessionSide::CLIENT));
}


Expected<PoolSharedPtr<st::MessageProvider>> ReactorTCPClientMessageProvider::
    make_instance(TCPClientSocketConfig config)
{
    static thread_local auto pool =
            boost::make_local_shared<pool::SimpleObjectPool<ReactorTCPClientMessageProvider>>();

    LOGOS_TRY(auto addr, parse_host(config.host()));
    U8String peer = tcp_peer(addr, config.port());
    MEMORIA_TRY_CONTEXT(auto socket, reactor::ClientSocket::create(addr, config.port()),
        "HRPC: connecting to {}", peer);

    return PoolSharedPtr<st::MessageProvider>(pool->allocate_shared(std::move(socket), std::move(peer), TCPLimits::of(config)));
}


Expected<PoolSharedPtr<TCPServer>> make_tcp_server(
    const TCPServerSocketConfig& cfg,
    const PoolSharedPtr<st::EndpointRepository>& endpoints
) {
    LOGOS_TRY(auto server, ReactorServerSocket::create(cfg, endpoints));
    return PoolSharedPtr<TCPServer>(server);
}

Expected<PoolSharedPtr<ReactorServerSocket>> ReactorServerSocket::create(
        const TCPServerSocketConfig& cfg,
        PoolSharedPtr<st::EndpointRepository> endpoints
) {
    static thread_local auto pool =
            boost::make_local_shared<pool::SimpleObjectPool<ReactorServerSocket>>();

    LOGOS_TRY(auto addr, parse_host(cfg.host()));
    MEMORIA_TRY_CONTEXT(auto socket, reactor::ServerSocket::create(addr, cfg.port()),
        "HRPC: making a server on {}", tcp_peer(addr, cfg.port()));

    return pool->allocate_shared(Key{}, cfg, endpoints, std::move(socket));
}

Expected<void> ReactorServerSocket::listen()
{
    MEMORIA_TRY_VOID_CONTEXT(socket_.listen(), "HRPC: listening on {}", tcp_peer(socket_.address(), socket_.port()));
    return {};
}

Expected<PoolSharedPtr<st::Session>> ReactorServerSocket::new_session()
{
    static thread_local auto pool =
            boost::make_local_shared<pool::SimpleObjectPool<ReactorHRPCSession>>();

    if (stopping_) {
        return make_error(ErrorCode::CLOSED, "HRPC: the TCP server on {} is stopping", tcp_peer(socket_.address(), socket_.port()));
    }
    MEMORIA_TRY_CONTEXT(reactor::SocketConnectionData conn_data, socket_.accept(),
        "HRPC: accepting a connection on {}", tcp_peer(socket_.address(), socket_.port()));
    LOGOS_TRY(auto conn, ReactorTCPServerMessageProvider::make_instance(this->shared_from_this(), std::move(conn_data)));

    PoolSharedPtr<st::Session> session(pool->allocate_shared(endpoints_, conn, cfg_, SessionSide::SERVER));
    std::erase_if(sessions_, [](pool::WeakPtr<st::Session>& w) { return w.lock().is_null(); });
    sessions_.emplace_back(session);
    return session;
}

Expected<void> ReactorServerSocket::stop(std::chrono::milliseconds drain)
{
    if (stopping_) {
        return {};
    }
    stopping_ = true;
    // A fiber in accept() returns CLOSED.
    auto closed = socket_.close();
    std::vector<PoolSharedPtr<st::Session>> live;
    for (auto& weak: sessions_) {
        if (auto session = weak.lock(); !session.is_null()) {
            live.push_back(session);
        }
    }
    sessions_.clear();
    drain_sessions(live, drain);
    MEMORIA_TRY_VOID_CONTEXT(std::move(closed), "HRPC: closing the TCP server on {}", tcp_peer(socket_.address(), socket_.port()));
    return {};
}


Expected<PoolSharedPtr<st::MessageProvider>> ReactorTCPServerMessageProvider::
    make_instance(
        ReactorServerSocketPtr socket,
        reactor::SocketConnectionData&& conn_data
    )
{
    static thread_local auto pool =
            boost::make_local_shared<pool::SimpleObjectPool<ReactorTCPServerMessageProvider>>();

    U8String peer = tcp_peer(conn_data.ip_address(), conn_data.ip_port());
    MEMORIA_TRY_CONTEXT(auto connection, reactor::ServerSocketConnection::create(std::move(conn_data)),
        "HRPC: the connection from {}", peer);

    return PoolSharedPtr<st::MessageProvider>(pool->allocate_shared(socket, std::move(connection), std::move(peer)));
}

ReactorTCPClientMessageProvider::
ReactorTCPClientMessageProvider(reactor::ClientSocket socket, U8String peer, TCPLimits limits):
    TCPMessageProviderBase(socket.input(), socket.output(), std::move(peer), limits),
    socket_(socket)
{
}


namespace {

// The message and write timeouts of one reactor thread's TCP providers,
// looked at every WATCH_TICK by a timer of the reactor. A timerfd, not a
// fiber that sleeps: while any fiber waits with a deadline, the fiber
// scheduler reads the clock at every switch, which cost about 1 us per call
// round trip over TCP (hrpc_bench).
constexpr std::chrono::milliseconds WATCH_TICK{100};

struct ReadWatches {
    std::vector<std::weak_ptr<TCPWatch>> watches;
    // Made with the first watch and kept for the thread's life: a timer
    // freed inside its own callback would free the callback it runs.
    reactor::Timer* timer{};
};

thread_local ReadWatches* read_watches = nullptr;

}

void check_tcp_watches()
{
    ReadWatches& w = *read_watches;
    auto now = std::chrono::steady_clock::now();
    std::vector<std::shared_ptr<TCPWatch>> late_reads;
    std::vector<std::shared_ptr<TCPWatch>> late_writes;
    std::erase_if(w.watches, [&](std::weak_ptr<TCPWatch>& weak) {
        auto watch = weak.lock();
        if (!watch || !watch->owner) {
            return true;
        }
        if (watch->timeout.count() > 0 && watch->inside && !watch->timed_out && now - watch->progress >= watch->timeout) {
            late_reads.push_back(watch);
        }
        if (watch->write_timeout.count() > 0 && watch->writing && !watch->write_timed_out) {
            if (watch->write_seq != watch->seen_write_seq) {
                // A piece began since the last tick.
                watch->seen_write_seq = watch->write_seq;
                watch->write_seen = now;
            }
            else if (now - watch->write_seen >= watch->write_timeout) {
                late_writes.push_back(watch);
            }
        }
        return false;
    });
    // close() switches no fiber; the providers stay while the watches are
    // held here.
    for (auto& watch: late_reads) {
        if (watch->owner) {
            // The blocked read returns; read_message() reports why.
            watch->timed_out = true;
            (void)watch->owner->close();
        }
    }
    for (auto& watch: late_writes) {
        if (TCPMessageProviderBase* owner = watch->owner) {
            // The blocked write returns and write_message() reports why;
            // the session learns it too, in case its loop is not reading.
            watch->write_timed_out = true;
            (void)owner->close();
            if (owner->events_) {
                owner->events_->transport_closed(owner->write_timed_out().error());
            }
        }
    }
}

void TCPMessageProviderBase::start_watch()
{
    watch_ = std::make_shared<TCPWatch>();
    watch_->owner = this;
    watch_->timeout = limits_.message_timeout;
    watch_->write_timeout = limits_.write_timeout;
    if (!read_watches) {
        read_watches = new ReadWatches();
    }
    if (!read_watches->timer) {
        auto timer = reactor::Timer::schedule(WATCH_TICK, [] { check_tcp_watches(); });
        if (!timer) {
            // No timerfd: the timeout is not enforced on this thread.
            return;
        }
        read_watches->timer = new reactor::Timer(std::move(*timer));
    }
    read_watches->watches.push_back(watch_);
}

Unexpected TCPMessageProviderBase::write_timed_out() const
{
    return make_error(ErrorCode::IO, "HRPC: {} read nothing of what this side wrote for {} ms; the connection is closed",
                      peer_, limits_.write_timeout.count());
}

void TCPMessageProviderBase::progress() noexcept
{
    if (watch_) {
        watch_->progress = std::chrono::steady_clock::now();
    }
}


Expected<RawMessagePtr> TCPMessageProviderBase::read_message()
{
    constexpr size_t basic_header_size = MessageHeader::basic_size();

    if (!watch_ && (limits_.message_timeout.count() > 0 || limits_.write_timeout.count() > 0)) {
        start_watch();
    }
    auto timed_out = [&]() -> Unexpected {
        if (watch_->write_timed_out) {
            return write_timed_out();
        }
        return make_error(ErrorCode::IO, "HRPC: {} sent nothing of a message it began for {} ms; the connection is closed",
                          peer_, limits_.message_timeout.count());
    };
    auto closed_by_watch = [&]() {
        return watch_ && (watch_->timed_out || watch_->write_timed_out);
    };
    struct Inside {
        TCPWatch* watch;
        ~Inside() {
            if (watch) {
                watch->inside = false;
            }
        }
    } inside{watch_.get()};

    alignas(MessageHeader)
    uint8_t header_buf[basic_header_size]{0,};

    // The first byte may wait as long as the peer likes: a session may be
    // idle. From then on the message must keep coming.
    size_t sz1 = 0;
    while (sz1 < basic_header_size)
    {
        auto rr = input_stream_.read(header_buf + sz1, basic_header_size - sz1);
        if (!rr) {
            if (closed_by_watch()) {
                return timed_out();
            }
            return with_context(std::move(rr.error()), "HRPC: reading a message header from {}", peer_);
        }
        if (*rr == 0) {
            break;
        }
        if (sz1 == 0 && watch_) {
            watch_->inside = true;
        }
        sz1 += *rr;
        progress();
        if (sz1 < basic_header_size) {
            fibers::this_fiber::yield();
        }
    }

    if (closed_by_watch()) {
        return timed_out();
    }
    if (sz1 == 0) {
        // The peer closed the connection between messages.
        return RawMessagePtr{nullptr, ::free};
    }
    if (sz1 < sizeof(header_buf)) {
        return make_error(ErrorCode::END_OF_FILE,
            "HRPC: {} closed the connection inside a message header ({} of {} bytes)", peer_, sz1, sizeof(header_buf));
    }

    MessageHeader* header = ptr_cast<MessageHeader>(header_buf);
    size_t message_size = header->message_size();
    if (message_size < basic_header_size || message_size > limits_.max_message_bytes) {
        return make_error(ErrorCode::PARSE_ERROR,
            "HRPC: a message from {} has size {}, outside [{}, {}]", peer_, message_size, basic_header_size, limits_.max_message_bytes);
    }

    // The buffer grows with what arrives: a size field alone makes this side
    // allocate at most INITIAL_MESSAGE_BYTES.
    size_t capacity = std::min(message_size, TCPLimits::INITIAL_MESSAGE_BYTES);
    auto buffer = allocate_system<uint8_t>(capacity);
    if (!buffer) {
        panic("HRPC: out of memory for a message of {} bytes", capacity);
    }
    std::memcpy(buffer.get(), header_buf, basic_header_size);

    size_t fill = basic_header_size;
    while (fill < message_size)
    {
        if (fill == capacity) {
            capacity = std::min(message_size, capacity * 2);
            // A failed realloc keeps the block (M-R6: it leaked, and the read
            // went to null + fill).
            auto grown = reallocate_system<uint8_t>(buffer.get(), capacity);
            if (!grown) {
                panic("HRPC: out of memory for a message of {} bytes", capacity);
            }
            (void)buffer.release();
            buffer = std::move(grown);
        }
        auto rr = input_stream_.read(buffer.get() + fill, capacity - fill);
        if (!rr) {
            if (closed_by_watch()) {
                return timed_out();
            }
            return with_context(std::move(rr.error()), "HRPC: reading a message of {} bytes from {}", message_size, peer_);
        }
        if (*rr == 0) {
            break;
        }
        fill += *rr;
        progress();
    }

    if (closed_by_watch()) {
        return timed_out();
    }
    if (fill < message_size) {
        return make_error(ErrorCode::END_OF_FILE,
            "HRPC: {} closed the connection inside a message ({} of {} bytes)", peer_, fill, message_size);
    }

    return std::move(buffer);
}


Expected<void> TCPMessageProviderBase::write_message(
        const MessageHeader& header,
        const uint8_t* data
) {
    std::unique_lock<fibers::mutex> lock(write_mutex_);

    if (!watch_ && (limits_.message_timeout.count() > 0 || limits_.write_timeout.count() > 0)) {
        start_watch();
    }
    if (watch_ && watch_->write_timed_out) {
        return write_timed_out();
    }

    struct Writing {
        TCPWatch* watch;
        ~Writing() {
            if (watch) {
                watch->writing = false;
            }
        }
    } writing{watch_.get()};
    if (watch_) {
        watch_->writing = true;
    }

    // In pieces: the timer sees a new piece as progress, so a peer that
    // reads slowly is not timed out. A message of one piece is one write.
    size_t size = header.message_size();
    size_t done = 0;
    while (done < size)
    {
        size_t piece = std::min(size - done, TCPLimits::WRITE_PIECE_BYTES);
        if (watch_) {
            watch_->write_seq++;
        }
        auto written = output_stream_.write_fully(data + done, piece);
        if (!written) {
            if (watch_ && watch_->write_timed_out) {
                return write_timed_out();
            }
            return with_context(std::move(written.error()), "HRPC: writing a message of {} bytes to {}", size, peer_);
        }
        done += *written;
        if (*written < piece) {
            break;
        }
    }

    if (done < size) {
        if (watch_ && watch_->write_timed_out) {
            return write_timed_out();
        }
        return make_error(ErrorCode::CLOSED,
            "HRPC: the connection to {} closed while writing a message ({} of {} bytes)", peer_, done, size);
    }
    return {};
}


ReactorTCPServerMessageProvider::
ReactorTCPServerMessageProvider(
        ReactorServerSocketPtr socket,
        reactor::ServerSocketConnection connection,
        U8String peer
):
    TCPMessageProviderBase(connection.input(), connection.output(), std::move(peer), TCPLimits::of(socket->cfg())),
    socket_(socket),
    connection_(connection)
{
}

}
