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

#include <filesystem>
#include <optional>

namespace memoria {
namespace tests {

using namespace memoria::reactor;

namespace {

size_t open_fds() {
    size_t n = 0;
    for ([[maybe_unused]] auto& entry: std::filesystem::directory_iterator("/proc/self/fd")) {
        n++;
    }
    return n;
}

}

// Client sockets and accepted connections release their fds. close() only shut
// them down, so every connection used to leave two fds open until exit.
auto socket_fd_release_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "SocketFdReleaseTest", [](auto& state){
    uint16_t port = 13000 + getRandomG(1000);
    ServerSocket server = assert_ok(ServerSocket::create(IPAddress(127,0,0,1), port));
    assert_ok(server.listen());

    constexpr size_t CONNECTIONS = 200;

    auto one_round = [&]{
        // The handshake completes in the listen backlog, so accept() after
        // connect() does not wait.
        ClientSocket client = assert_ok(ClientSocket::create(IPAddress(127,0,0,1), port));
        ServerSocketConnection conn = assert_ok(ServerSocketConnection::create(assert_ok(server.accept())));

        uint8_t byte = 42, got = 0;
        BinaryOutputStream out = client.output();
        assert_ok(out.write_fully(&byte, 1));
        BinaryInputStream in = conn.input();
        assert_equals(size_t{1}, assert_ok(in.read(&got, 1)), "bytes read");
        assert_equals(42, int(got), "byte read");

        assert_ok(client.close());
        assert_ok(conn.close());
    };

    one_round();    // the first round may open fds that stay (the engine's own)
    size_t before = open_fds();

    for (size_t c = 0; c < CONNECTIONS; c++) {
        one_round();
    }

    size_t after = open_fds();
    assert_equals(before, after, "open fds after the connections are gone");
});

}}
