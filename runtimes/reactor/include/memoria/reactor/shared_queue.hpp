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

// Shared queues: work without an owner CPU (docs/reactor-queues.md, kind 3).
//
// A SharedQueue holds tasks that any reactor subscribed to it may run. The
// reactors that subscribe to one queue are a worker pool on reactors. The
// tasks are messages in a BatchRing: producers and consumers claim whole
// batches of cells with one CAS each.
//
// - A subscribed reactor takes at most one batch (`batch`, 8 to 256, 32 by
//   default) from each of its queues per event-loop iteration and runs the
//   tasks there, in the event loop, outside any fiber.
// - A reactor that submits never waits. Its tasks go to a list of its own
//   for that queue (SharedOutgoing), which is pushed into the ring when it
//   holds `batch` tasks, at once for a call whose fiber waits, and at the
//   end of every iteration. What the ring has no room for stays in the list,
//   in order, and is tried again at the end of the next iteration, not on
//   every submit.
// - A thread that is not a reactor (or a reactor thread outside its event
//   loop) pushes each task into the ring itself. On a full ring it spins
//   about 10 us, then sleeps on a futex until a consumer takes a batch.
// - Order: each producer's tasks enter the ring in the order submitted, and
//   each consumer takes positions in ring order, so one consumer runs one
//   producer's tasks in the order submitted. Across consumers there is no
//   order: two tasks of one producer taken by two CPUs run in parallel.
// - close(): the queue takes no new tasks (submits fail with
//   ErrorCode::CLOSED). The tasks accepted before still run on the
//   subscribers; Reactor::drain() waits for them. Tasks still in a reactor's
//   list when its event loop ends, and in the ring when the last reference
//   to the queue goes, are disposed without running.
//
// The task contract (enforced where it can be):
// - a task runs on the CPU that takes it, and allocates from that CPU's heap
//   (the reactor threads route malloc to their heaps);
// - it must not touch CPU-local state of the submitter (registrations,
//   CPU-owned caches, fibers); objects it hands back travel as
//   memory::CpuOwnedPtr, so their destructors run where they were made;
// - its result goes back to the submitter as an addressed message over the
//   SPSC matrix (Reactor::call());
// - it must not block, nor wait on a fiber: blocking system calls stay in the
//   thread pool. Builds without NDEBUG stop a task that calls the reactor's
//   blocking functions, and report a task that runs longer than the queue's
//   `long_task_ns`.

#include <memoria/core/config.hpp>
#include <memoria/core/error.hpp>
#include <memoria/core/memory/heaps.hpp>
#include <memoria/reactor/batch_ring.hpp>
#include <memoria/reactor/inbox.hpp>
#include <memoria/reactor/message/message.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

namespace memoria::reactor {

struct SharedQueueOptions {
    // Cells in the ring: a power of two, at least twice `batch`.
    uint32_t capacity{1024};
    // The most tasks a consumer takes per event-loop iteration, and the
    // length at which a reactor's list is pushed: 8 to 256.
    uint32_t batch{32};
    // Builds without NDEBUG report a task that runs longer.
    uint64_t long_task_ns{10'000'000};
};

// Counters of one shared queue; read on any thread, approximate while the
// queue is in use.
struct SharedQueueStats {
    uint64_t capacity{};
    uint64_t batch{};
    uint64_t size{};            // tasks in the ring now
    uint64_t pushed{};          // tasks put into the ring so far
    uint64_t taken{};           // tasks consumers took out of it
    uint64_t completed{};       // tasks that ran
    uint64_t batches{};         // batches consumers took
    uint64_t staged{};          // tasks in reactors' lists now, not yet in the ring
    uint64_t max_staged{};      // the longest list of one reactor so far
    uint64_t full_pushes{};     // pushes from a reactor's list that found the ring full
    uint64_t thread_blocked{};  // pushes from other threads that found it full and waited
    uint64_t thread_wakeups{};  // consumers' wake-ups of those threads
    uint64_t rejected{};        // submits refused because the queue was closed
    uint64_t dropped{};         // tasks disposed unrun from reactors' lists at the end of their event loops
    uint64_t long_tasks{};      // tasks over long_task_ns (builds without NDEBUG)
    uint32_t subscribers{};
    bool closed{};
};


class SharedOutgoing;

class SharedQueue final: public std::enable_shared_from_this<SharedQueue> {
public:
    static constexpr uint32_t MIN_BATCH = 8;
    static constexpr uint32_t MAX_BATCH = 256;
    // The most cells a reactor's list claims with one CAS.
    static constexpr size_t PUSH_CHUNK = 64;
    // About 10 microseconds of tries before a thread on a full ring sleeps.
    static constexpr int SPINS = 1000;

private:
    // One CPU's part of the queue. The producer fields are written only by
    // that CPU's reactor in its event loop, the consumer fields only by that
    // CPU when it runs the queue's tasks; the atomics are read by others.
    struct alignas(64) CpuSlot {
        // The reactor's list of tasks not yet in the ring, linked through
        // Message::next_out_.
        Message* head{};
        Message* tail{};
        uint64_t length{};
        bool blocked{};     // a push found the ring full; tried again at the flush
        bool listed{};      // in the reactor's SharedOutgoing
        bool long_reported{};

        std::atomic<uint64_t> staged{0};        // == length, for other threads
        std::atomic<uint64_t> max_staged{0};
        std::atomic<uint64_t> full_pushes{0};
        std::atomic<uint64_t> dropped{0};
        std::atomic<uint64_t> completed{0};
        std::atomic<uint64_t> batches{0};
        std::atomic<uint64_t> long_tasks{0};

        // Idle sleep (docs/reactor-queues.md): set by the subscribed reactor
        // while it sleeps; a producer that sees it wakes `wake`.
        std::atomic<bool> asleep{false};
        std::atomic<WakeWord*> wake{nullptr};
    };

    struct PrivateTag {};

    BatchRing<Message*> ring_;
    const uint32_t batch_;
    const int cpus_;
    uint64_t long_task_ticks_;
    std::unique_ptr<CpuSlot[]> slots_;

    alignas(64) std::atomic<bool> closed_{false};
    std::atomic<uint32_t> subscribers_{0};
    // Subscribers asleep now: producers read it after each push, and look at
    // the CPUs' flags only if it is not 0.
    std::atomic<uint32_t> sleepers_{0};
    std::atomic<uint64_t> rejected_{0};

    // Threads that wait for room: a consumer that took a batch bumps `epoch_`
    // and wakes them if `waiters_` is not 0.
    alignas(64) std::atomic<uint32_t> waiters_{0};
    std::atomic<uint32_t> epoch_{0};
    std::atomic<uint64_t> thread_blocked_{0};
    std::atomic<uint64_t> thread_wakeups_{0};

    friend class SharedOutgoing;
    friend class Reactor;

public:
    // A queue for reactors of `cpus` CPUs. Fails with INVALID_ARGUMENT on
    // options out of range.
    static Expected<std::shared_ptr<SharedQueue>> make(int cpus, const SharedQueueOptions& options = {});

    SharedQueue(PrivateTag, int cpus, const SharedQueueOptions& options);
    ~SharedQueue() noexcept;

    SharedQueue(const SharedQueue&) = delete;
    SharedQueue& operator=(const SharedQueue&) = delete;

    // Hands `msg` to the queue; any thread. On a reactor thread in its event
    // loop the task goes to the reactor's list (pushed into the ring at once
    // if `now`), and this never waits. On any other thread the task goes into
    // the ring here, and this waits while the ring is full. Fails with
    // CLOSED after close(); the message is then not taken.
    Expected<void> submit(Message* msg, bool now = false) noexcept;

    // No new tasks from now on; the accepted ones still run. Wakes threads
    // waiting for room (their submits fail). Any thread.
    void close() noexcept;

    bool closed() const noexcept {
        return closed_.load(std::memory_order_acquire);
    }

    // True if every task accepted so far has run: none is in a reactor's
    // list, in the ring, or running. Any thread.
    bool idle() const noexcept;

    uint32_t batch() const noexcept {return batch_;}
    uint64_t capacity() const noexcept {return ring_.capacity();}
    int cpus() const noexcept {return cpus_;}

    uint32_t subscribers() const noexcept {
        return subscribers_.load(std::memory_order_acquire);
    }

    SharedQueueStats stats() const noexcept;

    // The consumer side, on reactor `cpu`'s thread: takes at most one batch
    // and calls run(msg) on each task, in ring order. Returns the tasks run.
    template <typename RunFn>
    size_t take(int cpu, RunFn&& run)
    {
        Message* batch[MAX_BATCH];
        size_t k = ring_.try_pop(batch, batch_);
        if (k == 0) {
            return 0;
        }
        wake_threads();
        for (size_t c = 0; c < k; c++) {
            run(batch[c]);
        }
        CpuSlot& s = slots_[cpu];
        s.completed.store(s.completed.load(std::memory_order_relaxed) + k, std::memory_order_release);
        s.batches.store(s.batches.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        return k;
    }

    uint64_t long_task_ticks() const noexcept {return long_task_ticks_;}

    // A task on `cpu` ran `ticks` TSC ticks, more than long_task_ticks().
    void report_long_task(int cpu, Message& msg, uint64_t ticks) noexcept;

private:
    Expected<void> push_from_thread(Message* msg) noexcept;

    // Pushes the reactor's list into the ring, PUSH_CHUNK cells per CAS.
    // False if the ring had no room for all of it.
    bool push_list(CpuSlot& s) noexcept;

    // Idle sleep, on subscribed reactor `cpu`'s thread: announce() before
    // the process barrier, then has_tasks() as the last look; end_sleep()
    // after the sleep (or instead of it).
    void announce_sleep(int cpu, WakeWord* wake) noexcept
    {
        CpuSlot& s = slots_[cpu];
        s.wake.store(wake, std::memory_order_relaxed);
        s.asleep.store(true, std::memory_order_relaxed);
        sleepers_.fetch_add(1, std::memory_order_relaxed);
    }

    void end_sleep(int cpu) noexcept
    {
        slots_[cpu].asleep.store(false, std::memory_order_relaxed);
        sleepers_.fetch_sub(1, std::memory_order_relaxed);
    }

    bool has_tasks() const noexcept {
        return !ring_.empty();
    }

    // After a push: wakes the subscribers asleep. The fence pairs with the
    // sleeper's process barrier, as WakeWord::wake_if_sleeping().
    void wake_sleepers() noexcept
    {
        if (MMA_UNLIKELY(senders_fence())) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
        else {
            std::atomic_signal_fence(std::memory_order_seq_cst);
        }
        if (MMA_UNLIKELY(sleepers_.load(std::memory_order_relaxed) > 0)) {
            wake_sleepers_slow();
        }
    }

    [[gnu::noinline]] void wake_sleepers_slow() noexcept;

    void wake_threads() noexcept
    {
        // Pairs with push_from_thread(): the thread raises `waiters_`, then
        // looks at the cells; the consumer frees cells, then reads `waiters_`.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (MMA_UNLIKELY(waiters_.load(std::memory_order_relaxed) > 0)) {
            wake_threads_slow();
        }
    }

    [[gnu::noinline]] void wake_threads_slow() noexcept;

    Expected<void> rejected() noexcept;
};

using SharedQueuePtr = std::shared_ptr<SharedQueue>;


// The producer side of one reactor: the queues for which it holds a list of
// tasks not yet in the ring. Used only on the reactor's thread.
class SharedOutgoing {
    int cpu_;
    std::vector<SharedQueuePtr> listed_;

    static constinit thread_local SharedOutgoing* current_;

public:
    explicit SharedOutgoing(int cpu): cpu_(cpu) {}

    SharedOutgoing(const SharedOutgoing&) = delete;
    SharedOutgoing& operator=(const SharedOutgoing&) = delete;

    // The SharedOutgoing of the reactor whose event loop runs on this thread;
    // null on other threads.
    static SharedOutgoing* current() noexcept {return current_;}
    static void install(SharedOutgoing* out) noexcept {current_ = out;}

    int cpu() const noexcept {return cpu_;}

    // Puts `msg` at the end of this reactor's list for `q`. The list is
    // pushed into the ring when it reaches the queue's batch, or at once if
    // `now`, unless a push found the ring full since the last flush.
    void stage(SharedQueue& q, Message* msg, bool now) noexcept;

    // The end of an event-loop iteration: pushes every list into its ring,
    // as far as the rings have room.
    void flush() noexcept;

    // After the event loop: disposes what the lists still hold, unrun.
    // Returns the tasks dropped.
    uint64_t drop_all() noexcept;

    // Tasks in this reactor's lists.
    uint64_t pending() const noexcept;
};


// Prints a fire-and-forget task's failure to stderr.
void report_shared_task_failure(const std::string& what) noexcept;

// A fire-and-forget task: runs `fn(args...)` once, on the CPU that takes it,
// and deletes itself there (a remote free to the submitter's heap). A
// failure has nowhere to go: an exception, or an Expected that holds an
// error, is printed to stderr. A task whose failures matter is a call
// (Reactor::call()).
template <typename Fn, typename... Args>
class TaskMessage final: public Message {
    Fn fn_;
    std::tuple<Args...> args_;

public:
    template <typename F, typename... As>
    TaskMessage(int cpu, F&& fn, As&&... args):
        Message(cpu, true),
        fn_(std::forward<F>(fn)),
        args_(std::forward<As>(args)...)
    {}

    void process() noexcept override
    {
        run_capturing(exception_, [&] {
            using R = decltype(std::apply(fn_, args_));
            if constexpr (std::is_void_v<R>) {
                std::apply(fn_, args_);
            }
            else if constexpr (requires (R r) { r.has_value(); r.error(); }) {
                R r = std::apply(fn_, args_);
                if (!r.has_value()) {
                    report_shared_task_failure(to_string(r.error()));
                }
            }
            else {
                (void)std::apply(fn_, args_);
            }
        });
        return_ = true;
        if (MMA_UNLIKELY(exception_ != nullptr)) {
            report_shared_task_failure("an exception");
        }
    }

    void finish() override {}

    void dispose() noexcept override {
        delete this;
    }

    std::string describe() override {
        return std::string("TaskMessage: ") + typeid(Fn).name();
    }

};

template <typename Fn, typename... Args>
Message* make_task_message(int cpu, Fn&& fn, Args&&... args)
{
    using MsgType = TaskMessage<std::decay_t<Fn>, std::decay_t<Args>...>;
    return new MsgType(cpu, std::forward<Fn>(fn), std::forward<Args>(args)...);
}

// Submits a fire-and-forget task to `q` from any thread (see
// SharedQueue::submit()). Fails with CLOSED after the queue's close().
template <typename Fn, typename... Args>
Expected<void> submit_task(SharedQueue& q, Fn&& fn, Args&&... args)
{
    Message* msg = make_task_message(memory::current_cpu(), std::forward<Fn>(fn), std::forward<Args>(args)...);
    auto result = q.submit(msg, false);
    if (MMA_UNLIKELY(!result)) {
        msg->dispose();
    }
    return result;
}

// The calibration of the TSC against the steady clock, once per process.
double tsc_ticks_per_ns() noexcept;

}
