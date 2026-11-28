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

// memory::CpuOwnedPtr (docs/memory-design.md, "Objects owned by one CPU")
// with threads bound to CPU heaps and a sender of the test's own in place of
// the reactor's, so that it runs in every build. The reactor's sender is
// tested by tests/reactor/memory/reactor_memory_test.cpp.

#include <memoria/core/memory/cpu_owned_ptr.hpp>
#include <memoria/core/memory/heaps.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

using namespace memoria;
using namespace memoria::memory;

namespace {

constexpr size_t MiB = 1024 * 1024;

struct Heaps {
    explicit Heaps(uint32_t cpus) {
        HeapConfig config;
        config.cpus = cpus;
        config.reserve_per_cpu = 256 * MiB;
        start_heaps(config);
    }
    ~Heaps() {
        bind_thread(-1);
        stop_heaps();
    }
};

// A thread bound to a CPU that runs the tasks sent to it, as a reactor would.
class Owner {
    int cpu_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::pair<CpuTask, void*>> tasks_;
    bool stop_{false};
    std::thread thread_;

public:
    explicit Owner(int cpu): cpu_(cpu), thread_([this] { run(); }) {}

    ~Owner() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_one();
        thread_.join();
    }

    void send(CpuTask task, void* arg)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tasks_.emplace_back(task, arg);
        }
        wake_.notify_one();
    }

    // Runs fn on the owner's thread and waits for it.
    template <typename Fn>
    void call(Fn&& fn)
    {
        std::atomic<bool> done{false};
        struct Call {
            Fn* fn;
            std::atomic<bool>* done;
        } call{&fn, &done};
        send([](void* arg) noexcept {
            auto* c = static_cast<Call*>(arg);
            (*c->fn)();
            c->done->store(true);
        }, &call);
        while (!done.load()) {
            std::this_thread::yield();
        }
    }

private:
    void run()
    {
        CpuBinding binding(cpu_);
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
            wake_.wait(lock, [&] { return stop_ || !tasks_.empty(); });
            while (!tasks_.empty()) {
                auto [task, arg] = tasks_.front();
                tasks_.pop_front();
                lock.unlock();
                task(arg);
                drain_remote_frees();
                lock.lock();
            }
            if (stop_) {
                return;
            }
        }
    }
};

std::vector<Owner*> owners;
std::atomic<int> sent{0};

bool test_sender(int cpu, CpuTask task, void* arg) noexcept
{
    if (cpu < 0 || static_cast<size_t>(cpu) >= owners.size() || !owners[cpu]) {
        return false;
    }
    sent++;
    owners[cpu]->send(task, arg);
    return true;
}

struct Sender {
    CpuTaskSender previous;
    Sender(): previous(set_cpu_task_sender(test_sender)) {}
    ~Sender() {
        set_cpu_task_sender(previous);
    }
};

struct Tracked {
    std::atomic<int>* deleted_on;
    explicit Tracked(std::atomic<int>* d): deleted_on(d) {}
    virtual ~Tracked() {
        deleted_on->store(current_cpu());
    }
};

struct Derived: Tracked {
    using Tracked::Tracked;
};

bool wait_for(const std::atomic<int>& value, int expected)
{
    for (int c = 0; c < 100'000 && value.load() != expected; c++) {
        std::this_thread::yield();
    }
    return value.load() == expected;
}

}


TEST_CASE("A CPU-owned pointer released on another CPU is deleted on its owner", "[heaps][cpu_owned]")
{
    Heaps heaps(3);
    Sender sender;
    Owner owner1(1), owner2(2);
    owners = {nullptr, &owner1, &owner2};

    CpuBinding binding(0);
    std::atomic<int> deleted_on{-2};

    // Made on CPU 1, released on CPU 0.
    CpuOwnedPtr<Tracked> ptr;
    owner1.call([&] { ptr = make_cpu_owned<Tracked>(&deleted_on); });
    CHECK(ptr.owner_cpu() == 1);
    CHECK(!ptr.on_owner());
    int before = sent.load();
    ptr.reset();
    CHECK(!ptr);
    CHECK(wait_for(deleted_on, 1));
    CHECK(sent.load() == before + 1);

    // Released on its owner: deleted there and then, nothing sent.
    deleted_on = -2;
    before = sent.load();
    owner2.call([&] {
        auto local = make_cpu_owned<Tracked>(&deleted_on);
        local = nullptr;
    });
    CHECK(deleted_on.load() == 2);
    CHECK(sent.load() == before);

    // Made on CPU 0, moved, converted to the base, released on a thread bound
    // to no CPU.
    deleted_on = -2;
    CpuOwnedPtr<Derived> derived = make_cpu_owned<Derived>(&deleted_on);
    CpuOwnedPtr<Tracked> base(std::move(derived));
    CHECK(!derived);
    CHECK(base.owner_cpu() == 0);
    owners[0] = &owner1;   // CPU 0's tasks go to a thread that can take them
    std::thread([&] { base.reset(); }).join();
    owners[0] = nullptr;
    // owner1 ran it: it is bound to CPU 1, so that is where it says it ran.
    CHECK(wait_for(deleted_on, 1));

    // No sender for the owner: deleted on the releasing thread.
    deleted_on = -2;
    CpuOwnedPtr<Tracked> orphan;
    owner2.call([&] { orphan = make_cpu_owned<Tracked>(&deleted_on); });
    owners[2] = nullptr;
    orphan.reset();
    CHECK(deleted_on.load() == 0);
    owners[2] = &owner2;

    // release() gives the object up.
    deleted_on = -2;
    auto kept = make_cpu_owned<Tracked>(&deleted_on);
    Tracked* raw = kept.release();
    CHECK(kept.owner_cpu() == -1);
    CHECK(deleted_on.load() == -2);
    delete raw;

    owners.clear();
}


TEST_CASE("CPU-owned pointers released on other CPUs under load", "[heaps][cpu_owned]")
{
    constexpr int cpus = 3;
    Heaps heaps(cpus);
    Sender sender;
    std::vector<std::unique_ptr<Owner>> threads;
    owners.assign(cpus, nullptr);
    for (int cpu = 0; cpu < cpus; cpu++) {
        threads.push_back(std::make_unique<Owner>(cpu));
        owners[cpu] = threads.back().get();
    }

    struct Counted {
        int owner;
        std::atomic<int>* right;
        std::atomic<int>* total;
        ~Counted() {
            if (current_cpu() == owner) {
                right->fetch_add(1);
            }
            total->fetch_add(1);
        }
    };

    std::atomic<int> right{0}, total{0};
    constexpr int per_cpu = 5000;
    std::vector<std::vector<CpuOwnedPtr<Counted>>> made(cpus);
    for (int cpu = 0; cpu < cpus; cpu++) {
        owners[cpu]->call([&, cpu] {
            for (int c = 0; c < per_cpu; c++) {
                made[cpu].push_back(make_cpu_owned<Counted>(cpu, &right, &total));
            }
        });
    }
    // Each CPU releases its neighbour's pointers.
    for (int cpu = 0; cpu < cpus; cpu++) {
        owners[(cpu + 1) % cpus]->call([&, cpu] {
            std::vector<CpuOwnedPtr<Counted>>().swap(made[cpu]);
        });
    }
    for (int c = 0; c < 1'000'000 && total.load() < cpus * per_cpu; c++) {
        std::this_thread::yield();
    }
    CHECK(total.load() == cpus * per_cpu);
    CHECK(right.load() == cpus * per_cpu);

    owners.clear();
    threads.clear();
    for (int cpu = 0; cpu < cpus; cpu++) {
        INFO("CPU " << cpu);
        REQUIRE_OK(check_heap(cpu));
        HeapStats stats = heap_stats(cpu);
        CHECK(stats.remote_pending == 0);
        CHECK(stats.small_used == 0);
    }
}
