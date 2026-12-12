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

// The CPU heaps (docs/memory-design.md, step 1): size classes, spans, commit
// and decommit, limits, the std::pmr resources and check_heap().

#include <memoria/core/memory/heaps.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory_resource>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace memoria;
using namespace memoria::memory;

namespace {

constexpr size_t KiB = 1024;
constexpr size_t MiB = 1024 * 1024;
constexpr size_t PAGE = HEAP_PAGE_SIZE;

// Starts the heaps for one test and stops them at its end.
struct Heaps {
    explicit Heaps(HeapConfig config) {
        start_heaps(config);
    }
    ~Heaps() {
        stop_heaps();
    }
};

HeapConfig small_config(uint32_t cpus = 1)
{
    HeapConfig config;
    config.cpus = cpus;
    config.reserve_per_cpu = 256 * MiB;
    return config;
}

// The overruns the test hook saw.
std::vector<testing::LimitOverrun> overruns;

void record_overrun(const testing::LimitOverrun& overrun) {
    overruns.push_back(overrun);
}

struct OverrunRecorder {
    testing::OverrunHook previous;
    OverrunRecorder(): previous(testing::set_overrun_hook(record_overrun)) {
        overruns.clear();
    }
    ~OverrunRecorder() {
        testing::set_overrun_hook(previous);
    }
};

uintptr_t addr(const void* ptr) {
    return reinterpret_cast<uintptr_t>(ptr);
}

// Runs `fn` in a child process; true if the child did not exit normally
// (panic() ends in std::terminate()). The child's output goes to /dev/null.
template <typename Fn>
bool dies(Fn&& fn)
{
    std::fflush(stdout);
    std::fflush(stderr);
    pid_t pid = ::fork();
    if (pid == 0) {
        // Catch2's handler would report the abort as a failed test.
        std::signal(SIGABRT, SIG_DFL);
        int null = ::open("/dev/null", O_WRONLY);
        ::dup2(null, 1);
        ::dup2(null, 2);
        fn();
        ::_exit(0);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    return WIFSIGNALED(status) || (WIFEXITED(status) && WEXITSTATUS(status) != 0);
}

}


TEST_CASE("Size classes go from 16 bytes to 16 KiB with bounded waste", "[heaps]")
{
    REQUIRE(size_class_size(0) == 16);
    REQUIRE(size_class_size(SIZE_CLASSES - 1) == MAX_SMALL_SIZE);

    for (unsigned cls = 0; cls < SIZE_CLASSES; cls++) {
        const SizeClassInfo& info = size_class_info(cls);
        INFO("class " << cls << " of " << info.size << " bytes");
        CHECK(info.size % HEAP_MIN_ALIGN == 0);
        if (cls > 0) {
            CHECK(info.size > size_class_size(cls - 1));
        }

        size_t span = info.pages * PAGE;
        CHECK(info.blocks == span / info.size);
        CHECK(info.blocks >= (info.size <= 4096 ? 8u : 4u));
        CHECK((span - info.blocks * info.size) * 32 <= span);
    }

    double max_waste_above_112 = 0;
    double sum_waste = 0;
    for (size_t size = 1; size <= MAX_SMALL_SIZE; size++) {
        unsigned cls = size_class_of(size);
        size_t block = size_class_size(cls);
        REQUIRE(block >= size);
        REQUIRE((cls == 0 || size_class_size(cls - 1) < size));

        double waste = double(block - size) / double(block);
        sum_waste += waste;
        if (size > 112) {
            max_waste_above_112 = std::max(max_waste_above_112, waste);
        }
        else {
            REQUIRE(block - size <= 15);
        }
    }
    REQUIRE(size_class_of(0) == 0);
    CHECK(max_waste_above_112 < 0.12);

    std::printf("size classes: worst waste above 112 bytes %.2f%%, mean waste over 1..16384 bytes %.2f%%\n",
                max_waste_above_112 * 100, sum_waste / MAX_SMALL_SIZE * 100);
}


TEST_CASE("A class's reciprocal divides every offset in its span exactly", "[heaps]")
{
    for (unsigned cls = 0; cls < SIZE_CLASSES; cls++) {
        const SizeClassInfo& info = size_class_info(cls);
        for (uint64_t offset = 0; offset < info.pages * PAGE; offset++) {
            uint64_t q = (offset * info.reciprocal) >> 32;
            if (q != offset / info.size) {
                FAIL("class " << info.size << ": offset " << offset << " gives " << q);
            }
        }
    }
}


TEST_CASE("Small blocks come from the bound CPU's heap and return to it", "[heaps]")
{
    Heaps heaps(small_config(2));
    CpuBinding binding(1);

    std::vector<void*> blocks;
    for (unsigned cls = 0; cls < SIZE_CLASSES; cls++) {
        size_t size = size_class_size(cls);
        for (int c = 0; c < 3; c++) {
            void* block = local_allocate(size);
            REQUIRE(block != nullptr);
            CHECK(owner_cpu(block) == 1);
            CHECK(addr(block) % HEAP_MIN_ALIGN == 0);
            CHECK(usable_size(block) == size);
            std::memset(block, 0xA5, size);
            blocks.push_back(block);
        }
    }

    HeapStats stats = heap_stats(1);
    CHECK(stats.small_spans == SIZE_CLASSES);
    for (unsigned cls = 0; cls < SIZE_CLASSES; cls++) {
        CHECK(stats.classes[cls].blocks_used == 3);
    }
    REQUIRE_OK(check_heap(1));
    REQUIRE_OK(check_heap(0));

    for (void* block : blocks) {
        cpu_free(block);
    }

    stats = heap_stats(1);
    CHECK(stats.small_used == 0);
    // Each class keeps its current span.
    CHECK(stats.small_spans == SIZE_CLASSES);
    REQUIRE_OK(check_heap(1));

    CHECK(owner_cpu(&stats) == -1);
    CHECK(owner_cpu(nullptr) == -1);
    CHECK(heap_stats(0).committed == 0);
}


TEST_CASE("Freed blocks are reused, and empty spans go back to the free spans", "[heaps]")
{
    Heaps heaps(small_config());
    CpuBinding binding(0);

    void* a = local_allocate(48);
    cpu_free(a);
    CHECK(local_allocate(48) == a);
    cpu_free(a);

    // Fill ten spans of the 1 KiB class; all but the last are full and wait
    // in no list, the last is the current one.
    const unsigned cls = size_class_of(1024);
    const SizeClassInfo& info = size_class_info(cls);
    std::vector<void*> blocks;
    for (uint32_t c = 0; c < info.blocks * 10; c++) {
        blocks.push_back(local_allocate(1024));
    }
    CHECK(heap_stats(0).classes[cls].spans == 10);
    CHECK(heap_stats(0).free_committed_pages == 0);

    // Freed blocks go to the class's free list; past its limit (two spans'
    // worth) half of it goes back to the spans, and spans that become empty
    // are released.
    for (void* block : blocks) {
        cpu_free(block);
        REQUIRE_OK(check_heap(0));
        REQUIRE(heap_stats(0).classes[cls].blocks_listed <= 2 * info.blocks);
    }
    HeapStats stats = heap_stats(0);
    CHECK(stats.classes[cls].blocks_used == 0);
    CHECK(stats.classes[cls].blocks_listed >= info.blocks);
    // The listed blocks keep their spans, and the current span stays.
    CHECK(stats.classes[cls].spans <= 3);
    CHECK(stats.free_committed_pages >= 7 * info.pages);

    // The listed blocks are handed out first.
    void* again = local_allocate(1024);
    CHECK(heap_stats(0).classes[cls].blocks_listed == stats.classes[cls].blocks_listed - 1);
    CHECK(std::find(blocks.begin(), blocks.end(), again) != blocks.end());
    cpu_free(again);
    REQUIRE_OK(check_heap(0));
}


TEST_CASE("Large blocks are page spans that split and merge", "[heaps]")
{
    HeapConfig config = small_config();
    config.decommit_target = 1024 * MiB;   // no decommits here
    Heaps heaps(config);
    CpuBinding binding(0);

    // Above 16 KiB a block is whole pages.
    void* a = local_allocate(5 * PAGE);
    void* b = local_allocate(7 * PAGE - 100);
    void* c = local_allocate(6 * PAGE);
    void* guard = local_allocate(5 * PAGE);

    // Fresh pages are handed out in order.
    REQUIRE(addr(b) == addr(a) + 5 * PAGE);
    REQUIRE(addr(c) == addr(b) + 7 * PAGE);
    REQUIRE(addr(guard) == addr(c) + 6 * PAGE);
    CHECK(usable_size(b) == 7 * PAGE);
    CHECK(addr(a) % PAGE == 0);
    CHECK(heap_stats(0).large_spans == 4);
    REQUIRE_OK(check_heap(0));

    cpu_free(b);
    HeapStats stats = heap_stats(0);
    CHECK(stats.free_spans == 1);
    CHECK(stats.free_committed_pages == 7);
    REQUIRE_OK(check_heap(0));

    cpu_free(a);   // merges with b's pages
    stats = heap_stats(0);
    CHECK(stats.free_spans == 1);
    CHECK(stats.free_committed_pages == 12);
    REQUIRE_OK(check_heap(0));

    cpu_free(c);   // merges with both
    stats = heap_stats(0);
    CHECK(stats.free_spans == 1);
    CHECK(stats.free_committed_pages == 18);
    CHECK(stats.large_spans == 1);
    REQUIRE_OK(check_heap(0));

    // A smaller request splits the free span; the piece comes from its end.
    void* d = local_allocate(8 * PAGE);
    CHECK(addr(d) == addr(a) + 10 * PAGE);
    stats = heap_stats(0);
    CHECK(stats.free_spans == 1);
    CHECK(stats.free_committed_pages == 10);
    REQUIRE_OK(check_heap(0));

    void* e = local_allocate(10 * PAGE);
    CHECK(e == a);
    CHECK(heap_stats(0).free_spans == 0);
    REQUIRE_OK(check_heap(0));

    cpu_free(d);
    cpu_free(e);
    cpu_free(guard);
    stats = heap_stats(0);
    CHECK(stats.free_spans == 1);
    CHECK(stats.free_committed_pages == 23);
    CHECK(stats.large_spans == 0);
    CHECK(stats.committed == 23 * PAGE);
    REQUIRE_OK(check_heap(0));
}


TEST_CASE("Large spans of more than 128 pages split and merge too", "[heaps]")
{
    HeapConfig config = small_config();
    config.decommit_target = 1024 * MiB;
    Heaps heaps(config);
    CpuBinding binding(0);

    void* a = local_allocate(300 * PAGE);
    void* b = local_allocate(200 * PAGE);
    void* guard = local_allocate(PAGE);
    cpu_free(a);
    cpu_free(b);
    CHECK(heap_stats(0).free_spans == 1);
    REQUIRE_OK(check_heap(0));

    void* c = local_allocate(150 * PAGE);
    CHECK(addr(c) == addr(a) + 350 * PAGE);
    void* d = local_allocate(350 * PAGE);
    CHECK(d == a);
    REQUIRE_OK(check_heap(0));

    cpu_free(c);
    cpu_free(d);
    cpu_free(guard);
    REQUIRE_OK(check_heap(0));
}


TEST_CASE("Aligned blocks", "[heaps]")
{
    Heaps heaps(small_config());
    CpuBinding binding(0);

    std::vector<void*> blocks;
    for (size_t align : {32ul, 64ul, 256ul, 1024ul, 4096ul, 8192ul, 64 * KiB, 2 * MiB}) {
        for (size_t size : {1ul, 24ul, 100ul, 5000ul, 20000ul}) {
            void* block = local_allocate(size, align);
            INFO("size " << size << ", alignment " << align);
            REQUIRE(block != nullptr);
            CHECK(addr(block) % align == 0);
            CHECK(usable_size(block) >= size);
            std::memset(block, 1, size);
            blocks.push_back(block);
        }
    }
    REQUIRE_OK(check_heap(0));

    for (void* block : blocks) {
        cpu_free(block);
    }
    REQUIRE_OK(check_heap(0));
    CHECK(heap_stats(0).large_spans == 0);
}


TEST_CASE("Free pages above the target go back to the kernel", "[heaps]")
{
    HeapConfig config = small_config();
    config.decommit_target = 12 * PAGE;
    Heaps heaps(config);
    CpuBinding binding(0);

    void* a = local_allocate(5 * PAGE);
    void* b = local_allocate(14 * PAGE);
    void* c = local_allocate(5 * PAGE);
    void* guard = local_allocate(5 * PAGE);
    std::memset(b, 0x5A, 14 * PAGE);
    CHECK(heap_stats(0).committed == 29 * PAGE);

    // 14 free pages are above the target of 12: they are returned.
    cpu_free(b);
    HeapStats stats = heap_stats(0);
    CHECK(stats.decommits == 1);
    CHECK(stats.decommitted_pages == 14);
    CHECK(stats.free_decommitted_pages == 14);
    CHECK(stats.free_committed_pages == 0);
    CHECK(stats.committed == 15 * PAGE);
    REQUIRE_OK(check_heap(0));

    // A committed free span is not merged with a decommitted neighbour.
    cpu_free(a);
    cpu_free(c);
    stats = heap_stats(0);
    CHECK(stats.free_spans == 3);
    CHECK(stats.free_committed_pages == 10);
    CHECK(stats.decommits == 1);
    REQUIRE_OK(check_heap(0));

    // No committed span has 14 pages: they come from the decommitted one,
    // and the kernel gives them zeroed.
    void* d = local_allocate(14 * PAGE);
    CHECK(d == b);
    CHECK(static_cast<unsigned char*>(d)[0] == 0);
    CHECK(static_cast<unsigned char*>(d)[14 * PAGE - 1] == 0);
    CHECK(heap_stats(0).committed == 29 * PAGE);
    REQUIRE_OK(check_heap(0));

    // d merges with a and c into 24 committed free pages, which go back.
    cpu_free(d);
    stats = heap_stats(0);
    CHECK(stats.decommits == 2);
    CHECK(stats.free_committed_pages == 0);
    CHECK(stats.free_decommitted_pages == 24);
    CHECK(stats.committed == 5 * PAGE);
    REQUIRE_OK(check_heap(0));

    // The guard's pages stay committed, beside the decommitted span.
    cpu_free(guard);
    stats = heap_stats(0);
    CHECK(stats.free_spans == 2);
    CHECK(stats.free_committed_pages == 5);
    CHECK(stats.committed == 5 * PAGE);
    CHECK(stats.high_water == 29 * PAGE);
    REQUIRE_OK(check_heap(0));
}


TEST_CASE("A CPU heap's limit stops its allocations", "[heaps]")
{
    HeapConfig config = small_config(2);
    config.limit_per_cpu = 1 * MiB;
    Heaps heaps(config);
    OverrunRecorder recorder;
    CpuBinding binding(0);

    std::vector<void*> blocks;
    while (void* block = local_allocate(64 * KiB)) {
        blocks.push_back(block);
        REQUIRE(blocks.size() < 100);
    }
    REQUIRE(overruns.size() == 1);
    CHECK(overruns[0].kind == testing::OverrunKind::CPU_LIMIT);
    CHECK(overruns[0].cpu == 0);
    CHECK(overruns[0].limit == 1 * MiB);
    CHECK(overruns[0].requested == 64 * KiB);
    CHECK(blocks.size() == 16);

    HeapStats stats = heap_stats(0);
    CHECK(stats.committed == 1 * MiB);
    CHECK(stats.limit == 1 * MiB);
    REQUIRE_OK(check_heap(0));

    // Small allocations stop at the limit too, with the heap consistent.
    cpu_free(blocks.back());
    blocks.pop_back();
    while (void* block = local_allocate(100)) {
        blocks.push_back(block);
        REQUIRE(blocks.size() < 100000);
    }
    CHECK(overruns.size() == 2);
    REQUIRE_OK(check_heap(0));

    for (void* block : blocks) {
        cpu_free(block);
    }
    REQUIRE_OK(check_heap(0));
}


TEST_CASE("The process limit is shared by the CPU heaps and the global heap", "[heaps]")
{
    // The limit is 4 MiB above what the process holds already: earlier test cases
    // in the same process (the whole binary, not one case per process) may leave
    // the global heap charged, and the test's room must not depend on them.
    const size_t charged_before = process_heap_stats().process_charged;
    const size_t limit = charged_before + 4 * MiB;
    HeapConfig config = small_config(2);
    config.process_limit = limit;
    config.limit_per_cpu = 4 * MiB;
    config.budget_batch = 256 * KiB;
    config.decommit_target = 0;

    Heaps heaps(config);
    OverrunRecorder recorder;

    const size_t room = 4 * MiB;

    std::vector<void*> blocks0, blocks1;
    {
        CpuBinding binding(0);
        for (size_t total = 0; total + 128 * KiB <= room / 2; total += 128 * KiB) {
            blocks0.push_back(local_allocate(128 * KiB));
            REQUIRE(blocks0.back() != nullptr);
        }
        CHECK(heap_stats(0).budget >= heap_stats(0).committed);
        CHECK(heap_stats(0).budget <= heap_stats(0).committed + 256 * KiB);
    }
    {
        CpuBinding binding(1);
        while (void* block = local_allocate(128 * KiB)) {
            blocks1.push_back(block);
            REQUIRE(blocks1.size() < 100);
        }
        REQUIRE(overruns.size() == 1);
        CHECK(overruns[0].kind == testing::OverrunKind::PROCESS_LIMIT);
        CHECK(overruns[0].cpu == 1);
        CHECK(overruns[0].limit == limit);
    }

    ProcessHeapStats process = process_heap_stats();
    CHECK(process.process_charged <= limit);
    CHECK(process.cpu_budgets == heap_stats(0).budget + heap_stats(1).budget);

    // The global heap is out of room as well.
    CHECK(global_allocate(512 * KiB) == nullptr);
    REQUIRE(overruns.size() == 2);
    CHECK(overruns[1].kind == testing::OverrunKind::PROCESS_LIMIT);
    CHECK(overruns[1].cpu == -1);

    // Freeing on CPU 1 returns its pages (decommit target 0) and budget.
    {
        CpuBinding binding(1);
        for (void* block : blocks1) {
            cpu_free(block);
        }
        REQUIRE_OK(check_heap(1));
        HeapStats stats = heap_stats(1);
        CHECK(stats.committed == 0);
        CHECK(stats.budget <= 2 * 256 * KiB);
    }

    void* global = global_allocate(512 * KiB);
    REQUIRE(global != nullptr);
    CHECK(process_heap_stats().global_bytes >= 512 * KiB);
    global_free(global);

    {
        CpuBinding binding(0);
        for (void* block : blocks0) {
            cpu_free(block);
        }
        REQUIRE_OK(check_heap(0));
    }
}


TEST_CASE("A full range is reported as an overrun of the reserve", "[heaps]")
{
    HeapConfig config = small_config();
    config.reserve_per_cpu = 16 * MiB;
    Heaps heaps(config);
    OverrunRecorder recorder;
    CpuBinding binding(0);

    HeapStats stats = heap_stats(0);
    CHECK(stats.reserved == 16 * MiB);
    CHECK(stats.capacity < 16 * MiB);
    CHECK(stats.capacity > 15 * MiB);

    CHECK(local_allocate(16 * MiB) == nullptr);
    REQUIRE(overruns.size() == 1);
    CHECK(overruns[0].kind == testing::OverrunKind::RESERVE);

    void* block = local_allocate(8 * MiB);
    REQUIRE(block != nullptr);
    CHECK(local_allocate(8 * MiB) == nullptr);
    CHECK(overruns.size() == 2);
    cpu_free(block);
    REQUIRE_OK(check_heap(0));
}


TEST_CASE("The std::pmr resources", "[heaps]")
{
    CHECK(local_resource() == global_resource());

    Heaps heaps(small_config(2));

    CHECK(cpu_resource(0) != cpu_resource(1));
    CHECK(cpu_resource(0)->is_equal(*cpu_resource(0)));
    CHECK(!cpu_resource(0)->is_equal(*cpu_resource(1)));
    CHECK(!cpu_resource(0)->is_equal(*global_resource()));

    CpuBinding binding(1);
    CHECK(local_resource() == cpu_resource(1));
    CHECK(current_cpu() == 1);

    {
        std::pmr::vector<std::pmr::string> strings(local_resource());
        for (int c = 0; c < 1000; c++) {
            strings.emplace_back(std::string(c % 100 + 20, 'x'));
        }
        CHECK(owner_cpu(strings.data()) == 1);
        CHECK(owner_cpu(strings[500].data()) == 1);
        CHECK(heap_stats(1).small_used > 0);
        REQUIRE_OK(check_heap(1));
    }
    REQUIRE_OK(check_heap(1));
    CHECK(heap_stats(1).small_used == 0);
    CHECK(heap_stats(1).large_spans == 0);

    {
        std::pmr::monotonic_buffer_resource arena(local_resource());
        std::pmr::vector<int> v(&arena);
        for (int c = 0; c < 100000; c++) {
            v.push_back(c);
        }
        CHECK(owner_cpu(v.data()) == 1);
    }
    CHECK(heap_stats(1).large_spans == 0);
    REQUIRE_OK(check_heap(1));

    struct Object {
        int value;
        explicit Object(int v): value(v) {}
    };
    size_t global_before = process_heap_stats().global_bytes;
    Object* obj = global_new<Object>(42);
    CHECK(obj->value == 42);
    CHECK(owner_cpu(obj) == -1);
    CHECK(process_heap_stats().global_bytes >= global_before + sizeof(Object));
    global_delete(obj);
    CHECK(process_heap_stats().global_bytes == global_before);

    std::pmr::vector<int> global_vector({1, 2, 3}, global_resource());
    CHECK(owner_cpu(global_vector.data()) == -1);
}


TEST_CASE("Each thread allocates from its own CPU's heap", "[heaps]")
{
    Heaps heaps(small_config(2));

    void* block0 = nullptr;
    std::thread thread([&] {
        CpuBinding binding(0);
        block0 = local_allocate(64);
        CHECK(owner_cpu(block0) == 0);
    });
    thread.join();

    // The other thread unbound itself, so this one may take CPU 0 and free
    // the block locally.
    CpuBinding binding(0);
    cpu_free(block0);
    REQUIRE_OK(check_heap(0));
}


TEST_CASE("A second binding and a double free terminate", "[heaps]")
{
    Heaps heaps(small_config(2));

    // A block freed locally and then remotely: the owner's drain finds it.
    CHECK(dies([] {
        CpuBinding binding(0);
        void* block = local_allocate(32);
        cpu_free(block);
        std::thread([&] { cpu_free(block); }).join();
        drain_remote_frees();
    }));

    CHECK(dies([] {
        CpuBinding binding(0);
        void* block = local_allocate(32);
        cpu_free(block);
        cpu_free(block);
    }));

    CHECK(dies([] {
        CpuBinding binding(0);
        void* block = local_allocate(64);
        cpu_free(static_cast<char*>(block) + 16);
    }));

    CHECK(dies([] {
        int local = 0;
        CpuBinding binding(0);
        cpu_free(&local);
    }));

    CHECK(dies([] {
        local_allocate(16);   // bound to no CPU
    }));

    CHECK(!dies([] {
        CpuBinding binding(0);
        cpu_free(local_allocate(32));
    }));

    // A CPU takes one thread at a time.
    CpuBinding binding(0);
    std::thread thread([] {
        CHECK(dies([] { bind_thread(0); }));
    });
    thread.join();
}


TEST_CASE("check_heap reports corruption as CORRUPT_DATA", "[heaps]")
{
    Heaps heaps(small_config());
    CpuBinding binding(0);

    void* a = local_allocate(64);
    void* b = local_allocate(64);
    void* other = local_allocate(256);
    void* big = local_allocate(MAX_SMALL_SIZE);
    REQUIRE_OK(check_heap(0));

    SECTION("a free list link to a block of another class") {
        cpu_free(a);
        testing::poke_free_link(a, other);
        REQUIRE_ERROR(check_heap(0), ErrorCode::CORRUPT_DATA);
        testing::poke_free_link(a, nullptr);
        REQUIRE_OK(check_heap(0));
        CHECK(local_allocate(64) == a);
    }

    SECTION("a free list that loops") {
        cpu_free(a);
        cpu_free(b);   // b -> a
        testing::poke_free_link(a, b);
        auto result = check_heap(0);
        REQUIRE_ERROR(result, ErrorCode::CORRUPT_DATA);
        CHECK(to_string(result.error()).find("twice") != std::string::npos);
        testing::poke_free_link(a, nullptr);
        REQUIRE_OK(check_heap(0));
        a = b = nullptr;
    }

    SECTION("a class counter") {
        testing::poke_class_used(0, size_class_of(64), 1);
        REQUIRE_ERROR(check_heap(0), ErrorCode::CORRUPT_DATA);
        testing::poke_class_used(0, size_class_of(64), -1);
        REQUIRE_OK(check_heap(0));
    }

    SECTION("a page map entry of a small span") {
        // The 16 KiB class's spans have several pages.
        REQUIRE(size_class_info(SIZE_CLASSES - 1).pages > 1);
        const char* second_page = static_cast<char*>(big) + PAGE;
        uint32_t old = testing::poke_page_map(0, second_page, 12345);
        auto result = check_heap(0);
        REQUIRE_ERROR(result, ErrorCode::CORRUPT_DATA);
        CHECK(to_string(result.error()).find("heap of CPU 0") != std::string::npos);
        testing::poke_page_map(0, second_page, old);
        REQUIRE_OK(check_heap(0));
    }

    cpu_free(a);
    cpu_free(b);
    cpu_free(other);
    cpu_free(big);
    REQUIRE_OK(check_heap(0));
}
