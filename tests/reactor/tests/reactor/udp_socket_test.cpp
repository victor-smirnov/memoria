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

// The reactor's UDP sockets (runtimes/reactor/include/memoria/reactor/udp_socket.hpp)
// on loopback: batches, blocking and timed receive, close with waiters,
// GSO and GRO, ECN, IPv6, argument errors and fd release.

#include <memoria/tests/tests.hpp>
#include <memoria/tests/assertions.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/udp_socket.hpp>

#include <memoria/fibers/fiber.hpp>

#include <array>
#include <chrono>
#include <filesystem>
#include <memory>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace memoria {
namespace tests {

using namespace memoria::reactor;

namespace {

const IPAddress LOOPBACK(127, 0, 0, 1);

void assert_true(bool value, const char* what) {
    assert_equals(true, value, what);
}

// A datagram's payload: its index in the first two bytes, then a pattern.
std::vector<uint8_t> payload(size_t idx, size_t size)
{
    std::vector<uint8_t> data(size);
    for (size_t c = 0; c < size; c++) {
        data[c] = static_cast<uint8_t>((idx * 31 + c) & 0xFF);
    }
    if (size >= 2) {
        data[0] = static_cast<uint8_t>(idx & 0xFF);
        data[1] = static_cast<uint8_t>(idx >> 8);
    }
    return data;
}

bool has_payload(std::span<const uint8_t> got, size_t idx, size_t size)
{
    auto want = payload(idx, size);
    return got.size() == size && std::equal(want.begin(), want.end(), got.begin());
}

struct RecvBuffers {
    std::vector<std::vector<uint8_t>> storage;
    std::vector<RecvDatagram> datagrams;

    RecvBuffers(size_t count, size_t size): storage(count, std::vector<uint8_t>(size)), datagrams(count)
    {
        for (size_t c = 0; c < count; c++) {
            datagrams[c].buffer = storage[c];
        }
    }
};

bool ipv6_loopback_available()
{
    int fd = ::socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd < 0) {
        return false;
    }
    sockaddr_in6 addr{};
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_loopback;
    bool ok = ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    ::close(fd);
    return ok;
}

size_t open_fds() {
    size_t n = 0;
    for ([[maybe_unused]] auto& entry: std::filesystem::directory_iterator("/proc/self/fd")) {
        n++;
    }
    return n;
}

}


// 300 datagrams in batches of 32 one way, each checked for content, order and
// sender; the receiver gets them in batches too.
auto udp_batch_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "UdpBatchTest", [](auto& state){
    UdpSocket a = assert_ok(UdpSocket::create(LOOPBACK, 0, {.receive_buffer = 4 * 1024 * 1024}));
    UdpSocket b = assert_ok(UdpSocket::create(LOOPBACK, 0));
    assert_true(a.local_address().port() != 0, "a free port was bound");

    constexpr size_t COUNT = 300;
    std::vector<std::vector<uint8_t>> data;
    std::vector<SendDatagram> out;
    for (size_t c = 0; c < COUNT; c++) {
        data.push_back(payload(c, 100 + c));
    }
    for (size_t c = 0; c < COUNT; c++) {
        out.push_back(SendDatagram{.data = data[c], .peer = &a.local_address()});
    }
    assert_ok(b.send_all(out));
    assert_true(b.stats().send_calls >= COUNT / 32, "sendmmsg batches");
    assert_true(b.stats().send_calls < COUNT, "fewer calls than datagrams");

    RecvBuffers in(64, 2048);
    size_t got = 0;
    while (got < COUNT)
    {
        size_t n = assert_ok(a.receive(in.datagrams));
        assert_true(n > 0, "receive() returned datagrams");
        for (size_t c = 0; c < n; c++) {
            const RecvDatagram& dg = in.datagrams[c];
            assert_true(has_payload(std::span<const uint8_t>(dg.buffer.data(), dg.size), got, 100 + got), "payload in order");
            assert_true(dg.peer == b.local_address(), "sender address");
            assert_equals(false, dg.truncated, "truncated");
            got++;
        }
    }
    assert_true(a.stats().receive_calls < COUNT, "recvmmsg batches");
    assert_equals(size_t{0}, assert_ok(a.try_receive(in.datagrams)), "nothing left");

    assert_ok(a.close());
    assert_ok(b.close());
});


// A fiber blocked in receive() wakes when a datagram arrives; a timed
// receive() returns 0 at its deadline; close() wakes a blocked receiver.
auto udp_blocking_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "UdpBlockingTest", [](auto& state){
    UdpSocket a = assert_ok(UdpSocket::create(LOOPBACK, 0));
    UdpSocket b = assert_ok(UdpSocket::create(LOOPBACK, 0));

    size_t received = 99;
    fibers::fiber reader([&]{
        RecvBuffers in(4, 256);
        received = assert_ok(a.receive(in.datagrams));
    });
    engine().sleep_for(std::chrono::milliseconds(20));
    assert_equals(size_t{99}, received, "the reader is still waiting");
    assert_true(a.stats().receive_waits >= 1, "the reader waited");

    auto msg = payload(1, 10);
    SendDatagram dg{.data = msg, .peer = &a.local_address()};
    assert_ok(b.send_all(std::span(&dg, 1)));
    assert_ok(reader.join());
    assert_equals(size_t{1}, received, "datagrams received after the wait");

    // The deadline.
    RecvBuffers in(4, 256);
    auto t0 = UdpSocket::Clock::now();
    size_t n = assert_ok(a.receive(in.datagrams, t0 + std::chrono::milliseconds(30)));
    auto waited = UdpSocket::Clock::now() - t0;
    assert_equals(size_t{0}, n, "a timed out receive");
    assert_true(waited >= std::chrono::milliseconds(30), "waited until the deadline");

    // A datagram before the deadline: the deadline's timer must not fire
    // later into a fiber that has moved on.
    fibers::fiber sender([&]{
        engine().sleep_for(std::chrono::milliseconds(5));
        assert_ok(b.send_all(std::span(&dg, 1)));
    });
    n = assert_ok(a.receive(in.datagrams, UdpSocket::Clock::now() + std::chrono::seconds(5)));
    assert_equals(size_t{1}, n, "received before the deadline");
    assert_ok(sender.join());

    // Two readers wait; close() wakes both and they return 0.
    size_t r1 = 99, r2 = 99;
    fibers::fiber reader1([&]{ RecvBuffers b1(1, 64); r1 = assert_ok(a.receive(b1.datagrams)); });
    fibers::fiber reader2([&]{ RecvBuffers b2(1, 64); r2 = assert_ok(a.receive(b2.datagrams, UdpSocket::Clock::now() + std::chrono::seconds(10))); });
    engine().sleep_for(std::chrono::milliseconds(10));
    assert_ok(a.close());
    assert_ok(reader1.join());
    assert_ok(reader2.join());
    assert_equals(size_t{0}, r1, "first reader after close");
    assert_equals(size_t{0}, r2, "second reader after close");
    assert_true(a.is_closed(), "closed");
    assert_equals(size_t{0}, assert_ok(a.receive(in.datagrams)), "receive on a closed socket");
    assert_equals(size_t{0}, assert_ok(a.send(std::span(&dg, 1))), "send on a closed socket");

    assert_ok(b.close());
});


// GSO sends a buffer as datagrams of segment_size; a receiver without GRO
// gets them one by one, a receiver with GRO gets them coalesced. With the
// gso option off the socket cuts the buffer itself.
auto udp_gso_gro_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "UdpGsoGroTest", [](auto& state){
    constexpr size_t SEGMENT = 1200;
    constexpr size_t SEGMENTS = 10;
    constexpr size_t LAST = 500;
    std::vector<uint8_t> buffer;
    for (size_t c = 0; c < SEGMENTS; c++) {
        auto seg = payload(c, c + 1 < SEGMENTS ? SEGMENT : LAST);
        buffer.insert(buffer.end(), seg.begin(), seg.end());
    }

    auto check_plain = [&](UdpSocket& sender, UdpSocket& receiver) {
        SendDatagram dg{.data = buffer, .peer = &receiver.local_address(), .segment_size = SEGMENT};
        assert_ok(sender.send_all(std::span(&dg, 1)));

        RecvBuffers in(16, 2048);
        size_t got = 0;
        while (got < SEGMENTS) {
            size_t n = assert_ok(receiver.receive(in.datagrams, UdpSocket::Clock::now() + std::chrono::seconds(5)));
            assert_true(n > 0, "segments arrive");
            for (size_t c = 0; c < n; c++) {
                const RecvDatagram& r = in.datagrams[c];
                assert_equals(uint16_t{0}, r.segment_size, "no GRO on the receiver");
                assert_true(has_payload(std::span<const uint8_t>(r.buffer.data(), r.size), got, got + 1 < SEGMENTS ? SEGMENT : LAST), "segment payload");
                got++;
            }
        }
    };

    UdpSocket receiver = assert_ok(UdpSocket::create(LOOPBACK, 0));

    UdpSocket gso = assert_ok(UdpSocket::create(LOOPBACK, 0));
    if (gso.gso_supported()) {
        check_plain(gso, receiver);
        assert_equals(uint64_t{1}, gso.stats().datagrams_sent, "one GSO buffer for the kernel");
    }
    else {
        state.out() << "UDP_SEGMENT is not supported by this kernel; the GSO path is not tested\n";
    }

    UdpSocket cut = assert_ok(UdpSocket::create(LOOPBACK, 0, {.gso = false}));
    assert_equals(false, cut.gso_supported(), "gso off");
    check_plain(cut, receiver);
    assert_equals(uint64_t{SEGMENTS}, cut.stats().datagrams_sent, "cut into datagrams by the socket");

    // A cut buffer in a batch with plain datagrams, the batch smaller than
    // the parts: order is kept across sendmmsg calls.
    {
        UdpSocket small = assert_ok(UdpSocket::create(LOOPBACK, 0, {.gso = false, .batch = 3}));
        auto before = payload(100, 50);
        auto after = payload(101, 60);
        std::array<SendDatagram, 3> dgs{
            SendDatagram{.data = before, .peer = &receiver.local_address()},
            SendDatagram{.data = buffer, .peer = &receiver.local_address(), .segment_size = SEGMENT},
            SendDatagram{.data = after, .peer = &receiver.local_address()},
        };
        assert_equals(size_t{3}, assert_ok(small.send(dgs)), "datagrams sent");

        RecvBuffers in(32, 2048);
        std::vector<std::vector<uint8_t>> got;
        while (got.size() < SEGMENTS + 2) {
            size_t n = assert_ok(receiver.receive(in.datagrams, UdpSocket::Clock::now() + std::chrono::seconds(5)));
            assert_true(n > 0, "datagrams arrive");
            for (size_t c = 0; c < n; c++) {
                got.emplace_back(in.datagrams[c].buffer.begin(), in.datagrams[c].buffer.begin() + in.datagrams[c].size);
            }
        }
        assert_true(has_payload(got.front(), 100, 50), "first datagram");
        assert_true(has_payload(got.back(), 101, 60), "last datagram");
        for (size_t c = 0; c < SEGMENTS; c++) {
            assert_true(has_payload(got[c + 1], c, c + 1 < SEGMENTS ? SEGMENT : LAST), "cut segment in order");
        }
        assert_ok(small.close());
    }

    UdpSocket gro = assert_ok(UdpSocket::create(LOOPBACK, 0, {.gro = true}));
    if (gro.gro_enabled() && gso.gso_supported())
    {
        SendDatagram dg{.data = buffer, .peer = &gro.local_address(), .segment_size = SEGMENT};
        assert_ok(gso.send_all(std::span(&dg, 1)));

        RecvBuffers in(4, 65536);
        size_t segments = 0;
        size_t receives = 0;
        while (segments < SEGMENTS) {
            size_t n = assert_ok(gro.receive(in.datagrams, UdpSocket::Clock::now() + std::chrono::seconds(5)));
            assert_true(n > 0, "coalesced datagrams arrive");
            for (size_t c = 0; c < n; c++) {
                receives++;
                for_each_segment(in.datagrams[c], [&](std::span<const uint8_t> seg) {
                    assert_true(has_payload(seg, segments, segments + 1 < SEGMENTS ? SEGMENT : LAST), "GRO segment payload");
                    segments++;
                });
            }
        }
        assert_true(receives < SEGMENTS, "GRO coalesced segments");
    }
    else {
        state.out() << "UDP_GRO or UDP_SEGMENT is not supported by this kernel; the GRO path is not tested\n";
    }

    assert_ok(gro.close());
    assert_ok(gso.close());
    assert_ok(cut.close());
    assert_ok(receiver.close());
});


// ECN codepoints set per datagram arrive at the receiver, on IPv4 and IPv6.
auto udp_ecn_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "UdpEcnTest", [](auto& state){
    auto check = [&](const IPAddress& address) {
        UdpSocket a = assert_ok(UdpSocket::create(address, 0, {.ecn = true}));
        UdpSocket b = assert_ok(UdpSocket::create(address, 0, {.ecn = true}));

        auto data = payload(0, 32);
        std::array<SendDatagram, 4> out{
            SendDatagram{.data = data, .peer = &a.local_address(), .ecn = Ecn::NOT_ECT},
            SendDatagram{.data = data, .peer = &a.local_address(), .ecn = Ecn::ECT_0},
            SendDatagram{.data = data, .peer = &a.local_address(), .ecn = Ecn::ECT_1},
            SendDatagram{.data = data, .peer = &a.local_address(), .ecn = Ecn::CE},
        };
        assert_ok(b.send_all(out));

        RecvBuffers in(4, 64);
        size_t got = 0;
        while (got < 4) {
            size_t n = assert_ok(a.receive(std::span(in.datagrams).subspan(got), UdpSocket::Clock::now() + std::chrono::seconds(5)));
            assert_true(n > 0, "datagrams arrive");
            got += n;
        }
        for (size_t c = 0; c < 4; c++) {
            assert_equals(static_cast<int>(out[c].ecn), static_cast<int>(in.datagrams[c].ecn), "ECN codepoint of datagram {}", c);
        }
        assert_ok(a.close());
        assert_ok(b.close());
    };

    check(LOOPBACK);
    if (ipv6_loopback_available()) {
        check(IPAddress("::1", false));
    }
    else {
        state.out() << "no IPv6 loopback; the IPv6 case is not tested\n";
    }
});


// IPv6 and a dual-stack socket that takes IPv4 traffic as v4-mapped
// addresses; a connected socket sends without a destination.
auto udp_ipv6_connect_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "UdpIpv6ConnectTest", [](auto& state){
    UdpSocket a4 = assert_ok(UdpSocket::create(LOOPBACK, 0));
    UdpSocket b4 = assert_ok(UdpSocket::create(LOOPBACK, 0));
    assert_ok(b4.connect(a4.local_address()));

    auto data = payload(7, 40);
    SendDatagram dg{.data = data};
    assert_ok(b4.send_all(std::span(&dg, 1)));

    RecvBuffers in(1, 64);
    assert_equals(size_t{1}, assert_ok(a4.receive(in.datagrams, UdpSocket::Clock::now() + std::chrono::seconds(5))), "connected send");
    assert_true(in.datagrams[0].peer == b4.local_address(), "sender of the connected send");

    if (!ipv6_loopback_available()) {
        state.out() << "no IPv6 loopback; the IPv6 cases are not tested\n";
        return;
    }

    UdpSocket a6 = assert_ok(UdpSocket::create(IPAddress("::1", false), 0));
    UdpSocket b6 = assert_ok(UdpSocket::create(IPAddress("::1", false), 0));
    assert_true(a6.local_address().is_v6(), "IPv6 socket");
    SendDatagram dg6{.data = data, .peer = &a6.local_address()};
    assert_ok(b6.send_all(std::span(&dg6, 1)));
    assert_equals(size_t{1}, assert_ok(a6.receive(in.datagrams, UdpSocket::Clock::now() + std::chrono::seconds(5))), "IPv6 datagram");
    assert_true(in.datagrams[0].peer == b6.local_address(), "IPv6 sender");

    // Dual stack: bound to ::, reached at 127.0.0.1.
    UdpSocket dual = assert_ok(UdpSocket::create(IPAddress("::", false), 0, {.v6_only = false}));
    SocketAddress dual_v4(LOOPBACK, dual.local_address().port());
    UdpSocket c4 = assert_ok(UdpSocket::create(LOOPBACK, 0));
    SendDatagram to_dual{.data = data, .peer = &dual_v4};
    assert_ok(c4.send_all(std::span(&to_dual, 1)));
    assert_equals(size_t{1}, assert_ok(dual.receive(in.datagrams, UdpSocket::Clock::now() + std::chrono::seconds(5))), "IPv4 datagram on a dual-stack socket");
    assert_true(in.datagrams[0].peer.is_v6(), "a v4-mapped sender address");
    assert_equals(c4.local_address().port(), in.datagrams[0].peer.port(), "the sender's port");

    // And back to the v4-mapped address.
    SocketAddress mapped = in.datagrams[0].peer;
    SendDatagram back{.data = data, .peer = &mapped};
    assert_ok(dual.send_all(std::span(&back, 1)));
    assert_equals(size_t{1}, assert_ok(c4.receive(in.datagrams, UdpSocket::Clock::now() + std::chrono::seconds(5))), "reply to a v4-mapped address");
});


// Argument errors are INVALID_ARGUMENT; a long datagram into a short buffer
// is truncated; datagrams before a failing one are sent and counted.
auto udp_errors_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "UdpErrorsTest", [](auto& state){
    UdpSocket a = assert_ok(UdpSocket::create(LOOPBACK, 0));
    UdpSocket b = assert_ok(UdpSocket::create(LOOPBACK, 0));

    auto bad_batch = UdpSocket::create(LOOPBACK, 0, {.batch = 0});
    assert_true(!bad_batch && error_code(bad_batch.error()) == ErrorCode::INVALID_ARGUMENT, "batch 0 is invalid");

    auto data = payload(3, 100);
    SendDatagram no_peer{.data = data};
    auto r = b.send(std::span(&no_peer, 1));
    assert_true(!r && error_code(r.error()) == ErrorCode::INVALID_ARGUMENT, "no destination on an unconnected socket");

    std::vector<uint8_t> big(65 * 100);
    SendDatagram too_many{.data = big, .peer = &a.local_address(), .segment_size = 100};
    r = b.send(std::span(&too_many, 1));
    assert_true(!r && error_code(r.error()) == ErrorCode::INVALID_ARGUMENT, "more than 64 GSO segments");

    // Two good datagrams, then a bad one: 2 sent, then the error.
    std::array<SendDatagram, 3> mixed{
        SendDatagram{.data = data, .peer = &a.local_address()},
        SendDatagram{.data = data, .peer = &a.local_address()},
        no_peer,
    };
    assert_equals(size_t{2}, assert_ok(b.send(mixed)), "datagrams before the bad one");
    r = b.send(std::span(mixed).subspan(2));
    assert_true(!r && error_code(r.error()) == ErrorCode::INVALID_ARGUMENT, "then the bad one");

    // A datagram larger than the kernel takes: EMSGSIZE is an I/O error.
    std::vector<uint8_t> huge(70000);
    SendDatagram oversize{.data = huge, .peer = &a.local_address()};
    r = b.send(std::span(&oversize, 1));
    assert_true(!r && error_code(r.error()) == ErrorCode::IO, "an oversized datagram");

    // Truncation.
    RecvBuffers in(2, 10);
    size_t n = 0;
    while (n < 2) {
        n += assert_ok(a.receive(std::span(in.datagrams).subspan(n), UdpSocket::Clock::now() + std::chrono::seconds(5)));
    }
    assert_equals(true, in.datagrams[0].truncated, "truncated");
    assert_equals(size_t{10}, in.datagrams[0].size, "bytes kept");

    assert_ok(a.close());
    assert_ok(b.close());
});


// Sockets release their fds, also when they are dropped without close().
auto udp_fd_release_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "UdpFdReleaseTest", [](auto& state){
    {
        UdpSocket warmup = assert_ok(UdpSocket::create(LOOPBACK, 0));
        assert_ok(warmup.close());
    }
    size_t before = open_fds();
    for (int c = 0; c < 200; c++) {
        UdpSocket s = assert_ok(UdpSocket::create(LOOPBACK, 0, {.gro = true, .ecn = true}));
        if (c % 2) {
            assert_ok(s.close());
        }
    }
    assert_equals(before, open_fds(), "open fds after the sockets are gone");
});

}}
