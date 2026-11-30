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

// The batch-claim ring of the shared queues (batch_ring.hpp), on plain
// threads: producers and consumers that claim random batch sizes, more
// threads than CPUs (so a thread is often preempted between its CAS and its
// writes), small capacities (so positions lap the ring many times: an ABA on
// a cell would show here). Every value must come out exactly once, and each
// consumer must see each producer's values in the order pushed.
//
//   batch_ring_test [--scale F]   (F multiplies the values per producer)
//
// Prints "ok ..." and "FAIL ..." lines; exits with 1 if any check failed and
// with 2 if a case does not finish in time.

#include <memoria/reactor/batch_ring.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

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
public:
    // On a timeout `dump` prints what the threads wait for, twice, a second
    // apart: positions that moved in between mean a slow run, positions that
    // did not mean a stuck ring.
    Watchdog(std::string name, std::chrono::seconds limit, std::function<void()> dump)
    {
        thread_ = std::thread([this, name = std::move(name), limit, dump = std::move(dump)] {
            std::unique_lock<std::mutex> lk(mutex_);
            if (!cv_.wait_for(lk, limit, [this] { return done_; })) {
                std::printf("FAIL %s: timed out after %lld s\n", name.c_str(), static_cast<long long>(limit.count()));
                dump();
                std::this_thread::sleep_for(std::chrono::seconds(1));
                dump();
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

// A value: the producer in the high 16 bits, its sequence number below.
constexpr int SEQ_BITS = 48;

uint64_t value_of(int producer, uint64_t seq) {
    return (static_cast<uint64_t>(producer) << SEQ_BITS) | seq;
}

// What a thread does after a push into a full ring or a pop from an empty
// one. Yielding at once ran at one value per scheduler slice on a loaded
// machine: the kernel gives a yielding thread's CPU to other processes for
// their whole slice, and with a ring of 2 nearly every call needs the other
// side to have run in between (240 values a second with 48 busy processes
// on 24 CPUs, 8 million to go). Spinning a while first lets the two sides
// meet while both are on a CPU; the yield still lets a thread that was
// preempted between its claim and its writes run on an oversubscribed CPU.
class Backoff {
    int misses_{0};
public:
    void miss()
    {
        if (++misses_ < 64) {
            __builtin_ia32_pause();
        }
        else {
            misses_ = 0;
            std::this_thread::yield();
        }
    }

    void hit() {
        misses_ = 0;
    }
};

struct Case {
    uint64_t capacity;
    int producers;
    int consumers;
    size_t max_batch;
    uint64_t per_producer;
};

void run_case(const Case& c)
{
    std::string name = "capacity " + std::to_string(c.capacity) + ", " + std::to_string(c.producers) +
                       " producers, " + std::to_string(c.consumers) + " consumers, batches 1 to " +
                       std::to_string(c.max_batch);
    BatchRing<uint64_t> ring(c.capacity);
    // runs[p][seq]: how many times the value came out.
    std::vector<std::unique_ptr<std::atomic<uint8_t>[]>> runs;
    for (int p = 0; p < c.producers; p++) {
        runs.emplace_back(new std::atomic<uint8_t>[c.per_producer]());
    }
    std::atomic<uint64_t> popped{0};
    std::atomic<int> producers_done{0};
    std::atomic<long> order_errors{0};
    std::atomic<long> bad_values{0};
    std::atomic<uint64_t> push_calls{0}, pop_calls{0}, full{0}, empty{0};
    const uint64_t total = c.per_producer * static_cast<uint64_t>(c.producers);
    // What each producer has pushed so far, for the watchdog's dump.
    std::unique_ptr<std::atomic<uint64_t>[]> pushed_by(new std::atomic<uint64_t>[c.producers]());

    Watchdog watchdog(name, std::chrono::seconds(240), [&] {
        std::string cells;
        for (uint64_t i = 0; i < c.capacity && i < 16; i++) {
            cells += " " + std::to_string(ring.cell_seq(i));
        }
        std::string producers;
        for (int p = 0; p < c.producers; p++) {
            producers += " " + std::to_string(pushed_by[p].load(std::memory_order_relaxed));
        }
        std::printf("  tail %llu, head %llu, popped %llu of %llu, producers done %d, %llu full and %llu empty "
                    "calls by finished threads; pushed by producer:%s; cell seqs:%s\n",
                    static_cast<unsigned long long>(ring.pushed()), static_cast<unsigned long long>(ring.popped()),
                    static_cast<unsigned long long>(popped.load()), static_cast<unsigned long long>(total),
                    producers_done.load(), static_cast<unsigned long long>(full.load()),
                    static_cast<unsigned long long>(empty.load()), producers.c_str(), cells.c_str());
        std::fflush(stdout);
    });
    auto started = std::chrono::steady_clock::now();

    std::vector<std::thread> threads;
    for (int p = 0; p < c.producers; p++) {
        threads.emplace_back([&, p] {
            std::mt19937_64 rnd(static_cast<uint64_t>(p) * 7919 + 1);
            std::vector<uint64_t> buf(c.max_batch);
            uint64_t seq = 0;
            uint64_t calls = 0, fulls = 0;
            Backoff backoff;
            while (seq < c.per_producer) {
                size_t want = 1 + rnd() % c.max_batch;
                want = std::min<uint64_t>(want, c.per_producer - seq);
                for (size_t i = 0; i < want; i++) {
                    buf[i] = value_of(p, seq + i);
                }
                size_t k = ring.try_push(buf.data(), want);
                calls++;
                seq += k;
                pushed_by[p].store(seq, std::memory_order_relaxed);
                if (k == 0) {
                    fulls++;
                    backoff.miss();
                }
                else {
                    backoff.hit();
                }
            }
            push_calls += calls;
            full += fulls;
            producers_done++;
        });
    }
    for (int k = 0; k < c.consumers; k++) {
        threads.emplace_back([&, k] {
            std::mt19937_64 rnd(static_cast<uint64_t>(k) * 104729 + 3);
            std::vector<uint64_t> buf(c.max_batch);
            std::vector<int64_t> last(c.producers, -1);
            uint64_t calls = 0, empties = 0;
            Backoff backoff;
            while (popped.load(std::memory_order_relaxed) < total) {
                size_t want = 1 + rnd() % c.max_batch;
                size_t n = ring.try_pop(buf.data(), want);
                calls++;
                if (n == 0) {
                    empties++;
                    backoff.miss();
                    continue;
                }
                backoff.hit();
                for (size_t i = 0; i < n; i++) {
                    uint64_t v = buf[i];
                    int p = static_cast<int>(v >> SEQ_BITS);
                    uint64_t seq = v & ((uint64_t{1} << SEQ_BITS) - 1);
                    if (p >= c.producers || seq >= c.per_producer) {
                        bad_values++;
                        continue;
                    }
                    runs[p][seq].fetch_add(1, std::memory_order_relaxed);
                    if (static_cast<int64_t>(seq) <= last[p]) {
                        order_errors++;
                    }
                    last[p] = static_cast<int64_t>(seq);
                }
                popped.fetch_add(n, std::memory_order_relaxed);
            }
            pop_calls += calls;
            empty += empties;
        });
    }
    for (auto& t : threads) {
        t.join();
    }

    long missing = 0, twice = 0;
    for (int p = 0; p < c.producers; p++) {
        for (uint64_t s = 0; s < c.per_producer; s++) {
            uint8_t r = runs[p][s].load();
            if (r == 0) {
                missing++;
            }
            else if (r > 1) {
                twice++;
            }
        }
    }
    check(missing == 0 && twice == 0 && bad_values == 0 && popped.load() == total,
          name + ": " + std::to_string(total) + " values, " + std::to_string(missing) + " missing, " +
          std::to_string(twice) + " more than once, " + std::to_string(bad_values.load()) + " bad");
    check(order_errors == 0, name + ": " + std::to_string(order_errors.load()) +
                             " out of producer order within a consumer");
    check(ring.pushed() == total && ring.popped() == total && ring.size() == 0 && ring.empty(),
          name + ": positions " + std::to_string(ring.pushed()) + " pushed, " + std::to_string(ring.popped()) +
          " popped, laps " + std::to_string(total / c.capacity) + ", " + std::to_string(push_calls.load()) +
          " push calls (" + std::to_string(full.load()) + " full), " + std::to_string(pop_calls.load()) +
          " pop calls (" + std::to_string(empty.load()) + " empty), " +
          std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                               started).count()) + " ms");
}

// One thread: the counts a push and a pop return at the edges.
void edges()
{
    BatchRing<uint64_t> ring(8);
    uint64_t in[16], out[16];
    for (uint64_t i = 0; i < 16; i++) {
        in[i] = 100 + i;
    }
    bool ok = ring.try_pop(out, 4) == 0 && ring.empty();
    ok = ok && ring.try_push(in, 5) == 5 && ring.try_push(in + 5, 5) == 3 && ring.try_push(in, 1) == 0;
    ok = ok && ring.size() == 8;
    ok = ok && ring.try_pop(out, 3) == 3 && out[0] == 100 && out[2] == 102;
    ok = ok && ring.try_push(in + 8, 8) == 3;
    size_t n = ring.try_pop(out, 16);
    ok = ok && n == 8 && out[0] == 103 && out[4] == 107 && out[5] == 108 && out[7] == 110;
    ok = ok && ring.try_pop(out, 1) == 0 && ring.empty();
    check(ok, "edges: a full ring takes nothing, a push takes what fits, a pop takes what is filled, in order");

    // Laps of a ring of 2 on one thread.
    BatchRing<uint64_t> two(2);
    bool laps = true;
    for (uint64_t i = 0; i < 100'000 && laps; i++) {
        uint64_t v = i;
        laps = two.try_push(&v, 1) == 1 && two.try_pop(&v, 1) == 1 && v == i;
    }
    check(laps, "edges: 100,000 laps of a ring of 2");
}

}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    double scale = 20.0;
    for (int c = 1; c < argc; c++) {
        if (std::strcmp(argv[c], "--scale") == 0 && c + 1 < argc) {
            scale = std::atof(argv[++c]);
        }
    }
    auto n = [scale](uint64_t v) { return std::max<uint64_t>(1000, static_cast<uint64_t>(static_cast<double>(v) * scale)); };

    int cpus = static_cast<int>(std::max(2u, std::thread::hardware_concurrency()));
    edges();
    // More threads than CPUs in the last cases: preemption between a claim
    // and its writes.
    run_case({.capacity = 2, .producers = 2, .consumers = 2, .max_batch = 2, .per_producer = n(200'000)});
    run_case({.capacity = 8, .producers = 4, .consumers = 4, .max_batch = 8, .per_producer = n(300'000)});
    run_case({.capacity = 64, .producers = 8, .consumers = 8, .max_batch = 64, .per_producer = n(300'000)});
    run_case({.capacity = 1024, .producers = 4, .consumers = 8, .max_batch = 64, .per_producer = n(1'000'000)});
    run_case({.capacity = 16, .producers = cpus, .consumers = cpus, .max_batch = 16, .per_producer = n(50'000)});
    run_case({.capacity = 256, .producers = cpus, .consumers = cpus / 2, .max_batch = 64, .per_producer = n(100'000)});

    std::printf("%s\n", failures ? "FAILED" : "PASSED");
    return failures ? 1 : 0;
}
