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

#pragma once

// How messages reach a CPU (docs/reactor-queues.md, kinds 1 and 2):
//
// - Between reactors, an SPSC matrix: one ring for each ordered pair of
//   reactor CPUs, the diagonal included (a reactor's messages to itself).
//   The sender writes slots and publishes them in batches, every BATCH items
//   and at the end of each event-loop iteration, with one release store of
//   the ring's tail. The receiver finds work by reading the tails of all its
//   rings once per iteration. A ring item is a Message*, or, with the low bit
//   set, a batch of remote frees for the receiver's heap
//   (memory::free_remote_batch()).
//
// - From any other thread (a thread-pool worker, a thread a tool or a test
//   started, a reactor thread outside its event loop), one intrusive MPSC
//   queue per CPU (ThreadInbox), drained by the owner each iteration. It
//   holds at most LIMIT messages; a sender that finds it at the limit sleeps
//   on a futex until the owner drains it.
//
// A reactor never waits for room in a ring: a message that does not fit goes
// to an overflow list on the sending reactor, one per destination, and the
// lists are retried once per event-loop iteration. Once a destination has a
// list, new messages to it go behind the list, so each destination gets one
// reactor's messages in the order sent.
//
// Each CPU has a wake word (WakeWord) for idle sleep. A sender looks at it
// after it publishes and wakes the receiver if the receiver said it is going
// to sleep. An idle event loop sleeps in epoll (docs/reactor-queues.md, "Idle
// sleep"); a wake-up writes the CPU's eventfd there.

#include <memoria/core/config.hpp>
#include <memoria/core/memory/heaps.hpp>
#include <memoria/reactor/message/message.hpp>

#include <sys/eventfd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace memoria::reactor {

// A slot of a ring: a Message*, or a batch of remote frees tagged with
// FREE_BATCH_TAG. Both are at least 8-byte aligned.
using RingItem = uintptr_t;
inline constexpr RingItem FREE_BATCH_TAG = 1;

// One ring of the matrix. The tail and the head are on lines of their own:
// the tail is written only when the sender publishes, so the receiver's scan
// of an idle ring reads a line that stays shared. The sender's and the
// receiver's private positions are kept by Outgoing and Incoming.
struct SpscRing {
    static constexpr uint64_t CAPACITY = 1024;
    static constexpr uint64_t MASK = CAPACITY - 1;

    alignas(64) std::atomic<uint64_t> tail{0};   // published by the sender
    alignas(64) std::atomic<uint64_t> head{0};   // taken by the receiver
    // Not initialized: the pages of a ring are touched when it is used.
    alignas(64) RingItem slots[CAPACITY];
};


// Process-wide memory barrier for idle sleep (Linux membarrier): the
// receiver that goes to sleep pays a system call, and a sender's check of the
// wake word needs only a compiler barrier. Where membarrier is missing,
// senders use a full fence instead.
void register_process_barrier() noexcept;
void process_barrier() noexcept;
bool senders_fence() noexcept;


// A CPU's wake word. The receiver sets it before it sleeps; a sender that
// made work visible to the receiver looks at it and wakes the receiver.
//
// The receiver: prepare_sleep(), then look at all its queues once more; if
// they are empty, sleep (wait()) until the word is cleared, otherwise
// cancel_sleep(). The sender: publish, then wake_if_sleeping(). The process
// barrier in prepare_sleep() makes one of the two see the other: either the
// receiver's last look finds the published item, or the sender finds the
// word set.
class WakeWord {
    alignas(64) std::atomic<uint32_t> sleeping_{0};
    std::atomic<uint64_t> wakeups_{0};
    // The eventfd in the CPU's epoll set that ends the event loop's sleep
    // (-1 before the reactor sets it).
    std::atomic<int> fd_{-1};

public:
    // The reactor, before its event loop starts.
    void set_fd(int fd) noexcept {
        fd_.store(fd, std::memory_order_release);
    }

    void prepare_sleep() noexcept
    {
        sleeping_.store(1, std::memory_order_relaxed);
        process_barrier();
    }

    void cancel_sleep() noexcept {
        sleeping_.store(0, std::memory_order_relaxed);
    }

    // Sleeps on a futex until a sender clears the word.
    void wait() noexcept
    {
        while (sleeping_.load(std::memory_order_acquire)) {
            sleeping_.wait(1, std::memory_order_acquire);
        }
    }

    bool sleeping() const noexcept {
        return sleeping_.load(std::memory_order_relaxed) != 0;
    }

    void wake_if_sleeping() noexcept
    {
        if (MMA_UNLIKELY(senders_fence())) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
        else {
            std::atomic_signal_fence(std::memory_order_seq_cst);
        }
        if (MMA_UNLIKELY(sleeping_.load(std::memory_order_relaxed) != 0)) {
            wake();
        }
    }

    // The wake-ups senders made.
    uint64_t wakeups() const noexcept {
        return wakeups_.load(std::memory_order_relaxed);
    }

    // Ends the sleep the word announces, if one is announced: the event
    // loop's in epoll (the eventfd) or sleep_until_woken()'s (the futex).
    // Any thread; the waker of a parked fiber scheduler calls it directly.
    [[gnu::noinline]] void wake() noexcept
    {
        if (sleeping_.exchange(0, std::memory_order_release) != 0) {
            wakeups_.fetch_add(1, std::memory_order_relaxed);
            if (int fd = fd_.load(std::memory_order_acquire); fd >= 0) {
                (void)::eventfd_write(fd, 1);
            }
            sleeping_.notify_all();
        }
    }
};


// Counters of one CPU's queue of messages from threads that are not
// reactors, for tests and tools.
struct InboxStats {
    size_t size{};              // messages in the queue now
    uint64_t received{};        // messages the owner took out so far
    uint64_t blocked_sends{};   // sends that found the queue at its limit
    uint64_t wakeups{};         // the owner's wake-ups of those senders
    uint32_t waiters{};         // senders sleeping on it now
    uint64_t sleep_wakeups{};   // wake-ups of the CPU from idle sleep (WakeWord)
};


// Kind 2: one CPU's queue of messages from threads that are not reactors. An
// intrusive stack (Treiber's) linked through Message::next_out_: a send is one
// compare-and-swap of the head, and the owner takes the whole stack with one
// exchange and reverses it, so each sender's messages run in the order sent.
//
// The stack itself has no capacity. A counter bounds it to LIMIT messages, so
// that a thread that sends faster than the owner drains (or to an owner that
// does not run its event loop for a while) waits instead of growing it
// without end: such a sender spins a little, then sleeps on a futex until the
// owner takes messages out. Once the owner's event loop has ended (close()),
// nothing waits any more.
class ThreadInbox {
    alignas(64) std::atomic<Message*> head_{nullptr};

    alignas(64) std::atomic<uint32_t> size_{0};
    std::atomic<uint32_t> waiters_{0};
    std::atomic<uint32_t> drained_{0};
    std::atomic<bool> closed_{false};
    std::atomic<uint64_t> blocked_sends_{0};
    std::atomic<uint64_t> wakeups_{0};

    // The owner's.
    alignas(64) uint64_t received_{0};

public:
    static constexpr uint32_t LIMIT = 4096;

    // About 10 microseconds of tries before a blocked sender sleeps.
    static constexpr int SPINS = 1000;

    // Any thread. Waits while the queue holds LIMIT messages.
    void send(Message* msg) noexcept
    {
        if (MMA_UNLIKELY(size_.fetch_add(1, std::memory_order_seq_cst) >= LIMIT)) {
            wait_for_room();
        }
        Message* head = head_.load(std::memory_order_relaxed);
        do {
            msg->next_out_ = head;
        }
        while (!head_.compare_exchange_weak(head, msg, std::memory_order_release, std::memory_order_relaxed));
    }

    // The owner: true if no message is queued. One load.
    bool empty() const noexcept {
        return head_.load(std::memory_order_relaxed) == nullptr;
    }

    // The owner: takes every queued message, oldest first.
    template <typename Fn>
    size_t receive(Fn&& fn)
    {
        if (MMA_LIKELY(head_.load(std::memory_order_relaxed) == nullptr)) {
            return 0;
        }
        Message* list = head_.exchange(nullptr, std::memory_order_acquire);
        Message* fifo = nullptr;
        uint32_t n = 0;
        while (list) {
            Message* next = list->next_out_;
            list->next_out_ = fifo;
            fifo = list;
            list = next;
            n++;
        }
        received_ += n;

        // Pairs with wait_for_room(): the sender raises `waiters_`, then
        // reads `size_`; the owner lowers `size_`, then reads `waiters_`.
        size_.fetch_sub(n, std::memory_order_seq_cst);
        if (MMA_UNLIKELY(waiters_.load(std::memory_order_seq_cst) > 0)) {
            wake_waiters();
            wakeups_.fetch_add(1, std::memory_order_relaxed);
        }

        while (fifo) {
            // `fn` may send the message on (a reply), which links it again.
            Message* next = fifo->next_out_;
            fn(fifo);
            fifo = next;
        }
        return n;
    }

    // The owner, when its event loop ends: senders no longer wait.
    void close() noexcept
    {
        closed_.store(true, std::memory_order_seq_cst);
        wake_waiters();
    }

    // What is left when the queue goes away (the Smp's teardown, after
    // every thread that sends): messages sent after close() would never run;
    // each is undelivered(), oldest first (M-R20, M-R14's open item).
    ~ThreadInbox() noexcept
    {
        (void)receive([](Message* m) { m->undelivered(); });
    }

    ThreadInbox() = default;
    ThreadInbox(const ThreadInbox&) = delete;
    ThreadInbox& operator=(const ThreadInbox&) = delete;

    InboxStats stats() const noexcept
    {
        return InboxStats{
            .size = size_.load(std::memory_order_relaxed),
            .received = received_,
            .blocked_sends = blocked_sends_.load(std::memory_order_relaxed),
            .wakeups = wakeups_.load(std::memory_order_relaxed),
            .waiters = waiters_.load(std::memory_order_relaxed),
        };
    }

private:
    void wake_waiters() noexcept
    {
        drained_.fetch_add(1, std::memory_order_release);
        drained_.notify_all();
    }

    bool has_room() const noexcept {
        return size_.load(std::memory_order_seq_cst) < LIMIT || closed_.load(std::memory_order_seq_cst);
    }

    // Called with a slot taken past the limit: gives it back, waits for
    // room, and takes one again.
    [[gnu::noinline]] void wait_for_room() noexcept
    {
        blocked_sends_.fetch_add(1, std::memory_order_relaxed);
        while (true) {
            size_.fetch_sub(1, std::memory_order_seq_cst);
            if (closed_.load(std::memory_order_seq_cst)) {
                size_.fetch_add(1, std::memory_order_seq_cst);
                return;
            }

            bool room = false;
            for (int c = 0; c < SPINS && !room; c++) {
                __builtin_ia32_pause();
                room = has_room();
            }
            if (!room) {
                waiters_.fetch_add(1, std::memory_order_seq_cst);
                while (true) {
                    uint32_t epoch = drained_.load(std::memory_order_acquire);
                    if (has_room()) {
                        break;
                    }
                    drained_.wait(epoch, std::memory_order_acquire);
                }
                waiters_.fetch_sub(1, std::memory_order_relaxed);
            }

            if (size_.fetch_add(1, std::memory_order_seq_cst) < LIMIT || closed_.load(std::memory_order_seq_cst)) {
                return;
            }
        }
    }
};


// Counters of one reactor's sends over the matrix. Read on the reactor's
// thread (Reactor::outgoing_stats()).
struct OutgoingStats {
    uint64_t sent{};            // messages sent, the overflowed ones included
    uint64_t overflowed{};      // messages that found their ring full or behind an overflow list
    uint64_t max_overflow{};    // the longest overflow list of one destination so far
    uint64_t flushes{};         // event-loop iterations that found overflow lists
    uint64_t flushed{};         // messages moved from overflow lists into rings
    uint64_t dropped{};         // messages left in the lists for CPUs that stopped
    uint64_t pending{};         // messages in the overflow lists now
    uint64_t publishes{};       // release stores of a ring's tail
    uint64_t free_batches{};    // batches of remote frees put into rings
    uint64_t free_batches_full{};   // batches that found their ring full and waited
};


// The sending side of one reactor: its rings to every CPU, with the
// positions only the sender knows, and an overflow list per destination. The
// lists link messages through Message::next_out_, so overflow allocates
// nothing. Used only on the reactor's thread.
class Outgoing {
public:
    // Items written before the sender publishes.
    static constexpr uint64_t BATCH = 32;

private:
    struct Dest {
        SpscRing* ring{};
        WakeWord* wake{};
        uint64_t write{};       // the next slot to write
        uint64_t published{};   // the tail the receiver can see
        uint64_t head{};        // the receiver's head when last read
        Message* ovf_head{};
        Message* ovf_tail{};
        uint64_t ovf_length{};
        bool dirty{};           // in dirty_: written, maybe not published
    };

    std::vector<Dest> dests_;
    std::vector<uint32_t> dirty_;
    uint64_t pending_{};
    OutgoingStats stats_;

public:
    // `rings[receiver * cpus + sender]`.
    Outgoing(int cpu, int cpus, SpscRing* rings, WakeWord* wakes):
        dests_(static_cast<size_t>(cpus))
    {
        for (int d = 0; d < cpus; d++) {
            dests_[d].ring = &rings[static_cast<size_t>(d) * cpus + cpu];
            dests_[d].wake = &wakes[d];
        }
        dirty_.reserve(static_cast<size_t>(cpus));
    }

    Outgoing(const Outgoing&) = delete;
    Outgoing& operator=(const Outgoing&) = delete;

    // The Outgoing of the reactor whose event loop runs on this thread;
    // null on other threads.
    static Outgoing* current() noexcept {
        return current_;
    }

    static void install(Outgoing* outgoing) noexcept {
        current_ = outgoing;
    }

    // Sends `msg` to `cpu`, or puts it on the overflow list for `cpu`.
    // Never waits. A full ring is not retried here: flush() does it once per
    // event-loop iteration.
    void send(int cpu, Message* msg) noexcept
    {
        stats_.sent++;
        Dest& d = dests_[static_cast<size_t>(cpu)];
        if (MMA_LIKELY(d.ovf_head == nullptr) && MMA_LIKELY(put(d, reinterpret_cast<RingItem>(msg)))) {
            return;
        }
        append(d, msg);
        // The receiver can take only what is published.
        publish(d);
    }

    // A batch of remote frees for `cpu`'s heap. Frees have no order with
    // messages, so a batch does not wait behind an overflow list. False if
    // the ring is full: the batch stays with the heaps, which offer it again
    // at the next flush.
    bool send_free_batch(int cpu, void* batch) noexcept
    {
        Dest& d = dests_[static_cast<size_t>(cpu)];
        if (put(d, reinterpret_cast<RingItem>(batch) | FREE_BATCH_TAG)) {
            stats_.free_batches++;
            return true;
        }
        stats_.free_batches_full++;
        publish(d);
        return false;
    }

    // The end of an event-loop iteration: moves what the overflow lists hold
    // into rings with room, hands the batched remote frees over, and
    // publishes every ring written to. Returns the messages moved.
    uint64_t flush() noexcept
    {
        uint64_t moved = 0;
        if (MMA_UNLIKELY(pending_ > 0)) {
            stats_.flushes++;
            uint64_t before = pending_;
            for (Dest& d : dests_) {
                if (d.ovf_head) {
                    flush_list(d);
                }
            }
            moved = before - pending_;
        }

        memory::flush_remote_batches();
        publish_all();
        return moved;
    }

    // Publishes every ring written to since the last publish.
    void publish_all() noexcept
    {
        for (uint32_t cpu : dirty_) {
            Dest& d = dests_[cpu];
            publish(d);
            d.dirty = false;
        }
        dirty_.clear();
    }

    // Forgets the lists of the CPUs for which `stopped(cpu)` is true: their
    // event loops ended, and nothing would run the messages.
    template <typename Fn>
    void drop_if(Fn&& stopped) noexcept
    {
        for (size_t cpu = 0; cpu < dests_.size(); cpu++) {
            Dest& d = dests_[cpu];
            if (d.ovf_head && stopped(static_cast<int>(cpu))) {
                pending_ -= d.ovf_length;
                stats_.dropped += d.ovf_length;
                Message* m = d.ovf_head;
                d.ovf_head = d.ovf_tail = nullptr;
                d.ovf_length = 0;
                // Never processed: undelivered (M-R20).
                while (m) {
                    Message* next = m->next_out_;
                    m->next_out_ = nullptr;
                    m->undelivered();
                    m = next;
                }
            }
        }
    }

    uint64_t pending() const noexcept {
        return pending_;
    }

    OutgoingStats stats() const noexcept
    {
        OutgoingStats stats = stats_;
        stats.pending = pending_;
        return stats;
    }

private:
    static constinit thread_local Outgoing* current_;

    uint32_t index_of(const Dest& d) const noexcept {
        return static_cast<uint32_t>(&d - dests_.data());
    }

    // Writes `item` into the ring if it has room; publishes every BATCH.
    [[gnu::always_inline]] bool put(Dest& d, RingItem item) noexcept
    {
        if (MMA_UNLIKELY(d.write - d.head >= SpscRing::CAPACITY)) {
            d.head = d.ring->head.load(std::memory_order_acquire);
            if (d.write - d.head >= SpscRing::CAPACITY) {
                return false;
            }
        }
        d.ring->slots[d.write & SpscRing::MASK] = item;
        d.write++;
        if (MMA_UNLIKELY(d.write - d.published >= BATCH)) {
            publish(d);
        }
        else if (!d.dirty) {
            d.dirty = true;
            dirty_.push_back(index_of(d));
        }
        return true;
    }

    void publish(Dest& d) noexcept
    {
        if (d.write != d.published) {
            d.ring->tail.store(d.write, std::memory_order_release);
            d.published = d.write;
            stats_.publishes++;
            d.wake->wake_if_sleeping();
        }
    }

    void append(Dest& d, Message* msg) noexcept
    {
        msg->next_out_ = nullptr;
        if (d.ovf_tail) {
            d.ovf_tail->next_out_ = msg;
        }
        else {
            d.ovf_head = msg;
        }
        d.ovf_tail = msg;
        d.ovf_length++;
        pending_++;
        stats_.overflowed++;
        if (d.ovf_length > stats_.max_overflow) {
            stats_.max_overflow = d.ovf_length;
        }
    }

    void flush_list(Dest& d) noexcept
    {
        while (d.ovf_head) {
            Message* next = d.ovf_head->next_out_;
            if (!put(d, reinterpret_cast<RingItem>(d.ovf_head))) {
                return;
            }
            d.ovf_head = next;
            d.ovf_length--;
            pending_--;
            stats_.flushed++;
        }
        d.ovf_tail = nullptr;
    }
};


// The receiving side of one reactor: the heads of its rings, which only it
// writes, and its queue from threads that are not reactors.
class Incoming {
    struct Source {
        SpscRing* ring;
        uint64_t head;
    };

    std::vector<Source> sources_;
    ThreadInbox* inbox_;

public:
    Incoming(int cpu, int cpus, SpscRing* rings, ThreadInbox* inbox):
        inbox_(inbox)
    {
        for (int s = 0; s < cpus; s++) {
            sources_.push_back(Source{&rings[static_cast<size_t>(cpu) * cpus + s], 0});
        }
    }

    // Takes everything published to this CPU: each ring's items up to the
    // tail read at the start, then the queue from other threads. `fn(msg)`
    // runs each message; a batch of remote frees is freed here. `after()`
    // runs after each ring that had items (the reactor publishes the
    // replies there, before it reads the next ring).
    template <typename Fn, typename AfterFn>
    size_t receive(Fn&& fn, AfterFn&& after)
    {
        size_t n = 0;
        for (Source& s : sources_) {
            uint64_t tail = s.ring->tail.load(std::memory_order_acquire);
            if (MMA_LIKELY(tail == s.head)) {
                continue;
            }
            for (uint64_t h = s.head; h != tail; h++) {
                RingItem item = s.ring->slots[h & SpscRing::MASK];
                if (MMA_UNLIKELY(item & FREE_BATCH_TAG)) {
                    memory::free_remote_batch(reinterpret_cast<void*>(item & ~FREE_BATCH_TAG));
                }
                else {
                    fn(reinterpret_cast<Message*>(item));
                }
            }
            n += tail - s.head;
            s.head = tail;
            s.ring->head.store(tail, std::memory_order_release);
            after();
        }
        if (size_t taken = inbox_->receive(fn)) {
            n += taken;
            after();
        }
        return n;
    }

    // True if nothing is published to this CPU: the last look before an idle
    // sleep (WakeWord::prepare_sleep()).
    bool empty() const noexcept
    {
        for (const Source& s : sources_) {
            if (s.ring->tail.load(std::memory_order_acquire) != s.head) {
                return false;
            }
        }
        return inbox_->empty();
    }
};

}
