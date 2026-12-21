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

// Allocation and free on a CPU heap (docs/memory-design.md) against glibc
// malloc. Each single-thread pattern runs on the heap through
// local_allocate() and cpu_free(), on the heap through its std::pmr
// resource, through malloc and free on a thread bound with Routing::MALLOC
// (the replacement's path to the CPU heap; with the replacement off, glibc),
// through malloc and free on a thread whose malloc is the global heap (the
// replacement's counted path to glibc), and through glibc's own
// __libc_malloc and __libc_free. Every block gets one byte written, so the
// pairs are not elided.
//
// The cross-CPU patterns allocate on one thread and free on another: on
// the heaps that is a remote free, queued to the owner and freed by its
// drain; through malloc and free it is glibc's (its per-thread caches and
// arenas).
//
//   heaps_bench [rounds]
//
// Prints nanoseconds per allocation and free, the best of `rounds` runs
// (default 5).

#include <memoria/core/memory/heaps.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory_resource>
#include <mutex>
#include <random>
#include <thread>
#include <tuple>
#include <vector>

extern "C" {
void* __libc_malloc(size_t size);
void  __libc_free(void* block);
}

using namespace memoria::memory;

namespace {

struct HeapApi {
    static void* allocate(size_t size) { return local_allocate(size); }
    static void free(void* ptr, size_t) { cpu_free(ptr); }
};

struct PmrApi {
    static inline std::pmr::memory_resource* resource;
    static void* allocate(size_t size) { return resource->allocate(size, 16); }
    static void free(void* ptr, size_t size) { resource->deallocate(ptr, size, 16); }
};

struct MallocApi {
    static void* allocate(size_t size) { return std::malloc(size); }
    static void free(void* ptr, size_t) { std::free(ptr); }
};

struct LibcApi {
    static void* allocate(size_t size) { return __libc_malloc(size); }
    static void free(void* ptr, size_t) { __libc_free(ptr); }
};

// MallocApi on a thread bound with Routing::MALLOC.
template <typename Fn>
double routed(Fn&& fn)
{
    bind_thread(0, Routing::MALLOC);
    double ns = fn();
    bind_thread(0, Routing::EXPLICIT);
    return ns;
}

template <typename Fn>
double best_ns(int rounds, uint64_t ops, Fn&& fn)
{
    double best = 1e300;
    for (int r = 0; r < rounds; r++) {
        auto start = std::chrono::steady_clock::now();
        fn();
        auto end = std::chrono::steady_clock::now();
        best = std::min(best, std::chrono::duration<double, std::nano>(end - start).count() / double(ops));
    }
    return best;
}

void touch(void* ptr) {
    *static_cast<volatile char*>(ptr) = 1;
}

// Batches of 64 blocks of one size, freed in reverse order.
template <typename Api>
void lifo(size_t size, uint64_t batches)
{
    void* blocks[64];
    for (uint64_t b = 0; b < batches; b++) {
        for (auto& block : blocks) {
            block = Api::allocate(size);
            touch(block);
        }
        for (int c = 63; c >= 0; c--) {
            Api::free(blocks[c], size);
        }
    }
}

// Batches of 64 blocks of the given sizes, freed in allocation order.
template <typename Api>
void fifo(const std::vector<size_t>& sizes, uint64_t batches)
{
    void* blocks[64];
    size_t pos = 0;
    for (uint64_t b = 0; b < batches; b++) {
        for (auto& block : blocks) {
            block = Api::allocate(sizes[pos++ & (sizes.size() - 1)]);
            touch(block);
        }
        for (int c = 0; c < 64; c++) {
            Api::free(blocks[c], 0);
        }
    }
}

// A working set of 4096 blocks; each step frees a random one and puts a new
// block of a random size in its place.
template <typename Api>
void random_churn(const std::vector<size_t>& sizes, const std::vector<uint32_t>& slots, uint64_t steps)
{
    std::vector<void*> live(4096);
    std::vector<size_t> live_size(4096);
    for (size_t c = 0; c < live.size(); c++) {
        live_size[c] = sizes[c];
        live[c] = Api::allocate(live_size[c]);
        touch(live[c]);
    }
    for (uint64_t s = 0; s < steps; s++) {
        uint32_t slot = slots[s & (slots.size() - 1)];
        Api::free(live[slot], live_size[slot]);
        live_size[slot] = sizes[s & (sizes.size() - 1)];
        live[slot] = Api::allocate(live_size[slot]);
        touch(live[slot]);
    }
    for (size_t c = 0; c < live.size(); c++) {
        Api::free(live[c], live_size[c]);
    }
}

// Producer-heavy: a million blocks allocated and held, then all freed.
template <typename Api>
void produce_then_free(const std::vector<size_t>& sizes, std::vector<void*>& blocks)
{
    for (size_t c = 0; c < blocks.size(); c++) {
        blocks[c] = Api::allocate(sizes[c & (sizes.size() - 1)]);
        touch(blocks[c]);
    }
    for (size_t c = 0; c < blocks.size(); c++) {
        Api::free(blocks[c], sizes[c & (sizes.size() - 1)]);
    }
}

std::vector<size_t> random_sizes(size_t from, size_t to, uint64_t seed)
{
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<size_t> dist(from, to);
    std::vector<size_t> sizes(1 << 16);
    for (auto& size : sizes) {
        size = dist(rng);
    }
    return sizes;
}

void report(const char* name, double heap, double pmr, double routed_malloc, double global_malloc, double glibc)
{
    std::printf("%-34s %8.2f %8.2f %8.2f %8.2f %8.2f   %5.2fx\n",
                name, heap, pmr, routed_malloc, global_malloc, glibc, glibc / heap);
}


// A batch of blocks handed from the allocating thread to the freeing one.
struct Channel {
    std::mutex mutex;
    std::deque<std::vector<void*>> batches;
    bool done{false};
};

// Thread A (bound to CPU 0) allocates `count` blocks of the given sizes in
// batches of 256 and hands each batch to thread B (bound to CPU 1), which
// frees the blocks. With `heap`, through local_allocate() and cpu_free(): B's
// frees are queued to CPU 0, which drains them after each batch. Otherwise
// through malloc and free on threads whose malloc is the global heap.
template <bool heap, typename Alloc, typename Free>
double cross_cpu(int rounds, const std::vector<size_t>& sizes, uint64_t count, Alloc&& alloc, Free&& release)
{
    double best = 1e300;
    for (int r = 0; r < rounds; r++) {
        Channel channel;
        std::atomic<bool> started{false};

        std::thread consumer([&] {
            if (heap) {
                bind_thread(1);
            }
            started = true;
            while (true) {
                std::vector<void*> batch;
                {
                    std::lock_guard<std::mutex> lock(channel.mutex);
                    if (!channel.batches.empty()) {
                        batch = std::move(channel.batches.front());
                        channel.batches.pop_front();
                    }
                    else if (channel.done) {
                        break;
                    }
                }
                for (void* block : batch) {
                    release(block);
                }
                if (batch.empty()) {
                    std::this_thread::yield();
                }
            }
            if (heap) {
                bind_thread(-1);
            }
        });
        while (!started) {
            std::this_thread::yield();
        }

        auto start = std::chrono::steady_clock::now();
        std::vector<void*> batch;
        batch.reserve(256);
        for (uint64_t c = 0; c < count; c++) {
            void* block = alloc(sizes[c & (sizes.size() - 1)]);
            touch(block);
            batch.push_back(block);
            if (batch.size() == 256) {
                {
                    std::lock_guard<std::mutex> lock(channel.mutex);
                    channel.batches.push_back(std::move(batch));
                }
                batch = {};
                batch.reserve(256);
                if (heap) {
                    drain_remote_frees();
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(channel.mutex);
            channel.batches.push_back(std::move(batch));
            channel.done = true;
        }
        consumer.join();
        if (heap) {
            drain_remote_frees();
        }
        auto end = std::chrono::steady_clock::now();
        best = std::min(best, std::chrono::duration<double, std::nano>(end - start).count() / double(count));
    }
    return best;
}

}

int main(int argc, char** argv)
{
    const int rounds = argc > 1 ? std::atoi(argv[1]) : 5;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    HeapConfig config;
    config.cpus = 2;
    config.reserve_per_cpu = size_t{4} << 30;
    start_heaps(config);
    bind_thread(0);
    PmrApi::resource = local_resource();

    std::printf("ns per allocation + free, best of %d runs; malloc %s\n", rounds,
                malloc_replaced() ? "replaced" : "not replaced (both malloc columns are glibc)");
    std::printf("%-34s %8s %8s %8s %8s %8s   %s\n", "pattern", "heap", "pmr", "m-cpu", "m-global", "glibc", "glibc/heap");

    auto routes = [](int rounds, uint64_t ops, auto&& fn) {
        return routed([&] { return best_ns(rounds, ops, fn); });
    };

    const uint64_t batches = 200'000;
    const uint64_t pair_ops = batches * 64;

    for (size_t size : {16ul, 64ul, 256ul, 1024ul, 4096ul, 16384ul}) {
        char name[64];
        std::snprintf(name, sizeof(name), "lifo, %zu bytes", size);
        // glibc trims its heap on every batch of the large sizes; fewer runs.
        const uint64_t n = size >= 4096 ? batches / 20 : batches;
        report(name,
               best_ns(rounds, n * 64, [&] { lifo<HeapApi>(size, n); }),
               best_ns(rounds, n * 64, [&] { lifo<PmrApi>(size, n); }),
               routes(rounds, n * 64, [&] { lifo<MallocApi>(size, n); }),
               best_ns(rounds, n * 64, [&] { lifo<MallocApi>(size, n); }),
               best_ns(rounds, n * 64, [&] { lifo<LibcApi>(size, n); }));
    }

    {
        auto small = random_sizes(16, 512, 1);
        report("fifo, 16..512 bytes",
               best_ns(rounds, pair_ops, [&] { fifo<HeapApi>(small, batches); }),
               best_ns(rounds, pair_ops, [&] { fifo<PmrApi>(small, batches); }),
               routes(rounds, pair_ops, [&] { fifo<MallocApi>(small, batches); }),
               best_ns(rounds, pair_ops, [&] { fifo<MallocApi>(small, batches); }),
               best_ns(rounds, pair_ops, [&] { fifo<LibcApi>(small, batches); }));

        auto medium = random_sizes(512, 16384, 2);
        report("fifo, 512..16384 bytes",
               best_ns(rounds, pair_ops, [&] { fifo<HeapApi>(medium, batches); }),
               best_ns(rounds, pair_ops, [&] { fifo<PmrApi>(medium, batches); }),
               routes(rounds, pair_ops, [&] { fifo<MallocApi>(medium, batches); }),
               best_ns(rounds, pair_ops, [&] { fifo<MallocApi>(medium, batches); }),
               best_ns(rounds, pair_ops, [&] { fifo<LibcApi>(medium, batches); }));
    }

    {
        const uint64_t steps = 5'000'000;
        std::mt19937_64 rng(3);
        std::vector<uint32_t> slots(1 << 16);
        for (auto& slot : slots) {
            slot = static_cast<uint32_t>(rng() % 4096);
        }

        auto small = random_sizes(16, 512, 4);
        report("random churn, 16..512 bytes",
               best_ns(rounds, steps, [&] { random_churn<HeapApi>(small, slots, steps); }),
               best_ns(rounds, steps, [&] { random_churn<PmrApi>(small, slots, steps); }),
               routes(rounds, steps, [&] { random_churn<MallocApi>(small, slots, steps); }),
               best_ns(rounds, steps, [&] { random_churn<MallocApi>(small, slots, steps); }),
               best_ns(rounds, steps, [&] { random_churn<LibcApi>(small, slots, steps); }));

        auto medium = random_sizes(512, 16384, 5);
        report("random churn, 512..16384 bytes",
               best_ns(rounds, steps, [&] { random_churn<HeapApi>(medium, slots, steps); }),
               best_ns(rounds, steps, [&] { random_churn<PmrApi>(medium, slots, steps); }),
               routes(rounds, steps, [&] { random_churn<MallocApi>(medium, slots, steps); }),
               best_ns(rounds, steps, [&] { random_churn<MallocApi>(medium, slots, steps); }),
               best_ns(rounds, steps, [&] { random_churn<LibcApi>(medium, slots, steps); }));
    }

    {
        std::vector<void*> blocks(1'000'000);
        auto small = random_sizes(16, 256, 6);
        report("produce 1M then free, 16..256",
               best_ns(rounds, blocks.size(), [&] { produce_then_free<HeapApi>(small, blocks); }),
               best_ns(rounds, blocks.size(), [&] { produce_then_free<PmrApi>(small, blocks); }),
               routes(rounds, blocks.size(), [&] { produce_then_free<MallocApi>(small, blocks); }),
               best_ns(rounds, blocks.size(), [&] { produce_then_free<MallocApi>(small, blocks); }),
               best_ns(rounds, blocks.size(), [&] { produce_then_free<LibcApi>(small, blocks); }));

        std::vector<size_t> fixed(1 << 16, 64);
        report("produce 1M then free, 64 bytes",
               best_ns(rounds, blocks.size(), [&] { produce_then_free<HeapApi>(fixed, blocks); }),
               best_ns(rounds, blocks.size(), [&] { produce_then_free<PmrApi>(fixed, blocks); }),
               routes(rounds, blocks.size(), [&] { produce_then_free<MallocApi>(fixed, blocks); }),
               best_ns(rounds, blocks.size(), [&] { produce_then_free<MallocApi>(fixed, blocks); }),
               best_ns(rounds, blocks.size(), [&] { produce_then_free<LibcApi>(fixed, blocks); }));

        std::vector<void*> medium_blocks(100'000);
        auto medium = random_sizes(1024, 16384, 7);
        report("produce 100K then free, 1..16 KiB",
               best_ns(rounds, medium_blocks.size(), [&] { produce_then_free<HeapApi>(medium, medium_blocks); }),
               best_ns(rounds, medium_blocks.size(), [&] { produce_then_free<PmrApi>(medium, medium_blocks); }),
               routes(rounds, medium_blocks.size(), [&] { produce_then_free<MallocApi>(medium, medium_blocks); }),
               best_ns(rounds, medium_blocks.size(), [&] { produce_then_free<MallocApi>(medium, medium_blocks); }),
               best_ns(rounds, medium_blocks.size(), [&] { produce_then_free<LibcApi>(medium, medium_blocks); }));
    }

    {
        std::printf("\nns per allocation + free on another thread, best of %d runs\n", rounds);
        std::printf("%-34s %8s %8s   %s\n", "pattern", "heap", "malloc", "malloc/heap");
        const uint64_t count = 4'000'000;
        for (auto [name, from, to] : {std::tuple{"cross-CPU, 16..256 bytes", 16ul, 256ul},
                                      std::tuple{"cross-CPU, 64 bytes", 64ul, 64ul},
                                      std::tuple{"cross-CPU, 512..16384 bytes", 512ul, 16384ul}})
        {
            auto sizes = random_sizes(from, to, 8);
            double heap = cross_cpu<true>(rounds, sizes, count,
                                          [](size_t size) { return local_allocate(size); },
                                          [](void* block) { cpu_free(block); });
            double glibc = cross_cpu<false>(rounds, sizes, count,
                                            [](size_t size) { return std::malloc(size); },
                                            [](void* block) { std::free(block); });
            std::printf("%-34s %8.2f %8.2f   %5.2fx\n", name, heap, glibc, glibc / heap);
        }
        HeapStats cpu0 = heap_stats(0);
        std::printf("CPU 0: %llu remote frees drained, %llu adopted\n",
                    static_cast<unsigned long long>(cpu0.remote_drained),
                    static_cast<unsigned long long>(cpu0.remote_adopted));
    }

    HeapStats stats = heap_stats(0);
    std::printf("heap after the runs: committed %zu KiB, high water %zu KiB, %zu small spans, %llu decommits\n",
                stats.committed >> 10, stats.high_water >> 10, stats.small_spans,
                static_cast<unsigned long long>(stats.decommits));

    bind_thread(-1);
    if (!malloc_replaced()) {
        // Once malloc has used the heaps they stay until the process exits.
        stop_heaps();
    }
    return 0;
}
