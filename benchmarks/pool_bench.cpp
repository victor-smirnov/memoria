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

// A worker pool on reactors (docs/reactor-queues.md, kind 3), through the
// reactor's public API: P producer reactors submit fire-and-forget tasks to
// one shared queue, K consumer reactors subscribed to it run them. Reactors
// are pinned one per core, as queues_bench and cross_cpu_bench do; the
// producers are reactors 0 .. P-1 (reactor 0's driver fiber sleeps
// meanwhile), the consumers the next K.
//
// - tasks/s: each producer submits as fast as it can for 300 ms, with at
//   most 1024 / P tasks of its own in flight (so the ring of 1024 is never
//   full: the measure is the queue, not the overflow lists); each task spins
//   for its work (0, 200 or 2000 ns) and counts itself on its consumer. M
//   tasks/s is what the consumers ran. One task in 64 carries its submit
//   time; the latency is from the submit to the start of the task (TSC).
// - call round trip: one fiber on reactor 0 calls a task on the pool in a
//   loop, nothing else running; the mean round trip.
//
// With -DPOOL_BENCH_MESSAGE_QUEUE the same source measures the queue that
// step 5 replaced (MessageQueue over MPMCQueue, a fixed 64 per iteration,
// one atomic operation per task), built against dev before step 5.
//
//   pool_bench --threads 12 [--reps N] [--quick]

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>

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
#include <x86intrin.h>

using namespace memoria;
using namespace memoria::reactor;

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto RUN_TIME = std::chrono::milliseconds(300);
constexpr long IN_FLIGHT = 1024;
constexpr int MAX_P = 8;
int g_reps = 3;

double g_ticks_per_ns = 1.0;

void calibrate()
{
    auto t0 = Clock::now();
    uint64_t c0 = __rdtsc();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    uint64_t c1 = __rdtsc();
    double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
    g_ticks_per_ns = static_cast<double>(c1 - c0) / ns;
}

inline void spin_ticks(uint64_t ticks)
{
    if (!ticks) {
        return;
    }
    uint64_t end = __rdtsc() + ticks;
    while (__rdtsc() < end) {
        _mm_pause();
    }
}

double median(std::vector<double> v)
{
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[v.size() / 2];
}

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

// Runnable tasks other than this process's, averaged over 1 s.
double others_runnable()
{
    double sum = 0;
    for (int i = 0; i < 10; i++) {
        if (FILE* f = std::fopen("/proc/loadavg", "r")) {
            double a, b, c;
            int running = 0, total = 0;
            if (std::fscanf(f, "%lf %lf %lf %d/%d", &a, &b, &c, &running, &total) == 5) {
                sum += running - 1;
            }
            std::fclose(f);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return sum / 10;
}

// The reactors spin, so the load average counts them: sampled while they
// would be idle is not possible from inside. The gate counts all runnable
// tasks minus this process's reactors.
double wait_for_quiet(int reactors)
{
    double load = 0;
    for (int c = 0; c < 60; c++) {
        load = others_runnable() - (reactors - 1);
        if (load <= 1.5) {
            break;
        }
    }
    return load;
}

#ifdef POOL_BENCH_MESSAGE_QUEUE
using Queue = MessageQueue;
#else
using Queue = SharedQueuePtr;
#endif

// What one consumer ran, per producer, on a line of its own; touched only on
// the consumer's CPU and read by the producers.
struct alignas(64) Done {
    std::atomic<long> by[MAX_P];
};

struct Run {
    Queue queue;
    int producers;
    int consumers;
    uint64_t work_ticks;
    std::vector<Done> done;
    std::vector<std::vector<uint32_t>> latencies;   // per consumer, ns
    std::atomic<bool> go{false};
    std::atomic<bool> stop{false};

    Run(int p, int k, uint64_t ticks, int cpus): producers(p), consumers(k), work_ticks(ticks), done(cpus), latencies(cpus)
    {
        for (auto& d : done) {
            for (auto& b : d.by) {
                b.store(0, std::memory_order_relaxed);
            }
        }
        for (auto& l : latencies) {
            l.reserve(1 << 16);
        }
    }

    // On the consumer.
    long task(int producer, uint64_t stamp)
    {
        int cpu = engine().cpu();
        if (stamp) {
            uint64_t now = __rdtsc();
            latencies[cpu].push_back(static_cast<uint32_t>(std::min<double>(4e9, static_cast<double>(now - stamp) / g_ticks_per_ns)));
        }
        spin_ticks(work_ticks);
        std::atomic<long>& d = done[cpu].by[producer];
        d.store(d.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        return 1;
    }

    long completed_of(int producer) const
    {
        long n = 0;
        for (const Done& d : done) {
            n += d.by[producer].load(std::memory_order_acquire);
        }
        return n;
    }

    long completed() const
    {
        long n = 0;
        for (int p = 0; p < producers; p++) {
            n += completed_of(p);
        }
        return n;
    }
};

template <typename Fn>
void submit(Queue& q, Fn&& fn)
{
#ifdef POOL_BENCH_MESSAGE_QUEUE
    auto* msg = make_one_way_lambda_message(engine().cpu(), std::forward<Fn>(fn));
    engine().send_message(q, msg);
#else
    (void)engine().submit(*q, std::forward<Fn>(fn));
#endif
}

Queue make_queue(uint32_t batch)
{
#ifdef POOL_BENCH_MESSAGE_QUEUE
    (void)batch;
    return MessageQueue::make();
#else
    return *engine().make_shared_queue(SharedQueueOptions{.capacity = 1024, .batch = batch});
#endif
}

void subscribe(Queue& q, const std::vector<int>& cpus)
{
#ifdef POOL_BENCH_MESSAGE_QUEUE
    for (int c : cpus) {
        engine().add_queue_to(q, c);
    }
#else
    engine().subscribe(q, cpus);
#endif
}

void unsubscribe(Queue& q, const std::vector<int>& cpus)
{
#ifdef POOL_BENCH_MESSAGE_QUEUE
    // MessageQueue has no unsubscribe from outside the reactor; the queue
    // stays registered, empty, until the end.
    (void)q;
    (void)cpus;
#else
    engine().unsubscribe(q, cpus);
#endif
}

struct Result {
    double mtps;
    double p50, p99, p999;   // us
};

Result pool_run(int producers, int consumers, uint32_t batch, double work_ns)
{
    const int cpus = engine().cpu_num();
    auto run = std::make_unique<Run>(producers, consumers, static_cast<uint64_t>(work_ns * g_ticks_per_ns), cpus);
    std::vector<int> pool;
    for (int c = producers; c < producers + consumers; c++) {
        pool.push_back(c);
    }
#ifdef POOL_BENCH_MESSAGE_QUEUE
    // A MessageQueue can't be unsubscribed from: one queue per pool, made
    // and subscribed once.
    static std::vector<std::pair<std::vector<int>, MessageQueue>> made;
    auto it = std::find_if(made.begin(), made.end(), [&](auto& m) { return m.first == pool; });
    if (it == made.end()) {
        made.emplace_back(pool, make_queue(batch));
        subscribe(made.back().second, pool);
        it = made.end() - 1;
    }
    run->queue = it->second;
#else
    run->queue = make_queue(batch);
    subscribe(run->queue, pool);
#endif

    std::vector<fibers::fiber> workers;
    for (int p = 0; p < producers; p++) {
        workers.push_back(in_fiber([&, p] {
            engine().run_at_v(p, [&, p] {
                while (!run->go.load(std::memory_order_acquire)) {
                    fibers::this_fiber::yield();
                }
                Run* r = run.get();
                const long window = IN_FLIGHT / producers;
                long sent = 0, seen = 0;
                while (!r->stop.load(std::memory_order_relaxed)) {
                    if (sent - seen >= window) {
                        seen = r->completed_of(p);
                        if (sent - seen >= window) {
                            fibers::this_fiber::yield();
                            continue;
                        }
                    }
                    uint64_t stamp = (sent & 63) == 0 ? __rdtsc() : 0;
                    submit(r->queue, [r, p, stamp] { return r->task(p, stamp); });
                    sent++;
                    if ((sent & 255) == 0) {
                        fibers::this_fiber::yield();
                    }
                }
            });
        }));
    }
    engine().sleep_for(std::chrono::milliseconds(20));
    long c0 = run->completed();
    auto t0 = Clock::now();
    run->go.store(true, std::memory_order_release);
    engine().sleep_for(RUN_TIME);
    long c1 = run->completed();
    auto t1 = Clock::now();
    run->stop.store(true, std::memory_order_release);
    for (auto& w : workers) {
        (void)w.join();
    }
    // Let the pool finish what is in flight before the next run.
    for (int c = 0; c < 1000; c++) {
        long before = run->completed();
        engine().sleep_for(std::chrono::milliseconds(2));
        if (run->completed() == before) {
            break;
        }
    }
    unsubscribe(run->queue, pool);

    std::vector<uint32_t> lat;
    for (int c : pool) {
        auto v = engine().run_at(c, [&, c] { return run->latencies[c]; });
        lat.insert(lat.end(), v.begin(), v.end());
    }
    std::sort(lat.begin(), lat.end());
    auto pct = [&](double q) {
        return lat.empty() ? 0.0 : lat[std::min(lat.size() - 1, static_cast<size_t>(q * static_cast<double>(lat.size())))] / 1000.0;
    };
    double secs = std::chrono::duration<double>(t1 - t0).count();
    return Result{static_cast<double>(c1 - c0) / secs / 1e6, pct(0.5), pct(0.99), pct(0.999)};
}

double call_round_trip(int consumers)
{
    Queue q = make_queue(32);
    std::vector<int> pool;
    for (int c = 1; c <= consumers; c++) {
        pool.push_back(c);
    }
    subscribe(q, pool);
    constexpr long CALLS = 100'000;
    long sum = 0;
    auto t0 = Clock::now();
    for (long c = 0; c < CALLS; c++) {
#ifdef POOL_BENCH_MESSAGE_QUEUE
        sum += engine().run(q, [c] { return c; });
#else
        sum += *engine().call(*q, [c] { return c; });
#endif
    }
    double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / CALLS;
    unsubscribe(q, pool);
    if (sum < 0) {
        std::printf("?");
    }
    return ns;
}

void cases(bool quick)
{
    const int cpus = engine().cpu_num();
    pin_reactors();
#ifdef POOL_BENCH_MESSAGE_QUEUE
    const std::vector<uint32_t> batches{64};
    const char* impl = "MessageQueue";
#else
    const std::vector<uint32_t> batches{8, 32, 64};
    const char* impl = "SharedQueue";
#endif
    std::vector<std::pair<int, int>> pk{{1, 4}, {1, 8}, {4, 4}, {4, 8}};
    std::vector<double> works{0, 200, 2000};
    if (quick) {
        pk = {{4, 8}};
        works = {0, 200};
    }

    std::printf("%s, %d reactors, median of %d runs of %lld ms\n", impl, cpus, g_reps,
                static_cast<long long>(RUN_TIME.count()));
    std::printf("%-6s %-4s %-4s %-6s %10s %10s %10s %10s %6s\n", "P", "K", "work", "batch", "M tasks/s", "p50 us",
                "p99 us", "p99.9 us", "load");
    for (auto [p, k] : pk) {
        if (p + k > cpus) {
            continue;
        }
        for (double w : works) {
            for (uint32_t b : batches) {
                double load = wait_for_quiet(cpus);
                std::vector<double> m, l50, l99, l999;
                for (int r = 0; r < g_reps; r++) {
                    Result res = pool_run(p, k, b, w);
                    m.push_back(res.mtps);
                    l50.push_back(res.p50);
                    l99.push_back(res.p99);
                    l999.push_back(res.p999);
                }
                std::printf("%-6d %-4d %-4.0f %-6u %10.2f %10.1f %10.1f %10.1f %6.1f\n", p, k, w, b, median(m),
                            median(l50), median(l99), median(l999), load);
            }
        }
    }
    for (int k : {1, 4}) {
        if (k + 1 > cpus) {
            continue;
        }
        std::vector<double> v;
#ifdef POOL_BENCH_MESSAGE_QUEUE
        // One queue per pool here too.
        v.push_back(call_round_trip(k));
#else
        for (int r = 0; r < g_reps; r++) {
            v.push_back(call_round_trip(k));
        }
#endif
        std::printf("call round trip, reactor 0 to a pool of %d: %.0f ns\n", k, median(v));
    }
}

}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    bool quick = false;
    std::vector<char*> args;
    for (int c = 0; c < argc; c++) {
        if (std::strcmp(argv[c], "--reps") == 0 && c + 1 < argc) {
            g_reps = std::atoi(argv[++c]);
        }
        else if (std::strcmp(argv[c], "--quick") == 0) {
            quick = true;
        }
        else {
            args.push_back(argv[c]);
        }
    }
    args.push_back(nullptr);
    calibrate();

    return Application::run(static_cast<int>(args.size()) - 1, args.data(), [&] {
        ShutdownOnScopeExit shutdown;
        if (engine().cpu_num() < 5) {
            std::printf("pool_bench needs --threads 5 or more\n");
            return 1;
        }
        cases(quick);
        return 0;
    });
}
