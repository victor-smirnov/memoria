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

// Remote frees (docs/memory-design.md, "Remote frees", step 3), through the
// explicit heap API, so that they run in every build, the sanitizer builds
// included: a block freed on another thread is queued to its owner and freed
// by the owner's drain, by its unbinding, or by the freeing thread itself
// when no thread is bound to the owner.

#include <memoria/core/memory/heaps.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

using namespace memoria;
using namespace memoria::memory;

namespace {

constexpr size_t KiB = 1024;
constexpr size_t MiB = 1024 * 1024;

struct Heaps {
    explicit Heaps(const HeapConfig& config) {
        start_heaps(config);
    }
    ~Heaps() {
        bind_thread(-1);
        stop_heaps();
    }
};

HeapConfig small_config(uint32_t cpus)
{
    HeapConfig config;
    config.cpus = cpus;
    config.reserve_per_cpu = 256 * MiB;
    return config;
}

}


TEST_CASE("A free on another thread is queued to the owner and freed by its drain", "[heaps][remote]")
{
    Heaps heaps(small_config(2));
    CpuBinding binding(0);

    std::vector<void*> blocks;
    for (size_t size : {16ul, 100ul, 1000ul, 16384ul, 20000ul, 300000ul}) {
        for (int c = 0; c < 50; c++) {
            blocks.push_back(local_allocate(size));
        }
    }
    HeapStats before = heap_stats(0);
    CHECK(before.remote_pending == 0);

    // A thread bound to CPU 1 and one bound to no CPU free half each.
    std::thread on_cpu1([&] {
        CpuBinding other(1);
        for (size_t c = 0; c < blocks.size(); c += 2) {
            cpu_free(blocks[c]);
        }
    });
    on_cpu1.join();
    std::thread unbound([&] {
        for (size_t c = 1; c < blocks.size(); c += 2) {
            cpu_free(blocks[c]);
        }
    });
    unbound.join();

    HeapStats queued = heap_stats(0);
    CHECK(queued.remote_pending == blocks.size());
    CHECK(queued.small_used == before.small_used);   // in use until the drain
    CHECK(queued.large_spans == before.large_spans);
    REQUIRE_OK(check_heap(0));
    REQUIRE_OK(check_heap(1));

    drain_remote_frees();
    HeapStats drained = heap_stats(0);
    CHECK(drained.remote_pending == 0);
    CHECK(drained.remote_drained == blocks.size());
    CHECK(drained.small_used == 0);
    CHECK(drained.large_spans == 0);
    REQUIRE_OK(check_heap(0));
    CHECK(heap_stats(1).remote_adopted == 0);
}


TEST_CASE("Unbinding frees the queued blocks", "[heaps][remote]")
{
    Heaps heaps(small_config(2));

    std::vector<void*> blocks;
    {
        CpuBinding binding(0);
        for (int c = 0; c < 100; c++) {
            blocks.push_back(local_allocate(48));
        }
        std::thread([&] {
            for (void* block : blocks) {
                cpu_free(block);
            }
        }).join();
        CHECK(heap_stats(0).remote_pending == blocks.size());
    }

    // No thread is bound to CPU 0 now, so its numbers may be read here.
    HeapStats stats = heap_stats(0);
    CHECK(stats.remote_pending == 0);
    CHECK(stats.remote_drained == blocks.size());
    CHECK(stats.small_used == 0);
    REQUIRE_OK(check_heap(0));
}


TEST_CASE("A free to a CPU no thread is bound to is done by the freeing thread", "[heaps][remote]")
{
    Heaps heaps(small_config(2));

    std::vector<void*> blocks;
    std::thread([&] {
        CpuBinding binding(0);
        for (int c = 0; c < 100; c++) {
            blocks.push_back(local_allocate(c % 2 ? 64 : 40000));
        }
    }).join();

    {
        CpuBinding binding(1);
        for (void* block : blocks) {
            cpu_free(block);
        }
    }

    HeapStats stats = heap_stats(0);
    CHECK(stats.remote_adopted == blocks.size());
    CHECK(stats.remote_pending == 0);
    CHECK(stats.small_used == 0);
    CHECK(stats.large_spans == 0);
    REQUIRE_OK(check_heap(0));
    REQUIRE_OK(check_heap(1));

    // The CPU is free to bind again.
    CpuBinding binding(0);
    cpu_free(local_allocate(64));
}


TEST_CASE("Several threads free each other's blocks under load", "[heaps][remote]")
{
    constexpr uint32_t cpus = 4;
    HeapConfig config = small_config(cpus);
    config.decommit_target = 256 * KiB;
    Heaps heaps(config);

    // Each CPU thread allocates and sends most blocks to another thread,
    // which frees them. A thread bound to no CPU (a thread-pool worker)
    // receives a share too.
    struct Mailbox {
        std::mutex mutex;
        std::vector<void*> blocks;
    };
    constexpr uint32_t threads = cpus + 1;
    std::vector<Mailbox> mailboxes(threads);
    std::atomic<uint32_t> producing{cpus};
    std::atomic<uint64_t> freed{0};
    std::atomic<bool> bad{false};
    constexpr uint64_t per_cpu = 200'000;

    auto take_mail = [&](uint32_t self) {
        std::vector<void*> mail;
        {
            std::lock_guard<std::mutex> lock(mailboxes[self].mutex);
            mail.swap(mailboxes[self].blocks);
        }
        for (void* block : mail) {
            if (*static_cast<uint32_t*>(block) >= cpus) {
                bad = true;
            }
            cpu_free(block);
        }
        freed += mail.size();
    };

    auto cpu_thread = [&](uint32_t cpu) {
        CpuBinding binding(static_cast<int>(cpu));
        uint64_t state = cpu * 7919 + 1;
        for (uint64_t c = 0; c < per_cpu; c++) {
            state = state * 6364136223846793005ull + 1442695040888963407ull;
            size_t size = (state >> 33) % 20 == 0 ? 20000 + (state >> 40) % 50000 : 16 + (state >> 40) % 2000;
            void* block = local_allocate(size);
            if (owner_cpu(block) != static_cast<int>(cpu)) {
                bad = true;
            }
            *static_cast<uint32_t*>(block) = cpu;
            uint32_t to = static_cast<uint32_t>((state >> 20) % threads);
            if (to == cpu) {
                cpu_free(block);
                freed++;
            }
            else {
                std::lock_guard<std::mutex> lock(mailboxes[to].mutex);
                mailboxes[to].blocks.push_back(block);
            }
            if (c % 64 == 0) {
                take_mail(cpu);
                drain_remote_frees();
            }
        }
        producing--;
        while (producing.load() > 0) {
            take_mail(cpu);
            drain_remote_frees();
        }
        take_mail(cpu);
    };

    std::vector<std::thread> pool;
    for (uint32_t cpu = 0; cpu < cpus; cpu++) {
        pool.emplace_back(cpu_thread, cpu);
    }
    pool.emplace_back([&] {
        while (producing.load() > 0) {
            take_mail(cpus);
        }
    });
    for (auto& thread : pool) {
        thread.join();
    }
    // Blocks mailed after their receiver's last look: freed here, on a
    // thread bound to no CPU, while no thread is bound to their owners.
    for (uint32_t self = 0; self < threads; self++) {
        take_mail(self);
    }

    CHECK(!bad);
    CHECK(freed == per_cpu * cpus);

    uint64_t remote = 0;
    for (uint32_t cpu = 0; cpu < cpus; cpu++) {
        INFO("CPU " << cpu);
        HeapStats stats = heap_stats(static_cast<int>(cpu));
        CHECK(stats.remote_pending == 0);
        CHECK(stats.small_used == 0);
        CHECK(stats.large_spans == 0);
        REQUIRE_OK(check_heap(static_cast<int>(cpu)));
        remote += stats.remote_drained + stats.remote_adopted;
    }
    CHECK(remote > per_cpu * cpus / 2);
}
