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

// The model-based test of the CPU heaps (docs/memory-design.md, "Introspection
// and checks"): random allocations and frees of random sizes and alignments
// on several CPU heaps, against a model of the live blocks. Each block is
// filled with a pattern of its own and checked when it is freed; the model
// checks that no two live blocks overlap, and check_heap() and the
// statistics are compared with it as the test goes.
//
// The seed is printed; MEMORIA_HEAP_MBT_SEED=<seed> repeats a run, and
// MEMORIA_HEAP_MBT_STEPS=<n> changes its length.
//
// Frees are cross-CPU too (step 3): the single-threaded test frees some
// blocks while bound to another CPU or to none, which the freeing thread
// does itself, as no thread holds the owner's heap. The multi-threaded test
// runs one thread per CPU heap, each with its own model; each thread sends
// some of its blocks to another, which frees them, so they are queued to
// their owner and freed by its drain.

#include <memoria/core/memory/heaps.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace memoria;
using namespace memoria::memory;

namespace {

constexpr size_t KiB = 1024;
constexpr size_t MiB = 1024 * 1024;

// Starts the heaps for one test and stops them at its end, failed or not.
struct Heaps {
    explicit Heaps(const HeapConfig& config) {
        start_heaps(config);
    }
    ~Heaps() {
        bind_thread(-1);
        stop_heaps();
    }
};

uint64_t env_u64(const char* name, uint64_t fallback)
{
    if (const char* value = std::getenv(name)) {
        return std::strtoull(value, nullptr, 0);
    }
    return fallback;
}

uint64_t mbt_seed()
{
    if (std::getenv("MEMORIA_HEAP_MBT_SEED")) {
        return env_u64("MEMORIA_HEAP_MBT_SEED", 0);
    }
    std::random_device device;
    return (uint64_t{device()} << 32) | device();
}

// The pattern of a block: a stream of 64-bit words from its id.
uint64_t pattern_word(uint64_t& state)
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

void fill(void* block, size_t size, uint64_t id)
{
    uint64_t state = id * 0x9E3779B97F4A7C15ull + 1;
    unsigned char* bytes = static_cast<unsigned char*>(block);
    size_t c = 0;
    for (; c + 8 <= size; c += 8) {
        uint64_t word = pattern_word(state);
        std::memcpy(bytes + c, &word, 8);
    }
    uint64_t word = pattern_word(state);
    for (; c < size; c++) {
        bytes[c] = static_cast<unsigned char>(word >> ((c & 7) * 8));
    }
}

// The offset of the first byte that differs from the pattern, or `size`.
size_t verify(const void* block, size_t size, uint64_t id)
{
    uint64_t state = id * 0x9E3779B97F4A7C15ull + 1;
    const unsigned char* bytes = static_cast<const unsigned char*>(block);
    size_t c = 0;
    for (; c + 8 <= size; c += 8) {
        uint64_t word = pattern_word(state);
        if (std::memcmp(bytes + c, &word, 8) != 0) {
            return c;
        }
    }
    uint64_t word = pattern_word(state);
    for (; c < size; c++) {
        if (bytes[c] != static_cast<unsigned char>(word >> ((c & 7) * 8))) {
            return c;
        }
    }
    return size;
}

struct Request {
    size_t size;
    size_t align;
};

Request random_request(std::mt19937_64& rng)
{
    auto uniform = [&](size_t from, size_t to) {
        return std::uniform_int_distribution<size_t>(from, to)(rng);
    };

    size_t size;
    unsigned kind = static_cast<unsigned>(uniform(0, 99));
    if (kind < 65) {
        size = uniform(0, 256);
    }
    else if (kind < 90) {
        size = uniform(257, MAX_SMALL_SIZE);
    }
    else if (kind < 98) {
        size = uniform(MAX_SMALL_SIZE + 1, 256 * KiB);
    }
    else {
        size = uniform(256 * KiB, 4 * MiB);
    }

    size_t align = HEAP_MIN_ALIGN;
    if (uniform(0, 99) < 8) {
        align = size_t{1} << uniform(5, uniform(0, 9) == 0 ? 21 : 13);
    }
    return Request{size, align};
}

struct Block {
    int cpu;
    size_t size;
    size_t usable;
    uint64_t id;
    bool small;
    size_t index;   // in Model::order
};

// The live blocks of all heaps, by address, and a vector of them for picking
// one at random.
struct Model {
    std::map<uintptr_t, Block> blocks;
    std::vector<uintptr_t> order;
    std::vector<std::vector<uint64_t>> class_used;   // [cpu][class]
    std::vector<uint64_t> large;                     // [cpu]

    explicit Model(uint32_t cpus):
        class_used(cpus, std::vector<uint64_t>(SIZE_CLASSES)),
        large(cpus)
    {}

    void add(void* ptr, const Block& block)
    {
        uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        auto [it, inserted] = blocks.emplace(addr, block);
        REQUIRE(inserted);
        it->second.index = order.size();
        order.push_back(addr);

        // The new block's usable bytes overlap no other live block.
        if (it != blocks.begin()) {
            auto prev = std::prev(it);
            REQUIRE(prev->first + prev->second.usable <= addr);
        }
        if (auto next = std::next(it); next != blocks.end()) {
            REQUIRE(addr + block.usable <= next->first);
        }

        if (block.small) {
            class_used[block.cpu][size_class_of(block.usable)]++;
        }
        else {
            large[block.cpu]++;
        }
    }

    Block remove(uintptr_t addr)
    {
        auto it = blocks.find(addr);
        REQUIRE(it != blocks.end());
        Block block = it->second;
        blocks.erase(it);

        // The last entry of the order takes the removed one's place.
        uintptr_t last = order.back();
        order[block.index] = last;
        order.pop_back();
        if (last != addr) {
            blocks.find(last)->second.index = block.index;
        }

        if (block.small) {
            class_used[block.cpu][size_class_of(block.usable)]--;
        }
        else {
            large[block.cpu]--;
        }
        return block;
    }
};

// The heaps' statistics agree with the model.
void compare_stats(const Model& model, uint32_t cpus)
{
    for (uint32_t cpu = 0; cpu < cpus; cpu++) {
        HeapStats stats = heap_stats(static_cast<int>(cpu));
        for (unsigned cls = 0; cls < SIZE_CLASSES; cls++) {
            if (stats.classes[cls].blocks_used != model.class_used[cpu][cls]) {
                FAIL("CPU " << cpu << ", class " << size_class_size(cls) << ": the heap counts "
                     << stats.classes[cls].blocks_used << " used blocks, the model "
                     << model.class_used[cpu][cls]);
            }
        }
        REQUIRE(stats.large_spans == model.large[cpu]);
        REQUIRE(stats.committed <= stats.limit);
        REQUIRE(stats.committed <= stats.high_water);
    }
}

void check_all(uint32_t cpus)
{
    for (uint32_t cpu = 0; cpu < cpus; cpu++) {
        auto result = check_heap(static_cast<int>(cpu));
        if (!result) {
            FAIL("check_heap(" << cpu << "): " << describe(result.error()));
        }
    }
}

}


TEST_CASE("Heaps MBT: random allocations and frees on several CPU heaps", "[heaps][mbt]")
{
    const uint64_t seed = mbt_seed();
    const uint64_t steps = env_u64("MEMORIA_HEAP_MBT_STEPS", 200'000);
    std::fprintf(stderr, "heaps MBT: seed = %llu (MEMORIA_HEAP_MBT_SEED=%llu repeats it), %llu steps\n",
                 static_cast<unsigned long long>(seed), static_cast<unsigned long long>(seed),
                 static_cast<unsigned long long>(steps));
    INFO("seed = " << seed << " (MEMORIA_HEAP_MBT_SEED=" << seed << " repeats it)");

    std::mt19937_64 rng(seed);

    const uint32_t cpus = 3;
    const size_t targets[] = {0, 64 * KiB, 4 * MiB};
    HeapConfig config;
    config.cpus = cpus;
    config.reserve_per_cpu = 1024 * MiB;
    config.decommit_target = targets[rng() % 3];
    config.budget_batch = 1 * MiB;
    INFO("decommit target " << config.decommit_target);

    Heaps heaps(config);

    Model model(cpus);
    uint64_t next_id = 1;
    uint64_t cross_frees = 0;
    // The live set grows and shrinks in waves, so the heaps both fill and drain.
    size_t wave_target = 2000;

    for (uint64_t step = 0; step < steps; step++) {
        if (step % 20'000 == 0) {
            wave_target = std::uniform_int_distribution<size_t>(10, 6000)(rng);
        }

        const bool grow = model.order.empty() ||
            (model.order.size() < wave_target ? rng() % 100 < 70 : rng() % 100 < 30);

        if (grow) {
            int cpu = static_cast<int>(rng() % cpus);
            bind_thread(cpu);

            Request request = random_request(rng);
            void* ptr = request.align == HEAP_MIN_ALIGN && (rng() & 1)
                ? local_allocate(request.size)
                : cpu_allocate(cpu, request.size, request.align);
            if (!ptr) {
                FAIL("step " << step << ": no block of " << request.size << " bytes");
            }

            uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
            REQUIRE(owner_cpu(ptr) == cpu);
            REQUIRE(addr % request.align == 0);
            size_t usable = usable_size(ptr);
            REQUIRE(usable >= request.size);

            // Alignments above a page take whole pages.
            bool small = request.size <= MAX_SMALL_SIZE && request.align <= HEAP_PAGE_SIZE;
            if (small) {
                REQUIRE(usable == size_class_size(size_class_of(usable)));
                if (request.align == HEAP_MIN_ALIGN) {
                    REQUIRE(usable == heap_block_size(request.size));
                }
            }
            else {
                REQUIRE(usable % HEAP_PAGE_SIZE == 0);
            }

            uint64_t id = next_id++;
            fill(ptr, request.size, id);
            model.add(ptr, Block{cpu, request.size, usable, id, small, 0});
        }
        else {
            uintptr_t addr = model.order[rng() % model.order.size()];
            Block block = model.remove(addr);
            void* ptr = reinterpret_cast<void*>(addr);

            // One free in four is cross-CPU: bound to another CPU or to none.
            int binder = block.cpu;
            unsigned how = static_cast<unsigned>(rng() % 8);
            if (how == 0) {
                binder = -1;
            }
            else if (how == 1) {
                binder = static_cast<int>((static_cast<uint32_t>(block.cpu) + 1 + rng() % (cpus - 1)) % cpus);
            }
            bind_thread(binder);
            size_t bad = verify(ptr, block.size, block.id);
            if (bad != block.size) {
                FAIL("step " << step << ": block " << ptr << " of " << block.size << " bytes on CPU "
                     << block.cpu << " differs from its pattern at byte " << bad);
            }
            cpu_free(ptr);
            if (binder != block.cpu) {
                cross_frees++;
            }
        }

        if (step % 5000 == 4999) {
            check_all(cpus);
            compare_stats(model, cpus);
        }
    }

    check_all(cpus);
    compare_stats(model, cpus);

    // Drain everything; the heaps end with nothing in use.
    while (!model.order.empty()) {
        uintptr_t addr = model.order.back();
        Block block = model.remove(addr);
        bind_thread(block.cpu);
        REQUIRE(verify(reinterpret_cast<void*>(addr), block.size, block.id) == block.size);
        cpu_free(reinterpret_cast<void*>(addr));
    }
    bind_thread(-1);

    check_all(cpus);
    uint64_t adopted = 0;
    for (uint32_t cpu = 0; cpu < cpus; cpu++) {
        HeapStats stats = heap_stats(static_cast<int>(cpu));
        CHECK(stats.small_used == 0);
        CHECK(stats.large_spans == 0);
        CHECK(stats.free_committed_pages <= config.decommit_target / HEAP_PAGE_SIZE);
        CHECK(stats.remote_pending == 0);
        adopted += stats.remote_adopted;
    }
    // Each cross-CPU free found its owner's heap free, and did it.
    CHECK(adopted == cross_frees);
    CHECK(cross_frees > 0);
}


TEST_CASE("Heaps MBT: one thread per CPU heap", "[heaps][mbt]")
{
    const uint64_t seed = mbt_seed();
    std::fprintf(stderr, "heaps MBT (threads): seed = %llu (MEMORIA_HEAP_MBT_SEED=%llu repeats it)\n",
                 static_cast<unsigned long long>(seed), static_cast<unsigned long long>(seed));
    INFO("seed = " << seed);

    const uint32_t cpus = 4;
    const uint64_t steps = env_u64("MEMORIA_HEAP_MBT_STEPS", 200'000) / 2;

    HeapConfig config;
    config.cpus = cpus;
    config.reserve_per_cpu = 512 * MiB;
    config.decommit_target = 256 * KiB;
    config.budget_batch = 512 * KiB;
    config.process_limit = 8ull << 30;
    Heaps heaps(config);

    std::vector<std::string> failures(cpus);

    // Blocks a thread sent to another thread to free.
    struct Sent {
        void* ptr;
        size_t size;
        uint64_t id;
        uint32_t owner;
    };
    struct Mailbox {
        std::mutex mutex;
        std::vector<Sent> blocks;
    };
    std::vector<Mailbox> mailboxes(cpus);
    std::atomic<uint32_t> sending{cpus};
    std::atomic<uint32_t> emptied{0};
    std::atomic<uint64_t> sent_total{0};

    auto take_mail = [&](uint32_t cpu) -> bool {
        std::vector<Sent> mail;
        {
            std::lock_guard<std::mutex> lock(mailboxes[cpu].mutex);
            mail.swap(mailboxes[cpu].blocks);
        }
        for (const Sent& block : mail) {
            if (owner_cpu(block.ptr) != static_cast<int>(block.owner) ||
                verify(block.ptr, block.size, block.id) != block.size)
            {
                return false;
            }
            cpu_free(block.ptr);   // queued to its owner
        }
        return true;
    };

    auto body = [&](uint32_t cpu) {
        std::mt19937_64 rng(seed + cpu);

        struct Live {
            void* ptr;
            size_t size;
            uint64_t id;
        };
        std::vector<Live> live;
        uint64_t next_id = 1;

        for (uint64_t step = 0; step < steps; step++) {
            if (live.empty() || (live.size() < 3000 && rng() % 100 < 55)) {
                Request request = random_request(rng);
                if (request.size > 256 * KiB) {
                    request.size /= 4;
                }
                void* ptr = local_allocate(request.size, request.align);
                if (!ptr || owner_cpu(ptr) != static_cast<int>(cpu) ||
                    reinterpret_cast<uintptr_t>(ptr) % request.align != 0)
                {
                    failures[cpu] = "bad block at step " + std::to_string(step);
                    return;
                }
                fill(ptr, request.size, next_id);
                live.push_back(Live{ptr, request.size, next_id++});
            }
            else {
                size_t index = rng() % live.size();
                Live block = live[index];
                live[index] = live.back();
                live.pop_back();
                if (verify(block.ptr, block.size, block.id) != block.size) {
                    failures[cpu] = "pattern differs at step " + std::to_string(step);
                    return;
                }
                if (rng() % 8 == 0) {
                    // Another thread frees it.
                    uint32_t to = static_cast<uint32_t>((cpu + 1 + rng() % (cpus - 1)) % cpus);
                    std::lock_guard<std::mutex> lock(mailboxes[to].mutex);
                    mailboxes[to].blocks.push_back(Sent{block.ptr, block.size, block.id, cpu});
                    sent_total++;
                }
                else {
                    cpu_free(block.ptr);
                }
            }

            if (step % 64 == 0) {
                if (!take_mail(cpu)) {
                    failures[cpu] = "a block sent to this thread differs at step " + std::to_string(step);
                    return;
                }
                drain_remote_frees();
            }

            if (step % 20'000 == 19'999) {
                if (auto result = check_heap(static_cast<int>(cpu)); !result) {
                    failures[cpu] = describe(result.error());
                    return;
                }
            }
        }

        for (const Live& block : live) {
            cpu_free(block.ptr);
        }
    };

    auto run = [&](uint32_t cpu) {
        CpuBinding binding(static_cast<int>(cpu));
        body(cpu);

        // No thread sends after this; then each frees what it was sent,
        // which queues the blocks to their owners; then each drains.
        sending--;
        while (sending.load() > 0) {
            take_mail(cpu);
            drain_remote_frees();
        }
        if (!take_mail(cpu)) {
            failures[cpu] = "a block sent to this thread differs at the end";
        }
        emptied++;
        while (emptied.load() < cpus) {
            drain_remote_frees();
        }
        drain_remote_frees();

        if (auto result = check_heap(static_cast<int>(cpu)); !result) {
            failures[cpu] = describe(result.error());
            return;
        }
        HeapStats stats = heap_stats(static_cast<int>(cpu));
        if (stats.remote_pending != 0) {
            failures[cpu] = "remote frees left pending";
        }
        if (stats.small_used != 0 && failures[cpu].empty()) {
            failures[cpu] = "small blocks left in use";
        }
    };

    std::vector<std::thread> threads;
    for (uint32_t cpu = 0; cpu < cpus; cpu++) {
        threads.emplace_back(run, cpu);
    }
    for (auto& thread : threads) {
        thread.join();
    }

    for (uint32_t cpu = 0; cpu < cpus; cpu++) {
        INFO("CPU " << cpu);
        CHECK(failures[cpu].empty());
        if (!failures[cpu].empty()) {
            UNSCOPED_INFO(failures[cpu]);
        }
    }

    ProcessHeapStats process = process_heap_stats();
    size_t budgets = 0;
    for (uint32_t cpu = 0; cpu < cpus; cpu++) {
        budgets += heap_stats(static_cast<int>(cpu)).budget;
    }
    CHECK(process.cpu_budgets == budgets);

    uint64_t drained = 0;
    for (uint32_t cpu = 0; cpu < cpus; cpu++) {
        HeapStats stats = heap_stats(static_cast<int>(cpu));
        drained += stats.remote_drained + stats.remote_adopted;
        CHECK(stats.remote_pending == 0);
    }
    CHECK(sent_total.load() > 0);
    CHECK(drained == sent_total.load());
}
