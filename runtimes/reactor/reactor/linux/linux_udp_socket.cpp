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

#include <memoria/reactor/udp_socket.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/fibers/fiber.hpp>

#include <memoria/core/construct.hpp>

#include "linux_fd.hpp"
#include "linux_io_messages.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/udp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace memoria {
namespace reactor {

namespace {

// The kernel's limits for one GSO buffer (UDP_MAX_SEGMENTS, the IP length).
constexpr std::size_t MAX_GSO_SEGMENTS = 64;
constexpr std::size_t MAX_UDP_PAYLOAD  = 65535 - 8 - 40;

// Control data of one message: UDP_GRO or UDP_SEGMENT, and IP_TOS or
// IPV6_TCLASS, each an int; room for both families on a dual-stack socket.
constexpr std::size_t CONTROL_SIZE = CMSG_SPACE(sizeof(int)) * 4;

struct alignas(cmsghdr) ControlBuffer {
    unsigned char bytes[CONTROL_SIZE];
};

bool is_v4_mapped(const SocketAddress& addr) noexcept
{
    if (!addr.is_v6()) {
        return false;
    }
    auto* a6 = reinterpret_cast<const sockaddr_in6*>(addr.sockaddr_ptr());
    return IN6_IS_ADDR_V4MAPPED(&a6->sin6_addr);
}

Expected<void> set_int_option(int fd, int level, int name, int value, const char* what)
{
    if (::setsockopt(fd, level, name, &value, sizeof(value)) < 0) {
        int err = errno;
        return make_io_error(err, "can't set {} on UDP socket fd {}", what, fd);
    }
    return {};
}

}


// The socket's readiness. Readers and writers wait in separate queues, and an
// event wakes only the side it is for. A waiter with a deadline is taken out
// of its queue by the scheduler when the deadline passes.
class DatagramIOMessage final: public EPollIOMessage {
    fibers::detail::WaitQueue readers_;
    fibers::detail::WaitQueue writers_;

public:
    explicit DatagramIOMessage(int cpu): EPollIOMessage(cpu) {}

    ~DatagramIOMessage() noexcept override
    {
        if (!readers_.empty() || !writers_.empty()) {
            panic("a UDP socket was destroyed while fibers wait on it");
        }
    }

    void process() noexcept override {}

    // Events of the socket accumulate until finish(): the message may be
    // queued twice before it is finished (an EPOLLIN, then an EPOLLOUT from
    // the next poll), and the second event replaced the first's flags (M-R5:
    // the readers were never woken, the socket being edge-triggered).
    void on_receive(const epoll_event& event) override
    {
        flags_ |= event.events;
    }

    void finish() override
    {
        uint32_t flags = std::exchange(flags_, 0);
        if (flags & (EPOLLIN | EPOLLERR | EPOLLHUP)) {
            wake(readers_);
        }
        if (flags & (EPOLLOUT | EPOLLERR | EPOLLHUP)) {
            wake(writers_);
        }
    }

    // Blocks the running fiber until the socket is readable (writable), or
    // until the deadline. Returns true when the deadline woke it.
    bool wait_readable(const std::optional<UdpSocket::Clock::time_point>& deadline) {
        return wait(readers_, deadline, "udp receive");
    }

    bool wait_writable() {
        return wait(writers_, std::nullopt, "udp send");
    }

    void wake_all()
    {
        wake(readers_);
        wake(writers_);
    }

    std::string describe() override {return "DatagramIOMessage";}

private:
    static void wake(fibers::detail::WaitQueue& queue)
    {
        while (!queue.empty()) {
            engine().resume_fiber(queue.pop_front());
        }
    }

    static bool wait(fibers::detail::WaitQueue& queue, const std::optional<UdpSocket::Clock::time_point>& deadline, const char* reason)
    {
        fibers::Scheduler* scheduler = engine().scheduler();
        queue.push_back(scheduler->running());
        if (deadline) {
            return scheduler->suspend_until(*deadline, reason);
        }
        scheduler->suspend(reason);
        return false;
    }
};


// Made by make_local_shared_init(): the epoll registration points at
// io_message_. A constructor that fails leaves fd_ = -1 or registered_ =
// false, and close() undoes only what was done.
class UdpSocketImpl {
    friend struct memoria::Construct;

    int fd_{-1};
    bool closed_{false};
    bool registered_{false};
    bool gso_supported_{false};
    bool gro_enabled_{false};

    UdpSocketOptions options_;
    SocketAddress local_;
    bool connected_{false};

    DatagramIOMessage io_message_;

    // One batch of messages, kept between calls so a call does not allocate.
    std::vector<mmsghdr> msgs_;
    std::vector<iovec> iovs_;
    std::vector<ControlBuffer> controls_;

    // For send(): which datagram a message of the batch carries, and where in
    // it the message ends (a GSO buffer the socket cuts itself is several
    // messages).
    struct Part {
        std::size_t datagram;
        std::size_t end;
        bool last;
    };
    std::vector<Part> parts_;

    UdpSocket::Stats stats_{};

    UdpSocketImpl(Error& err, const IPAddress& address, uint16_t port, const UdpSocketOptions& options);

    Expected<void> open(const IPAddress& address, uint16_t port);

public:
    ~UdpSocketImpl() noexcept
    {
        // A destructor can't return the error; close() first to see it.
        (void)close();
    }

    int fd() const noexcept {return fd_;}
    bool is_closed() const noexcept {return closed_;}
    bool gso_supported() const noexcept {return gso_supported_;}
    bool gro_enabled() const noexcept {return gro_enabled_;}
    const SocketAddress& local_address() const noexcept {return local_;}
    const UdpSocketOptions& options() const noexcept {return options_;}
    UdpSocket::Stats stats() const noexcept {return stats_;}

    Expected<void> connect(const SocketAddress& peer);
    Expected<std::size_t> receive(std::span<RecvDatagram> datagrams, std::optional<UdpSocket::Clock::time_point> deadline, bool wait);
    Expected<std::size_t> send(std::span<const SendDatagram> datagrams);
    Expected<void> close();

private:
    void parse_control(const msghdr& hdr, RecvDatagram& datagram) const noexcept;
    socklen_t fill_send_control(unsigned char* control, const SendDatagram& datagram, uint16_t segment_size) const noexcept;
    Expected<void> validate(const SendDatagram& datagram, std::size_t idx) const;
};


UdpSocketImpl::UdpSocketImpl(Error& err, const IPAddress& address, uint16_t port, const UdpSocketOptions& options):
    options_(options),
    io_message_(engine().cpu())
{
    MEMORIA_CTOR_TRY_VOID(err, open(address, port));
}

Expected<void> UdpSocketImpl::open(const IPAddress& address, uint16_t port)
{
    if (options_.batch < 1 || options_.batch > 1024) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "UDP socket {}:{}: batch {} is not in 1 ... 1024", address, port, options_.batch);
    }

    msgs_.resize(options_.batch);
    iovs_.resize(options_.batch);
    controls_.resize(options_.batch);
    parts_.resize(options_.batch);

    SocketAddress bind_address(address, port);
    const bool v6 = bind_address.is_v6();

    fd_ = ::socket(v6 ? AF_INET6 : AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
    if (fd_ < 0) {
        int err = errno;
        return make_io_error(err, "can't create a UDP socket for {}:{}", address, port);
    }

    if (v6) {
        LOGOS_TRY_VOID(set_int_option(fd_, IPPROTO_IPV6, IPV6_V6ONLY, options_.v6_only ? 1 : 0, "IPV6_V6ONLY"));
    }
    if (options_.reuse_port) {
        LOGOS_TRY_VOID(set_int_option(fd_, SOL_SOCKET, SO_REUSEPORT, 1, "SO_REUSEPORT"));
    }
    if (options_.receive_buffer > 0) {
        LOGOS_TRY_VOID(set_int_option(fd_, SOL_SOCKET, SO_RCVBUF, options_.receive_buffer, "SO_RCVBUF"));
    }
    if (options_.send_buffer > 0) {
        LOGOS_TRY_VOID(set_int_option(fd_, SOL_SOCKET, SO_SNDBUF, options_.send_buffer, "SO_SNDBUF"));
    }
    if (options_.ecn)
    {
        if (!v6 || !options_.v6_only) {
            LOGOS_TRY_VOID(set_int_option(fd_, IPPROTO_IP, IP_RECVTOS, 1, "IP_RECVTOS"));
        }
        if (v6) {
            LOGOS_TRY_VOID(set_int_option(fd_, IPPROTO_IPV6, IPV6_RECVTCLASS, 1, "IPV6_RECVTCLASS"));
        }
    }

    // Offloads the kernel may lack are not errors: GSO is probed, and GRO
    // stays off if the kernel refuses it.
    {
        int value{};
        socklen_t len = sizeof(value);
        gso_supported_ = options_.gso && ::getsockopt(fd_, SOL_UDP, UDP_SEGMENT, &value, &len) == 0;
    }
    if (options_.gro) {
        int one = 1;
        gro_enabled_ = ::setsockopt(fd_, SOL_UDP, UDP_GRO, &one, sizeof(one)) == 0;
    }

    if (::bind(fd_, bind_address.sockaddr_ptr(), bind_address.length()) < 0) {
        int err = errno;
        return make_io_error(err, "can't bind a UDP socket to {}:{}", address, port);
    }

    socklen_t len = SocketAddress::capacity();
    if (::getsockname(fd_, local_.sockaddr_ptr(), &len) < 0) {
        int err = errno;
        return make_io_error(err, "can't get the address of the UDP socket bound to {}:{}", address, port);
    }
    local_.set_length(len);

    MEMORIA_TRY_VOID_CONTEXT(
        epoll_add(fd_, EPOLLIN | EPOLLOUT | EPOLLERR | EPOLLET, &io_message_),
        "UDP socket {}", local_.to_string()
    );
    registered_ = true;

    return {};
}

Expected<void> UdpSocketImpl::connect(const SocketAddress& peer)
{
    if (closed_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "UDP socket {} is closed", local_.to_string());
    }
    if (::connect(fd_, peer.sockaddr_ptr(), peer.length()) < 0) {
        int err = errno;
        return make_io_error(err, "can't connect UDP socket {} to {}", local_.to_string(), peer.to_string());
    }
    connected_ = true;
    return {};
}

void UdpSocketImpl::parse_control(const msghdr& hdr, RecvDatagram& datagram) const noexcept
{
    for (cmsghdr* cmsg = CMSG_FIRSTHDR(&hdr); cmsg; cmsg = CMSG_NXTHDR(const_cast<msghdr*>(&hdr), cmsg))
    {
        if (cmsg->cmsg_level == SOL_UDP && cmsg->cmsg_type == UDP_GRO) {
            int size{};
            std::memcpy(&size, CMSG_DATA(cmsg), sizeof(size));
            // A single datagram is reported with its own size: not coalesced.
            if (size > 0 && static_cast<std::size_t>(size) < datagram.size) {
                datagram.segment_size = static_cast<uint16_t>(size);
            }
        }
        else if (cmsg->cmsg_level == IPPROTO_IP && cmsg->cmsg_type == IP_TOS) {
            // One byte (IP_RECVTOS).
            uint8_t tos{};
            std::memcpy(&tos, CMSG_DATA(cmsg), 1);
            datagram.ecn = static_cast<Ecn>(tos & 0x3);
        }
        else if (cmsg->cmsg_level == IPPROTO_IPV6 && cmsg->cmsg_type == IPV6_TCLASS) {
            int tclass{};
            std::memcpy(&tclass, CMSG_DATA(cmsg), sizeof(tclass));
            datagram.ecn = static_cast<Ecn>(tclass & 0x3);
        }
    }
}

Expected<std::size_t> UdpSocketImpl::receive(std::span<RecvDatagram> datagrams, std::optional<UdpSocket::Clock::time_point> deadline, bool wait)
{
    std::size_t filled = 0;
    while (filled < datagrams.size())
    {
        if (closed_) {
            return filled;
        }

        std::size_t k = std::min<std::size_t>(datagrams.size() - filled, msgs_.size());
        for (std::size_t c = 0; c < k; c++)
        {
            RecvDatagram& dg = datagrams[filled + c];
            iovs_[c].iov_base = dg.buffer.data();
            iovs_[c].iov_len  = dg.buffer.size();

            msghdr& hdr = msgs_[c].msg_hdr;
            hdr = msghdr{};
            hdr.msg_name    = dg.peer.sockaddr_ptr();
            hdr.msg_namelen = SocketAddress::capacity();
            hdr.msg_iov     = &iovs_[c];
            hdr.msg_iovlen  = 1;
            if (options_.ecn || gro_enabled_) {
                hdr.msg_control    = controls_[c].bytes;
                hdr.msg_controllen = CONTROL_SIZE;
            }
            msgs_[c].msg_len = 0;
        }

        int result = ::recvmmsg(fd_, msgs_.data(), static_cast<unsigned>(k), MSG_DONTWAIT, nullptr);
        if (result > 0)
        {
            for (int c = 0; c < result; c++)
            {
                RecvDatagram& dg = datagrams[filled + c];
                const msghdr& hdr = msgs_[c].msg_hdr;
                dg.size = std::min<std::size_t>(msgs_[c].msg_len, dg.buffer.size());
                dg.peer.set_length(hdr.msg_namelen);
                dg.truncated = (hdr.msg_flags & MSG_TRUNC) != 0;
                dg.ecn = Ecn::NOT_ECT;
                dg.segment_size = 0;
                if (hdr.msg_controllen > 0) {
                    parse_control(hdr, dg);
                }
            }
            filled += static_cast<std::size_t>(result);
            stats_.receive_calls++;
            stats_.datagrams_received += static_cast<uint64_t>(result);

            if (static_cast<std::size_t>(result) < k) {
                // The queue is empty now.
                return filled;
            }
            continue;
        }

        int err = errno;
        if (result == 0 || err == EAGAIN || err == EWOULDBLOCK)
        {
            if (filled > 0 || !wait) {
                return filled;
            }
            if (deadline && UdpSocket::Clock::now() >= *deadline) {
                return 0;
            }

            stats_.receive_waits++;
            if (io_message_.wait_readable(deadline)) {
                return 0;
            }
        }
        else if (err == EINTR) {
            continue;
        }
        else {
            if (filled > 0) {
                // The error stays pending on the socket for the next call.
                return filled;
            }
            return make_io_error(err, "can't receive from UDP socket {}", local_.to_string());
        }
    }
    return filled;
}

socklen_t UdpSocketImpl::fill_send_control(unsigned char* control, const SendDatagram& datagram, uint16_t segment_size) const noexcept
{
    // The headers are laid out by hand: CMSG_NXTHDR() reads the length of
    // the next, not yet written, header.
    socklen_t used = 0;

    if (segment_size)
    {
        auto* cmsg = reinterpret_cast<cmsghdr*>(control);
        cmsg->cmsg_level = SOL_UDP;
        cmsg->cmsg_type  = UDP_SEGMENT;
        cmsg->cmsg_len   = CMSG_LEN(sizeof(uint16_t));
        std::memcpy(CMSG_DATA(cmsg), &segment_size, sizeof(segment_size));
        used += CMSG_SPACE(sizeof(uint16_t));
    }

    if (options_.ecn && datagram.ecn != Ecn::NOT_ECT)
    {
        auto* cmsg = reinterpret_cast<cmsghdr*>(control + used);
        int value = static_cast<int>(datagram.ecn);
        const SocketAddress* peer = datagram.peer;
        bool v4 = local_.is_v4() || (peer && is_v4_mapped(*peer));
        cmsg->cmsg_level = v4 ? IPPROTO_IP : IPPROTO_IPV6;
        cmsg->cmsg_type  = v4 ? IP_TOS : IPV6_TCLASS;
        cmsg->cmsg_len   = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), &value, sizeof(value));
        used += CMSG_SPACE(sizeof(int));
    }

    return used;
}

Expected<void> UdpSocketImpl::validate(const SendDatagram& datagram, std::size_t idx) const
{
    if (!datagram.peer && !connected_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "UDP socket {}: datagram {} has no destination and the socket is not connected", local_.to_string(), idx);
    }
    if (datagram.segment_size && datagram.data.size() > datagram.segment_size)
    {
        std::size_t segments = (datagram.data.size() + datagram.segment_size - 1) / datagram.segment_size;
        if (segments > MAX_GSO_SEGMENTS || datagram.data.size() > MAX_UDP_PAYLOAD) {
            return make_error(ErrorCode::INVALID_ARGUMENT,
                "UDP socket {}: datagram {} of {} bytes in segments of {}: more than {} segments or {} bytes",
                local_.to_string(), idx, datagram.data.size(), datagram.segment_size, MAX_GSO_SEGMENTS, MAX_UDP_PAYLOAD);
        }
    }
    return {};
}

Expected<std::size_t> UdpSocketImpl::send(std::span<const SendDatagram> datagrams)
{
    std::size_t done = 0;       // datagrams sent completely
    std::size_t offset = 0;     // bytes of datagrams[done] sent, when the socket cuts it

    while (done < datagrams.size())
    {
        if (closed_) {
            return done;
        }

        // Fill a batch.
        std::size_t k = 0;
        std::size_t idx = done;
        std::size_t off = offset;
        while (k < msgs_.size() && idx < datagrams.size())
        {
            const SendDatagram& dg = datagrams[idx];
            if (off == 0)
            {
                if (auto valid = validate(dg, idx); !valid)
                {
                    if (k > 0) {
                        break;      // send what is before it first
                    }
                    if (done > 0) {
                        return done;
                    }
                    return std::unexpected(std::move(valid.error()));
                }
            }

            const bool segmented = dg.segment_size && dg.data.size() > dg.segment_size;
            std::size_t end;
            uint16_t gso = 0;
            if (segmented && !gso_supported_) {
                end = std::min(dg.data.size(), off + dg.segment_size);
            }
            else {
                end = dg.data.size();
                gso = segmented ? dg.segment_size : 0;
            }

            iovs_[k].iov_base = const_cast<uint8_t*>(dg.data.data() + off);
            iovs_[k].iov_len  = end - off;

            msghdr& hdr = msgs_[k].msg_hdr;
            hdr = msghdr{};
            if (dg.peer) {
                hdr.msg_name    = const_cast<sockaddr*>(dg.peer->sockaddr_ptr());
                hdr.msg_namelen = dg.peer->length();
            }
            hdr.msg_iov    = &iovs_[k];
            hdr.msg_iovlen = 1;
            socklen_t control = fill_send_control(controls_[k].bytes, dg, gso);
            if (control) {
                hdr.msg_control    = controls_[k].bytes;
                hdr.msg_controllen = control;
            }
            msgs_[k].msg_len = 0;

            bool last = end == dg.data.size();
            parts_[k] = Part{idx, end, last};
            k++;
            if (last) {
                idx++;
                off = 0;
            }
            else {
                off = end;
            }
        }

        int result = ::sendmmsg(fd_, msgs_.data(), static_cast<unsigned>(k), MSG_NOSIGNAL);
        if (result > 0)
        {
            const Part& part = parts_[result - 1];
            if (part.last) {
                done = part.datagram + 1;
                offset = 0;
            }
            else {
                done = part.datagram;
                offset = part.end;
            }
            stats_.send_calls++;
            stats_.datagrams_sent += static_cast<uint64_t>(result);
            continue;
        }

        int err = errno;
        if (err == ENOBUFS)
        {
            // The device's queue is full, not the socket's buffer: no
            // writable edge comes for it (M-R5). Retried after a pause.
            stats_.send_waits++;
            fibers::this_fiber::sleep_for(std::chrono::microseconds(200));
        }
        else if (result == 0 || err == EAGAIN || err == EWOULDBLOCK)
        {
            stats_.send_waits++;
            io_message_.wait_writable();
        }
        else if (err == EINTR) {
            continue;
        }
        else if (err == EIO && gso_supported_ && msgs_[0].msg_hdr.msg_controllen > 0 && datagrams[parts_[0].datagram].segment_size)
        {
            // The device can't checksum a GSO buffer; the socket cuts them
            // from now on.
            gso_supported_ = false;
            stats_.gso_fallbacks++;
        }
        else {
            if (done > 0) {
                return done;
            }
            if (offset > 0) {
                // Part of a cut buffer is gone; the rest is lost as a
                // datagram would be.
                return std::size_t{1};
            }
            return make_io_error(err, "can't send datagram {} of {} bytes from UDP socket {}",
                                 parts_[0].datagram, datagrams[parts_[0].datagram].data.size(), local_.to_string());
        }
    }
    return done;
}

Expected<void> UdpSocketImpl::close()
{
    if (closed_) {
        return {};
    }
    closed_ = true;

    Expected<void> result;
    if (registered_)
    {
        registered_ = false;
        result = epoll_remove(fd_);
        engine().drain_pending_io_events(&io_message_);
    }

    // Waiters check closed_ before they touch the fd again, so it can go now.
    io_message_.wake_all();

    if (fd_ >= 0)
    {
        auto closed = close_fd(std::exchange(fd_, -1));
        if (result && !closed) {
            result = std::move(closed);
        }
    }

    if (!result) {
        return with_context(std::move(result.error()), "while closing UDP socket {}", local_.to_string());
    }
    return {};
}


// ---------------------------------------------------------------- SocketAddress

SocketAddress::SocketAddress(const IPAddress& address, uint16_t port) noexcept
{
    if (address.is_v4())
    {
        auto* a4 = reinterpret_cast<sockaddr_in*>(&storage_);
        a4->sin_family = AF_INET;
        a4->sin_port   = htons(port);
        a4->sin_addr   = address.to_in_addr();
        length_ = sizeof(sockaddr_in);
    }
    else {
        auto* a6 = reinterpret_cast<sockaddr_in6*>(&storage_);
        a6->sin6_family = AF_INET6;
        a6->sin6_port   = htons(port);
        a6->sin6_addr   = address.to_in6_addr();
        length_ = sizeof(sockaddr_in6);
    }
}

Expected<SocketAddress> SocketAddress::of(const sockaddr* addr, socklen_t length)
{
    socklen_t need = 0;
    if (addr && addr->sa_family == AF_INET) {
        need = sizeof(sockaddr_in);
    }
    else if (addr && addr->sa_family == AF_INET6) {
        need = sizeof(sockaddr_in6);
    }
    else {
        return make_error(ErrorCode::INVALID_ARGUMENT, "socket address of family {}: not IPv4 or IPv6", addr ? addr->sa_family : -1);
    }
    if (length < need) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "socket address of {} bytes, {} needed", length, need);
    }

    SocketAddress result;
    std::memcpy(&result.storage_, addr, need);
    result.length_ = need;
    return result;
}

IPAddress SocketAddress::address() const
{
    if (is_v4()) {
        return IPAddress(reinterpret_cast<const sockaddr_in*>(&storage_)->sin_addr);
    }
    else if (is_v6()) {
        return IPAddress(reinterpret_cast<const sockaddr_in6*>(&storage_)->sin6_addr.s6_addr, false);
    }
    return IPAddress();
}

uint16_t SocketAddress::port() const noexcept
{
    if (is_v4()) {
        return ntohs(reinterpret_cast<const sockaddr_in*>(&storage_)->sin_port);
    }
    else if (is_v6()) {
        return ntohs(reinterpret_cast<const sockaddr_in6*>(&storage_)->sin6_port);
    }
    return 0;
}

std::string SocketAddress::to_string() const
{
    if (is_v4()) {
        return fmt::format("{}:{}", address().to_string(), port());
    }
    else if (is_v6()) {
        return fmt::format("[{}]:{}", address().to_string(), port());
    }
    return "(no address)";
}

bool SocketAddress::operator==(const SocketAddress& other) const noexcept
{
    if (length_ != other.length_ || family() != other.family()) {
        return false;
    }
    if (is_v4()) {
        auto* a = reinterpret_cast<const sockaddr_in*>(&storage_);
        auto* b = reinterpret_cast<const sockaddr_in*>(&other.storage_);
        return a->sin_port == b->sin_port && a->sin_addr.s_addr == b->sin_addr.s_addr;
    }
    else if (is_v6()) {
        auto* a = reinterpret_cast<const sockaddr_in6*>(&storage_);
        auto* b = reinterpret_cast<const sockaddr_in6*>(&other.storage_);
        return a->sin6_port == b->sin6_port &&
               std::memcmp(&a->sin6_addr, &b->sin6_addr, sizeof(in6_addr)) == 0 &&
               a->sin6_scope_id == b->sin6_scope_id;
    }
    return length_ == 0;
}


// ---------------------------------------------------------------- UdpSocket

Expected<UdpSocket> UdpSocket::create(const IPAddress& address, uint16_t port, const UdpSocketOptions& options)
{
    LOGOS_TRY(auto impl, make_local_shared_init<UdpSocketImpl>(address, port, options));
    return UdpSocket(std::move(impl));
}

Expected<void> UdpSocket::connect(const SocketAddress& peer) {
    return ptr_->connect(peer);
}

Expected<std::size_t> UdpSocket::receive(std::span<RecvDatagram> datagrams) {
    return ptr_->receive(datagrams, std::nullopt, true);
}

Expected<std::size_t> UdpSocket::receive(std::span<RecvDatagram> datagrams, Clock::time_point deadline) {
    return ptr_->receive(datagrams, deadline, true);
}

Expected<std::size_t> UdpSocket::try_receive(std::span<RecvDatagram> datagrams) {
    return ptr_->receive(datagrams, std::nullopt, false);
}

Expected<std::size_t> UdpSocket::send(std::span<const SendDatagram> datagrams) {
    return ptr_->send(datagrams);
}

Expected<void> UdpSocket::send_all(std::span<const SendDatagram> datagrams)
{
    std::size_t done = 0;
    while (done < datagrams.size())
    {
        LOGOS_TRY(std::size_t sent, ptr_->send(datagrams.subspan(done)));
        if (sent == 0) {
            return make_error(ErrorCode::IO, "UDP socket {} was closed with {} datagrams unsent",
                              ptr_->local_address().to_string(), datagrams.size() - done);
        }
        done += sent;
    }
    return {};
}

Expected<void> UdpSocket::close() {
    return ptr_->close();
}

bool UdpSocket::is_closed() const {
    return ptr_->is_closed();
}

int UdpSocket::fd() const {
    return ptr_->fd();
}

const SocketAddress& UdpSocket::local_address() const {
    return ptr_->local_address();
}

const UdpSocketOptions& UdpSocket::options() const {
    return ptr_->options();
}

bool UdpSocket::gso_supported() const {
    return ptr_->gso_supported();
}

bool UdpSocket::gro_enabled() const {
    return ptr_->gro_enabled();
}

UdpSocket::Stats UdpSocket::stats() const {
    return ptr_->stats();
}

}}
