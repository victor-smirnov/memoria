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

// I/O round trips through the reactor on one CPU: a 64-byte ping-pong over a
// loopback TCP connection, and a 4K write and read of a buffered file (the
// reactor runs file I/O in its thread pool).
//
// Each line is the best of 7 runs.
//
//   reactor_bench

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/file.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <vector>

using namespace memoria;
using namespace memoria::reactor;

namespace {

template <typename Fn>
double best_of(int rounds, long ops, Fn&& fn)
{
    double best = 1e300;
    for (int r = 0; r < rounds; r++) {
        auto t0 = std::chrono::steady_clock::now();
        fn();
        auto t1 = std::chrono::steady_clock::now();
        best = std::min(best, std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(ops));
    }
    return best;
}

constexpr size_t MESSAGE = 64;
constexpr long PINGS = 50'000;
constexpr size_t BLOCK = 4096;
constexpr long FILE_OPS = 20'000;

void socket_ping_pong(int rounds)
{
    // A failure in the benchmark's own setup is not measured: it terminates.
    ServerSocket server = value_or_terminate(ServerSocket::create(IPAddress(127, 0, 0, 1), 0));
    value_or_terminate(server.listen());
    uint16_t port = server.port();

    std::optional<ServerSocketConnection> conn;
    fibers::fiber acceptor([&]() -> Expected<void> {
        LOGOS_TRY(auto data, server.accept());
        LOGOS_TRY(conn, ServerSocketConnection::create(std::move(data)));
        return {};
    });
    ClientSocket client = value_or_terminate(ClientSocket::create(IPAddress(127, 0, 0, 1), port));
    value_or_terminate(acceptor.join());

    const long total = PINGS * rounds;
    fibers::fiber echo([&]() -> Expected<void> {
        BinaryInputStream in = conn->input();
        BinaryOutputStream out = conn->output();
        uint8_t buf[MESSAGE];
        for (long c = 0; c < total; c++) {
            LOGOS_TRY_VOID(in.read_fully(buf, MESSAGE));
            LOGOS_TRY_VOID(out.write_fully(buf, MESSAGE));
        }
        return {};
    });

    BinaryInputStream in = client.input();
    BinaryOutputStream out = client.output();
    uint8_t buf[MESSAGE]{};
    double ns = best_of(rounds, PINGS, [&] {
        for (long c = 0; c < PINGS; c++) {
            value_or_terminate(out.write_fully(buf, MESSAGE));
            value_or_terminate(in.read_fully(buf, MESSAGE));
        }
    });
    value_or_terminate(echo.join());

    std::printf("%-40s %10.1f ns/op\n", "socket ping-pong, 64 bytes", ns);

    value_or_terminate(client.close());
    value_or_terminate(conn->close());
    value_or_terminate(server.close());
}

void file_round_trip(int rounds)
{
    auto path = std::filesystem::temp_directory_path() / "memoria_reactor_bench.bin";
    File file = value_or_terminate(open_buffered_file(path, FileFlags::CREATE | FileFlags::RDWR | FileFlags::TRUNCATE));

    std::vector<uint8_t> block(BLOCK, 5);
    double ns = best_of(rounds, FILE_OPS, [&] {
        for (long c = 0; c < FILE_OPS; c++) {
            uint64_t offset = static_cast<uint64_t>(c % 256) * BLOCK;
            value_or_terminate(file.write(block.data(), offset, BLOCK));
            value_or_terminate(file.read(block.data(), offset, BLOCK));
        }
    });

    std::printf("%-40s %10.1f ns/op\n", "buffered file write + read, 4K", ns);

    value_or_terminate(file.close());
    std::filesystem::remove(path);
}

}

int main(int argc, char** argv)
{
    return Application::run(argc, argv, [] {
        ShutdownOnScopeExit shutdown;
        constexpr int rounds = 7;
        socket_ping_pong(rounds);
        file_round_trip(rounds);
        return 0;
    });
}
