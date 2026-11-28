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

// UDP sockets of the calling thread's reactor (docs/http-design.md, "UDP").
//
// A socket belongs to the reactor that made it. receive() and send() block
// the calling fiber, not the thread: the socket is non-blocking and
// registered with the reactor's epoll set, and a fiber that would block
// waits for the socket's readiness. Several fibers may wait on one socket;
// readers and writers wait in separate FIFO queues.
//
// Datagrams move in batches (recvmmsg / sendmmsg). The kernel's UDP
// segmentation offloads are options: GRO coalesces received datagrams of one
// flow into one buffer (RecvDatagram::segment_size says how to cut it), GSO
// sends one buffer as several datagrams of SendDatagram::segment_size bytes.
// ECN codepoints are read and set per datagram when UdpSocketOptions::ecn is
// on.
//
// A failed system call is ErrorCode::IO with the system's message; an
// argument the API rejects is ErrorCode::INVALID_ARGUMENT.

#include <memoria/reactor/linux/linux_socket_impl.hpp>

#include <memoria/core/error.hpp>
#include <memoria/core/tools/pimpl_base.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include <netinet/in.h>
#include <sys/socket.h>

namespace memoria {
namespace reactor {

// An IPv4 or IPv6 address with a port, in the kernel's form, so it goes into
// a system call (or into ngtcp2's ngtcp2_addr) without conversion.
class SocketAddress {
    sockaddr_storage storage_{};
    socklen_t length_{};

public:
    SocketAddress() noexcept = default;
    SocketAddress(const IPAddress& address, uint16_t port) noexcept;

    // From a kernel address of family AF_INET or AF_INET6;
    // ErrorCode::INVALID_ARGUMENT for another family or a short length.
    [[nodiscard]] static Expected<SocketAddress> of(const sockaddr* addr, socklen_t length);

    bool empty() const noexcept {return length_ == 0;}
    int family() const noexcept {return storage_.ss_family;}
    bool is_v4() const noexcept {return family() == AF_INET;}
    bool is_v6() const noexcept {return family() == AF_INET6;}

    IPAddress address() const;
    uint16_t port() const noexcept;

    const sockaddr* sockaddr_ptr() const noexcept {return reinterpret_cast<const sockaddr*>(&storage_);}
    sockaddr* sockaddr_ptr() noexcept {return reinterpret_cast<sockaddr*>(&storage_);}
    socklen_t length() const noexcept {return length_;}

    // The capacity of the storage, for the kernel to fill; then set_length().
    static constexpr socklen_t capacity() noexcept {return sizeof(sockaddr_storage);}
    void set_length(socklen_t length) noexcept {length_ = length;}

    std::string to_string() const;

    bool operator==(const SocketAddress& other) const noexcept;
};

// The two ECN bits of the IP header (RFC 3168).
enum class Ecn: uint8_t {
    NOT_ECT = 0,
    ECT_1   = 1,
    ECT_0   = 2,
    CE      = 3,
};

struct UdpSocketOptions {
    // SO_REUSEPORT: several sockets, one per reactor, bound to one port; the
    // kernel spreads the flows over them.
    bool reuse_port{false};

    // Receive coalesced datagrams (UDP_GRO). Receive buffers should then be
    // 64 KiB; smaller ones get datagrams cut at the buffer's end
    // (RecvDatagram::truncated).
    bool gro{false};

    // Send SendDatagram::segment_size buffers with UDP_SEGMENT when the kernel
    // has it; off: the socket cuts them into datagrams itself.
    bool gso{true};

    // Report the ECN codepoint of received datagrams (IP_RECVTOS /
    // IPV6_RECVTCLASS) and set it per sent datagram.
    bool ecn{false};

    // IPV6_V6ONLY for an IPv6 socket; off: the socket also takes IPv4
    // traffic as v4-mapped addresses.
    bool v6_only{true};

    // SO_RCVBUF / SO_SNDBUF in bytes; 0 keeps the system default.
    int receive_buffer{0};
    int send_buffer{0};

    // Messages per recvmmsg / sendmmsg call; a longer span goes in several
    // calls. 1 ... 1024.
    uint32_t batch{32};
};

// One datagram to receive into. `buffer` is the caller's; receive() fills
// the other fields.
struct RecvDatagram {
    std::span<uint8_t> buffer;

    std::size_t size{};
    SocketAddress peer;
    Ecn ecn{Ecn::NOT_ECT};

    // With GRO: `size` bytes are several datagrams of `segment_size` bytes,
    // the last one possibly shorter. 0: one datagram.
    uint16_t segment_size{};

    // The datagram was longer than the buffer; the rest is lost.
    bool truncated{};
};

// One datagram (or, with segment_size, a run of datagrams) to send.
struct SendDatagram {
    std::span<const uint8_t> data;

    // The destination; nullptr on a connected socket.
    const SocketAddress* peer{};

    Ecn ecn{Ecn::NOT_ECT};

    // GSO: send `data` as datagrams of this many bytes, the last one possibly
    // shorter; 0: one datagram. Needs UdpSocket::gso_supported() (otherwise
    // the socket cuts the buffer itself and sends the parts one by one).
    uint16_t segment_size{};
};

class UdpSocketImpl;

class UdpSocket final: public PimplBase<UdpSocketImpl> {
    using Base = PimplBase<UdpSocketImpl>;
public:
    using Clock = std::chrono::steady_clock;

    MMA_PIMPL_DECLARE_DEFAULT_FUNCTIONS(UdpSocket)

    // A socket bound to the address and port (0: a free port, see
    // local_address()). IPv4 or IPv6, by the address.
    [[nodiscard]] static Expected<UdpSocket> create(const IPAddress& address, uint16_t port, const UdpSocketOptions& options = {});

    // Sets the default destination and accepts datagrams only from it.
    [[nodiscard]] Expected<void> connect(const SocketAddress& peer);

    // Blocks the calling fiber until at least one datagram is there, then
    // fills as many of `datagrams` as are ready. Returns how many; 0 only
    // when the socket was closed.
    [[nodiscard]] Expected<std::size_t> receive(std::span<RecvDatagram> datagrams);

    // As receive(), until `deadline`: returns 0 when it passes first.
    [[nodiscard]] Expected<std::size_t> receive(std::span<RecvDatagram> datagrams, Clock::time_point deadline);

    // Does not wait: 0 if nothing is ready.
    [[nodiscard]] Expected<std::size_t> try_receive(std::span<RecvDatagram> datagrams);

    // Sends datagrams in order, blocking the calling fiber while the send
    // buffer is full. Returns how many were sent: all of them, or fewer when
    // a datagram failed after some were sent (the next call returns that
    // datagram's error). An error of the first datagram is the result.
    [[nodiscard]] Expected<std::size_t> send(std::span<const SendDatagram> datagrams);

    // send() until all are sent or one fails.
    [[nodiscard]] Expected<void> send_all(std::span<const SendDatagram> datagrams);

    // Wakes the waiting fibers (they return 0), takes the socket out of the
    // reactor and closes it.
    [[nodiscard]] Expected<void> close();
    bool is_closed() const;

    int fd() const;
    const SocketAddress& local_address() const;
    const UdpSocketOptions& options() const;

    // Buffers go to the kernel with UDP_SEGMENT: the option is on, the kernel
    // has it (Linux 4.18+), and no send failed for it (a device without
    // checksum offload fails with EIO; the socket then cuts buffers itself).
    bool gso_supported() const;
    // UDP_GRO is on (asked for and taken by the kernel, Linux 5.0+).
    bool gro_enabled() const;

    struct Stats {
        uint64_t receive_calls{};       // recvmmsg calls that returned datagrams
        uint64_t datagrams_received{};
        uint64_t send_calls{};          // sendmmsg calls that sent datagrams
        uint64_t datagrams_sent{};      // as the kernel counts them: a GSO buffer is one
        uint64_t receive_waits{};       // a fiber blocked for readability
        uint64_t send_waits{};          // a fiber blocked for writability
        uint64_t gso_fallbacks{};       // GSO buffers the socket cut itself
    };
    Stats stats() const;
};

// The datagrams a GRO receive coalesced: calls fn(std::span<const uint8_t>)
// for each one.
template <typename Fn>
void for_each_segment(const RecvDatagram& datagram, Fn&& fn)
{
    std::size_t step = datagram.segment_size ? datagram.segment_size : datagram.size;
    if (step == 0) {
        fn(std::span<const uint8_t>{});
        return;
    }
    for (std::size_t offset = 0; offset < datagram.size; offset += step) {
        std::size_t len = std::min(step, datagram.size - offset);
        fn(std::span<const uint8_t>(datagram.buffer.data() + offset, len));
    }
}

}}
