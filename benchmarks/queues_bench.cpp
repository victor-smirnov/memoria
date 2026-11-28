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

// Cross-CPU message passing for the reactor (docs/reactor-queues.md,
// "Measurement first"). Threads are pinned one per CPU. Implementations:
//
//   a       the inbox as SmpBase used it before step 2 of the doc: one
//           MPMCQueue<Message*, 1024> per CPU (AtomicQueue2 without NDEBUG,
//           AtomicQueue with it), send() spins in push() while full, the
//           owner pops up to 512 per iteration.
//   a+ovf   the same inbox, sent as the reactor sends since step 2 (its
//           Outgoing): try_send, and a full inbox puts the message on a
//           local overflow list for that destination; a send first flushes
//           that list, and flush() retries all lists.
//   b       SPSC matrix: one ring of 1024 per ordered pair; the sender
//           publishes a batch with one release store, the receiver takes all
//           published with one acquire load; a pending mask per receiver,
//           one bit per sender, set on empty to non-empty; overflow list.
//   b-scan  the matrix without the mask: the receiver polls every ring.
//   b1      the matrix with mask, but every message published on its own.
//   c       per-owner MPSC: a Treiber-style intrusive stack; the sender pushes
//           a pre-linked batch with one CAS, the owner takes the whole stack
//           with one exchange and reverses it. Unbounded.
//
// Each measurement runs in a forked child with a timeout, so a hang (the
// full-inbox deadlock) is reported, not waited on. Before each run the
// benchmark waits until other processes are quiet (see wait_for_quiet()).
//
//   queues_bench [--reps N] [--only SUBSTR] [--max-wait SEC] [--millis N] [--rounds N]
//                [--a-only] [--no-deadlock] [--no-pool] [--no-cases]
//
// Without NDEBUG the inbox is AtomicQueue2, with NDEBUG AtomicQueue; the
// target queues_bench_ndebug is this file built with NDEBUG.

#include "mpmc_queue.hpp"

#include <x86intrin.h>

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

#ifdef NDEBUG
constexpr const char* INBOX_NAME = "AtomicQueue (NDEBUG)";
#else
constexpr const char* INBOX_NAME = "AtomicQueue2 (no NDEBUG)";
#endif

constexpr size_t CAP          = 1024;  // inbox and ring capacity, as SmpBase
constexpr size_t RECV_BATCH   = 512;   // the reactor pops up to 512 per iteration
constexpr size_t SEND_BATCH   = 32;    // b and c: messages per published batch
constexpr size_t WINDOW       = 2048;  // messages in flight per (sender, receiver)
constexpr int    MAX_THREADS  = 24;

struct alignas(64) Msg {
    Msg* next;
    uint64_t tsc;     // send time (0: not sampled); a pong carries its ping's
    int32_t from;
    int32_t kind;     // 0 data, 1 ping, 2 pong
};

enum Kind { DATA = 0, PING = 1, PONG = 2 };

inline uint64_t rdtsc() { return __rdtsc(); }

// A receive time: rdtscp waits for the earlier loads (of the message), so the
// stamp is not taken before the message is seen.
inline uint64_t rdtsc_after()
{
    unsigned aux;
    return __rdtscp(&aux);
}
inline void cpu_relax() { _mm_pause(); }

double g_ns_per_tick = 1.0;

void calibrate_tsc()
{
    auto t0 = std::chrono::steady_clock::now();
    uint64_t c0 = rdtsc();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    uint64_t c1 = rdtsc();
    auto t1 = std::chrono::steady_clock::now();
    double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
    g_ns_per_tick = ns / double(c1 - c0);
}

// CPU order: the receiver (thread 0) on CPU 0, then the other physical cores,
// then the SMT siblings, CPU 12 (the receiver's sibling) last.
// Filled from the topology at start; see main().
std::vector<int> g_cpus;

void pin_to(int cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) != 0) {
        std::fprintf(stderr, "cannot pin to CPU %d\n", cpu);
        std::_Exit(3);
    }
}

template <typename T>
struct alignas(64) Padded {
    T v{};
};

// Messages in flight are bounded per (sender, receiver) by a credit window:
// the receiver publishes how many it has consumed from each sender.
struct Credits {
    int n;
    std::unique_ptr<Padded<std::atomic<uint64_t>>[]> consumed;  // [r * n + s]

    explicit Credits(int n_): n(n_), consumed(new Padded<std::atomic<uint64_t>>[n_ * n_]) {}

    std::atomic<uint64_t>& at(int r, int s) { return consumed[r * n + s].v; }
};

// ---------------------------------------------------------------- a: inbox

template <bool Overflow>
class Inbox {
    using Q = memoria::reactor::MPMCQueue<Msg*, CAP>;
    int n_;
    std::vector<std::unique_ptr<Q>> inboxes_;
    struct alignas(64) SenderState {
        std::vector<std::deque<Msg*>> ovf;
        size_t ovf_total{};
    };
    std::vector<SenderState> senders_;

public:
    explicit Inbox(int n): n_(n), senders_(n)
    {
        for (int c = 0; c < n; c++) {
            inboxes_.push_back(std::make_unique<Q>());
            senders_[c].ovf.resize(n);
        }
    }

    void send(int s, int d, Msg* m)
    {
        if constexpr (Overflow) {
            auto& st = senders_[s];
            auto& o = st.ovf[d];
            // As the reactor's Outgoing (step 2): a list for the destination
            // is flushed first, and the new message goes behind what remains.
            while (!o.empty() && inboxes_[d]->try_send(o.front())) {
                o.pop_front();
                st.ovf_total--;
            }
            if (!o.empty() || !inboxes_[d]->try_send(m)) {
                o.push_back(m);
                st.ovf_total++;
            }
        }
        else {
            (void)s;
            inboxes_[d]->send(m);
        }
    }

    // Returns true when the sender has nothing left to deliver.
    bool flush(int s)
    {
        if constexpr (Overflow) {
            auto& st = senders_[s];
            if (st.ovf_total == 0) {
                return true;
            }
            for (int d = 0; d < n_; d++) {
                auto& o = st.ovf[d];
                while (!o.empty() && inboxes_[d]->try_send(o.front())) {
                    o.pop_front();
                    st.ovf_total--;
                }
            }
            return st.ovf_total == 0;
        }
        else {
            (void)s;
            return true;
        }
    }

    template <typename Fn>
    size_t drain(int r, Fn&& fn)
    {
        return inboxes_[r]->get(RECV_BATCH, fn);
    }
};

// ---------------------------------------------------------- b: SPSC matrix

struct alignas(64) SpscRing {
    alignas(64) std::atomic<uint64_t> tail{0};   // written by the sender
    alignas(64) std::atomic<uint64_t> head{0};   // written by the receiver
    alignas(64) uint64_t local_tail{0};          // sender: written, not published
    uint64_t published{0};                       // sender: last published tail
    uint64_t cached_head{0};                     // sender: last head seen
    std::deque<Msg*> ovf;                        // sender: overflow, in order
    alignas(64) uint64_t rhead{0};               // receiver: private head
    alignas(64) Msg* slots[CAP];
};

// Mask: the pending mask is on. Batch: messages per publish (1 or SEND_BATCH).
class Matrix {
    int n_;
    bool mask_;
    size_t batch_;
    std::unique_ptr<SpscRing[]> rings_;   // [s * n + d]
    std::unique_ptr<Padded<std::atomic<uint64_t>>[]> pending_;   // per receiver
    std::unique_ptr<Padded<uint64_t>[]> ovf_total_;              // per sender

    SpscRing& ring(int s, int d) { return rings_[s * n_ + d]; }

    void publish(int s, int d, SpscRing& q)
    {
        uint64_t old = q.published;
        if (q.local_tail == old) {
            return;
        }
        q.tail.store(q.local_tail, std::memory_order_release);
        q.published = q.local_tail;
        if (mask_) {
            // Dekker with the receiver: tail store, then head load; the
            // receiver stores head, then loads tail.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            uint64_t h = q.head.load(std::memory_order_relaxed);
            if (h == old) {
                uint64_t bit = uint64_t{1} << s;
                auto& p = pending_[d].v;
                if ((p.load(std::memory_order_relaxed) & bit) == 0) {
                    p.fetch_or(bit, std::memory_order_release);
                }
            }
        }
    }

    bool try_put(SpscRing& q, Msg* m)
    {
        if (q.local_tail - q.cached_head == CAP) {
            q.cached_head = q.head.load(std::memory_order_acquire);
            if (q.local_tail - q.cached_head == CAP) {
                return false;
            }
        }
        q.slots[q.local_tail & (CAP - 1)] = m;
        q.local_tail++;
        return true;
    }

    template <typename Fn>
    size_t drain_ring(SpscRing& q, Fn& fn)
    {
        size_t cnt = 0;
        uint64_t h = q.rhead;
        while (true) {
            uint64_t t = q.tail.load(std::memory_order_acquire);
            if (t == h) {
                break;
            }
            for (; h != t; h++) {
                fn(q.slots[h & (CAP - 1)]);
            }
            cnt += t - q.rhead;
            q.rhead = h;
            q.head.store(h, std::memory_order_release);
            if (!mask_) {
                break;
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (q.tail.load(std::memory_order_relaxed) == h) {
                break;
            }
        }
        return cnt;
    }

public:
    Matrix(int n, bool mask, size_t batch):
        n_(n), mask_(mask), batch_(batch),
        rings_(new SpscRing[n * n]),
        pending_(new Padded<std::atomic<uint64_t>>[n]),
        ovf_total_(new Padded<uint64_t>[n])
    {}

    void send(int s, int d, Msg* m)
    {
        auto& q = ring(s, d);
        if (!q.ovf.empty() || !try_put(q, m)) {
            q.ovf.push_back(m);
            ovf_total_[s].v++;
            publish(s, d, q);
            return;
        }
        if (q.local_tail - q.published >= batch_) {
            publish(s, d, q);
        }
    }

    bool flush(int s)
    {
        for (int d = 0; d < n_; d++) {
            if (d == s) {
                continue;
            }
            auto& q = ring(s, d);
            while (!q.ovf.empty() && try_put(q, q.ovf.front())) {
                q.ovf.pop_front();
                ovf_total_[s].v--;
            }
            publish(s, d, q);
        }
        return ovf_total_[s].v == 0;
    }

    template <typename Fn>
    size_t drain(int r, Fn&& fn)
    {
        size_t cnt = 0;
        if (mask_) {
            auto& p = pending_[r].v;
            if (p.load(std::memory_order_relaxed) == 0) {
                return 0;
            }
            uint64_t bits = p.exchange(0, std::memory_order_acquire);
            while (bits) {
                int s = __builtin_ctzll(bits);
                bits &= bits - 1;
                cnt += drain_ring(ring(s, r), fn);
            }
        }
        else {
            for (int s = 0; s < n_; s++) {
                if (s != r) {
                    cnt += drain_ring(ring(s, r), fn);
                }
            }
        }
        return cnt;
    }
};

// ------------------------------------------------ c: Treiber MPSC stack

class TreiberMpsc {
    int n_;
    std::unique_ptr<Padded<std::atomic<Msg*>>[]> heads_;   // per receiver
    struct Chain {
        Msg* first{};   // newest
        Msg* last{};    // oldest
        size_t size{};
    };
    struct alignas(64) SenderState {
        std::vector<Chain> chains;
    };
    std::vector<SenderState> senders_;

    void push_chain(int d, Chain& c)
    {
        if (c.size == 0) {
            return;
        }
        auto& h = heads_[d].v;
        Msg* old = h.load(std::memory_order_relaxed);
        do {
            c.last->next = old;
        }
        while (!h.compare_exchange_weak(old, c.first, std::memory_order_release,
                                        std::memory_order_relaxed));
        c = Chain{};
    }

public:
    explicit TreiberMpsc(int n): n_(n), heads_(new Padded<std::atomic<Msg*>>[n]), senders_(n)
    {
        for (auto& s: senders_) {
            s.chains.resize(n);
        }
    }

    void send(int s, int d, Msg* m)
    {
        auto& c = senders_[s].chains[d];
        m->next = c.first;
        c.first = m;
        if (!c.last) {
            c.last = m;
        }
        if (++c.size >= SEND_BATCH) {
            push_chain(d, c);
        }
    }

    bool flush(int s)
    {
        auto& st = senders_[s];
        for (int d = 0; d < n_; d++) {
            push_chain(d, st.chains[d]);
        }
        return true;
    }

    template <typename Fn>
    size_t drain(int r, Fn&& fn)
    {
        auto& h = heads_[r].v;
        if (h.load(std::memory_order_relaxed) == nullptr) {
            return 0;
        }
        Msg* list = h.exchange(nullptr, std::memory_order_acquire);
        Msg* fifo = nullptr;
        while (list) {
            Msg* next = list->next;
            list->next = fifo;
            fifo = list;
            list = next;
        }
        size_t cnt = 0;
        while (fifo) {
            Msg* next = fifo->next;
            fn(fifo);
            fifo = next;
            cnt++;
        }
        return cnt;
    }
};

// ------------------------------------------------------------ results

struct Percentiles {
    double p50{}, p99{}, p999{};
};

Percentiles percentiles(std::vector<uint64_t>& v)
{
    Percentiles p;
    if (v.empty()) {
        return p;
    }
    // A stamp can come out below the send stamp by the TSC skew between
    // cores; those count as zero.
    for (auto& x: v) {
        if (int64_t(x) < 0) {
            x = 0;
        }
    }
    std::sort(v.begin(), v.end());
    auto at = [&](double q) {
        size_t i = std::min(v.size() - 1, size_t(q * double(v.size())));
        return double(v[i]) * g_ns_per_tick;
    };
    p.p50 = at(0.50);
    p.p99 = at(0.99);
    p.p999 = at(0.999);
    return p;
}

// Lives in a shared mapping: the child writes it, the parent reads it.
struct Shared {
    std::atomic<uint64_t> progress[MAX_THREADS];   // messages received per thread
    int status;              // 0 ok, 1 timed out (killed)
    double mps;              // messages per second
    Percentiles lat;         // flood: one-way; ping-pong: one-way
    Percentiles rtt;         // ping-pong: round trip
};

Shared* g_shared;

struct Pools {
    int n;
    std::vector<std::unique_ptr<Msg[]>> pools;   // [s * n + d], WINDOW each

    explicit Pools(int n_): n(n_), pools(size_t(n_) * n_) {}

    Msg* get(int s, int d, uint64_t i)
    {
        auto& p = pools[size_t(s) * n + d];
        if (!p) {
            p.reset(new Msg[WINDOW]);
        }
        return &p[i % WINDOW];
    }
};

struct StartGate {
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};

    void arrive_and_wait()
    {
        ready.fetch_add(1);
        while (!go.load(std::memory_order_acquire)) {
            cpu_relax();
        }
    }

    void open(int n)
    {
        while (ready.load() < n) {
            cpu_relax();
        }
        go.store(true, std::memory_order_release);
    }
};

// ----------------------------------------------------- flood: N to 1

// Messages a receiver got before the stop signal, and when it saw it.
struct StopSnapshot {
    std::atomic<bool> stop{false};
    uint64_t t_start{}, t_stop{};
};

// Thread 0 receives, threads 1..senders send until `millis` pass. Throughput
// counts the messages received before the stop.
template <typename T>
void flood_n_to_1(T& tr, int senders, int millis)
{
    int n = senders + 1;
    Pools pools(n);
    for (int s = 1; s < n; s++) {
        pools.get(s, 0, 0);
    }
    Credits credits(n);
    StartGate gate;
    StopSnapshot sn;
    std::vector<uint64_t> samples;
    std::vector<Padded<std::atomic<uint64_t>>> sent_total(n);
    std::atomic<int> finished{0};
    uint64_t at_stop = 0;

    std::vector<std::thread> threads;
    threads.emplace_back([&] {
        pin_to(g_cpus[0]);
        std::vector<uint64_t> got(n, 0), published(n, 0);
        samples.reserve(1 << 22);
        uint64_t total = 0;
        bool stopped = false;
        auto fn = [&](Msg* m) {
            got[m->from]++;
            if (m->tsc) {
                samples.push_back(rdtsc_after() - m->tsc);
            }
        };
        gate.arrive_and_wait();
        while (true) {
            size_t k = tr.drain(0, fn);
            if (k) {
                total += k;
                for (int s = 1; s < n; s++) {
                    if (got[s] != published[s]) {
                        credits.at(0, s).store(got[s], std::memory_order_release);
                        published[s] = got[s];
                    }
                }
                g_shared->progress[0].store(total, std::memory_order_relaxed);
            }
            else {
                cpu_relax();
            }
            if (!stopped && sn.stop.load(std::memory_order_relaxed)) {
                stopped = true;
                at_stop = total;
            }
            if (stopped && finished.load(std::memory_order_acquire) == senders) {
                uint64_t expect = 0;
                for (int s = 1; s < n; s++) {
                    expect += sent_total[s].v.load(std::memory_order_relaxed);
                }
                if (total == expect) {
                    break;
                }
            }
        }
    });

    for (int s = 1; s < n; s++) {
        threads.emplace_back([&, s] {
            pin_to(g_cpus[s]);
            uint64_t credit = 0, i = 0;
            gate.arrive_and_wait();
            for (; !sn.stop.load(std::memory_order_relaxed); i++) {
                while (i - credit >= WINDOW) {
                    tr.flush(s);
                    credit = credits.at(0, s).load(std::memory_order_acquire);
                    cpu_relax();
                }
                Msg* m = pools.get(s, 0, i);
                m->from = s;
                m->kind = DATA;
                m->tsc = (i & 63) == 0 ? rdtsc() : 0;
                tr.send(s, 0, m);
            }
            sent_total[s].v.store(i, std::memory_order_relaxed);
            finished.fetch_add(1, std::memory_order_release);
            while (!tr.flush(s)) {
                cpu_relax();
            }
        });
    }

    gate.open(n);
    sn.t_start = rdtsc();
    std::this_thread::sleep_for(std::chrono::milliseconds(millis));
    sn.t_stop = rdtsc();
    sn.stop.store(true);
    for (auto& t: threads) {
        t.join();
    }
    double secs = double(sn.t_stop - sn.t_start) * g_ns_per_tick * 1e-9;
    g_shared->mps = double(at_stop) / secs;
    g_shared->lat = percentiles(samples);
}

// -------------------------------------------------- flood: all to all

// Every thread sends round robin to the others until `millis` pass, and
// drains its own inbox every 32 sends and whenever it waits for credit.
template <typename T>
void flood_all_to_all(T& tr, int n, int millis)
{
    Pools pools(n);
    for (int s = 0; s < n; s++) {
        for (int d = 0; d < n; d++) {
            if (s != d) {
                pools.get(s, d, 0);
            }
        }
    }
    Credits credits(n);
    StartGate gate;
    StopSnapshot sn;
    std::vector<std::vector<uint64_t>> samples(n);
    std::unique_ptr<Padded<std::atomic<uint64_t>>[]> sent_to(new Padded<std::atomic<uint64_t>>[n * n]);
    std::vector<Padded<uint64_t>> at_stop(n);
    std::atomic<int> finished{0};

    std::vector<std::thread> threads;
    for (int s = 0; s < n; s++) {
        threads.emplace_back([&, s] {
            pin_to(g_cpus[s]);
            std::vector<uint64_t> got(n, 0), published(n, 0), sent(n, 0), credit(n, 0);
            auto& smp = samples[s];
            smp.reserve(1 << 20);
            uint64_t total = 0;
            bool stopped = false;
            auto fn = [&](Msg* m) {
                got[m->from]++;
                if (m->tsc) {
                    smp.push_back(rdtsc_after() - m->tsc);
                }
            };
            auto drain = [&] {
                size_t k = tr.drain(s, fn);
                if (k) {
                    total += k;
                    for (int r = 0; r < n; r++) {
                        if (got[r] != published[r]) {
                            credits.at(s, r).store(got[r], std::memory_order_release);
                            published[r] = got[r];
                        }
                    }
                    g_shared->progress[s].store(total, std::memory_order_relaxed);
                }
                if (!stopped && sn.stop.load(std::memory_order_relaxed)) {
                    stopped = true;
                    at_stop[s].v = total;
                }
                return k;
            };

            gate.arrive_and_wait();
            for (uint64_t i = 0; !sn.stop.load(std::memory_order_relaxed); i++) {
                int d = int((s + 1 + i % (n - 1)) % n);
                while (sent[d] - credit[d] >= WINDOW) {
                    tr.flush(s);
                    drain();
                    credit[d] = credits.at(d, s).load(std::memory_order_acquire);
                }
                Msg* m = pools.get(s, d, sent[d]);
                m->from = s;
                m->kind = DATA;
                m->tsc = (i & 63) == 0 ? rdtsc() : 0;
                tr.send(s, d, m);
                sent[d]++;
                if ((i & 31) == 31) {
                    tr.flush(s);
                    drain();
                }
            }
            for (int d = 0; d < n; d++) {
                sent_to[s * n + d].v.store(sent[d], std::memory_order_relaxed);
            }
            finished.fetch_add(1, std::memory_order_release);
            while (true) {
                bool clear = tr.flush(s);
                if (!drain()) {
                    cpu_relax();
                }
                if (clear && finished.load(std::memory_order_acquire) == n) {
                    uint64_t expect = 0;
                    for (int r = 0; r < n; r++) {
                        expect += sent_to[r * n + s].v.load(std::memory_order_relaxed);
                    }
                    if (total == expect) {
                        break;
                    }
                }
            }
        });
    }

    gate.open(n);
    sn.t_start = rdtsc();
    std::this_thread::sleep_for(std::chrono::milliseconds(millis));
    sn.t_stop = rdtsc();
    sn.stop.store(true);
    for (auto& t: threads) {
        t.join();
    }
    std::vector<uint64_t> all;
    uint64_t total = 0;
    for (int s = 0; s < n; s++) {
        total += at_stop[s].v;
        all.insert(all.end(), samples[s].begin(), samples[s].end());
    }
    double secs = double(sn.t_stop - sn.t_start) * g_ns_per_tick * 1e-9;
    g_shared->mps = double(total) / secs;
    g_shared->lat = percentiles(all);
}

// ------------------------------------------------------------ ping-pong

// clients: thread ids that ping; server: -1 means every thread pings round
// robin and serves (all to all), otherwise thread 0 serves only.
template <typename T>
void ping_pong(T& tr, int n, bool all_to_all, uint64_t rounds)
{
    Pools pools(n);
    StartGate gate;
    std::vector<std::vector<uint64_t>> rtts(n), oneway(n);
    std::atomic<int> done{0};
    int clients = all_to_all ? n : n - 1;

    std::vector<std::thread> threads;
    for (int s = 0; s < n; s++) {
        threads.emplace_back([&, s] {
            pin_to(g_cpus[s]);
            bool client = all_to_all || s != 0;
            bool serves = all_to_all || s == 0;
            std::vector<uint64_t> pong_cnt(n, 0);
            uint64_t ping_cnt = 0, completed = 0, received = 0;
            bool waiting = false, marked = !client;
            int peer = s;
            auto& my_rtt = rtts[s];
            auto& my_ow = oneway[s];
            if (client) {
                my_rtt.reserve(rounds);
            }
            if (serves) {
                my_ow.reserve(all_to_all ? rounds * 2 : rounds * (n - 1));
            }

            auto fn = [&](Msg* m) {
                uint64_t now = rdtsc_after();
                received++;
                if (m->kind == PING) {
                    my_ow.push_back(now - m->tsc);
                    // Pings take the even slots of a pool, pongs the odd ones.
                    Msg* r = pools.get(s, m->from, 2 * pong_cnt[m->from]++ + 1);
                    r->from = s;
                    r->kind = PONG;
                    r->tsc = m->tsc;
                    tr.send(s, m->from, r);
                }
                else {
                    my_rtt.push_back(now - m->tsc);
                    waiting = false;
                    completed++;
                }
            };

            gate.arrive_and_wait();
            while (true) {
                if (client && !waiting && completed < rounds) {
                    peer = all_to_all ? (peer + 1) % n : 0;
                    if (peer == s) {
                        peer = (peer + 1) % n;
                    }
                    Msg* m = pools.get(s, peer, 2 * ping_cnt++);
                    m->from = s;
                    m->kind = PING;
                    m->tsc = rdtsc();
                    tr.send(s, peer, m);
                    tr.flush(s);
                    waiting = true;
                }
                if (tr.drain(s, fn)) {
                    tr.flush(s);
                    g_shared->progress[s].store(received, std::memory_order_relaxed);
                }
                else {
                    cpu_relax();
                }
                if (!marked && completed == rounds) {
                    marked = true;
                    done.fetch_add(1);
                }
                if (done.load(std::memory_order_relaxed) == clients) {
                    while (!tr.flush(s)) {
                        cpu_relax();
                    }
                    break;
                }
            }
        });
    }

    auto t0 = std::chrono::steady_clock::now();
    gate.open(n);
    for (auto& t: threads) {
        t.join();
    }
    auto t1 = std::chrono::steady_clock::now();
    std::vector<uint64_t> r_all, o_all;
    for (int s = 0; s < n; s++) {
        r_all.insert(r_all.end(), rtts[s].begin(), rtts[s].end());
        o_all.insert(o_all.end(), oneway[s].begin(), oneway[s].end());
    }
    double secs = std::chrono::duration<double>(t1 - t0).count();
    g_shared->mps = double(r_all.size()) / secs;   // round trips per second
    g_shared->rtt = percentiles(r_all);
    g_shared->lat = percentiles(o_all);
}

// ------------------------------------------------------------- deadlock

// Two threads each send bursts of `burst` messages to the other, then drain
// their own inbox, `rounds` times. With a spinning send and a burst larger
// than the capacity both spin in send and nobody drains.
template <typename T>
void flood_each_other(T& tr, size_t burst, int rounds)
{
    int n = 2;
    Pools pools(n);
    StartGate gate;
    uint64_t total_each = burst * rounds;
    std::vector<std::thread> threads;
    for (int s = 0; s < n; s++) {
        threads.emplace_back([&, s] {
            pin_to(g_cpus[s + 1]);
            int d = 1 - s;
            uint64_t sent = 0, got = 0;
            auto fn = [&](Msg*) { got++; };
            gate.arrive_and_wait();
            for (int r = 0; r < rounds; r++) {
                for (size_t i = 0; i < burst; i++) {
                    Msg* m = pools.get(s, d, sent++);
                    m->from = s;
                    m->kind = DATA;
                    m->tsc = 0;
                    tr.send(s, d, m);
                }
                tr.flush(s);
                tr.drain(s, fn);
                g_shared->progress[s].store(got, std::memory_order_relaxed);
            }
            bool clear = false;
            while (!clear || got < total_each) {
                clear = tr.flush(s);
                tr.drain(s, fn);
                g_shared->progress[s].store(got, std::memory_order_relaxed);
            }
        });
    }
    auto t0 = std::chrono::steady_clock::now();
    gate.open(n);
    for (auto& t: threads) {
        t.join();
    }
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    g_shared->mps = double(2 * total_each) / secs;
}

// ---------------------------------------------------------- shared pool

// A bounded MPMC ring (per-cell sequence numbers) where a producer claims up
// to `b` free cells with one CAS on the tail and a consumer claims up to `b`
// filled cells with one CAS on the head: the cost of contention is paid per
// batch.
class BatchMpmc {
    struct alignas(64) Cell {
        std::atomic<uint64_t> seq;
        Msg* v;
    };
    std::unique_ptr<Cell[]> cells_;
    alignas(64) std::atomic<uint64_t> tail_{0};
    alignas(64) std::atomic<uint64_t> head_{0};

public:
    BatchMpmc(): cells_(new Cell[CAP])
    {
        for (size_t i = 0; i < CAP; i++) {
            cells_[i].seq.store(i, std::memory_order_relaxed);
        }
    }

    bool try_push(Msg* v)
    {
        uint64_t pos = tail_.load(std::memory_order_relaxed);
        Cell* c;
        while (true) {
            c = &cells_[pos & (CAP - 1)];
            uint64_t seq = c->seq.load(std::memory_order_acquire);
            int64_t dif = int64_t(seq) - int64_t(pos);
            if (dif == 0) {
                if (tail_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                    break;
                }
            }
            else if (dif < 0) {
                return false;
            }
            else {
                pos = tail_.load(std::memory_order_relaxed);
            }
        }
        c->v = v;
        c->seq.store(pos + 1, std::memory_order_release);
        return true;
    }

    // Pushes up to `b` copies of `v`; returns how many.
    size_t push_batch(size_t b, Msg* v)
    {
        uint64_t pos = tail_.load(std::memory_order_relaxed);
        uint64_t k;
        while (true) {
            k = 0;
            while (k < b && cells_[(pos + k) & (CAP - 1)].seq.load(std::memory_order_acquire) == pos + k) {
                k++;
            }
            if (k == 0) {
                uint64_t now = tail_.load(std::memory_order_relaxed);
                if (now == pos) {
                    return 0;   // full
                }
                pos = now;
                continue;
            }
            if (tail_.compare_exchange_weak(pos, pos + k, std::memory_order_relaxed)) {
                break;
            }
        }
        for (uint64_t i = 0; i < k; i++) {
            Cell& c = cells_[(pos + i) & (CAP - 1)];
            c.v = v;
            c.seq.store(pos + i + 1, std::memory_order_release);
        }
        return k;
    }

    template <typename Fn>
    size_t pop_batch(size_t b, Fn&& fn)
    {
        uint64_t pos = head_.load(std::memory_order_relaxed);
        uint64_t k;
        while (true) {
            uint64_t t = tail_.load(std::memory_order_acquire);
            if (t <= pos) {
                return 0;
            }
            k = std::min<uint64_t>(b, t - pos);
            if (head_.compare_exchange_weak(pos, pos + k, std::memory_order_relaxed)) {
                break;
            }
        }
        for (uint64_t i = 0; i < k; i++) {
            Cell& c = cells_[(pos + i) & (CAP - 1)];
            while (c.seq.load(std::memory_order_acquire) != pos + i + 1) {
                cpu_relax();
            }
            Msg* v = c.v;
            c.seq.store(pos + i + CAP, std::memory_order_release);
            fn(v);
        }
        return k;
    }
};

inline void spin_ns(uint64_t ticks)
{
    uint64_t end = rdtsc() + ticks;
    while (rdtsc() < end) {
        cpu_relax();
    }
}

// P producers push tasks into one shared queue for `millis`, K consumers pop
// up to `b` per iteration and spend `work_ns` on each task. On the batch-claim
// ring the producers push `b` at a time too; on MPMCQueue one at a time.
template <bool Batched>
void shared_pool(int producers, int consumers, size_t b, double work_ns, int millis)
{
    using AQ = memoria::reactor::MPMCQueue<Msg*, CAP>;
    auto aq = std::make_unique<AQ>();
    auto bq = std::make_unique<BatchMpmc>();
    std::atomic<bool> stop{false};
    StartGate gate;
    int n = producers + consumers;
    std::vector<Padded<uint64_t>> popped(n);
    uint64_t work_ticks = uint64_t(work_ns / g_ns_per_tick);
    Msg dummy{};

    std::vector<std::thread> threads;
    for (int t = 0; t < n; t++) {
        threads.emplace_back([&, t] {
            pin_to(g_cpus[t]);
            gate.arrive_and_wait();
            if (t < producers) {
                while (!stop.load(std::memory_order_relaxed)) {
                    if constexpr (Batched) {
                        if (!bq->push_batch(b, &dummy)) {
                            cpu_relax();
                        }
                        continue;
                    }
                    for (int i = 0; i < 64; i++) {
                        {
                            while (!aq->try_send(&dummy)) {
                                if (stop.load(std::memory_order_relaxed)) {
                                    return;
                                }
                                cpu_relax();
                            }
                        }
                    }
                }
            }
            else {
                uint64_t cnt = 0;
                auto fn = [&](Msg*) {
                    cnt++;
                    if (work_ticks) {
                        spin_ns(work_ticks);
                    }
                };
                while (!stop.load(std::memory_order_relaxed)) {
                    size_t k;
                    if constexpr (Batched) {
                        k = bq->pop_batch(b, fn);
                    }
                    else {
                        k = aq->get(b, fn);
                    }
                    if (!k) {
                        cpu_relax();
                    }
                }
                popped[t].v = cnt;
            }
        });
    }
    gate.open(n);
    auto t0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(millis));
    stop.store(true);
    auto t1 = std::chrono::steady_clock::now();
    for (auto& t: threads) {
        t.join();
    }
    uint64_t total = 0;
    for (auto& p: popped) {
        total += p.v;
    }
    g_shared->mps = double(total) / std::chrono::duration<double>(t1 - t0).count();
}

// --------------------------------------------------------------- driver

struct Load {
    double avg1;      // /proc/loadavg, one minute
    double others;    // runnable tasks other than this one, averaged over 1 s
};

Load read_load()
{
    Load l{};
    double sum = 0;
    int samples = 10;
    for (int i = 0; i < samples; i++) {
        FILE* f = std::fopen("/proc/loadavg", "r");
        double a1 = 0, a5, a15;
        int running = 0, total;
        if (f) {
            if (std::fscanf(f, "%lf %lf %lf %d/%d", &a1, &a5, &a15, &running, &total) != 5) {
                running = 1;
            }
            std::fclose(f);
        }
        l.avg1 = a1;
        sum += running - 1;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    l.others = sum / samples;
    return l;
}

double g_max_wait = 600;
double g_quiet = 1.5;

// The one-minute load average counts this benchmark's own threads, so the
// gate is the number of other runnable tasks, sampled while this benchmark
// is idle. After a wait runs out the machine counts as busy and the next
// waits are 30 s, until a quiet sample; the table marks the busy rows, which
// are worth running again with --only.
bool g_busy = false;

Load wait_for_quiet()
{
    auto t0 = std::chrono::steady_clock::now();
    double limit = g_busy ? std::min(30.0, g_max_wait) : g_max_wait;
    while (true) {
        Load l = read_load();
        double waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (l.others <= g_quiet) {
            g_busy = false;
            return l;
        }
        if (waited >= limit) {
            g_busy = true;
            return l;
        }
        std::this_thread::sleep_for(std::chrono::seconds(5));
    }
}

struct RunResult {
    int status;
    double mps;
    Percentiles lat, rtt;
    Load load;
    uint64_t progress[2];
};

template <typename Fn>
RunResult run_forked(double timeout_s, Fn&& fn, bool gate_load = true)
{
    RunResult res{};
    res.load = gate_load ? wait_for_quiet() : Load{};
    std::memset(static_cast<void*>(g_shared), 0, sizeof(Shared));
    std::fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        fn();
        std::_Exit(0);
    }
    auto t0 = std::chrono::steady_clock::now();
    int wstatus = 0;
    while (true) {
        pid_t w = waitpid(pid, &wstatus, WNOHANG);
        if (w == pid) {
            res.status = (WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0) ? 0 : 2;
            break;
        }
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > timeout_s) {
            res.progress[0] = g_shared->progress[0].load();
            res.progress[1] = g_shared->progress[1].load();
            kill(pid, SIGKILL);
            waitpid(pid, &wstatus, 0);
            res.status = 1;
            return res;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    res.mps = g_shared->mps;
    res.lat = g_shared->lat;
    res.rtt = g_shared->rtt;
    res.progress[0] = g_shared->progress[0].load();
    res.progress[1] = g_shared->progress[1].load();
    return res;
}

const char* status_name(int s) { return s == 0 ? "ok" : s == 1 ? "HANG" : "FAIL"; }

struct Options {
    int reps = 5;
    std::string only;
    int millis = 300;
    uint64_t rounds = 1'000'000;
    bool a_only = false;
    bool deadlock = true;
    bool pool = true;
    bool cases = true;
};

Options g_opt;

bool selected(const std::string& name)
{
    return g_opt.only.empty() || name.find(g_opt.only) != std::string::npos;
}

double median(std::vector<double> v)
{
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[v.size() / 2];
}

double minimum(const std::vector<double>& v)
{
    return v.empty() ? 0 : *std::min_element(v.begin(), v.end());
}

auto make_a      = [](int n) { return std::make_unique<Inbox<false>>(n); };
auto make_a_ovf  = [](int n) { return std::make_unique<Inbox<true>>(n); };
auto make_b      = [](int n) { return std::make_unique<Matrix>(n, true, SEND_BATCH); };
auto make_b_scan = [](int n) { return std::make_unique<Matrix>(n, false, SEND_BATCH); };
auto make_b1     = [](int n) { return std::make_unique<Matrix>(n, true, 1); };
auto make_c      = [](int n) { return std::make_unique<TreiberMpsc>(n); };

struct Variant {
    std::string name;
    std::function<void()> fn;
};

struct Stats {
    std::vector<double> mps, l50, l99, l999, r50, r99, r999, loads;
    int hangs = 0;
};

// Runs the variants of one case `reps` times, alternating them run by run
// (v1, v2, ..., v1, v2, ...) so that all see the same load, and prints one
// row per variant: median / minimum. kind: 0 flood, 1 ping-pong, 2 pool
// (`prefix` holds the leading cells of a row).
void measure(const std::string& prefix, int kind, std::vector<Variant> variants)
{
    std::erase_if(variants, [&](const Variant& v) { return !selected(prefix + " " + v.name); });
    if (variants.empty()) {
        return;
    }
    std::vector<Stats> st(variants.size());
    for (int r = 0; r < g_opt.reps; r++) {
        for (size_t i = 0; i < variants.size(); i++) {
            auto& sv = st[i];
            if (sv.hangs >= 2) {
                continue;
            }
            std::string name = prefix + " " + variants[i].name;
            RunResult res = run_forked(kind == 2 ? 10 : 30, variants[i].fn);
            sv.loads.push_back(res.load.others);
            if (res.status != 0) {
                sv.hangs++;
                std::printf("#   %s rep %d: %s (received %llu / %llu)\n", name.c_str(), r,
                            status_name(res.status),
                            (unsigned long long)res.progress[0], (unsigned long long)res.progress[1]);
                continue;
            }
            sv.mps.push_back(res.mps / 1e6);
            sv.l50.push_back(res.lat.p50);
            sv.l99.push_back(res.lat.p99);
            sv.l999.push_back(res.lat.p999);
            sv.r50.push_back(res.rtt.p50);
            sv.r99.push_back(res.rtt.p99);
            sv.r999.push_back(res.rtt.p999);
            std::printf("#   %s rep %d: %.2f M/s, lat %.0f/%.0f/%.0f ns, rtt %.0f/%.0f/%.0f ns, "
                        "load others %.1f avg1 %.1f\n",
                        name.c_str(), r, res.mps / 1e6, res.lat.p50, res.lat.p99, res.lat.p999,
                        res.rtt.p50, res.rtt.p99, res.rtt.p999, res.load.others, res.load.avg1);
            std::fflush(stdout);
        }
    }
    for (size_t i = 0; i < variants.size(); i++) {
        auto& sv = st[i];
        std::string note = sv.hangs ? " (" + std::to_string(sv.hangs) + " hung)" : "";
        if (median(sv.loads) > g_quiet) {
            note += " BUSY";
        }
        const char* impl = variants[i].name.c_str();
        if (kind == 0) {
            std::printf("| %s | %s | %.1f / %.1f | %.0f / %.0f | %.0f / %.0f | %.0f / %.0f | %.1f |%s\n",
                        prefix.c_str(), impl, median(sv.mps), minimum(sv.mps),
                        median(sv.l50), minimum(sv.l50), median(sv.l99), minimum(sv.l99),
                        median(sv.l999), minimum(sv.l999), median(sv.loads), note.c_str());
        }
        else if (kind == 1) {
            std::printf("| %s | %s | %.2f / %.2f | %.0f / %.0f | %.0f / %.0f | %.0f / %.0f | %.0f / %.0f | %.0f / %.0f | %.0f / %.0f | %.1f |%s\n",
                        prefix.c_str(), impl, median(sv.mps), minimum(sv.mps),
                        median(sv.r50), minimum(sv.r50), median(sv.r99), minimum(sv.r99),
                        median(sv.r999), minimum(sv.r999), median(sv.l50), minimum(sv.l50),
                        median(sv.l99), minimum(sv.l99), median(sv.l999), minimum(sv.l999),
                        median(sv.loads), note.c_str());
        }
        else {
            std::printf("| %s | %s | %.1f / %.1f | %.1f |%s\n", prefix.c_str(), impl,
                        median(sv.mps), minimum(sv.mps), median(sv.loads), note.c_str());
        }
    }
    std::fflush(stdout);
}

template <typename Body>
std::vector<Variant> impl_variants(Body&& body)
{
    std::vector<Variant> v;
    auto add = [&](const char* name, auto make) {
        v.push_back({name, [=] {
            auto tr = make(MAX_THREADS);
            body(*tr);
        }});
    };
    add("a", make_a);
    add("a+ovf", make_a_ovf);
    if (!g_opt.a_only) {
        add("b", make_b);
        add("b-scan", make_b_scan);
        add("b1", make_b1);
        add("c", make_c);
    }
    return v;
}

void flood_cases()
{
    int millis = g_opt.millis;
    for (int senders: {1, 4, 12, 23}) {
        measure(std::to_string(senders) + " to 1", 0,
                impl_variants([=](auto& tr) { flood_n_to_1(tr, senders, millis); }));
    }
    for (int n: {24, 12}) {
        measure("all to all " + std::to_string(n), 0,
                impl_variants([=](auto& tr) { flood_all_to_all(tr, n, millis); }));
    }
}

void ping_cases()
{
    uint64_t rounds = g_opt.rounds;
    for (int senders: {1, 4, 12, 23}) {
        measure(std::to_string(senders) + " to 1", 1,
                impl_variants([=](auto& tr) { ping_pong(tr, senders + 1, false, rounds / senders + 1000); }));
    }
    for (int n: {24, 12}) {
        measure("all to all " + std::to_string(n), 1,
                impl_variants([=](auto& tr) { ping_pong(tr, n, true, rounds / n + 1000); }));
    }
}

// Cost of one receive on an empty queue, on one thread: what an idle reactor
// pays per iteration. The matrix is 24 wide, so b-scan polls 23 rings.
template <typename Make>
double idle_poll_ns(Make&& make)
{
    auto tr = make(MAX_THREADS);
    pin_to(g_cpus[0]);
    size_t got = 0;
    auto fn = [&](Msg*) { got++; };
    constexpr int iters = 10'000'000;
    double best = 1e300;
    for (int r = 0; r < 5; r++) {
        uint64_t t0 = rdtsc();
        for (int i = 0; i < iters; i++) {
            got += tr->drain(0, fn);
        }
        uint64_t t1 = rdtsc();
        best = std::min(best, double(t1 - t0) * g_ns_per_tick / iters);
    }
    if (got) {
        std::printf("unexpected messages\n");
    }
    return best;
}

void idle_poll()
{
    std::printf("\n## Receive on empty queues, one thread, 24-wide (best of 5)\n\n");
    std::printf("| impl | ns per empty receive |\n|---|---|\n");
    auto row = [&](const char* impl, auto make) {
        RunResult res = run_forked(30, [&] { g_shared->mps = idle_poll_ns(make); });
        std::printf("| %s | %.2f |\n", impl, res.mps);
        std::fflush(stdout);
    };
    row("a", make_a);
    if (!g_opt.a_only) {
        row("b", make_b);
        row("b-scan", make_b_scan);
        row("c", make_c);
    }
}

void deadlock_demo()
{
    std::printf("\n## Two threads flood each other (CPUs %d and %d), capacity %zu\n\n",
                g_cpus[1], g_cpus[2], CAP);
    std::printf("| impl | burst | result | messages received by each thread |\n|---|---|---|---|\n");
    for (size_t burst: {size_t(512), size_t(1025), size_t(2048)}) {
        auto row = [&](const char* impl, auto make) {
            RunResult res = run_forked(5, [&] {
                auto tr = make(2);
                flood_each_other(*tr, burst, 2000);
            });
            std::printf("| %s | %zu | %s | %llu, %llu of %llu |\n", impl, burst, status_name(res.status),
                        (unsigned long long)res.progress[0], (unsigned long long)res.progress[1],
                        (unsigned long long)(burst * 2000));
            std::fflush(stdout);
        };
        row("a", make_a);
        row("a+ovf", make_a_ovf);
        if (!g_opt.a_only) {
            row("b", make_b);
        }
    }
}

void pool_cases()
{
    std::printf("\n## Shared pool: P producers, K consumers, one queue of %zu (median / min of reps)\n\n", CAP);
    std::printf("| P, K, task work | queue, batch | Mtasks/s | load |\n|---|---|---|---|\n");
    for (auto [p, k]: {std::pair{4, 4}, std::pair{4, 8}, std::pair{1, 8}}) {
        for (double work: {0.0, 200.0}) {
            std::vector<Variant> v;
            for (int batched = 0; batched < 2; batched++) {
                if (batched && g_opt.a_only) {
                    continue;
                }
                for (size_t b: {size_t(1), size_t(8), size_t(64)}) {
                    std::string name = std::string(batched ? "batch-claim ring" : "MPMCQueue (a)") +
                                       ", " + std::to_string(b);
                    v.push_back({name, [=] {
                        if (batched) {
                            shared_pool<true>(p, k, b, work, 400);
                        }
                        else {
                            shared_pool<false>(p, k, b, work, 400);
                        }
                    }});
                }
            }
            char prefix[64];
            std::snprintf(prefix, sizeof(prefix), "pool %d, %d, %.0f ns", p, k, work);
            measure(prefix, 2, std::move(v));
        }
    }
}

// Physical cores first (by `CORE` in lscpu -e), CPU 0 first, then the
// remaining SMT siblings with CPU 0's sibling last.
void build_cpu_order()
{
    int ncpu = int(std::thread::hardware_concurrency());
    std::vector<int> core_of(ncpu, -1);
    for (int c = 0; c < ncpu; c++) {
        std::string path = "/sys/devices/system/cpu/cpu" + std::to_string(c) + "/topology/core_id";
        FILE* f = std::fopen(path.c_str(), "r");
        if (f) {
            if (std::fscanf(f, "%d", &core_of[c]) != 1) {
                core_of[c] = c;
            }
            std::fclose(f);
        }
    }
    std::vector<bool> used_core(1024, false);
    std::vector<int> firsts, siblings;
    for (int c = 0; c < ncpu; c++) {
        int core = core_of[c] < 0 ? c : core_of[c];
        if (!used_core[core]) {
            used_core[core] = true;
            firsts.push_back(c);
        }
        else {
            siblings.push_back(c);
        }
    }
    // The receiver's sibling goes last.
    int recv_core = core_of[firsts[0]];
    std::stable_partition(siblings.begin(), siblings.end(),
                          [&](int c) { return core_of[c] != recv_core; });
    g_cpus = firsts;
    g_cpus.insert(g_cpus.end(), siblings.begin(), siblings.end());
}

}

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; i++) {
        std::string_view a = argv[i];
        if (a == "--reps" && i + 1 < argc) {
            g_opt.reps = std::atoi(argv[++i]);
        }
        else if (a == "--only" && i + 1 < argc) {
            g_opt.only = argv[++i];
        }
        else if (a == "--max-wait" && i + 1 < argc) {
            g_max_wait = std::atof(argv[++i]);
        }
        else if (a == "--millis" && i + 1 < argc) {
            g_opt.millis = std::atoi(argv[++i]);
        }
        else if (a == "--rounds" && i + 1 < argc) {
            g_opt.rounds = std::strtoull(argv[++i], nullptr, 10);
        }
        else if (a == "--a-only") {
            g_opt.a_only = true;
        }
        else if (a == "--no-deadlock") {
            g_opt.deadlock = false;
        }
        else if (a == "--no-pool") {
            g_opt.pool = false;
        }
        else if (a == "--no-cases") {
            g_opt.cases = false;
        }
        else {
            std::fprintf(stderr, "usage: queues_bench [--reps N] [--only SUBSTR] [--max-wait SEC] "
                                 "[--millis N] [--rounds N] [--a-only] [--no-deadlock] [--no-pool] "
                                 "[--no-cases]\n");
            return 1;
        }
    }

    void* mem = mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        std::perror("mmap");
        return 1;
    }
    g_shared = static_cast<Shared*>(mem);

    build_cpu_order();
    if (g_cpus.size() < size_t(MAX_THREADS)) {
        std::fprintf(stderr, "needs %d CPUs, has %zu\n", MAX_THREADS, g_cpus.size());
        return 1;
    }
    calibrate_tsc();

    std::printf("# inbox: %s; %.3f ns per TSC tick; reps %d; flood %d ms; ping-pong %llu round trips\n",
                INBOX_NAME, g_ns_per_tick, g_opt.reps, g_opt.millis,
                (unsigned long long)g_opt.rounds);
    std::printf("# CPU order (thread i on CPU):");
    for (int c: g_cpus) {
        std::printf(" %d", c);
    }
    std::printf("\n");

    if (g_opt.cases) {
        std::printf("\n## Flood: throughput, one-way latency of 1 in 64 messages (median / min of reps)\n\n");
        std::printf("| case | impl | Mmsg/s | p50 ns | p99 ns | p99.9 ns | load |\n|---|---|---|---|---|---|---|\n");
        flood_cases();

        std::printf("\n## Ping-pong: one message in flight per client (median / min of reps)\n\n");
        std::printf("| case | impl | M round trips/s | RTT p50 ns | RTT p99 ns | RTT p99.9 ns | one-way p50 ns | one-way p99 ns | one-way p99.9 ns | load |\n"
                    "|---|---|---|---|---|---|---|---|---|---|\n");
        ping_cases();
    }

    if (g_opt.deadlock) {
        idle_poll();
        deadlock_demo();
    }
    if (g_opt.pool) {
        pool_cases();
    }
    return 0;
}
