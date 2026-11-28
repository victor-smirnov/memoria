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

#pragma once

#include <memoria/hrpc/hrpc_impl_common.hpp>
#include <memoria/reactor/hrpc/hrpc.hpp>

#include <memoria/core/flat_map/flat_hash_map.hpp>
#include <memoria/core/tools/optional.hpp>

#include <memoria/reactor/socket.hpp>

#include <memoria/fibers/mutex.hpp>

#include <chrono>
#include <memory>
#include <vector>

// HRPC's TCP transport (docs/hrpc-transport.md): a session per connection,
// messages framed by their header's size field.

namespace memoria::reactor::hrpc {

using namespace memoria::hrpc;

class ReactorServerSocket;
using ReactorServerSocketPtr = PoolSharedPtr<ReactorServerSocket>;

class ReactorServerSocket final:
        public TCPServer,
        public pool::enable_shared_from_this<ReactorServerSocket>
{
    TCPServerSocketConfig cfg_;
    PoolSharedPtr<st::EndpointRepository> endpoints_;

    reactor::ServerSocket socket_;

    // The sessions it made, for stop().
    std::vector<pool::WeakPtr<st::Session>> sessions_;
    bool stopping_{false};

    struct Key {
        explicit Key() = default;
    };

public:
    // Made by create(): the socket is made first.
    ReactorServerSocket(
            Key,
            const TCPServerSocketConfig& cfg,
            PoolSharedPtr<st::EndpointRepository> endpoints,
            reactor::ServerSocket socket
    ):
        cfg_(cfg), endpoints_(endpoints),
        socket_(std::move(socket))
    {
    }

    static Expected<PoolSharedPtr<ReactorServerSocket>> create(
            const TCPServerSocketConfig& cfg,
            PoolSharedPtr<st::EndpointRepository> endpoints
    );

    PoolSharedPtr<st::EndpointRepository> service() {
        return endpoints_;
    }

    const TCPServerSocketConfig& cfg() const {
        return cfg_;
    }

    uint16_t port() const override {
        return socket_.port();
    }

    Expected<void> listen() override;

    Expected<PoolSharedPtr<st::Session>> new_session() override;

    // Closes the listening socket (new_session() returns CLOSED), drains the
    // sessions it made, and closes those still open after `drain`.
    Expected<void> stop(std::chrono::milliseconds drain) override;
};




// The limits of a TCP provider (docs/hrpc-quic.md, "Limits and attack
// surface", the TCP column): the largest message, checked before anything
// is allocated, the message timeout and the write timeout. A message's
// buffer grows with the bytes that arrive, so a size field alone allocates
// at most INITIAL_MESSAGE_BYTES. A message is written in pieces of at most
// WRITE_PIECE_BYTES; the write timeout runs from the start of the piece in
// progress.
struct TCPLimits {
    static constexpr std::size_t INITIAL_MESSAGE_BYTES = 1024 * 1024;
    static constexpr std::size_t WRITE_PIECE_BYTES = 256 * 1024;

    uint64_t max_message_bytes{ProtocolConfigDefaults::MAX_MESSAGE_BYTES};
    std::chrono::milliseconds message_timeout{ProtocolConfigDefaults::MESSAGE_TIMEOUT_MS};
    std::chrono::milliseconds write_timeout{ProtocolConfigDefaults::WRITE_TIMEOUT_MS};

    static TCPLimits of(const ProtocolConfig& config) {
        return TCPLimits{config.max_message_bytes(), config.message_timeout(), config.write_timeout()};
    }
};

class TCPMessageProviderBase;

// The timeouts of one provider, looked at by a timer of the reactor thread
// (no clock is read on the hot path of a write). The message timeout: while
// a message is being read, the connection closes when no byte came for
// `timeout` since `progress`. The write timeout: while a write is in
// progress, the connection closes when `write_seq` (one more for each piece
// begun) stays the same for `write_timeout`, measured from the tick that
// first saw it. It outlives the provider (`owner` is cleared then).
struct TCPWatch {
    std::chrono::steady_clock::time_point progress{};
    std::chrono::milliseconds timeout{};
    bool inside{false};
    bool timed_out{false};

    std::chrono::milliseconds write_timeout{};
    bool writing{false};
    uint64_t write_seq{0};
    uint64_t seen_write_seq{0};
    std::chrono::steady_clock::time_point write_seen{};
    bool write_timed_out{false};

    TCPMessageProviderBase* owner{};
};

class TCPMessageProviderBase: public st::MessageProvider  {
protected:
    BinaryInputStream input_stream_;
    BinaryOutputStream output_stream_;
    U8String peer_;
    TCPLimits limits_;
    std::shared_ptr<TCPWatch> watch_;
    st::TransportEvents* events_{};
    // One message is written at a time: a writer that waits for the socket
    // holds it, so messages do not interleave, and the socket has at most
    // this writer and the reader waiting on it.
    fibers::mutex write_mutex_;

    void start_watch();
    void progress() noexcept;
    Unexpected write_timed_out() const;

    friend void check_tcp_watches();

public:
    TCPMessageProviderBase(
        BinaryInputStream input_stream,
        BinaryOutputStream output_stream,
        U8String peer,
        TCPLimits limits = {}
    ):
        input_stream_(input_stream),
        output_stream_(output_stream),
        peer_(std::move(peer)),
        limits_(limits)
    {}

    ~TCPMessageProviderBase() noexcept override {
        if (watch_) {
            watch_->owner = nullptr;
        }
    }

    bool needs_session_id() override {
        return false;
    }

    U8String peer() override {
        return peer_;
    }

    void set_events(st::TransportEvents* events) override {
        events_ = events;
    }

    Expected<RawMessagePtr> read_message() override;
    // TCP writes at once: the owned variant is the default, which calls this.
    using st::MessageProvider::write_message;
    Expected<void> write_message(const MessageHeader& header, const uint8_t* data) override;
};



class ReactorTCPClientMessageProvider final: public TCPMessageProviderBase {
    reactor::ClientSocket socket_;

public:
    ReactorTCPClientMessageProvider(reactor::ClientSocket socket, U8String peer, TCPLimits limits);

    Expected<void> close() override
    {
        MEMORIA_TRY_VOID_CONTEXT(socket_.close(), "HRPC: closing the connection to {}", peer_);
        return {};
    }

    bool is_closed() override {
        return socket_.is_closed();
    }

    static Expected<PoolSharedPtr<MessageProvider>> make_instance(TCPClientSocketConfig config);
};


class ReactorTCPServerMessageProvider final: public TCPMessageProviderBase {
    ReactorServerSocketPtr socket_;
    reactor::ServerSocketConnection connection_;

public:
    ReactorTCPServerMessageProvider(
        ReactorServerSocketPtr socket,
        reactor::ServerSocketConnection connection,
        U8String peer
    );

    Expected<void> close() override {
        MEMORIA_TRY_VOID_CONTEXT(connection_.close(), "HRPC: closing the connection from {}", peer_);
        return {};
    }

    bool is_closed() override {
        return connection_.is_closed();
    }

    static Expected<PoolSharedPtr<MessageProvider>> make_instance(
        ReactorServerSocketPtr socket,
        reactor::SocketConnectionData&& conn_data
    );
};


}
