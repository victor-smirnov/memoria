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

// Cross-CPU messages and frees on the reactor itself (docs/reactor-queues.md),
// with the public API only, so that the same source measures any version of
// the reactor's queues.
//
// --cases small (with --threads 2):
// - a one-way message from reactor CPU 0 to CPU 1, sent in bursts of 256,
//   which fit in the queue; the time is of the sends alone, the message's
//   allocation included;
// - the same from a thread that is not a reactor;
// - a round trip, run_at() from CPU 0 to CPU 1 and back.
// Each line is the best of 7 runs.
//
// --cases matrix (with --threads 24): reactor threads pinned one per CPU,
// physical cores first (CPU 0, then one thread of each other core, then the
// SMT siblings, CPU 0's sibling last), as queues_bench (removed) did.
// - flood N to 1: reactors 1..N send one-way messages to reactor 0 as fast as
//   they can for 300 ms, at most 2048 in flight per sender; M msg/s received;
// - flood all to all: every reactor sends round robin to all the others, at
//   most 2048 in flight per pair;
// - round trips N to 1: reactors 1..N each call run_at(0) in a loop for
//   300 ms; M round trips/s and the mean round trip per client.
// Each line is the median of 5 runs.
//
// --cases frees (with --threads 4): reactor 1 allocates 1M blocks of 64
// bytes, reactor 2 frees them all; the time of the frees on CPU 2, and until
// CPU 1's heap has taken them all back. Best of 7.
//
//   cross_cpu_bench --threads 24 --cases matrix

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>

#include <memoria/core/memory/heaps.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <pthread.h>
#include <sched.h>

using namespace memoria;
using namespace memoria::reactor;

namespace {

using Clock = std::chrono::steady_clock;

constexpr int ROUNDS = 7;
constexpr long BURST = 256;
constexpr long BURSTS = 400;
constexpr long CALLS = 50'000;

double ns_per(Clock::duration d, long ops) {
    return std::chrono::duration<double, std::nano>(d).count() / static_cast<double>(ops);
}

double seconds(Clock::duration d) {
    return std::chrono::duration<double>(d).count();
}

double median(std::vector<double> v)
{
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[v.size() / 2];
}

void wait_until(const std::atomic<long>& counter, long value)
{
    while (counter.load(std::memory_order_acquire) < value) {
        fibers::this_fiber::yield();
    }
}

// ------------------------------------------------------------------ small

void one_way_from_reactor()
{
    std::atomic<long> received{0};
    long sent = 0;
    double best = 1e300;
    for (int r = 0; r < ROUNDS; r++) {
        Clock::duration total{};
        for (long b = 0; b < BURSTS; b++) {
            auto t0 = Clock::now();
            for (long c = 0; c < BURST; c++) {
                engine().run_at_async(1, [&received] { received.fetch_add(1, std::memory_order_release); });
            }
            total += Clock::now() - t0;
            sent += BURST;
            wait_until(received, sent);
        }
        best = std::min(best, ns_per(total, BURSTS * BURST));
    }
    std::printf("%-44s %10.1f ns/op\n", "one-way send, reactor to reactor", best);
}

void one_way_from_thread()
{
    std::atomic<long> received{0};
    std::atomic<long> sent{0};
    std::atomic<bool> done{false};
    double best = 1e300;
    std::thread sender([&] {
        for (int r = 0; r < ROUNDS; r++) {
            Clock::duration total{};
            for (long b = 0; b < BURSTS; b++) {
                auto t0 = Clock::now();
                for (long c = 0; c < BURST; c++) {
                    auto* msg = make_one_way_lambda_message(1, [&received] {
                        received.fetch_add(1, std::memory_order_release);
                    });
                    app().send_message(1, msg);
                }
                total += Clock::now() - t0;
                long expected = sent.fetch_add(BURST) + BURST;
                while (received.load(std::memory_order_acquire) < expected) {
                    std::this_thread::yield();
                }
            }
            best = std::min(best, ns_per(total, BURSTS * BURST));
        }
        done.store(true, std::memory_order_release);
    });
    while (!done.load(std::memory_order_acquire)) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }
    sender.join();
    std::printf("%-44s %10.1f ns/op\n", "one-way send, thread to reactor", best);
}

void round_trip()
{
    double best = 1e300;
    long sum = 0;
    for (int r = 0; r < ROUNDS; r++) {
        auto t0 = Clock::now();
        for (long c = 0; c < CALLS; c++) {
            sum += engine().run_at(1, [c] { return c; });
        }
        best = std::min(best, ns_per(Clock::now() - t0, CALLS));
    }
    std::printf("%-44s %10.1f ns/op  (%ld)\n", "run_at round trip, CPU 0 to CPU 1", best, sum % 10);
}

// ----------------------------------------------------------------- matrix

constexpr long WINDOW = 2048;
constexpr int REPS = 5;
constexpr auto RUN_TIME = std::chrono::milliseconds(300);

struct alignas(64) Counter {
    std::atomic<long> value{0};
};

// The messages one receiver took from one sender. The sender reads only
// `credit`, which the receiver updates every 256 messages, so the count does
// not move a cache line between them on every message.
struct Credit {
    alignas(64) std::atomic<long> received{0};
    alignas(64) std::atomic<long> credit{0};

    // On the receiver. The message's function returns a value: a function
    // that returns void runs in a fiber of its own (LambdaMessage), which
    // would measure fiber starts, not the queues.
    long take() noexcept
    {
        long r = received.load(std::memory_order_relaxed) + 1;
        received.store(r, std::memory_order_relaxed);
        if ((r & 255) == 0) {
            credit.store(r, std::memory_order_relaxed);
        }
        return r;
    }
};

// A sender's window over one Credit.
struct Window {
    Credit* c;
    long sent{0};
    long seen{0};

    bool open() noexcept
    {
        if (sent - seen < WINDOW) {
            return true;
        }
        seen = c->credit.load(std::memory_order_relaxed);
        return sent - seen < WINDOW;
    }
};

// Physical cores first, CPU 0 first, CPU 0's SMT sibling last.
std::vector<int> cpu_order()
{
    int ncpu = static_cast<int>(std::thread::hardware_concurrency());
    std::vector<int> core_of(ncpu, -1);
    for (int c = 0; c < ncpu; c++) {
        std::string path = "/sys/devices/system/cpu/cpu" + std::to_string(c) + "/topology/core_id";
        if (FILE* f = std::fopen(path.c_str(), "r")) {
            if (std::fscanf(f, "%d", &core_of[c]) != 1) {
                core_of[c] = c;
            }
            std::fclose(f);
        }
    }
    std::vector<bool> used(4096, false);
    std::vector<int> firsts, siblings;
    for (int c = 0; c < ncpu; c++) {
        int core = core_of[c] < 0 ? c : core_of[c];
        if (!used[core]) {
            used[core] = true;
            firsts.push_back(c);
        }
        else {
            siblings.push_back(c);
        }
    }
    int first_core = core_of[firsts[0]];
    std::stable_partition(siblings.begin(), siblings.end(), [&](int c) { return core_of[c] != first_core; });
    firsts.insert(firsts.end(), siblings.begin(), siblings.end());
    return firsts;
}

void pin_reactors()
{
    std::vector<int> order = cpu_order();
    for (int r = 0; r < engine().cpu_num() && r < static_cast<int>(order.size()); r++) {
        int cpu = order[r];
        engine().run_at_v(r, [cpu] {
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(cpu, &set);
            pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
        });
    }
}

// Runs `body(reactor)` in a fiber on each of `reactors` until `stop` is set,
// while this fiber (on reactor 0) sleeps for RUN_TIME. Returns the elapsed
// time between the start and the stop.
template <typename Body>
double run_on(const std::vector<int>& reactors, std::atomic<bool>& go, std::atomic<bool>& stop, Body&& body)
{
    std::vector<fibers::fiber> workers;
    for (int r : reactors) {
        workers.push_back(in_fiber([&, r] {
            engine().run_at_v(r, [&, r] {
                while (!go.load(std::memory_order_acquire)) {
                    fibers::this_fiber::yield();
                }
                body(r);
            });
        }));
    }
    engine().sleep_for(std::chrono::milliseconds(20));
    auto t0 = Clock::now();
    go.store(true, std::memory_order_release);
    engine().sleep_for(std::chrono::duration_cast<std::chrono::milliseconds>(RUN_TIME));
    stop.store(true, std::memory_order_release);
    auto t1 = Clock::now();
    for (auto& w : workers) {
        (void)w.join();
    }
    return seconds(t1 - t0);
}

// Reactors 1..n flood reactor 0.
double flood_n_to_1(int n)
{
    std::vector<Credit> received(static_cast<size_t>(n) + 1);
    std::vector<long> sent(static_cast<size_t>(n) + 1, 0);
    std::atomic<bool> go{false}, stop{false};

    std::vector<int> senders;
    for (int s = 1; s <= n; s++) {
        senders.push_back(s);
    }
    auto total = [&] {
        long t = 0;
        for (auto& c : received) {
            t += c.received.load(std::memory_order_relaxed);
        }
        return t;
    };

    std::vector<fibers::fiber> workers;
    for (int s : senders) {
        workers.push_back(in_fiber([&, s] {
            engine().run_at_v(s, [&, s] {
                while (!go.load(std::memory_order_acquire)) {
                    fibers::this_fiber::yield();
                }
                Window w{&received[s]};
                while (!stop.load(std::memory_order_relaxed)) {
                    if (w.open()) {
                        Credit* c = w.c;
                        engine().run_at_async(0, [c] { return c->take(); });
                        w.sent++;
                    }
                    else {
                        fibers::this_fiber::yield();
                    }
                }
                sent[s] = w.sent;
            });
        }));
    }
    engine().sleep_for(std::chrono::milliseconds(20));
    go.store(true, std::memory_order_release);
    // Counted on reactor 0, the receiver, in its own fiber.
    auto t0 = Clock::now();
    long r0 = total();
    engine().sleep_for(std::chrono::duration_cast<std::chrono::milliseconds>(RUN_TIME));
    long r1 = total();
    auto t1 = Clock::now();
    stop.store(true, std::memory_order_release);
    for (auto& w : workers) {
        (void)w.join();
    }
    long all = 0;
    for (long v : sent) {
        all += v;
    }
    while (total() < all) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }
    return static_cast<double>(r1 - r0) / seconds(t1 - t0) / 1e6;
}

// Every reactor sends round robin to all the others.
double flood_all_to_all(int n)
{
    // received[s * n + d], written by d.
    std::vector<Credit> received(static_cast<size_t>(n) * n);
    std::vector<long> sent(static_cast<size_t>(n) * n, 0);
    std::atomic<bool> go{false}, stop{false};

    std::vector<int> all;
    for (int r = 0; r < n; r++) {
        all.push_back(r);
    }
    auto total = [&] {
        long t = 0;
        for (auto& c : received) {
            t += c.received.load(std::memory_order_relaxed);
        }
        return t;
    };

    std::vector<fibers::fiber> workers;
    for (int s : all) {
        workers.push_back(in_fiber([&, s] {
            engine().run_at_v(s, [&, s] {
                while (!go.load(std::memory_order_acquire)) {
                    fibers::this_fiber::yield();
                }
                std::vector<Window> windows;
                for (int d = 0; d < n; d++) {
                    windows.push_back(Window{&received[static_cast<size_t>(s) * n + d]});
                }
                int d = s;
                while (!stop.load(std::memory_order_relaxed)) {
                    bool any = false;
                    for (int k = 1; k < n; k++) {
                        d = (d + 1) % n;
                        if (d == s) {
                            continue;
                        }
                        Window& w = windows[d];
                        if (w.open()) {
                            Credit* c = w.c;
                            engine().run_at_async(d, [c] { return c->take(); });
                            w.sent++;
                            any = true;
                        }
                    }
                    if (!any) {
                        fibers::this_fiber::yield();
                    }
                }
                for (int d = 0; d < n; d++) {
                    sent[static_cast<size_t>(s) * n + d] = windows[d].sent;
                }
            });
        }));
    }
    engine().sleep_for(std::chrono::milliseconds(20));
    go.store(true, std::memory_order_release);
    auto t0 = Clock::now();
    long r0 = total();
    engine().sleep_for(std::chrono::duration_cast<std::chrono::milliseconds>(RUN_TIME));
    long r1 = total();
    auto t1 = Clock::now();
    stop.store(true, std::memory_order_release);
    for (auto& w : workers) {
        (void)w.join();
    }
    long expected = 0;
    for (long v : sent) {
        expected += v;
    }
    while (total() < expected) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }
    return static_cast<double>(r1 - r0) / seconds(t1 - t0) / 1e6;
}

struct RoundTrips {
    double mps;         // M round trips/s, all clients
    double mean_ns;     // mean round trip of one client
};

// Reactors 1..n call run_at(0) in a loop.
RoundTrips round_trips_n_to_1(int n)
{
    std::vector<Counter> done(static_cast<size_t>(n) + 1);
    std::atomic<bool> go{false}, stop{false};
    std::vector<int> clients;
    for (int c = 1; c <= n; c++) {
        clients.push_back(c);
    }
    double elapsed = run_on(clients, go, stop, [&](int c) {
        long count = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            count += engine().run_at(0, [] { return 1L; });
        }
        done[c].value.store(count, std::memory_order_relaxed);
    });
    long total = 0;
    for (auto& d : done) {
        total += d.value.load();
    }
    double per_client = static_cast<double>(total) / n;
    return RoundTrips{static_cast<double>(total) / elapsed / 1e6, elapsed * 1e9 / per_client};
}

void matrix_cases()
{
    const int cpus = engine().cpu_num();
    pin_reactors();

    for (int n : {1, 4, 12, 23}) {
        if (n + 1 > cpus) {
            continue;
        }
        std::vector<double> v;
        for (int r = 0; r < REPS; r++) {
            v.push_back(flood_n_to_1(n));
        }
        std::printf("%-44s %10.1f M msg/s  (min %.1f, max %.1f)\n",
                    ("flood " + std::to_string(n) + " to 1").c_str(), median(v),
                    *std::min_element(v.begin(), v.end()), *std::max_element(v.begin(), v.end()));
    }
    for (int n : {12, 24}) {
        if (n > cpus) {
            continue;
        }
        std::vector<double> v;
        for (int r = 0; r < REPS; r++) {
            v.push_back(flood_all_to_all(n));
        }
        std::printf("%-44s %10.1f M msg/s  (min %.1f, max %.1f)\n",
                    ("flood all to all " + std::to_string(n)).c_str(), median(v),
                    *std::min_element(v.begin(), v.end()), *std::max_element(v.begin(), v.end()));
    }
    for (int n : {1, 4, 12, 23}) {
        if (n + 1 > cpus) {
            continue;
        }
        std::vector<double> mps, mean;
        for (int r = 0; r < REPS; r++) {
            RoundTrips rt = round_trips_n_to_1(n);
            mps.push_back(rt.mps);
            mean.push_back(rt.mean_ns);
        }
        std::printf("%-44s %10.2f M rt/s   mean round trip %.0f ns\n",
                    ("round trips " + std::to_string(n) + " to 1").c_str(), median(mps), median(mean));
    }
}

// ------------------------------------------------------------------ frees

uint64_t taken_back(int cpu)
{
    return engine().run_at(cpu, [] {
        memory::HeapStats stats = memory::heap_stats(memory::current_cpu());
        return stats.remote_drained + stats.remote_adopted;
    });
}

void cross_cpu_frees()
{
    constexpr size_t BLOCKS = size_t{1} << 20;
    std::vector<void*> blocks(BLOCKS);
    double best_free = 1e300, best_all = 1e300;
    for (int r = 0; r < ROUNDS; r++) {
        engine().run_at_v(1, [&] {
            for (size_t c = 0; c < BLOCKS; c++) {
                blocks[c] = memory::local_allocate(64);
                std::memset(blocks[c], 1, 16);
            }
        });
        uint64_t before = taken_back(1);
        auto t0 = Clock::now();
        double free_ns = engine().run_at(2, [&] {
            auto f0 = Clock::now();
            for (void* block : blocks) {
                memory::cpu_free(block);
            }
            return ns_per(Clock::now() - f0, static_cast<long>(BLOCKS));
        });
        while (taken_back(1) - before < BLOCKS) {
            engine().sleep_for(std::chrono::milliseconds(0));
        }
        double all_ns = ns_per(Clock::now() - t0, static_cast<long>(BLOCKS));
        best_free = std::min(best_free, free_ns);
        best_all = std::min(best_all, all_ns);
    }
    std::printf("%-44s %10.1f ns/block\n", "cross-CPU free, 64 bytes, the frees", best_free);
    std::printf("%-44s %10.1f ns/block\n", "cross-CPU free, 64 bytes, until taken back", best_all);
}

}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    // --cases NAME; the rest of the command line is the Application's.
    std::string cases = "small";
    std::vector<char*> args;
    for (int c = 0; c < argc; c++) {
        if (std::string(argv[c]) == "--cases" && c + 1 < argc) {
            cases = argv[++c];
        }
        else {
            args.push_back(argv[c]);
        }
    }
    args.push_back(nullptr);

    return Application::run(static_cast<int>(args.size()) - 1, args.data(), [&] {
        ShutdownOnScopeExit shutdown;
        if (cases == "small") {
            if (engine().cpu_num() < 2) {
                std::printf("--cases small needs --threads 2 or more\n");
                return 1;
            }
            one_way_from_reactor();
            one_way_from_thread();
            round_trip();
        }
        else if (cases == "matrix") {
            if (engine().cpu_num() < 2) {
                std::printf("--cases matrix needs --threads 2 or more\n");
                return 1;
            }
            matrix_cases();
        }
        else if (cases == "frees") {
            if (engine().cpu_num() < 3) {
                std::printf("--cases frees needs --threads 3 or more\n");
                return 1;
            }
            cross_cpu_frees();
        }
        else {
            std::printf("unknown --cases %s (small, matrix, frees)\n", cases.c_str());
            return 1;
        }
        return 0;
    });
}
