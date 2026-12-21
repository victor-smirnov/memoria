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

#include <memoria/tests/tests.hpp>
#include <memoria/tests/assertions.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>

#include <memoria/fibers/fiber.hpp>

#include <chrono>
#include <memory>

namespace memoria {
namespace tests {

using namespace memoria::reactor;

// close() wakes a fiber blocked in accept(), which returns CLOSED. It used to
// sleep on the closed socket forever.
auto server_socket_close_wakes_accept_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "ServerSocketCloseWakesAcceptTest", [](auto& state){
    uint16_t port = 14000 + getRandomG(1000);
    auto server = std::make_shared<ServerSocket>(assert_ok(ServerSocket::create(IPAddress(127,0,0,1), port)));
    assert_ok(server->listen());

    auto result = std::make_shared<std::optional<Error>>();
    auto done = std::make_shared<bool>(false);
    fibers::fiber acceptor([server, result, done]{
        auto data = server->accept();
        if (!data) {
            *result = std::move(data.error());
        }
        *done = true;
    });

    engine().sleep_for(std::chrono::milliseconds(50));     // the acceptor waits
    assert_equals(false, *done, "accept() returned before any connection");

    assert_ok(server->close());

    for (int c = 0; c < 100 && !*done; c++) {
        engine().sleep_for(std::chrono::milliseconds(10));
    }
    bool woke = *done;
    if (woke) {
        acceptor.join();
    }
    else {
        acceptor.detach();    // lost: nothing will wake it
    }

    assert_equals(true, woke, "accept() returned after close()");
    assert_equals(true, result->has_value(), "accept() failed after close()");
    assert_equals(true, ErrorCode::CLOSED == error_code(**result), "the error is CLOSED");
});

// Client sockets and accepted connections set TCP_NODELAY. Each request here
// is two small writes; with Nagle's algorithm the second waits for the ACK of
// the first, which the peer delays (about 40 ms on Linux), so 50 exchanges took
// about two seconds.
auto socket_nodelay_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "SocketNoDelayTest", [](auto& state){
    uint16_t port = 15000 + getRandomG(1000);
    ServerSocket server = assert_ok(ServerSocket::create(IPAddress(127,0,0,1), port));
    assert_ok(server.listen());

    ClientSocket client = assert_ok(ClientSocket::create(IPAddress(127,0,0,1), port));
    ServerSocketConnection conn = assert_ok(ServerSocketConnection::create(assert_ok(server.accept())));

    constexpr int EXCHANGES = 50;

    fibers::fiber responder([&]() -> Expected<void> {
        BinaryInputStream in = conn.input();
        BinaryOutputStream out = conn.output();
        uint8_t request[2];
        uint8_t response = 1;
        for (int c = 0; c < EXCHANGES; c++) {
            LOGOS_TRY_VOID(in.read_fully(request, 2));
            LOGOS_TRY_VOID(out.write_fully(&response, 1));
        }
        return {};
    });

    BinaryInputStream in = client.input();
    BinaryOutputStream out = client.output();
    uint8_t head = 7, body = 8, response = 0;

    auto t0 = std::chrono::steady_clock::now();
    for (int c = 0; c < EXCHANGES; c++) {
        assert_ok(out.write_fully(&head, 1));
        assert_ok(out.write_fully(&body, 1));
        assert_ok(in.read_fully(&response, 1));
    }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    assert_ok(responder.join());

    assert_equals(true, ms < 1000, "50 two-write exchanges in under a second (Nagle would take about 2 s)");

    assert_ok(client.close());
    assert_ok(conn.close());
    assert_ok(server.close());
});

// SO_REUSEPORT: two listening sockets bind the same port when both ask for
// it, and a third without the option can't.
auto server_socket_reuse_port_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "ServerSocketReusePortTest", [](auto& state){
    ServerSocketOptions options;
    options.reuse_port = true;

    ServerSocket first = assert_ok(ServerSocket::create(IPAddress(127,0,0,1), 0, options));
    uint16_t port = first.port();
    ServerSocket second = assert_ok(ServerSocket::create(IPAddress(127,0,0,1), port, options));
    assert_ok(first.listen());
    assert_ok(second.listen());

    auto third = ServerSocket::create(IPAddress(127,0,0,1), port);
    assert_equals(false, third.has_value(), "a socket without SO_REUSEPORT can't bind the port");

    assert_ok(first.close());
    assert_ok(second.close());
});

}}
