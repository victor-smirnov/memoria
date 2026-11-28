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

// The malloc / operator new replacement (docs/memory-design.md, "Replacing
// malloc", step 2). Its own program: once malloc has used the CPU heaps they
// stay started until the process exits, so these tests start them once and
// never stop them. Under the sanitizers the replacement is not built and the
// tests skip.
//
// Catch2 is not used on the threads the tests start; they record what they
// see, and the test thread checks it.

#include <memoria/core/memory/heaps.hpp>

#include "../expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <malloc.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace memoria;
using namespace memoria::memory;

namespace {

constexpr uint32_t CPUS = 4;
constexpr size_t MiB = 1024 * 1024;

// Allocated before main(), before the heaps start.
void* early_block = std::malloc(1000);
std::string* early_string = new std::string(500, 'e');

void start_once()
{
    if (!heaps_started()) {
        HeapConfig config;
        config.cpus = CPUS;
        config.reserve_per_cpu = 1024 * MiB;
        start_heaps(config);
    }
}

// Runs fn on a new thread bound to `cpu` for malloc too.
template <typename Fn>
void on_cpu(int cpu, Fn&& fn)
{
    std::thread thread([&] {
        CpuBinding binding(cpu, Routing::MALLOC);
        fn();
    });
    thread.join();
}

template <typename Fn>
void on_unbound_thread(Fn&& fn)
{
    std::thread thread([&] { fn(); });
    thread.join();
}

void check_all_heaps()
{
    // The test threads are gone: the heaps are idle.
    for (uint32_t cpu = 0; cpu < CPUS; cpu++) {
        INFO("CPU " << cpu);
        REQUIRE_OK(check_heap(static_cast<int>(cpu)));
        CHECK(heap_stats(static_cast<int>(cpu)).remote_pending == 0);
    }
}

using UsableSizeFn = size_t (*)(void*);

// glibc's own malloc_usable_size(), past the replacement's.
UsableSizeFn libc_usable_size()
{
    return reinterpret_cast<UsableSizeFn>(::dlvsym(RTLD_NEXT, "malloc_usable_size", "GLIBC_2.2.5"));
}

template <typename Fn>
bool dies(Fn&& fn)
{
    std::fflush(stdout);
    std::fflush(stderr);
    pid_t pid = ::fork();
    if (pid == 0) {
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

bool aligned(const void* ptr, size_t align) {
    return reinterpret_cast<uintptr_t>(ptr) % align == 0;
}

#define SKIP_WITHOUT_REPLACEMENT() \
    if (!malloc_replaced()) { SKIP("malloc is not replaced in this build"); }

}


TEST_CASE("malloc and operator new on a bound thread come from its CPU's heap", "[malloc]")
{
    SKIP_WITHOUT_REPLACEMENT();
    start_once();

    int owners[8]{};
    size_t usable[2]{};
    size_t sizes[2]{};
    bool zeroed = true;
    on_cpu(1, [&] {
        void* small = std::malloc(100);
        void* large = std::malloc(100'000);
        int* object = new int(5);
        int* array = new int[1000];
        std::string text(300, 'x');
        auto* over = new (std::align_val_t{64}) char[10];

        owners[0] = owner_cpu(small);
        owners[1] = owner_cpu(large);
        owners[2] = owner_cpu(object);
        owners[3] = owner_cpu(array);
        owners[4] = owner_cpu(text.data());
        owners[5] = owner_cpu(over) == 1 && aligned(over, 64) ? 1 : -2;

        usable[0] = ::malloc_usable_size(small);
        usable[1] = ::malloc_usable_size(large);
        sizes[0] = memoria::memory::usable_size(small);
        sizes[1] = memoria::memory::usable_size(large);

        // A freed block comes back dirty; calloc zeroes it.
        unsigned char* dirty = static_cast<unsigned char*>(std::malloc(256));
        std::memset(dirty, 0xAB, 256);
        std::free(dirty);
        unsigned char* clean = static_cast<unsigned char*>(std::calloc(16, 16));
        owners[6] = owner_cpu(clean);
        for (int c = 0; c < 256; c++) {
            zeroed = zeroed && clean[c] == 0;
        }
        std::free(clean);

        std::free(small);
        std::free(large);
        delete object;
        delete[] array;
        ::operator delete[](over, std::align_val_t{64});

        // malloc(0) is a block of its own.
        void* empty1 = std::malloc(0);
        void* empty2 = std::malloc(0);
        owners[7] = empty1 && empty2 && empty1 != empty2 ? owner_cpu(empty1) : -2;
        std::free(empty1);
        std::free(empty2);
    });

    for (int c = 0; c < 8; c++) {
        INFO("allocation " << c);
        CHECK(owners[c] == 1);
    }
    CHECK(usable[0] == sizes[0]);
    CHECK(usable[0] >= 100);
    CHECK(usable[1] == sizes[1]);
    CHECK(usable[1] >= 100'000);
    CHECK(zeroed);
    check_all_heaps();
}


TEST_CASE("Elsewhere malloc is the counted global heap", "[malloc]")
{
    SKIP_WITHOUT_REPLACEMENT();
    start_once();

    UsableSizeFn libc_size = libc_usable_size();
    REQUIRE(libc_size != nullptr);

    // Also a thread bound with Routing::EXPLICIT: only the explicit API uses
    // its heap.
    std::vector<int> owners;
    std::vector<std::pair<size_t, size_t>> usable;   // ours, glibc's
    size_t counted = 0;
    auto run = [&] {
        size_t before = process_heap_stats().global_bytes;
        std::vector<void*> blocks;
        for (size_t size : {0ul, 1ul, 24ul, 25ul, 100ul, 4000ul, 100'000ul, 140'000ul, 1'000'000ul}) {
            void* block = std::malloc(size);
            blocks.push_back(block);
            owners.push_back(owner_cpu(block));
            usable.emplace_back(::malloc_usable_size(block), libc_size(block));
        }
        void* aligned_block = std::aligned_alloc(4096, 10'000);
        blocks.push_back(aligned_block);
        owners.push_back(owner_cpu(aligned_block));
        usable.emplace_back(::malloc_usable_size(aligned_block), libc_size(aligned_block));

        size_t after = process_heap_stats().global_bytes;
        counted = after - before;
        for (void* block : blocks) {
            std::free(block);
        }
    };
    on_unbound_thread(run);
    size_t sum = 0;
    for (auto [ours, glibc] : usable) {
        CHECK(ours == glibc);
        sum += ours;
    }
    // Other threads may allocate meanwhile (Catch2 does not); at least ours.
    CHECK(counted >= sum);
    for (int owner : owners) {
        CHECK(owner == -1);
    }

    owners.clear();
    usable.clear();
    std::thread([&] {
        CpuBinding binding(2, Routing::EXPLICIT);
        run();
        void* block = local_allocate(32);
        owners.push_back(owner_cpu(block) == 2 ? 100 : -100);
        cpu_free(block);
    }).join();
    CHECK(owners.back() == 100);
    owners.pop_back();
    for (int owner : owners) {
        CHECK(owner == -1);
    }
    check_all_heaps();
}


TEST_CASE("Blocks from before the heaps started are freed and reallocated correctly", "[malloc]")
{
    SKIP_WITHOUT_REPLACEMENT();
    start_once();

    REQUIRE(owner_cpu(early_block) == -1);
    REQUIRE(owner_cpu(early_string->data()) == -1);
    std::memset(early_block, 7, 1000);

    void* moved = nullptr;
    bool kept = true;
    on_cpu(0, [&] {
        // realloc on a CPU thread moves a glibc block into the CPU's heap.
        moved = std::realloc(early_block, 5000);
        const unsigned char* bytes = static_cast<const unsigned char*>(moved);
        for (int c = 0; c < 1000; c++) {
            kept = kept && bytes[c] == 7;
        }
        delete early_string;
    });
    CHECK(owner_cpu(moved) == 0);
    CHECK(kept);
    // Freed on this thread, bound to no CPU, while no thread is bound to
    // CPU 0.
    std::free(moved);
    early_block = nullptr;
    early_string = nullptr;
    CHECK(heap_stats(0).remote_adopted > 0);
    check_all_heaps();
}


TEST_CASE("realloc across CPUs", "[malloc]")
{
    SKIP_WITHOUT_REPLACEMENT();
    start_once();

    unsigned char* block = nullptr;
    on_cpu(0, [&] {
        block = static_cast<unsigned char*>(std::malloc(3000));
        for (int c = 0; c < 3000; c++) {
            block[c] = static_cast<unsigned char>(c);
        }
    });
    REQUIRE(owner_cpu(block) == 0);
    const size_t usable = memoria::memory::usable_size(block);

    void* same = nullptr;
    unsigned char* grown = nullptr;
    unsigned char* global = nullptr;
    bool kept = true;
    on_cpu(1, [&] {
        // A size the block still fits stays in place, on its owner.
        same = std::realloc(block, usable - 10);
        // A larger one moves to this CPU; the old block is a remote free.
        grown = static_cast<unsigned char*>(std::realloc(same, 50'000));
        for (int c = 0; c < 3000; c++) {
            kept = kept && grown[c] == static_cast<unsigned char>(c);
        }
    });
    CHECK(same == block);
    CHECK(owner_cpu(grown) == 1);
    CHECK(kept);

    on_unbound_thread([&] {
        // On a thread bound to no CPU it moves to the global heap.
        global = static_cast<unsigned char*>(std::realloc(grown, 200'000));
        for (int c = 0; c < 3000; c++) {
            kept = kept && global[c] == static_cast<unsigned char>(c);
        }
        // Shrinking a lot moves it too, here within the global heap.
        global = static_cast<unsigned char*>(std::realloc(global, 2000));
        for (int c = 0; c < 2000; c++) {
            kept = kept && global[c] == static_cast<unsigned char>(c);
        }
    });
    CHECK(owner_cpu(global) == -1);
    CHECK(kept);

    // realloc(p, 0) frees p, as glibc does.
    errno = 0;
    CHECK(std::realloc(global, 0) == nullptr);

    // A realloc on CPU 2 of a block of CPU 3, small to small.
    void* b3 = nullptr;
    on_cpu(3, [&] { b3 = std::malloc(40); std::memset(b3, 3, 40); });
    void* b2 = nullptr;
    on_cpu(2, [&] { b2 = std::realloc(b3, 400); });
    CHECK(owner_cpu(b2) == 2);
    CHECK(static_cast<unsigned char*>(b2)[39] == 3);
    on_cpu(2, [&] { std::free(b2); });

    check_all_heaps();
    for (uint32_t cpu = 0; cpu < CPUS; cpu++) {
        CHECK(heap_stats(static_cast<int>(cpu)).small_used == 0);
    }
}


TEST_CASE("calloc, reallocarray and huge requests fail with ENOMEM on both paths", "[malloc]")
{
    SKIP_WITHOUT_REPLACEMENT();
    start_once();

    struct Result {
        bool calloc_null{};
        int calloc_errno{};
        bool calloc_max_null{};
        bool reallocarray_null{};
        int reallocarray_errno{};
        bool huge_null{};
        int huge_errno{};
        bool new_throws{};
        bool nothrow_null{};
        bool realloc_huge_null{};
    };

    auto probe = [](Result& r) {
        errno = 0;
        r.calloc_null = std::calloc(SIZE_MAX / 2, 3) == nullptr;
        r.calloc_errno = errno;
        r.calloc_max_null = std::calloc(SIZE_MAX, SIZE_MAX) == nullptr;

        void* block = std::malloc(64);
        errno = 0;
        r.reallocarray_null = ::reallocarray(block, SIZE_MAX / 4, 8) == nullptr;
        r.reallocarray_errno = errno;
        std::free(block);   // reallocarray left it as it was

        errno = 0;
        r.huge_null = std::malloc(size_t{PTRDIFF_MAX} + 1) == nullptr;
        r.huge_errno = errno;

        // volatile: the compiler may not assume operator new's argument.
        volatile size_t huge = SIZE_MAX - 4096;
        try {
            void* p = ::operator new(huge);
            ::operator delete(p);
        }
        catch (const std::bad_alloc&) {
            r.new_throws = true;
        }
        r.nothrow_null = ::operator new(huge, std::nothrow) == nullptr;

        void* small = std::malloc(16);
        r.realloc_huge_null = std::realloc(small, huge) == nullptr;
        std::free(small);
    };

    Result on_heap, on_global;
    on_cpu(0, [&] { probe(on_heap); });
    on_unbound_thread([&] { probe(on_global); });

    for (const Result* r : {&on_heap, &on_global}) {
        INFO((r == &on_heap ? "CPU heap" : "global heap"));
        CHECK(r->calloc_null);
        CHECK(r->calloc_errno == ENOMEM);
        CHECK(r->calloc_max_null);
        CHECK(r->reallocarray_null);
        CHECK(r->reallocarray_errno == ENOMEM);
        CHECK(r->huge_null);
        CHECK(r->huge_errno == ENOMEM);
        CHECK(r->new_throws);
        CHECK(r->nothrow_null);
        CHECK(r->realloc_huge_null);
    }
    check_all_heaps();
}


TEST_CASE("Aligned allocations and their edge cases", "[malloc]")
{
    SKIP_WITHOUT_REPLACEMENT();
    start_once();

    struct Result {
        std::vector<std::string> failures;
    };

    auto probe = [](Result& r, int cpu) {
        auto fail = [&](std::string what) { r.failures.push_back(std::move(what)); };

        for (size_t align = sizeof(void*); align <= (size_t{4} << 20); align *= 2) {
            for (size_t size : {0ul, 1ul, 100ul, 5000ul, 70'000ul}) {
                void* ptr = nullptr;
                int rc = ::posix_memalign(&ptr, align, size);
                if (rc != 0 || !aligned(ptr, align) || owner_cpu(ptr) != cpu ||
                    ::malloc_usable_size(ptr) < size)
                {
                    fail("posix_memalign(" + std::to_string(align) + ", " + std::to_string(size) + ")");
                }
                std::free(ptr);

                void* a = std::aligned_alloc(align, size);
                if (!a || !aligned(a, align) || owner_cpu(a) != cpu) {
                    fail("aligned_alloc(" + std::to_string(align) + ", " + std::to_string(size) + ")");
                }
                std::free(a);
            }
        }

        void* ptr = reinterpret_cast<void*>(1);
        if (::posix_memalign(&ptr, 24, 10) != EINVAL || ptr != reinterpret_cast<void*>(1)) {
            fail("posix_memalign with alignment 24");
        }
        if (::posix_memalign(&ptr, 4, 10) != EINVAL) {
            fail("posix_memalign with alignment 4");
        }
        if (::posix_memalign(&ptr, 0, 10) != EINVAL) {
            fail("posix_memalign with alignment 0");
        }
        volatile size_t three = 3, forty_eight = 48;
        errno = 0;
        if (std::aligned_alloc(three, 10) != nullptr || errno != EINVAL) {
            fail("aligned_alloc with alignment 3");
        }

        // memalign rounds an alignment up to a power of two.
        void* m = ::memalign(forty_eight, 100);
        if (!m || !aligned(m, 64) || owner_cpu(m) != cpu) {
            fail("memalign(48)");
        }
        std::free(m);
        void* m1 = ::memalign(1, 100);
        if (!m1 || !aligned(m1, 16)) {
            fail("memalign(1)");
        }
        std::free(m1);

        void* v = ::valloc(10);
        if (!v || !aligned(v, 4096) || owner_cpu(v) != cpu) {
            fail("valloc");
        }
        std::free(v);
        void* pv = ::pvalloc(5000);
        if (!pv || !aligned(pv, 4096) || ::malloc_usable_size(pv) < 8192) {
            fail("pvalloc");
        }
        std::free(pv);

        auto* over = static_cast<char*>(::operator new(100, std::align_val_t{256}));
        if (!aligned(over, 256) || owner_cpu(over) != cpu) {
            fail("aligned operator new");
        }
        ::operator delete(over, 100, std::align_val_t{256});
    };

    Result on_heap, on_global;
    on_cpu(2, [&] { probe(on_heap, 2); });
    on_unbound_thread([&] { probe(on_global, -1); });

    for (const auto& failure : on_heap.failures) {
        FAIL_CHECK("CPU heap: " << failure);
    }
    for (const auto& failure : on_global.failures) {
        FAIL_CHECK("global heap: " << failure);
    }
    check_all_heaps();
    CHECK(heap_stats(2).small_used == 0);
    CHECK(heap_stats(2).large_spans == 0);
}


TEST_CASE("Blocks of a CPU are freed on any thread under load", "[malloc]")
{
    SKIP_WITHOUT_REPLACEMENT();
    start_once();

    // Each thread allocates with new and malloc, and the next thread frees.
    constexpr int rounds = 20;
    constexpr int per_round = 5000;
    std::vector<std::vector<std::string*>> strings(CPUS);
    std::vector<std::vector<void*>> raw(CPUS);

    for (int round = 0; round < rounds; round++) {
        std::vector<std::thread> threads;
        for (uint32_t cpu = 0; cpu < CPUS; cpu++) {
            threads.emplace_back([&, cpu, round] {
                CpuBinding binding(static_cast<int>(cpu), Routing::MALLOC);
                // Free what the previous CPU made last round.
                uint32_t from = (cpu + CPUS - 1) % CPUS;
                for (std::string* s : strings[from]) {
                    delete s;
                }
                for (void* block : raw[from]) {
                    std::free(block);
                }
                drain_remote_frees();
                (void)round;
            });
        }
        for (auto& thread : threads) {
            thread.join();
        }
        threads.clear();
        for (uint32_t cpu = 0; cpu < CPUS; cpu++) {
            threads.emplace_back([&, cpu] {
                CpuBinding binding(static_cast<int>(cpu), Routing::MALLOC);
                std::vector<std::string*> made;
                std::vector<void*> blocks;
                for (int c = 0; c < per_round; c++) {
                    made.push_back(new std::string(static_cast<size_t>(c % 300 + 20), 'a'));
                    blocks.push_back(std::malloc(static_cast<size_t>(c % 7 == 0 ? 30'000 : c % 500 + 1)));
                }
                // Moved out from this CPU's heap: the vectors' buffers are
                // CPU blocks too, freed later by another thread.
                strings[cpu] = std::move(made);
                raw[cpu] = std::move(blocks);
            });
        }
        for (auto& thread : threads) {
            thread.join();
        }
    }
    for (uint32_t cpu = 0; cpu < CPUS; cpu++) {
        for (std::string* s : strings[cpu]) {
            delete s;
        }
        for (void* block : raw[cpu]) {
            std::free(block);
        }
        std::vector<std::string*>().swap(strings[cpu]);
        std::vector<void*>().swap(raw[cpu]);
    }

    check_all_heaps();
    uint64_t remote = 0;
    for (uint32_t cpu = 0; cpu < CPUS; cpu++) {
        HeapStats stats = heap_stats(static_cast<int>(cpu));
        remote += stats.remote_drained + stats.remote_adopted;
        CHECK(stats.large_spans == 0);
    }
    CHECK(remote >= uint64_t{rounds} * per_round * CPUS);
}


TEST_CASE("The heaps can't be stopped once malloc has used them", "[malloc]")
{
    SKIP_WITHOUT_REPLACEMENT();
    start_once();
    on_cpu(0, [] { std::free(std::malloc(10)); });
    CHECK(dies([] { stop_heaps(); }));
}
