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

// The CPU heaps on the reactors (docs/memory-design.md, steps 2 and 3): each
// reactor thread allocates from its CPU's heap, the reactors free each
// other's blocks under load, a thread-pool worker frees them too, and a
// memory::CpuOwnedPtr released on another CPU or on a worker is deleted on
// its owner. check_heap() runs on each CPU after each scenario.
//
// The explicit heap API (local_allocate, cpu_free) works in every build;
// malloc and operator new reach the CPU heaps only where the replacement is
// built in (not under the sanitizers), and the test says which it exercised.
//
//   reactor_memory_test --threads 4
//
// Prints "ok ..." and "FAIL ..." lines; exits with 1 if any check failed.

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>

#include <memoria/core/memory/cpu_owned_ptr.hpp>
#include <memoria/core/memory/heaps.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::reactor;

namespace {

int failures = 0;

void check(bool ok, const std::string& what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) {
        failures++;
    }
}

// Lets every CPU run a few event-loop iterations, twice: each iteration ends
// with a flush, which hands the frees a CPU has batched for others to their
// rings. A block still in a sender's batch is counted nowhere, so a check of
// `remote_pending` before this could see 0 while frees are still to come.
void settle_batches()
{
    for (int round = 0; round < 2; round++) {
        for (int cpu = 0; cpu < engine().cpu_num(); cpu++) {
            engine().run_at_v(cpu, [] {
                for (int c = 0; c < 10; c++) {
                    fibers::this_fiber::yield();
                }
            });
        }
    }
}

// check_heap() and the statistics of each CPU, read on that CPU. Frees from
// other reactors arrive in batches with the messages, so the event loop runs
// until none is on its way.
void check_heaps(const std::string& scenario)
{
    settle_batches();
    for (int cpu = 0; cpu < engine().cpu_num(); cpu++) {
        auto [error, pending] = engine().run_at(cpu, [] {
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            while (std::chrono::steady_clock::now() < deadline) {
                memory::drain_remote_frees();
                if (memory::heap_stats(memory::current_cpu()).remote_pending == 0) {
                    break;
                }
                fibers::this_fiber::yield();
            }
            auto result = memory::check_heap(memory::current_cpu());
            memory::HeapStats stats = memory::heap_stats(memory::current_cpu());
            if (stats.remote_pending) {
                std::printf("CPU %d: %llu remote frees queued, %llu in batches on their way\n",
                            memory::current_cpu(), static_cast<unsigned long long>(stats.remote_queued),
                            static_cast<unsigned long long>(stats.remote_in_batches));
            }
            return std::make_pair(result ? std::string{} : describe(result.error()), stats.remote_pending);
        });
        check(error.empty(), scenario + ": check_heap(" + std::to_string(cpu) + ")" + (error.empty() ? "" : ": " + error));
        check(pending == 0, scenario + ": no remote frees pending on CPU " + std::to_string(cpu) +
                            (pending ? " (" + std::to_string(pending) + " are)" : ""));
    }
}

// Blocks made on one CPU: some through the explicit heap API, some through
// operator new and malloc.
struct Batch {
    std::vector<void*> heap_blocks;
    std::vector<std::string*> strings;
    std::vector<void*> malloc_blocks;
    int cpu{-1};
    bool owners_ok{true};
};

Batch make_batch(uint64_t seed, size_t count)
{
    Batch batch;
    batch.cpu = memory::current_cpu();
    uint64_t state = seed * 0x9E3779B97F4A7C15ull + 1;
    for (size_t c = 0; c < count; c++) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        size_t size = (state >> 33) % 16 == 0 ? 20'000 + (state >> 40) % 60'000 : 16 + (state >> 40) % 3000;
        void* block = memory::local_allocate(size);
        std::memset(block, static_cast<int>(batch.cpu), std::min<size_t>(size, 64));
        batch.heap_blocks.push_back(block);
        batch.owners_ok = batch.owners_ok && memory::owner_cpu(block) == batch.cpu;

        if (c % 4 == 0) {
            auto* s = new std::string(size % 500 + 32, 'r');
            batch.strings.push_back(s);
            void* m = std::malloc(size);
            batch.malloc_blocks.push_back(m);
            if (memory::malloc_replaced()) {
                batch.owners_ok = batch.owners_ok && memory::owner_cpu(s->data()) == batch.cpu &&
                                  memory::owner_cpu(m) == batch.cpu;
            }
        }
    }
    return batch;
}

void free_batch(Batch& batch)
{
    for (void* block : batch.heap_blocks) {
        memory::cpu_free(block);
    }
    for (std::string* s : batch.strings) {
        delete s;
    }
    for (void* m : batch.malloc_blocks) {
        std::free(m);
    }
    batch = Batch{};
}

uint64_t remote_frees_done()
{
    uint64_t total = 0;
    for (int cpu = 0; cpu < engine().cpu_num(); cpu++) {
        total += engine().run_at(cpu, [] {
            memory::HeapStats stats = memory::heap_stats(memory::current_cpu());
            return stats.remote_drained + stats.remote_adopted;
        });
    }
    return total;
}

// Every CPU makes a batch each round and frees the batch its left neighbour
// made the round before, all CPUs at once.
void cross_cpu_frees()
{
    const int cpus = engine().cpu_num();
    constexpr int rounds = 30;
    constexpr size_t per_batch = 4000;

    std::vector<Batch> previous(cpus);
    bool owners_ok = true;
    uint64_t before = remote_frees_done();

    for (int round = 0; round < rounds; round++) {
        std::vector<Batch> made(cpus);
        std::vector<fibers::fiber> workers;
        for (int cpu = 0; cpu < cpus; cpu++) {
            workers.push_back(in_fiber([&, cpu, round] {
                engine().run_at_v(cpu, [&, cpu, round] {
                    free_batch(previous[(cpu + cpus - 1) % cpus]);
                    made[cpu] = make_batch(static_cast<uint64_t>(round * 1000 + cpu), per_batch);
                });
            }));
        }
        for (auto& worker : workers) {
            (void)worker.join();
        }
        for (int cpu = 0; cpu < cpus; cpu++) {
            owners_ok = owners_ok && made[cpu].owners_ok && made[cpu].cpu == cpu;
        }
        // The vectors of `made` are CPU blocks of their makers; they move
        // here and are freed on CPU 0 later: remote frees as well.
        previous = std::move(made);
    }

    // A thread-pool worker frees the last batches.
    engine().run_in_thread_pool([&] {
        for (auto& batch : previous) {
            free_batch(batch);
        }
    });
    previous.clear();

    uint64_t after = remote_frees_done();
    check(owners_ok, "cross-CPU frees: each batch came from its CPU's heap");
    check(after - before >= uint64_t(rounds - 1) * cpus * per_batch,
          "cross-CPU frees: " + std::to_string(after - before) + " remote frees done");
    check_heaps("cross-CPU frees");
}


struct BatchCounts {
    uint64_t batches{};
    uint64_t batched{};
};

BatchCounts batch_counts(int cpu)
{
    return engine().run_at(cpu, [] {
        memory::HeapStats stats = memory::heap_stats(memory::current_cpu());
        return BatchCounts{stats.remote_batches, stats.remote_batched};
    });
}

// Many small blocks, each freed by the next CPU: the frees travel to their
// owners in batches over the matrix (docs/memory-design.md, "Remote frees").
void small_frees_in_batches()
{
    const int cpus = engine().cpu_num();
    constexpr int rounds = 5;
    constexpr size_t per_cpu = 100'000;

    std::vector<BatchCounts> before;
    for (int cpu = 0; cpu < cpus; cpu++) {
        before.push_back(batch_counts(cpu));
    }

    std::vector<std::vector<void*>> made(cpus);
    for (int round = 0; round < rounds; round++) {
        std::vector<fibers::fiber> workers;
        for (int cpu = 0; cpu < cpus; cpu++) {
            workers.push_back(in_fiber([&, cpu] {
                engine().run_at_v(cpu, [&, cpu] {
                    std::vector<void*>& blocks = made[cpu];
                    blocks.reserve(per_cpu);
                    for (size_t c = 0; c < per_cpu; c++) {
                        void* block = memory::local_allocate(16 + (c * 7) % 112);
                        std::memset(block, cpu, 16);
                        blocks.push_back(block);
                    }
                });
            }));
        }
        for (auto& worker : workers) {
            (void)worker.join();
        }
        workers.clear();
        for (int cpu = 0; cpu < cpus; cpu++) {
            workers.push_back(in_fiber([&, cpu] {
                engine().run_at_v(cpu, [&, cpu] {
                    std::vector<void*>& blocks = made[(cpu + cpus - 1) % cpus];
                    for (void* block : blocks) {
                        memory::cpu_free(block);
                    }
                    blocks.clear();
                });
            }));
        }
        for (auto& worker : workers) {
            (void)worker.join();
        }
    }

    check_heaps("small frees in batches");

    bool all = true;
    std::string counts;
    for (int cpu = 0; cpu < cpus; cpu++) {
        BatchCounts now = batch_counts(cpu);
        uint64_t batches = now.batches - before[cpu].batches;
        uint64_t batched = now.batched - before[cpu].batched;
        // All of them while every reactor runs. A batch has REMOTE_BATCH
        // blocks, or more when it waited for room in its ring.
        all = all && batched >= rounds * per_cpu && batches > 0 && batches <= batched;
        counts += " " + std::to_string(batched) + "/" + std::to_string(batches);
    }
    check(all, "small frees in batches: blocks/batches per CPU:" + counts);
}


// One-way messages are deleted on the CPU that ran them: remote frees to the
// sender.
void one_way_messages()
{
    const int cpus = engine().cpu_num();
    std::atomic<int> ran{0};
    constexpr int messages = 20'000;
    for (int c = 0; c < messages; c++) {
        engine().run_at_async(1 + c % (cpus - 1), [&ran] { ran.fetch_add(1, std::memory_order_relaxed); });
        if (c % 256 == 0) {
            engine().sleep_for(std::chrono::milliseconds(0));
        }
    }
    while (ran.load() < messages) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }
    check(true, "one-way messages: " + std::to_string(messages) + " ran");
    check_heaps("one-way messages");
}


struct Tracked {
    std::atomic<int>* deleted_on;
    explicit Tracked(std::atomic<int>* deleted_on): deleted_on(deleted_on) {}
    ~Tracked() {
        deleted_on->store(memory::current_cpu());
    }
};

bool wait_for(const std::atomic<int>& value, int expected)
{
    for (int c = 0; c < 5000 && value.load() != expected; c++) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }
    return value.load() == expected;
}

void cpu_owned_pointers()
{
    const int cpus = engine().cpu_num();

    // Made on CPU 1, released on CPU 0.
    std::atomic<int> deleted_on{-2};
    // run_at() copies its result, so the pointer comes back through a
    // reference.
    memory::CpuOwnedPtr<Tracked> ptr;
    engine().run_at_v(1, [&] { ptr = memory::make_cpu_owned<Tracked>(&deleted_on); });
    check(ptr.owner_cpu() == 1 && !ptr.on_owner(), "CPU-owned pointer: made on CPU 1");
    ptr.reset();
    check(wait_for(deleted_on, 1), "CPU-owned pointer: released on CPU 0, deleted on CPU 1 (" +
                                   std::to_string(deleted_on.load()) + ")");

    // Made on CPU 0, released on the last CPU.
    deleted_on = -2;
    auto mine = memory::make_cpu_owned<Tracked>(&deleted_on);
    engine().run_at_v(cpus - 1, [p = std::move(mine)] mutable { p.reset(); });
    check(wait_for(deleted_on, 0), "CPU-owned pointer: released on CPU " + std::to_string(cpus - 1) +
                                   ", deleted on CPU 0 (" + std::to_string(deleted_on.load()) + ")");

    // Released on its owner: deleted at once.
    deleted_on = -2;
    auto local = memory::make_cpu_owned<Tracked>(&deleted_on);
    local = nullptr;
    check(deleted_on.load() == 0, "CPU-owned pointer: released on its owner, deleted at once");

    // Made on CPU 1, released on a thread-pool worker.
    deleted_on = -2;
    memory::CpuOwnedPtr<Tracked> pooled;
    engine().run_at_v(1, [&] { pooled = memory::make_cpu_owned<Tracked>(&deleted_on); });
    engine().run_in_thread_pool([&] { pooled.reset(); });
    check(wait_for(deleted_on, 1), "CPU-owned pointer: released on a thread-pool worker, deleted on CPU 1 (" +
                                   std::to_string(deleted_on.load()) + ")");

    // Many, from all CPUs to all CPUs.
    std::atomic<int> deleted_right{0};
    std::atomic<int> deleted_total{0};
    struct Counted {
        int owner;
        std::atomic<int>* right;
        std::atomic<int>* total;
        ~Counted() {
            if (memory::current_cpu() == owner) {
                right->fetch_add(1);
            }
            total->fetch_add(1);
        }
    };
    constexpr int per_cpu = 2000;
    std::vector<std::vector<memory::CpuOwnedPtr<Counted>>> made(cpus);
    for (int cpu = 0; cpu < cpus; cpu++) {
        engine().run_at_v(cpu, [&, cpu] {
            for (int c = 0; c < per_cpu; c++) {
                made[cpu].push_back(memory::make_cpu_owned<Counted>(cpu, &deleted_right, &deleted_total));
            }
        });
    }
    std::vector<fibers::fiber> workers;
    for (int cpu = 0; cpu < cpus; cpu++) {
        workers.push_back(in_fiber([&, cpu] {
            engine().run_at_v((cpu + 1) % cpus, [&, cpu] { made[cpu].clear(); });
        }));
    }
    for (auto& worker : workers) {
        (void)worker.join();
    }
    for (int c = 0; c < 5000 && deleted_total.load() < cpus * per_cpu; c++) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }
    check(deleted_total.load() == cpus * per_cpu && deleted_right.load() == cpus * per_cpu,
          "CPU-owned pointers: " + std::to_string(deleted_right.load()) + " of " +
          std::to_string(cpus * per_cpu) + " deleted on their owners");

    check_heaps("CPU-owned pointers");
}

}


int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    return Application::run(argc, argv, [] {
        ShutdownOnScopeExit shutdown;

        if (engine().cpu_num() < 2) {
            std::printf("FAIL the test needs --threads 2 or more\n");
            return 1;
        }
        std::printf("%d reactor CPUs; malloc %s\n", engine().cpu_num(),
                    memory::malloc_replaced() ? "replaced" : "not replaced (the explicit heap API only)");

        check(memory::heaps_started() && memory::heap_cpus() >= static_cast<uint32_t>(engine().cpu_num()),
              "the heaps are started for the reactors");
        check(memory::current_cpu() == 0, "the main reactor thread is bound to CPU 0");

        cross_cpu_frees();
        small_frees_in_batches();
        one_way_messages();
        cpu_owned_pointers();

        std::printf("%s\n", failures ? "FAILED" : "PASSED");
        return failures ? 1 : 0;
    });
}
