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

// Shared queues on the reactor (docs/reactor-queues.md, kind 3;
// shared_queue.hpp): a worker pool of reactors that subscribe to one queue.
//
// - pool4, pool8: reactors, plain threads and a thread-pool worker submit to
//   a pool of 4 or 8 subscribers. Every task runs exactly once, on a
//   subscribed CPU, and each consumer sees each producer's tasks in the order
//   submitted. (There is no order across consumers.)
// - overflow: a reactor submits ten times the ring's capacity without
//   yielding to a queue with no subscribers; it must not spin. A plain
//   thread on the full ring sleeps until a consumer takes a batch.
// - subscribe: CPUs subscribe and unsubscribe while producers flood; tasks
//   unsubscribe their own CPU and subscribe it again.
// - close: pending tasks when the queue closes still run; later submits
//   fail with CLOSED, from reactors and threads; a thread asleep on the full
//   ring wakes with CLOSED.
// - calls: results back to the submitters, failures as Expected, objects
//   as CpuOwnedPtr whose destructors run on the CPU that made them.
// - memory: tasks allocate on one CPU and free on others; check_heap() on
//   every CPU after.
// - long: builds without NDEBUG report a task that runs past the limit.
//
// Each scenario runs under a watchdog: one that does not finish in time
// prints "FAIL ... timed out" and ends the process with exit code 2.
//
//   reactor_shared_queue_test --threads 12 [--scenario NAME]
//
// Prints "ok ..." and "FAIL ..." lines; exits with 1 if any check failed.

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>

#include <memoria/core/memory/cpu_owned_ptr.hpp>
#include <memoria/core/memory/heaps.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>
#include <functional>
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

class Watchdog {
    std::mutex mutex_;
    std::condition_variable cv_;
    bool done_{false};
    std::thread thread_;
    std::function<void()> on_timeout_;
public:
    // `on_timeout` (if set) prints what the scenario knows of its state
    // before the process exits.
    Watchdog(std::string name, std::chrono::seconds limit, std::function<void()> on_timeout = {}):
        on_timeout_(std::move(on_timeout))
    {
        thread_ = std::thread([this, name = std::move(name), limit] {
            std::unique_lock<std::mutex> lk(mutex_);
            if (!cv_.wait_for(lk, limit, [this] { return done_; })) {
                std::printf("FAIL %s: timed out after %lld s\n", name.c_str(),
                            static_cast<long long>(limit.count()));
                if (on_timeout_) {
                    on_timeout_();
                }
                std::fflush(stdout);
                _exit(2);
            }
        });
    }

    ~Watchdog()
    {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            done_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
};

constexpr auto LIMIT = std::chrono::seconds(90);

std::string str(uint64_t v) {
    return std::to_string(v);
}

std::vector<int> range(int from, int to)
{
    std::vector<int> v;
    for (int c = from; c < to; c++) {
        v.push_back(c);
    }
    return v;
}

SharedQueuePtr make_queue(uint32_t capacity, uint32_t batch = 32)
{
    auto q = engine().make_shared_queue(SharedQueueOptions{.capacity = capacity, .batch = batch});
    if (!q) {
        std::printf("FAIL make_shared_queue: %s\n", describe(q.error()).c_str());
        std::exit(1);
    }
    return std::move(*q);
}

// Waits on the calling fiber until `pred()` or `limit` passes.
template <typename Pred>
bool wait_for(Pred&& pred, std::chrono::milliseconds limit = std::chrono::milliseconds(60'000))
{
    auto deadline = std::chrono::steady_clock::now() + limit;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        engine().sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// What the tasks of several producers did, checked at the end: how many
// times each task ran, on CPUs subscribed at the time, and in each producer's
// order within each consumer.
struct Tracker {
    int producers;
    long per_producer;
    int cpus;
    std::vector<std::unique_ptr<std::atomic<uint8_t>[]>> runs;
    // last[consumer * producers + producer], touched on the consumer's CPU.
    std::vector<long> last;
    std::vector<long> out_of_order;     // per consumer
    std::vector<long> ran_on;           // per consumer
    std::atomic<long> total{0};
    std::atomic<long> unsubscribed_runs{0};
    const SharedQueue* queue;

    Tracker(int p, long n, int c, const SharedQueue* q):
        producers(p), per_producer(n), cpus(c),
        last(static_cast<size_t>(c * p), -1), out_of_order(c, 0), ran_on(c, 0), queue(q)
    {
        for (int i = 0; i < p; i++) {
            runs.emplace_back(new std::atomic<uint8_t>[n]());
        }
    }

    // In the task, on the consumer.
    void ran(int producer, long seq)
    {
        int cpu = engine().cpu();
        runs[producer][seq].fetch_add(1, std::memory_order_relaxed);
        long& l = last[static_cast<size_t>(cpu * producers + producer)];
        if (seq <= l) {
            out_of_order[cpu]++;
        }
        l = seq;
        ran_on[cpu]++;
        if (!engine().subscribed(*queue)) {
            unsubscribed_runs.fetch_add(1, std::memory_order_relaxed);
        }
        total.fetch_add(1, std::memory_order_release);
    }

    long expected() const {
        return producers * per_producer;
    }

    void check_all(const std::string& name, const std::vector<int>& consumers)
    {
        long missing = 0, twice = 0;
        for (int p = 0; p < producers; p++) {
            for (long s = 0; s < per_producer; s++) {
                uint8_t r = runs[p][s].load();
                missing += r == 0;
                twice += r > 1;
            }
        }
        check(missing == 0 && twice == 0 && total.load() == expected(),
              name + ": " + std::to_string(expected()) + " tasks, " + std::to_string(missing) + " not run, " +
              std::to_string(twice) + " run more than once");

        long ooo = 0;
        std::string spread;
        long elsewhere = 0;
        for (int cpu = 0; cpu < cpus; cpu++) {
            ooo += engine().run_at(cpu, [this, cpu] { return out_of_order[cpu]; });
            long r = engine().run_at(cpu, [this, cpu] { return ran_on[cpu]; });
            if (std::find(consumers.begin(), consumers.end(), cpu) != consumers.end()) {
                spread += (spread.empty() ? "" : " ") + std::to_string(r);
            }
            else {
                elsewhere += r;
            }
        }
        check(ooo == 0, name + ": " + std::to_string(ooo) + " out of producer order within a consumer");
        check(elsewhere == 0 && unsubscribed_runs.load() == 0,
              name + ": tasks per consumer: " + spread + "; " + std::to_string(elsewhere) +
              " on other CPUs, " + std::to_string(unsubscribed_runs.load()) + " on CPUs not subscribed");
    }
};

// The producers of `t`: reactors `reactor_cpus` (ids 0..), then `threads`
// plain threads, then a thread-pool worker of CPU `pool_cpu` (the last id).
// Each submits t.per_producer tasks. A reactor yields every `yield_every`
// tasks (0: never).
void produce(SharedQueue& q, Tracker& t, const std::vector<int>& reactor_cpus, int threads, int pool_cpu,
             long yield_every)
{
    std::atomic<long> failed{0};
    std::atomic<bool> go{false};
    std::atomic<int> threads_done{0};
    auto thread_body = [&](int id) {
        while (!go.load()) {
            std::this_thread::yield();
        }
        Tracker* tr = &t;
        for (long seq = 0; seq < t.per_producer; seq++) {
            if (!submit_task(q, [tr, id, seq] { tr->ran(id, seq); })) {
                failed++;
            }
        }
        threads_done.fetch_add(1, std::memory_order_release);
    };

    std::vector<std::thread> plain;
    int id = static_cast<int>(reactor_cpus.size());
    for (int c = 0; c < threads; c++, id++) {
        plain.emplace_back(thread_body, id);
    }

    std::vector<fibers::fiber> workers;
    for (size_t r = 0; r < reactor_cpus.size(); r++) {
        int pid = static_cast<int>(r);
        workers.push_back(in_fiber([&, pid, cpu = reactor_cpus[r]] {
            engine().run_at_v(cpu, [&, pid] {
                go.store(true);
                Tracker* tr = &t;
                for (long seq = 0; seq < t.per_producer; seq++) {
                    if (!engine().submit(q, [tr, pid, seq] { tr->ran(pid, seq); })) {
                        failed++;
                    }
                    if (yield_every && (seq + 1) % yield_every == 0) {
                        fibers::this_fiber::yield();
                    }
                }
            });
        }));
    }
    if (pool_cpu >= 0) {
        int pid = id;
        workers.push_back(in_fiber([&, pid] {
            engine().run_at_v(pool_cpu, [&, pid] {
                engine().run_in_thread_pool([&, pid] { thread_body(pid); });
            });
        }));
    }
    go.store(true);
    for (auto& w : workers) {
        (void)w.join();
    }
    // The plain threads may wait on a full ring that only fibers of this
    // reactor can empty (the subscribe scenario's controller changes the
    // subscriptions from here). A join would block this reactor's thread
    // and with it those fibers, so the wait is a fiber's sleep; the joins
    // after it return at once.
    while (threads_done.load(std::memory_order_acquire) < threads) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }
    for (auto& p : plain) {
        p.join();
    }
    check(failed.load() == 0, "producers: " + std::to_string(failed.load()) + " submits failed");
}

void print_stats(const std::string& name, const SharedQueueStats& s)
{
    std::printf("     %s: pushed %llu, completed %llu, batches %llu (%.1f a batch), max staged %llu, full pushes %llu, "
                "thread waits %llu, wake-ups %llu\n",
                name.c_str(), (unsigned long long)s.pushed, (unsigned long long)s.completed,
                (unsigned long long)s.batches, s.batches ? double(s.completed) / double(s.batches) : 0.0,
                (unsigned long long)s.max_staged, (unsigned long long)s.full_pushes,
                (unsigned long long)s.thread_blocked, (unsigned long long)s.thread_wakeups);
}

// Everything stats() reports, for a scenario that timed out.
void print_state(const std::string& name, const SharedQueueStats& s)
{
    std::printf("     %s: capacity %llu, batch %llu, in the ring %llu, pushed %llu, taken %llu, completed %llu, "
                "staged %llu, full pushes %llu, thread waits %llu, wake-ups %llu, rejected %llu, dropped %llu, "
                "subscribers %u, closed %d\n",
                name.c_str(), (unsigned long long)s.capacity, (unsigned long long)s.batch,
                (unsigned long long)s.size, (unsigned long long)s.pushed, (unsigned long long)s.taken,
                (unsigned long long)s.completed, (unsigned long long)s.staged,
                (unsigned long long)s.full_pushes, (unsigned long long)s.thread_blocked,
                (unsigned long long)s.thread_wakeups, (unsigned long long)s.rejected,
                (unsigned long long)s.dropped, s.subscribers, int(s.closed));
}

void pool(int consumers_n)
{
    std::string name = "pool of " + std::to_string(consumers_n);
    Watchdog watchdog(name, LIMIT);

    const std::vector<int> producers{0, 1, 2, 3};
    const std::vector<int> consumers = range(4, 4 + consumers_n);
    constexpr int THREADS = 3;
    constexpr long PER = 100'000;

    // A small ring, so that reactors overflow and threads wait.
    SharedQueuePtr q = make_queue(256, 32);
    engine().subscribe(q, consumers);
    check(q->subscribers() == static_cast<uint32_t>(consumers_n), name + ": " + str(q->subscribers()) + " subscribers");

    Tracker t(static_cast<int>(producers.size()) + THREADS + 1, PER, engine().cpu_num(), q.get());
    produce(*q, t, producers, THREADS, 1, 64);
    bool all = wait_for([&] { return t.total.load(std::memory_order_acquire) >= t.expected(); });
    auto drained = engine().drain(*q);
    check(all && drained.has_value() && q->idle(), name + ": drained");
    t.check_all(name, consumers);

    SharedQueueStats s = q->stats();
    print_stats(name, s);
    check(s.pushed == uint64_t(t.expected()) && s.completed == s.pushed && s.taken == s.pushed && s.staged == 0 &&
          s.batches > 0 && s.completed <= s.batches * s.batch,
          name + ": counters agree, at most a batch of " + str(s.batch) + " per take");

    engine().unsubscribe(q, consumers);
    check(q->subscribers() == 0, name + ": all unsubscribed");
}

// A reactor submits ten times the capacity without yielding, with no
// subscriber: the submits must return (a spin would never end). Then a plain
// thread pushes as many past the full ring and sleeps on it; the subscribers
// take batches and wake it.
void overflow()
{
    std::string name = "overflow";
    Watchdog watchdog(name, LIMIT);

    constexpr uint32_t CAP = 256;
    constexpr long REACTOR_TASKS = 10 * CAP;
    SharedQueuePtr q = make_queue(CAP, 32);
    Tracker t(2, REACTOR_TASKS, engine().cpu_num(), q.get());

    auto t0 = std::chrono::steady_clock::now();
    long submitted = engine().run_at(1, [&] {
        long n = 0;
        Tracker* tr = &t;
        for (long seq = 0; seq < REACTOR_TASKS; seq++) {
            n += engine().submit(*q, [tr, seq] { tr->ran(0, seq); }).has_value();
        }
        return n;
    });
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    // Let CPU 1's event loop run its flushes: the ring fills, the rest stays.
    engine().run_at_v(1, [] {
        for (int c = 0; c < 10; c++) {
            fibers::this_fiber::yield();
        }
    });
    SharedQueueStats s = q->stats();
    check(submitted == REACTOR_TASKS && s.size == CAP && s.staged == REACTOR_TASKS - CAP && s.full_pushes > 0 &&
          s.max_staged >= REACTOR_TASKS - CAP,
          name + ": a reactor submitted " + str(submitted) + " tasks in " + std::to_string(ms) + " ms to a full ring: " +
          str(s.size) + " in the ring, " + str(s.staged) + " in its list, " + str(s.full_pushes) + " full pushes");

    // A plain thread pushes past the full ring and sleeps there.
    std::atomic<long> thread_pushed{0};
    std::atomic<pid_t> tid{0};
    std::thread thread([&] {
        tid = static_cast<pid_t>(gettid());
        Tracker* tr = &t;
        for (long seq = 0; seq < REACTOR_TASKS; seq++) {
            if (submit_task(*q, [tr, seq] { tr->ran(1, seq); })) {
                thread_pushed++;
            }
        }
    });
    bool blocked = wait_for([&] { return q->stats().thread_blocked > 0; }, std::chrono::milliseconds(20'000));
    engine().sleep_for(std::chrono::milliseconds(50));
    check(blocked && thread_pushed.load() == 0, name + ": a thread waits on the full ring (" +
                                                str(q->stats().thread_blocked) + " waits)");

    engine().subscribe(q, {2, 3});
    bool all = wait_for([&] { return t.total.load(std::memory_order_acquire) >= t.expected(); });
    thread.join();
    check(all && engine().drain(*q).has_value(), name + ": all ran after the subscribe");
    t.check_all(name, {2, 3});
    s = q->stats();
    print_stats(name, s);
    check(s.thread_wakeups > 0 && s.staged == 0, name + ": consumers woke the thread " + str(s.thread_wakeups) + " times");
    engine().unsubscribe(q, {2, 3});
}

// Producers flood while a controller changes the subscriptions every
// millisecond; some tasks unsubscribe their own CPU and subscribe it again.
void subscribe_while_running()
{
    std::string name = "subscribe and unsubscribe while running";

    const std::vector<int> producers{0, 1};
    const std::vector<int> pool = range(2, 8);
    constexpr long PER = 200'000;
    SharedQueuePtr q = make_queue(512, 16);
    Tracker t(static_cast<int>(producers.size()) + 1, PER, engine().cpu_num(), q.get());

    std::atomic<bool> stop{false};
    std::atomic<long> toggles{0};
    std::atomic<long> self_toggles{0};
    std::atomic<long> self_done{0};
    // What the controller does now: the CPU it waits for, and 's'
    // (subscribe), 'u' (unsubscribe), 'z' (sleeps) or '-' (between).
    std::atomic<int> ctl_cpu{-1};
    std::atomic<char> ctl_op{'-'};
    Watchdog watchdog(name, LIMIT, [&] {
        print_state(name, q->stats());
        std::printf("     %s: ran %ld of %ld, %ld subscription changes, %ld by tasks of %ld, stop %d, "
                    "controller '%c' on CPU %d\n",
                    name.c_str(), t.total.load(), t.expected(), toggles.load(), self_toggles.load(),
                    self_done.load(), int(stop.load()), ctl_op.load(), ctl_cpu.load());
    });
    engine().subscribe(q, {2});

    fibers::fiber controller = in_fiber([&] {
        std::mt19937 rnd(42);
        std::vector<bool> on(engine().cpu_num(), false);
        on[2] = true;
        while (!stop.load()) {
            int cpu = pool[rnd() % pool.size()];
            ctl_cpu.store(cpu);
            ctl_op.store(on[cpu] ? 'u' : 's');
            if (on[cpu]) {
                engine().unsubscribe(q, {cpu});
            }
            else {
                engine().subscribe(q, {cpu});
            }
            on[cpu] = !on[cpu];
            toggles++;
            ctl_op.store('z');
            engine().sleep_for(std::chrono::milliseconds(1));
            ctl_op.store('-');
        }
        // Everyone on, for the rest.
        engine().subscribe(q, pool);
    });

    // A task that unsubscribes its CPU and subscribes it again, inline.
    fibers::fiber self = in_fiber([&] {
        for (int c = 0; c < 2000 && !stop.load(); c++) {
            (void)engine().submit(*q, [&] {
                SharedQueuePtr keep = q;
                if (engine().unsubscribe_here(*keep)) {
                    self_toggles++;
                    engine().subscribe_here(keep);
                }
                self_done++;
            });
            engine().sleep_for(std::chrono::milliseconds(1));
        }
    });

    produce(*q, t, producers, 1, -1, 32);
    (void)self.join();
    stop.store(true);
    (void)controller.join();
    bool all = wait_for([&] { return t.total.load(std::memory_order_acquire) >= t.expected(); });
    check(all && engine().drain(*q).has_value(), name + ": drained");
    t.check_all(name, pool);
    print_stats(name, q->stats());
    check(toggles.load() > 10 && self_toggles.load() > 0,
          name + ": " + std::to_string(toggles.load()) + " subscription changes, " +
          std::to_string(self_toggles.load()) + " by tasks of " + std::to_string(self_done.load()));
    engine().unsubscribe(q, pool);
    check(q->subscribers() == 0, name + ": all unsubscribed");
}

void close_pending()
{
    std::string name = "close with pending tasks";
    Watchdog watchdog(name, LIMIT);

    constexpr uint32_t CAP = 256;
    SharedQueuePtr q = make_queue(CAP, 32);
    // Producer 0: a reactor, 3 * CAP tasks (most stay in its list); 1: a
    // thread that fills the ring's rest and then sleeps on it.
    Tracker t(2, 3 * CAP, engine().cpu_num(), q.get());
    engine().run_at_v(1, [&] {
        Tracker* tr = &t;
        for (long seq = 0; seq < 3 * CAP; seq++) {
            (void)engine().submit(*q, [tr, seq] { tr->ran(0, seq); });
        }
    });
    std::atomic<long> thread_ok{0}, thread_closed{0};
    std::thread thread([&] {
        Tracker* tr = &t;
        for (long seq = 0; seq < 3 * CAP; seq++) {
            auto r = submit_task(*q, [tr, seq] { tr->ran(1, seq); });
            if (r) {
                thread_ok++;
            }
            else if (error_code(r.error()) == ErrorCode::CLOSED) {
                thread_closed++;
            }
        }
    });
    bool blocked = wait_for([&] { return q->stats().thread_blocked > 0; }, std::chrono::milliseconds(20'000));
    engine().sleep_for(std::chrono::milliseconds(20));
    q->close();
    thread.join();
    check(blocked && thread_ok.load() == 0 && thread_closed.load() == 3 * CAP,
          name + ": the thread asleep on the full ring woke with CLOSED (" + std::to_string(thread_closed.load()) +
          " submits refused)");

    auto from_reactor = engine().run_at(2, [&] { return engine().submit(*q, [] {}); });
    auto call = engine().run_at(3, [&] { return engine().call(*q, [] { return 1; }); });
    check(!from_reactor && error_code(from_reactor.error()) == ErrorCode::CLOSED && !call &&
          error_code(call.error()) == ErrorCode::CLOSED,
          name + ": a submit and a call after close fail with CLOSED");
    auto no_one = engine().drain(*q);
    check(!no_one && error_code(no_one.error()) == ErrorCode::CONFLICT,
          name + ": drain with tasks and no subscribers fails");

    // The tasks accepted before close() run.
    t.per_producer = 3 * CAP;
    engine().subscribe(q, {4, 5, 6});
    check(engine().drain(*q).has_value() && q->idle(), name + ": drained after the subscribe");
    long ran0 = 0, ran1 = 0;
    for (long s = 0; s < 3 * CAP; s++) {
        ran0 += t.runs[0][s].load();
        ran1 += t.runs[1][s].load();
    }
    SharedQueueStats s = q->stats();
    print_stats(name, s);
    check(ran0 == 3 * CAP && ran1 == 0 && s.completed == 3 * CAP && s.rejected == 3 * CAP + 2,
          name + ": the " + std::to_string(ran0) + " tasks accepted before close ran once, " +
          std::to_string(ran1) + " refused ones ran, " + str(s.rejected) + " refused");
    engine().unsubscribe(q, {4, 5, 6});
}

// An object made by a task on the consumer and handed back to the
// submitter; its destructor must run on the consumer's CPU.
struct Made {
    int cpu;
    std::vector<int>* destroyed_on;
    std::atomic<long>* destroyed;
    explicit Made(std::vector<int>* d, std::atomic<long>* n): cpu(engine().cpu()), destroyed_on(d), destroyed(n) {}
    ~Made() {
        (*destroyed_on)[static_cast<size_t>(cpu)] += engine().cpu() == cpu;
        destroyed->fetch_add(1);
    }
};

void calls()
{
    std::string name = "calls";
    Watchdog watchdog(name, LIMIT);

    const std::vector<int> producers{0, 1, 2, 3};
    const std::vector<int> pool = range(4, 8);
    constexpr int FIBERS = 8;
    constexpr long CALLS = 2000;
    SharedQueuePtr q = make_queue(256, 32);
    engine().subscribe(q, pool);

    std::atomic<long> right{0}, wrong{0}, on_pool{0}, errors{0}, back_home{0};
    std::vector<fibers::fiber> workers;
    for (int p : producers) {
        workers.push_back(in_fiber([&, p] {
            engine().run_at_v(p, [&, p] {
                std::vector<fibers::fiber> local;
                for (int f = 0; f < FIBERS; f++) {
                    local.push_back(in_fiber([&, p, f] {
                        for (long c = 0; c < CALLS; c++) {
                            long x = (p * FIBERS + f) * CALLS + c;
                            auto r = engine().call(*q, [x] { return std::make_pair(x * 3 + 1, engine().cpu()); });
                            if (r && r->first == x * 3 + 1) {
                                right++;
                            }
                            else {
                                wrong++;
                            }
                            if (r && r->second >= 4 && r->second < 8) {
                                on_pool++;
                            }
                            if (engine().cpu() == p) {
                                back_home++;
                            }
                            // Every 16th call fails, as an Expected.
                            if (c % 16 == 0) {
                                auto e = engine().call(*q, [] () -> Expected<int> {
                                    return make_error(ErrorCode::NOT_FOUND, "nothing here");
                                });
                                errors += !e && error_code(e.error()) == ErrorCode::NOT_FOUND;
                            }
                        }
                    }));
                }
                for (auto& l : local) {
                    (void)l.join();
                }
            });
        }));
    }
    for (auto& w : workers) {
        (void)w.join();
    }
    const long total = static_cast<long>(producers.size()) * FIBERS * CALLS;
    check(right.load() == total && wrong.load() == 0 && on_pool.load() == total && back_home.load() == total,
          name + ": " + std::to_string(right.load()) + " of " + std::to_string(total) + " results right, " +
          std::to_string(on_pool.load()) + " ran on the pool, " + std::to_string(back_home.load()) +
          " returned to the submitter's CPU");
    check(errors.load() == total / 16, name + ": " + std::to_string(errors.load()) + " failures came back as errors");

    // Objects as CpuOwnedPtr: made on a consumer, released on the submitter;
    // the destructor runs where the object was made.
    std::vector<int> destroyed_on(engine().cpu_num(), 0);
    std::atomic<long> destroyed{0};
    constexpr long OBJECTS = 1000;
    engine().run_at_v(1, [&] {
        for (long c = 0; c < OBJECTS; c++) {
            auto r = engine().call(*q, [&] {
                return memory::make_cpu_owned<Made>(&destroyed_on, &destroyed);
            });
            if (r && (*r)->cpu == engine().cpu()) {
                wrong++;
            }
            // `r` dies here, on CPU 1: the deletion goes to the object's CPU.
        }
    });
    bool all = wait_for([&] { return destroyed.load() == OBJECTS; });
    long on_owner = 0;
    for (int cpu : pool) {
        on_owner += engine().run_at(cpu, [&, cpu] { return destroyed_on[static_cast<size_t>(cpu)]; });
    }
    check(all && on_owner == OBJECTS && wrong.load() == 0,
          name + ": " + std::to_string(on_owner) + " of " + std::to_string(OBJECTS) +
          " objects returned as CpuOwnedPtr were destroyed on the CPU that made them");
    engine().unsubscribe(q, pool);
}

// Lets every CPU run a few event-loop iterations, twice, so the frees
// batched for other CPUs are handed over (see reactor_memory_test.cpp).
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

size_t small_used(int cpu) {
    return engine().run_at(cpu, [] { return memory::heap_stats(memory::current_cpu()).small_used; });
}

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
            return std::make_pair(result ? std::string{} : describe(result.error()), stats.remote_pending);
        });
        check(error.empty(), scenario + ": check_heap(" + std::to_string(cpu) + ")" + (error.empty() ? "" : ": " + error));
        check(pending == 0, scenario + ": no remote frees pending on CPU " + std::to_string(cpu));
    }
}

// Producers send payloads made on their CPUs; a task frees the payload (a
// remote free), allocates a new block on its own CPU and passes it to a
// second task, which frees it on whatever CPU takes it.
void memory_across()
{
    std::string name = "memory across CPUs";
    Watchdog watchdog(name, LIMIT);

    const std::vector<int> producers{0, 1, 2, 3};
    const std::vector<int> pool = range(4, 8);
    constexpr long PER = 50'000;
    SharedQueuePtr q = make_queue(1024, 32);
    engine().subscribe(q, pool);
    settle_batches();

    std::vector<size_t> before;
    for (int cpu = 0; cpu < engine().cpu_num(); cpu++) {
        before.push_back(small_used(cpu));
    }

    std::atomic<long> second{0}, bad{0};
    SharedQueue* qp = q.get();
    std::vector<fibers::fiber> workers;
    for (int p : producers) {
        workers.push_back(in_fiber([&, p] {
            engine().run_at_v(p, [&, p] {
                std::mt19937 rnd(static_cast<unsigned>(p));
                for (long c = 0; c < PER; c++) {
                    size_t size = 16 + rnd() % 1000;
                    auto* payload = new std::vector<char>(size, static_cast<char>(c));
                    (void)engine().submit(*qp, [payload, qp, &second, &bad, size] {
                        if (payload->size() != size) {
                            bad++;
                        }
                        delete payload;
                        auto* made = new std::string(size / 2 + 1, 'x');
                        (void)engine().submit(*qp, [made, &second] {
                            delete made;
                            second++;
                        });
                    });
                    if (c % 64 == 0) {
                        fibers::this_fiber::yield();
                    }
                }
            });
        }));
    }
    for (auto& w : workers) {
        (void)w.join();
    }
    const long total = static_cast<long>(producers.size()) * PER;
    bool all = wait_for([&] { return second.load() == total; });
    check(all && bad.load() == 0 && engine().drain(*q).has_value(),
          name + ": " + std::to_string(second.load()) + " of " + std::to_string(total) + " chains of two tasks ran");
    print_stats(name, q->stats());

    check_heaps(name);
    std::string growth;
    bool small = true;
    for (int cpu = 0; cpu < engine().cpu_num(); cpu++) {
        size_t now = small_used(cpu);
        long d = static_cast<long>(now) - static_cast<long>(before[static_cast<size_t>(cpu)]);
        growth += (growth.empty() ? "" : " ") + std::to_string(d);
        // Fiber stacks and caches may grow a little; the payloads were
        // 2 x 200,000 blocks of 8 to 1000 bytes.
        small = small && d < 512 * 1024;
    }
    check(small, name + ": small blocks in use per CPU after, against before, bytes: " + growth);
    engine().unsubscribe(q, pool);
}

void long_task()
{
    std::string name = "long task";
    Watchdog watchdog(name, LIMIT);
#ifdef NDEBUG
    check(true, name + ": not detected in NDEBUG builds");
#else
    auto made = engine().make_shared_queue(SharedQueueOptions{.capacity = 64, .batch = 8, .long_task_ns = 1'000'000});
    SharedQueuePtr q = std::move(*made);
    engine().subscribe(q, {2});
    std::atomic<int> done{0};
    for (int c = 0; c < 3; c++) {
        (void)engine().submit(*q, [&] {
            auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(5);
            while (std::chrono::steady_clock::now() < end) {}
            done++;
        });
    }
    (void)engine().submit(*q, [&] { done++; });
    bool all = wait_for([&] { return done.load() == 4; });
    SharedQueueStats s = q->stats();
    check(all && s.long_tasks == 3, name + ": " + str(s.long_tasks) + " of 3 tasks over 1 ms reported");
    engine().unsubscribe(q, {2});
#endif

    auto bad = engine().make_shared_queue(SharedQueueOptions{.capacity = 64, .batch = 4});
    auto bad2 = engine().make_shared_queue(SharedQueueOptions{.capacity = 100, .batch = 8});
    auto bad3 = engine().make_shared_queue(SharedQueueOptions{.capacity = 32, .batch = 32});
    check(!bad && !bad2 && !bad3 && error_code(bad.error()) == ErrorCode::INVALID_ARGUMENT,
          "options: a batch under 8, a capacity not a power of two, a capacity under twice the batch are refused");
}

struct Scenario {
    const char* name;
    int cpus;
    void (*run)();
};

const Scenario scenarios[] = {
    {"pool4", 8, [] { pool(4); }},
    {"pool8", 12, [] { pool(8); }},
    {"overflow", 4, overflow},
    {"subscribe", 8, subscribe_while_running},
    {"close", 7, close_pending},
    {"calls", 8, calls},
    {"memory", 8, memory_across},
    {"long", 3, long_task},
};

}


int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    std::string only;
    std::vector<char*> args;
    for (int c = 0; c < argc; c++) {
        if (std::string(argv[c]) == "--scenario" && c + 1 < argc) {
            only = argv[++c];
        }
        else {
            args.push_back(argv[c]);
        }
    }
    args.push_back(nullptr);

    return Application::run(static_cast<int>(args.size()) - 1, args.data(), [&] {
        ShutdownOnScopeExit shutdown;

        int ran = 0;
        for (const Scenario& s : scenarios) {
            if (!only.empty() && only != s.name) {
                continue;
            }
            if (engine().cpu_num() < s.cpus) {
                check(false, std::string(s.name) + ": needs --threads " + std::to_string(s.cpus));
                continue;
            }
            s.run();
            ran++;
        }
        check(ran > 0, "scenarios run: " + std::to_string(ran));

        std::printf("%s\n", failures ? "FAILED" : "PASSED");
        return failures ? 1 : 0;
    });
}
