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

// The block I/O stack's costs per block (docs/io-stack-design.md): a 4 KiB
// read straight from a RAM device, through the queue, and as a cache miss;
// and a dirty block written by a plugged flush. Count instructions:
//
//   valgrind --tool=callgrind --toggle-collect='*run_probe*' \
//       build/release/benchmarks/io_queue_bench <mode> <n>
//
// and divide by n. Modes: device, queue, cache, flush; and over a file in
// TMPDIR (callgrind counts the user space only, not the kernel's work):
// file-sync, a cache miss through the synchronous driver, and file-ring, a
// cache miss through the thread's io_uring, the main context reaping
// (docs/swmr-aio-design.md, S5 D5).

#include <memoria/store/device/block_cache.hpp>
#include <memoria/store/device/io_queue.hpp>
#include <memoria/store/device/ring_driver.hpp>
#include <memoria/core/io/io_ring.hpp>

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

using namespace memoria;
using namespace memoria::store;

namespace {

constexpr size_t B = DEVICE_ALIGNMENT;
constexpr size_t BLOCKS = 16384;

[[gnu::noinline]] uint64_t run_file_probe(size_t n, FileDevice& file, bool ringed)
{
    uint64_t sum = 0;
    std::unique_ptr<io::IoRing> ring;
    std::optional<io::IoRing::Binding> binding;
    if (ringed) {
        auto made = io::IoRing::make(64);
        if (!made) {
            std::abort();
        }
        ring = std::move(*made);
        binding.emplace(*ring);
    }
    {
        RingDriver driver(file);
        BlockCache cache(driver, 0);
        for (size_t c = 0; c < n; c++) {
            auto pin = cache.get((c % BLOCKS) * B, B);
            if (!pin) {
                std::abort();
            }
            sum += pin->data()[0];
        }
    }
    return sum;
}

[[gnu::noinline]] uint64_t run_probe(std::string_view mode, size_t n, RamDevice& dev)
{
    uint64_t sum = 0;
    AlignedBuffer buf(B);
    if (mode == "device") {
        for (size_t c = 0; c < n; c++) {
            if (!dev.read((c % BLOCKS) * B, buf.span())) {
                std::abort();
            }
            sum += buf.data()[0];
        }
    }
    else if (mode == "queue") {
        IoQueue queue(dev);
        for (size_t c = 0; c < n; c++) {
            if (!queue.read((c % BLOCKS) * B, buf.span())) {
                std::abort();
            }
            sum += buf.data()[0];
        }
    }
    else if (mode == "cache") {
        BlockCache cache(dev, 0);
        for (size_t c = 0; c < n; c++) {
            auto pin = cache.get((c % BLOCKS) * B, B);
            if (!pin) {
                std::abort();
            }
            sum += pin->data()[0];
        }
    }
    else if (mode == "flush") {
        BlockCache cache(dev, size_t{1} << 40);
        for (size_t done = 0; done < n;) {
            for (size_t c = 0; c < 64 && done < n; c++, done++) {
                auto pin = cache.create(((done % BLOCKS) / 64 * 64 + c) * B, B);
                if (!pin) {
                    std::abort();
                }
            }
            if (!cache.flush()) {
                std::abort();
            }
        }
        sum = cache.queue().stats().writes;
    }
    else {
        std::fprintf(stderr, "modes: device, queue, cache, flush, file-sync, file-ring\n");
        std::exit(2);
    }
    return sum;
}

}

int main(int argc, char** argv)
{
    std::string_view mode = argc > 1 ? argv[1] : "queue";
    size_t n = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 100000;
    uint64_t sum;
    if (mode == "file-sync" || mode == "file-ring") {
        const char* tmp = std::getenv("TMPDIR");
        std::filesystem::path path = std::filesystem::path(tmp ? tmp : "/tmp") /
                                     ("memoria-io-bench-" + std::to_string(::getpid()));
        auto file = FileDevice::open(path, FileDeviceOptions{.create = true, .initial_size = BLOCKS * B});
        if (!file) {
            std::fprintf(stderr, "can't create %s\n", path.c_str());
            return 1;
        }
        sum = run_file_probe(n, **file, mode == "file-ring");
        file->reset();
        std::filesystem::remove(path);
    }
    else {
        RamDevice dev(BLOCKS * B);
        sum = run_probe(mode, n, dev);
    }
    std::printf("%s: %zu blocks, %llu\n", std::string(mode).c_str(), n, static_cast<unsigned long long>(sum));
    return 0;
}
