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

// The reactor's I/O, the review M-R5 (docs/memoria-review.md): pipes closed
// and detached under waiting fibers, positional file reads from many fibers,
// the peer of an accepted connection.

#include <memoria/tests/tests.hpp>
#include <memoria/tests/assertions.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/pipe_streams.hpp>
#include <memoria/reactor/file.hpp>
#include <memoria/reactor/socket.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/core/tools/random.hpp>

#include <chrono>
#include <optional>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace memoria {
namespace tests {

using namespace std::chrono_literals;
using namespace memoria::reactor;

// A pipe's input closed while a fiber waits in read(): the reader was never
// woken (close did not wake the end's waiters).
auto pipe_close_wakes_reader_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "PipeCloseWakesReaderTest", [](auto& state){
    auto pipe = assert_ok(open_pipe());
    bool finished = false;
    std::optional<Expected<size_t>> result;

    fibers::fiber reader([&] {
        uint8_t byte;
        result = pipe.input.read(&byte, 1);
        finished = true;
    });
    engine().sleep_for(20ms);
    assert_ok(pipe.input.close());
    for (int c = 0; c < 100 && !finished; c++) {
        engine().sleep_for(10ms);
    }
    if (!finished) {
        reader.detach();    // lost: nothing will wake it
    }
    else {
        assert_ok(reader.join());
    }
    assert_equals(true, finished, "read() returned after close()");
    assert_equals(true, result->has_value(), "read() of a closed end is not an error");
    assert_equals(size_t{0}, **result);
    assert_ok(pipe.output.close());
});

// detach() of an end that read its end of stream handed out the fd and
// still owned it: the stream's destructor closed the caller's fd.
auto pipe_detach_after_eof_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "PipeDetachAfterEofTest", [](auto& state){
    IOHandle fd = -1;
    {
        auto pipe = assert_ok(open_pipe());
        assert_ok(pipe.output.close());
        uint8_t byte;
        assert_equals(size_t{0}, assert_ok(pipe.input.read(&byte, 1)));
        fd = assert_ok(pipe.input.detach());
        assert_equals(true, fd >= 0, "detach() hands out the fd");
    }
    assert_equals(true, ::fcntl(fd, F_GETFD) >= 0, "the detached fd outlives the stream");
    ::close(fd);

    // A closed end has no fd to hand out.
    auto pipe = assert_ok(open_pipe());
    assert_ok(pipe.input.close());
    auto detached = pipe.input.detach();
    assert_equals(true, !detached.has_value(), "detach() of a closed end is an error");
    assert_ok(pipe.output.close());
});

// Positional reads from many fibers: each ran a seek and a read in the
// thread pool, and another's seek came between them.
auto file_positional_reads_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "FilePositionalReadsTest", [](auto& state){
    auto path = state.working_directory_;
    path.append("positional.bin");

    constexpr size_t BLOCK = 512;
    constexpr size_t BLOCKS = 64;
    File file = assert_ok(open_buffered_file(path, FileFlags::RDWR | FileFlags::CREATE | FileFlags::TRUNCATE));
    std::vector<uint8_t> data(BLOCK * BLOCKS);
    for (size_t c = 0; c < data.size(); c++) {
        data[c] = static_cast<uint8_t>(c / BLOCK);
    }
    assert_equals(data.size(), assert_ok(file.write(data.data(), uint64_t{0}, data.size())));

    size_t wrong = 0;
    std::vector<fibers::fiber> readers;
    for (size_t f = 0; f < 32; f++) {
        readers.emplace_back([&, f] {
            std::vector<uint8_t> got(BLOCK);
            for (size_t round = 0; round < 50; round++) {
                const size_t block = (f * 7 + round * 13) % BLOCKS;
                auto rr = file.read(got.data(), block * BLOCK, BLOCK);
                if (!rr || *rr != BLOCK || got[0] != block || got[BLOCK - 1] != block) {
                    wrong++;
                }
            }
        });
    }
    for (auto& ff: readers) {
        assert_ok(ff.join());
    }
    assert_ok(file.close());
    assert_equals(size_t{0}, wrong);
});

// More DMA reads in flight than the reactor's AIO context holds: io_submit()
// failed with EAGAIN and the fibers retried at once, without letting the
// event loop reap a completion (the reactor spun forever).
auto dma_many_reads_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "DmaManyReadsTest", [](auto& state){
    auto path = state.working_directory_;
    path.append("dma.bin");

    DMAFile file = assert_ok(open_dma_file(path, FileFlags::RDWR | FileFlags::CREATE | FileFlags::TRUNCATE));
    const size_t block = file.alignment() > 4096 ? file.alignment() : 4096;
    constexpr size_t BLOCKS = 16;
    auto init = allocate_dma_buffer(block * BLOCKS);
    for (size_t c = 0; c < block * BLOCKS; c++) {
        init.get()[c] = static_cast<uint8_t>(c / block);
    }
    assert_equals(block * BLOCKS, assert_ok(file.write(init.get(), 0, block * BLOCKS)));

    constexpr size_t FIBERS = 1000;
    size_t done = 0, wrong = 0;
    std::vector<fibers::fiber> readers;
    for (size_t f = 0; f < FIBERS; f++) {
        readers.emplace_back([&, f] {
            auto buf = allocate_dma_buffer(block);
            const size_t b = f % BLOCKS;
            auto rr = file.read(buf.get(), b * block, block);
            if (!rr || *rr != block || buf.get()[0] != b) {
                wrong++;
            }
            done++;
        });
    }
    for (auto& ff: readers) {
        assert_ok(ff.join());
    }
    assert_ok(file.close());
    assert_equals(FIBERS, done);
    assert_equals(size_t{0}, wrong);
});

// accept() reported the server's address and port as the peer's.
auto accept_peer_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "AcceptPeerTest", [](auto& state){
    uint16_t port = 16000 + getRandomG(1000);
    ServerSocket server = assert_ok(ServerSocket::create(IPAddress(127,0,0,1), port));
    assert_ok(server.listen());
    ClientSocket client = assert_ok(ClientSocket::create(IPAddress(127,0,0,1), port));
    auto accepted = assert_ok(server.accept());
    const uint16_t peer_port = accepted.ip_port();
    ServerSocketConnection conn = assert_ok(ServerSocketConnection::create(std::move(accepted)));
    assert_equals(true, peer_port != port, "the peer's port is the client's, not the server's");
    assert_ok(conn.close());
    assert_ok(client.close());
    assert_ok(server.close());
});

}}
