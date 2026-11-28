// Copyright 2026 Ralph Montague
// Copyright 2018 Ralph Montague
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

#include <memory>
#include <optional>
#include <vector>

namespace memoria {
namespace tests {

using namespace memoria::reactor;

// A reader and a writer waiting on one socket at once (ADR 0062 R11h). The reader
// waits first; the writer then fills the send buffer and waits too. One byte from
// the peer must wake the reader. The socket's I/O message held one waiting fiber,
// so the writer's wait replaced the reader's and the reader never woke (the hrpc
// reactor pair hung so, 1-2 runs in 10).
auto socket_two_waiters_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "SocketTwoWaitersTest", [](auto& state){
    uint16_t port = 12000 + getRandomG(1000);
    ServerSocket server = assert_ok(ServerSocket::create(IPAddress(127,0,0,1), port));
    assert_ok(server.listen());

    std::optional<ServerSocketConnection> conn;
    fibers::fiber acceptor([&]() -> Expected<void> {
        LOGOS_TRY(auto data, server.accept());
        LOGOS_TRY(conn, ServerSocketConnection::create(std::move(data)));
        return {};
    });
    // Shared with the reader, which outlives the test if it never wakes.
    auto client = std::make_shared<reactor::ClientSocket>(assert_ok(reactor::ClientSocket::create(IPAddress(127,0,0,1), port)));
    assert_ok(acceptor.join());

    auto read_done = std::make_shared<bool>(false);
    fibers::fiber reader([client, read_done]{
        uint8_t byte{};
        BinaryInputStream in = client->input();
        auto n = in.read(&byte, 1);
        *read_done = n && *n == 1 && byte == 42;
    });
    engine().sleep_for(std::chrono::milliseconds(50));     // the reader waits

    constexpr size_t WRITE_SIZE = 64 * 1024 * 1024;        // far past the send buffer
    std::vector<uint8_t> data(WRITE_SIZE, 7);
    fibers::fiber writer([&]{
        BinaryOutputStream out = client->output();
        assert_ok(out.write_fully(data.data(), data.size()));
    });
    engine().sleep_for(std::chrono::milliseconds(200));    // the writer waits too

    uint8_t byte = 42;
    BinaryOutputStream conn_out = conn->output();
    assert_ok(conn_out.write_fully(&byte, 1));

    for (int c = 0; c < 200 && !*read_done; c++) {
        engine().sleep_for(std::chrono::milliseconds(10));
    }
    bool woke = *read_done;

    // Drain the writer's bytes so it completes.
    std::vector<uint8_t> sink(1024 * 1024);
    BinaryInputStream conn_in = conn->input();
    size_t total = 0;
    while (total < WRITE_SIZE) {
        size_t n = assert_ok(conn_in.read(sink.data(), sink.size()));
        if (n == 0) break;
        total += n;
    }
    assert_ok(writer.join());

    if (woke) {
        assert_ok(reader.join());
    }
    else {
        reader.detach();    // lost: nothing will wake it
    }

    assert_equals(true, woke, "the reader woke while the writer waited");
    assert_equals(WRITE_SIZE, total, "bytes received");
});

}}
