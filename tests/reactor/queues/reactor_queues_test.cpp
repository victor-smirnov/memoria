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

// The reactor's queues (docs/reactor-queues.md). Reactors that flood each
// other with one-way messages far past a ring's capacity, without yielding,
// must all finish, with no message lost and each sender's messages run in the
// order sent. Before the overflow lists, two such reactors spun in their
// sends and never drained their own inboxes. Also: a thread-pool worker on a
// CPU's queue for other threads at its limit, the wake-up of a CPU that went
// to sleep, and messages from reactors and from other threads to one CPU.
//
// Each scenario runs under a watchdog: one that does not finish in time
// prints "FAIL ... timed out" and ends the process with exit code 2.
//
//   reactor_queues_test --threads 8 [--scenario NAME]
//
// Prints "ok ..." and "FAIL ..." lines; exits with 1 if any check failed.

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>
#include <memoria/fibers/future.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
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

// Ends the process if the scenario it guards runs longer than `limit`.
class Watchdog {
    std::mutex mutex_;
    std::condition_variable cv_;
    bool done_{false};
    std::thread thread_;
public:
    Watchdog(std::string name, std::chrono::seconds limit)
    {
        thread_ = std::thread([this, name = std::move(name), limit] {
            std::unique_lock<std::mutex> lk(mutex_);
            if (!cv_.wait_for(lk, limit, [this] { return done_; })) {
                std::printf("FAIL %s: timed out after %lld s\n", name.c_str(),
                            static_cast<long long>(limit.count()));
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

constexpr auto LIMIT = std::chrono::seconds(60);
constexpr int CAPACITY = static_cast<int>(SpscRing::CAPACITY);

// What one receiver CPU saw: per sender, the count and the order. Touched
// only on the receiver's CPU.
struct Received {
    std::vector<long> next;              // the sequence number expected next
    long out_of_order{0};
    std::atomic<long> total{0};

    explicit Received(int cpus): next(cpus, 0) {}
};

void receive(Received& r, int sender, long seq)
{
    if (r.next[sender] != seq) {
        r.out_of_order++;
    }
    r.next[sender] = seq + 1;
    r.total.fetch_add(1, std::memory_order_release);
}

OutgoingStats outgoing_stats(int cpu)
{
    return engine().run_at(cpu, [] { return engine().outgoing_stats(); });
}

std::vector<OutgoingStats> outgoing_stats_all(const std::vector<int>& cpus)
{
    std::vector<OutgoingStats> stats;
    for (int cpu : cpus) {
        stats.push_back(outgoing_stats(cpu));
    }
    return stats;
}

// The senders' overflow since `before`: the overflow path was taken, and the
// lists are empty now.
void check_overflow(const std::string& name, const std::vector<int>& cpus,
                    const std::vector<OutgoingStats>& before, uint64_t min_sent)
{
    uint64_t sent = 0, overflowed = 0, max_overflow = 0, flushes = 0, pending = 0;
    for (size_t c = 0; c < cpus.size(); c++) {
        OutgoingStats now = outgoing_stats(cpus[c]);
        sent += now.sent - before[c].sent;
        overflowed += now.overflowed - before[c].overflowed;
        max_overflow = std::max(max_overflow, now.max_overflow);
        flushes += now.flushes - before[c].flushes;
        pending += now.pending;
    }
    check(sent >= min_sent && overflowed > 0 && flushes > 0 && max_overflow > 0 && pending == 0,
          name + ": sent " + std::to_string(sent) + ", overflowed " + std::to_string(overflowed) +
          ", max overflow " + std::to_string(max_overflow) + ", flushes " + std::to_string(flushes) +
          ", pending " + std::to_string(pending));
}

// Lets fibers on several CPUs start a flood at once.
struct StartLine {
    std::atomic<int> ready{0};
    int expected;
    explicit StartLine(int n): expected(n) {}

    void wait() {
        ready.fetch_add(1);
        while (ready.load() < expected) {
            fibers::this_fiber::yield();
        }
    }
};

// Each CPU of `senders` sends `count` one-way messages to `target(cpu)`, all
// at once and without yielding, then waits until every message arrived.
template <typename TargetFn>
void flood(const std::string& name, const std::vector<int>& senders, long count, TargetFn&& target)
{
    Watchdog watchdog(name, LIMIT);
    const int cpus = engine().cpu_num();

    std::vector<std::unique_ptr<Received>> received;
    for (int c = 0; c < cpus; c++) {
        received.push_back(std::make_unique<Received>(cpus));
    }
    std::vector<long> expected(cpus, 0);
    for (int s : senders) {
        expected[target(s)] += count;
    }

    std::vector<OutgoingStats> before = outgoing_stats_all(senders);
    StartLine start(static_cast<int>(senders.size()));
    std::vector<fibers::fiber> workers;
    for (int s : senders) {
        workers.push_back(in_fiber([&, s] {
            engine().run_at_v(s, [&, s] {
                start.wait();
                int dst = target(s);
                Received* r = received[dst].get();
                for (long seq = 0; seq < count; seq++) {
                    engine().run_at_async(dst, [r, s, seq] { receive(*r, s, seq); });
                }
            });
        }));
    }
    for (auto& w : workers) {
        (void)w.join();
    }

    bool all = false;
    for (int c = 0; c < 60'000 && !all; c++) {
        all = true;
        for (int cpu = 0; cpu < cpus; cpu++) {
            all = all && received[cpu]->total.load(std::memory_order_acquire) == expected[cpu];
        }
        if (!all) {
            engine().sleep_for(std::chrono::milliseconds(1));
        }
    }

    long lost = 0;
    long out_of_order = 0;
    for (int cpu = 0; cpu < cpus; cpu++) {
        // Read on the receiver's CPU: its counters are its own.
        out_of_order += engine().run_at(cpu, [&, cpu] { return received[cpu]->out_of_order; });
        lost += expected[cpu] - received[cpu]->total.load();
    }
    check(lost == 0, name + ": " + std::to_string(senders.size() * count) + " messages, " +
                     std::to_string(lost) + " lost");
    check(out_of_order == 0, name + ": " + std::to_string(out_of_order) + " out of order");
    check_overflow(name, senders, before, senders.size() * count);
}

void pair_flood()
{
    flood("pair flood, CPUs 1 and 2", {1, 2}, 50 * CAPACITY, [](int cpu) { return cpu == 1 ? 2 : 1; });
}

// Seven CPUs flood one: every ring into CPU 1 overflows, and each sender's
// messages must still run in order.
void fan_in_flood()
{
    flood("fan-in, 7 CPUs to CPU 1", {0, 2, 3, 4, 5, 6, 7}, 20 * CAPACITY, [](int) { return 1; });
}

void ring_flood(int n)
{
    std::vector<int> ring;
    for (int c = 0; c < n; c++) {
        ring.push_back(c);
    }
    flood("ring flood, " + std::to_string(n) + " CPUs", ring, 20 * CAPACITY, [n](int cpu) { return (cpu + 1) % n; });
}

// Requests (run_at) between CPUs whose inboxes are full: each CPU floods its
// right neighbour with one-way messages while its fibers make requests to the
// left one. Every request gets its own answer.
void requests_under_flood(int n)
{
    std::string name = "requests under flood, " + std::to_string(n) + " CPUs";
    Watchdog watchdog(name, LIMIT);

    constexpr long FLOOD = 20 * CAPACITY;
    constexpr int REQUESTERS = 8;
    constexpr long REQUESTS = 2000;

    std::atomic<long> flooded{0};
    std::atomic<long> answered{0};
    std::atomic<long> wrong{0};

    std::vector<int> cpus;
    for (int cpu = 0; cpu < n; cpu++) {
        cpus.push_back(cpu);
    }
    std::vector<OutgoingStats> before = outgoing_stats_all(cpus);
    StartLine start(n);
    std::vector<fibers::fiber> workers;
    for (int cpu = 0; cpu < n; cpu++) {
        workers.push_back(in_fiber([&, cpu] {
            engine().run_at_v(cpu, [&, cpu] {
                start.wait();
                std::vector<fibers::fiber> local;
                int left = (cpu + n - 1) % n;
                for (int f = 0; f < REQUESTERS; f++) {
                    local.push_back(in_fiber([&, left, f] {
                        for (long c = 0; c < REQUESTS; c++) {
                            long x = c * REQUESTERS + f;
                            long y = engine().run_at(left, [x] { return x * 3 + 1; });
                            if (y == x * 3 + 1) {
                                answered.fetch_add(1, std::memory_order_relaxed);
                            }
                            else {
                                wrong.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                    }));
                }
                int right = (cpu + 1) % n;
                for (long c = 0; c < FLOOD; c++) {
                    engine().run_at_async(right, [&flooded] { flooded.fetch_add(1, std::memory_order_relaxed); });
                }
                for (auto& f : local) {
                    (void)f.join();
                }
            });
        }));
    }
    for (auto& w : workers) {
        (void)w.join();
    }
    for (int c = 0; c < 60'000 && flooded.load() < n * FLOOD; c++) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }
    check(answered.load() == n * REQUESTERS * REQUESTS && wrong.load() == 0,
          name + ": " + std::to_string(answered.load()) + " of " + std::to_string(n * REQUESTERS * REQUESTS) +
          " requests answered right, " + std::to_string(wrong.load()) + " wrong");
    check(flooded.load() == n * FLOOD, name + ": " + std::to_string(flooded.load()) + " of " +
                                       std::to_string(n * FLOOD) + " one-way messages ran");
    check_overflow(name, cpus, before, n * FLOOD);
}

struct ThreadStat {
    char state{'?'};        // 'R' running, 'S' sleeping, '?' unknown
    long cpu_ticks{-1};     // user and system time, in clock ticks
};

// Thread `tid` of this process, from /proc.
ThreadStat thread_stat(pid_t tid)
{
    std::string path = "/proc/self/task/" + std::to_string(tid) + "/stat";
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) {
        return {};
    }
    char buf[512]{};
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    // "tid (comm) S ppid ...": the state follows the last ')'; utime and
    // stime are the 12th and 13th fields after it.
    std::string line(buf, n);
    size_t paren = line.rfind(')');
    if (paren == std::string::npos || paren + 2 >= line.size()) {
        return {};
    }
    ThreadStat stat;
    stat.state = line[paren + 2];
    long utime = 0, stime = 0;
    if (std::sscanf(line.c_str() + paren + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld",
                    &utime, &stime) == 2)
    {
        stat.cpu_ticks = utime + stime;
    }
    return stat;
}

// A thread-pool worker of CPU 1 sends its reply while CPU 1's queue for
// threads that are not reactors is at its limit: CPU 1 runs a function that
// does not yield, and a plain thread floods that queue meanwhile (and blocks
// on it). The worker must sleep (not spin) until CPU 1 drains the queue, and
// then its reply must arrive.
void thread_pool_blocked()
{
    std::string name = "thread-pool worker on a full queue";
    Watchdog watchdog(name, LIMIT);

    constexpr int FLOOD = ThreadInbox::LIMIT + ThreadInbox::LIMIT / 2;
    std::atomic<bool> flood_go{false};
    std::atomic<bool> flood_done{false};
    std::atomic<bool> release_worker{false};
    std::atomic<pid_t> worker_tid{0};
    std::atomic<int> flooded{0};

    InboxStats inbox_before = engine().inbox_stats(1);

    std::thread flooder([&] {
        while (!flood_go.load()) {
            std::this_thread::yield();
        }
        for (int c = 0; c < FLOOD; c++) {
            app().send_message(1, make_one_way_lambda_message(1, [&flooded] {
                flooded.fetch_add(1, std::memory_order_relaxed);
            }));
        }
        flood_done.store(true);
    });

    struct Seen {
        bool queue_full{};
        bool worker_waits{};
        bool asleep{};
        long ticks{-1};
        long result{};
    };

    Seen seen = engine().run_at(1, [&] {
        Seen seen;
        fibers::fiber requester = in_fiber([&] {
            seen.result = engine().run_in_thread_pool([&] {
                worker_tid.store(static_cast<pid_t>(gettid()));
                while (!release_worker.load()) {
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                }
                return 42L;
            });
        });

        // From here on CPU 1 does not run its event loop until this
        // function returns.
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (worker_tid.load() == 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        flood_go.store(true);
        while (engine().inbox_stats(1).size < ThreadInbox::LIMIT && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        seen.queue_full = engine().inbox_stats(1).size >= ThreadInbox::LIMIT;

        // The flooder waits for room; the worker joins it.
        release_worker.store(true);
        while (engine().inbox_stats(1).waiters < 2 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        // Asleep in the kernel, not spinning: seen sleeping, and almost no
        // CPU time over 200 ms (a spinning thread would take about 20 ticks).
        // On a loaded machine it may take a while to get to the futex.
        while (!seen.asleep && std::chrono::steady_clock::now() < deadline) {
            seen.asleep = thread_stat(worker_tid.load()).state == 'S';
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        long ticks0 = thread_stat(worker_tid.load()).cpu_ticks;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        long ticks1 = thread_stat(worker_tid.load()).cpu_ticks;
        seen.ticks = ticks0 >= 0 && ticks1 >= 0 ? ticks1 - ticks0 : -1;
        seen.worker_waits = engine().inbox_stats(1).waiters >= 2;

        (void)requester.join();     // CPU 1 drains, the senders wake
        return seen;
    });
    for (int c = 0; c < 60'000 && !flood_done.load(); c++) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }
    flooder.join();
    for (int c = 0; c < 60'000 && flooded.load() < FLOOD; c++) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }

    InboxStats inbox_after = engine().inbox_stats(1);
    check(seen.queue_full, name + ": CPU 1's queue reached its limit");
    check(seen.worker_waits && seen.asleep && seen.ticks >= 0 && seen.ticks <= 2,
          name + ": the worker waits asleep (" + (seen.asleep ? "seen sleeping" : "never seen sleeping") +
          ", " + std::to_string(seen.ticks) + " CPU ticks in 200 ms)");
    check(inbox_after.blocked_sends >= inbox_before.blocked_sends + 2 && inbox_after.wakeups > inbox_before.wakeups &&
          inbox_after.waiters == 0,
          name + ": blocked sends " + std::to_string(inbox_after.blocked_sends - inbox_before.blocked_sends) +
          ", wake-ups " + std::to_string(inbox_after.wakeups - inbox_before.wakeups));
    check(seen.result == 42, name + ": the worker's reply arrived");
    check(flooded.load() == FLOOD, name + ": " + std::to_string(flooded.load()) + " of " +
                                   std::to_string(FLOOD) + " one-way messages ran");
}


// CPU 1 announces an idle sleep and sleeps on its wake word; CPU 2 sends to
// it whenever it sees the word set. The send must wake CPU 1, and the message
// must run. Sends to a CPU that does not sleep wake nothing.
void wake_sleeping()
{
    std::string name = "wake of a sleeping CPU";
    Watchdog watchdog(name, LIMIT);

    std::atomic<int> ran{0};
    std::atomic<int> sent{0};
    std::atomic<bool> woken{false};

    uint64_t wakeups0 = engine().inbox_stats(1).sleep_wakeups;
    engine().run_at_v(2, [&] {
        for (int c = 0; c < 1000; c++) {
            engine().run_at_async(1, [&ran] { ran.fetch_add(1); });
        }
    });
    sent = 1000;
    for (int c = 0; c < 60'000 && ran.load() < sent.load(); c++) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }
    uint64_t wakeups1 = engine().inbox_stats(1).sleep_wakeups;
    check(ran.load() == 1000 && wakeups1 == wakeups0,
          name + ": 1000 messages to a CPU that is awake ran with " + std::to_string(wakeups1 - wakeups0) +
          " wake-ups");

    fibers::fiber sender = in_fiber([&] {
        engine().run_at_v(2, [&] {
            while (!woken.load()) {
                // Seen set, then still set after a while: CPU 1 is past its
                // last look at the queues and asleep. (A send right after
                // the word is set is found by that look, and CPU 1 does not
                // sleep.)
                if (engine().cpu_sleeping(1)) {
                    engine().sleep_for(std::chrono::milliseconds(2));
                }
                if (engine().cpu_sleeping(1)) {
                    sent.fetch_add(1);
                    engine().run_at_async(1, [&ran] { ran.fetch_add(1); });
                    // The message goes out at the end of this iteration; wait
                    // for it to clear the word before looking again.
                    while (engine().cpu_sleeping(1) && !woken.load()) {
                        fibers::this_fiber::yield();
                    }
                }
                fibers::this_fiber::yield();
            }
        });
    });

    int tries = 0;
    bool slept = engine().run_at(1, [&] {
        bool slept = false;
        // A try finds work when something reached CPU 1 meanwhile; the event
        // loop runs it before the next try.
        while (!slept && tries < 10'000) {
            tries++;
            slept = engine().sleep_until_woken();
            if (!slept) {
                fibers::this_fiber::yield();
            }
        }
        woken.store(true);
        return slept;
    });
    (void)sender.join();
    for (int c = 0; c < 60'000 && ran.load() < sent.load(); c++) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }

    uint64_t wakeups2 = engine().inbox_stats(1).sleep_wakeups;
    check(slept, name + ": CPU 1 slept and was woken (" + std::to_string(tries) + " tries)");
    check(wakeups2 > wakeups1, name + ": " + std::to_string(wakeups2 - wakeups1) + " wake-ups by senders");
    check(ran.load() == sent.load() && !engine().cpu_sleeping(1),
          name + ": " + std::to_string(ran.load()) + " of " + std::to_string(sent.load()) + " messages ran");
}


// The event loop's idle sleep (docs/reactor-queues.md, "Idle sleep"): CPU 1,
// left idle, sleeps and uses next to no CPU time; each kind of work wakes it
// from the sleep: a reactor's message, a plain thread's message, a fiber
// resumed from a plain thread, a fiber's sleep_for, a socket's connection
// and data, a shared queue's task from a plain thread.
// True once `cpu` has announced a sleep and still has it a little later
// (past its last look at the queues: asleep in epoll).
bool wait_asleep(int cpu)
{
    for (int c = 0; c < 10'000; c++) {
        if (engine().cpu_sleeping(cpu)) {
            engine().sleep_for(std::chrono::milliseconds(2));
            if (engine().cpu_sleeping(cpu)) {
                return true;
            }
        }
        else {
            engine().sleep_for(std::chrono::milliseconds(1));
        }
    }
    return false;
}

uint64_t idle_sleeps(int cpu)
{
    return engine().run_at(cpu, [] { return engine().idle_sleeps(); });
}

double thread_cpu_ms(int cpu)
{
    return engine().run_at(cpu, [] {
        timespec ts{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        return static_cast<double>(ts.tv_sec) * 1e3 + static_cast<double>(ts.tv_nsec) / 1e6;
    });
}

// Waits (polling from this fiber) until `flag` is set; false after 10 s.
bool wait_flag(const std::atomic<bool>& flag)
{
    for (int c = 0; c < 10'000 && !flag.load(); c++) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }
    return flag.load();
}

void idle_sleep()
{
    std::string name = "idle sleep";
    Watchdog watchdog(name, LIMIT);

    // Left idle, it sleeps, and its thread uses next to no CPU time.
    uint64_t s0 = idle_sleeps(1);
    double cpu0 = thread_cpu_ms(1);
    engine().sleep_for(std::chrono::milliseconds(300));
    double cpu1 = thread_cpu_ms(1);
    uint64_t s1 = idle_sleeps(1);
    check(s1 > s0, name + ": CPU 1 slept " + std::to_string(s1 - s0) + " times in 300 ms");
    check(cpu1 - cpu0 < 30.0, name + ": CPU 1 used " + std::to_string(cpu1 - cpu0) + " ms of CPU time in 300 ms idle");

    // A reactor's message.
    uint64_t before = idle_sleeps(1);
    check(wait_asleep(1), name + ": CPU 1 asleep before a reactor's message");
    auto t0 = std::chrono::steady_clock::now();
    bool ran = engine().run_at(1, [] { return true; });
    auto rt_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    check(ran, name + ": a reactor's message woke CPU 1 (round trip " + std::to_string(rt_us) + " us)");

    // A plain thread's message.
    check(wait_asleep(1), name + ": CPU 1 asleep before a plain thread's message");
    std::atomic<bool> got{false};
    std::thread([&got] {
        app().send_message(1, make_one_way_lambda_message(1, [&got] { got.store(true); }));
    }).join();
    check(wait_flag(got), name + ": a plain thread's message woke CPU 1");

    // A fiber of CPU 1 resumed from a plain thread.
    auto promise = std::make_shared<fibers::promise<int>>();
    std::atomic<bool> resumed{false};
    engine().run_at_v(1, [promise, &resumed] {
        engine().in_fiber([promise, &resumed] {
            auto f = promise->get_future();
            auto v = f.get();
            resumed.store(v.has_value() && *v == 42);
        }).detach();
    });
    check(wait_asleep(1), name + ": CPU 1 asleep with a fiber waiting on a promise");
    std::thread([promise] { promise->set_value(42); }).join();
    check(wait_flag(resumed), name + ": a fiber resumed from a plain thread woke CPU 1");

    // A fiber's sleep_for: the timer ends the sleep on time.
    uint64_t sleeps_before_timer = idle_sleeps(1);
    auto slept_ms = engine().run_at(1, [] {
        auto t = std::chrono::steady_clock::now();
        engine().sleep_for(std::chrono::milliseconds(50));
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
    });
    uint64_t sleeps_after_timer = idle_sleeps(1);
    check(slept_ms >= 50 && slept_ms < 80 && sleeps_after_timer > sleeps_before_timer,
          name + ": sleep_for(50 ms) on a sleeping CPU took " + std::to_string(slept_ms) + " ms, " +
          std::to_string(sleeps_after_timer - sleeps_before_timer) + " sleeps");

    // A socket: a connection, then data, from a plain thread.
    std::atomic<bool> read_byte{false};
    uint16_t port = engine().run_at(1, [&read_byte]() -> uint16_t {
        auto created = ServerSocket::create(IPAddress(127, 0, 0, 1), 0);
        if (!created) {
            return 0;
        }
        auto server = std::make_shared<ServerSocket>(std::move(*created));
        if (!server->listen()) {
            return 0;
        }
        uint16_t p = server->port();
        engine().in_fiber([server, &read_byte] {
            auto data = server->accept();
            if (!data) {
                return;
            }
            auto conn = ServerSocketConnection::create(std::move(*data));
            if (!conn) {
                return;
            }
            uint8_t b = 0;
            auto in = conn->input();
            if (in.read_fully(&b, 1) && b == 7) {
                read_byte.store(true);
            }
            (void)conn->close();
            (void)server->close();
        }).detach();
        return p;
    });
    check(port != 0, name + ": CPU 1 listens");
    check(wait_asleep(1), name + ": CPU 1 asleep in accept()");
    std::thread([port] {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));   // CPU 1 sleeps in read()
            uint8_t b = 7;
            (void)!::write(fd, &b, 1);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        ::close(fd);
    }).join();
    check(wait_flag(read_byte), name + ": a connection and its data woke CPU 1");

    // A shared queue's task from a plain thread, to CPU 1 alone subscribed.
    auto q = engine().make_shared_queue(SharedQueueOptions{});
    check(q.has_value(), name + ": a shared queue");
    if (q) {
        engine().subscribe(*q, {1});
        check(wait_asleep(1), name + ": CPU 1 asleep, subscribed to a shared queue");
        std::atomic<bool> task_ran{false};
        std::thread([&q, &task_ran] {
            (void)submit_task(**q, [&task_ran] { task_ran.store(true); });
        }).join();
        check(wait_flag(task_ran), name + ": a shared queue's task from a plain thread woke CPU 1");
        engine().unsubscribe(*q, {1});
    }

    uint64_t after = idle_sleeps(1);
    check(after > before + 4, name + ": CPU 1 slept " + std::to_string(after - before) + " times between the wake-ups");
}


// Reactors (over the matrix) and threads that are not reactors (over the
// CPU's queue for them) send to CPU 1 at once, far past both limits. No
// message is lost and each sender's run in the order sent.
void mixed_senders()
{
    std::string name = "reactors and other threads to CPU 1";
    Watchdog watchdog(name, LIMIT);

    const std::vector<int> reactors{2, 3, 4};
    constexpr int THREADS = 2;
    constexpr long PER_REACTOR = 20 * CAPACITY;
    constexpr long PER_THREAD = 3 * ThreadInbox::LIMIT;

    // Senders: the reactor CPUs by number, then the threads, then a
    // thread-pool worker of CPU 5.
    const int cpus = engine().cpu_num();
    const int senders = cpus + THREADS + 1;
    Received received(senders);
    const long expected = static_cast<long>(reactors.size()) * PER_REACTOR + (THREADS + 1) * PER_THREAD;

    InboxStats inbox_before = engine().inbox_stats(1);
    std::vector<OutgoingStats> before = outgoing_stats_all(reactors);
    std::atomic<bool> go{false};

    auto thread_flood = [&](int id) {
        while (!go.load()) {
            std::this_thread::yield();
        }
        Received* r = &received;
        for (long seq = 0; seq < PER_THREAD; seq++) {
            app().send_message(1, make_one_way_lambda_message(1, [r, id, seq] { receive(*r, id, seq); }));
        }
    };

    std::vector<std::thread> threads;
    for (int t = 0; t < THREADS; t++) {
        threads.emplace_back(thread_flood, cpus + t);
    }

    StartLine start(static_cast<int>(reactors.size()) + 1);
    std::vector<fibers::fiber> workers;
    for (int s : reactors) {
        workers.push_back(in_fiber([&, s] {
            engine().run_at_v(s, [&, s] {
                start.wait();
                go.store(true);
                Received* r = &received;
                for (long seq = 0; seq < PER_REACTOR; seq++) {
                    engine().run_at_async(1, [r, s, seq] { receive(*r, s, seq); });
                }
            });
        }));
    }
    workers.push_back(in_fiber([&] {
        engine().run_at_v(5, [&] {
            start.wait();
            engine().run_in_thread_pool([&] { thread_flood(cpus + THREADS); });
        });
    }));
    for (auto& w : workers) {
        (void)w.join();
    }
    for (int c = 0; c < 60'000 && received.total.load(std::memory_order_acquire) < expected; c++) {
        engine().sleep_for(std::chrono::milliseconds(1));
    }
    for (auto& t : threads) {
        t.join();
    }

    // Read on CPU 1, whose counters they are.
    auto [out_of_order, counts] = engine().run_at(1, [&] {
        bool counts = true;
        for (int s : reactors) {
            counts = counts && received.next[s] == PER_REACTOR;
        }
        for (int t = 0; t <= THREADS; t++) {
            counts = counts && received.next[cpus + t] == PER_THREAD;
        }
        return std::make_pair(received.out_of_order, counts);
    });
    InboxStats inbox_after = engine().inbox_stats(1);
    check(received.total.load() == expected && counts,
          name + ": " + std::to_string(received.total.load()) + " of " + std::to_string(expected) + " messages ran");
    check(out_of_order == 0, name + ": " + std::to_string(out_of_order) + " out of order");
    check(inbox_after.received - inbox_before.received >= uint64_t((THREADS + 1) * PER_THREAD),
          name + ": " + std::to_string(inbox_after.received - inbox_before.received) +
          " came through the queue for other threads");
    check_overflow(name, reactors, before, reactors.size() * PER_REACTOR);
}

// M-R20 (M-R14's open item): a message left in a queue that goes away is
// undelivered(): a one-way one disposed, a call's left to its sender, a CPU
// task run.
struct CountedMessage final: Message {
    int& disposed;
    int& undelivered_calls;
    CountedMessage(int cpu, bool one_way, int& d, int& u): Message(cpu, one_way), disposed(d), undelivered_calls(u) {}
    void process() noexcept override {}
    void finish() override {}
    void dispose() noexcept override { disposed++; }
    void undelivered() noexcept override {
        undelivered_calls++;
        Message::undelivered();
    }
    std::string describe() override { return "CountedMessage"; }
};

void undelivered_messages()
{
    const std::string name = "undelivered";
    int disposed = 0, undelivered_calls = 0;
    std::vector<std::unique_ptr<CountedMessage>> msgs;
    for (int i = 0; i < 5; i++) {
        msgs.push_back(std::make_unique<CountedMessage>(0, i % 2 == 0, disposed, undelivered_calls));
    }
    {
        auto inbox = std::make_unique<ThreadInbox>();
        for (auto& m: msgs) inbox->send(m.get());
        inbox->close();
    }
    check(undelivered_calls == 5, name + ": every left message undelivered (" + std::to_string(undelivered_calls) + ")");
    check(disposed == 3, name + ": the one-way ones disposed (" + std::to_string(disposed) + ")");
}

struct Scenario {
    const char* name;
    int cpus;
    void (*run)();
};

// P5a (docs/msqld-parallelism-design.md): a reactor's busy fraction rises
// while its fibers work and falls when it idles; any thread reads it.
void busy_fraction()
{
    std::string name = "busy fraction";
    Watchdog watchdog(name, LIMIT);
    engine().sleep_for(std::chrono::milliseconds(400));
    const uint32_t idle0 = app().busy(1);
    check(idle0 < 200, name + ": idle CPU 1 busy " + std::to_string(idle0) + " permille");
    // A fiber of CPU 1 computes and yields for 500 ms.
    std::atomic<bool> done{false};
    engine().run_at_async(1, [&done] {
        fibers::fiber([&done] {
            const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            volatile uint64_t x = 0;
            while (std::chrono::steady_clock::now() < end) {
                for (int c = 0; c < 10000; c++) x = x + uint64_t(c);
                fibers::this_fiber::yield();
            }
            done = true;
        }).detach();
    });
    check(wait_flag(done), name + ": the busy fiber ended");
    const uint32_t busy = app().busy(1);
    check(busy > 800, name + ": CPU 1 busy " + std::to_string(busy) + " permille after 500 ms of work");
    check(app().busy(2) < 200, name + ": CPU 2 (idle) busy " + std::to_string(app().busy(2)) + " permille");
    engine().sleep_for(std::chrono::milliseconds(600));
    const uint32_t after = app().busy(1);
    check(after < 200, name + ": CPU 1 busy " + std::to_string(after) + " permille 600 ms after its work");
}

const Scenario scenarios[] = {
    {"pair", 3, pair_flood},
    {"fanin", 8, fan_in_flood},
    {"ring4", 4, [] { ring_flood(4); }},
    {"ring8", 8, [] { ring_flood(8); }},
    {"requests", 4, [] { requests_under_flood(4); }},
    {"requests8", 8, [] { requests_under_flood(8); }},
    {"pool", 3, thread_pool_blocked},
    {"wake", 3, wake_sleeping},
    {"mixed", 6, mixed_senders},
    {"idle", 3, idle_sleep},
    {"undelivered", 1, undelivered_messages},
    {"busy", 3, busy_fraction},
};

}


int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    // --scenario NAME runs one; the rest of the command line is the
    // Application's.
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
