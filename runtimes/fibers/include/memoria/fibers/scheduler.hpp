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

#include <memoria/fibers/context.hpp>
#include <memoria/fibers/stack.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iosfwd>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace memoria::fibers {

namespace detail {

// now + `duration` on the steady clock, saturated at time_point::max(): a
// "forever" timeout (nanoseconds::max(), hours::max()) overflowed the sum
// and timed out at once (M-R4). A negative or zero duration is now.
template <typename Rep, typename Period>
std::chrono::steady_clock::time_point deadline_after(const std::chrono::duration<Rep, Period>& duration) noexcept
{
    using Clock = std::chrono::steady_clock;
    using Wide = std::chrono::duration<long double, Clock::period>;

    const Clock::time_point now = Clock::now();
    if (duration <= std::chrono::duration<Rep, Period>::zero()) {
        return now;
    }
    const Clock::duration left = Clock::time_point::max() - now;
    if (Wide(duration) >= Wide(left)) {
        return Clock::time_point::max();
    }
    return now + std::chrono::ceil<Clock::duration>(duration);
}

}


struct SchedulerOptions {
    // Usable stack size of fibers that do not ask for a size.
    std::size_t default_stack_size{1024 * 1024};

    // Free stacks of the default size kept for reuse.
    std::size_t stack_cache_size{16};

    // Install the guard-page overflow reporter for this thread
    // (see install_stack_overflow_handler()).
    bool report_stack_overflow{true};
};

struct SchedulerStats {
    std::uint64_t fibers_created{};
    std::uint64_t fibers_finished{};
    std::uint64_t switches{};
    std::uint64_t remote_wakeups{};
    std::uint64_t timer_wakeups{};
    std::uint64_t idle_waits{};
    std::size_t   live_fibers{};       // main context excluded
    StackPoolStats stacks{};
};

struct FiberInfo {
    FiberId id;
    std::string name;
    FiberState state;
    const char* wait_reason;   // nullptr unless BLOCKED
    bool is_main;
    std::size_t stack_size;
    std::size_t stack_depth;
};


namespace detail {

class MainContext final: public FiberContext {
public:
    explicit MainContext(Scheduler* scheduler):
        FiberContext(scheduler, "main")
    {}

    ~MainContext() noexcept override = default;

private:
    void run() noexcept override {}
};

}


// The per-thread fiber scheduler.
//
// A scheduler belongs to the thread that created it, and every fiber it runs
// stays on that thread. The thread's own stack is the main context, which is
// scheduled like any fiber. Only resume_remote() may be called from other
// threads; every other member function must be called on the owner thread.
//
// At most one scheduler exists per thread. Scheduler::current() returns it,
// creating a default one on first use if the thread has none.
class Scheduler {
public:
    explicit Scheduler(SchedulerOptions options = {});
    ~Scheduler() noexcept;

    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;

    // The calling thread's scheduler, created with default options if absent.
    static Scheduler& current();

    // The calling thread's scheduler, or nullptr.
    static Scheduler* current_if_any() noexcept;

    FiberContext* running() const noexcept {return current_;}
    FiberContext* main_context() noexcept {return &main_;}
    bool in_main_context() const noexcept {return current_ == &main_;}
    bool is_owner_thread() const noexcept {return std::this_thread::get_id() == owner_;}

    const SchedulerOptions& options() const noexcept {return options_;}

    // The running context goes to the back of the ready queue and the next
    // ready context runs. Returns at once if nothing else is ready.
    void yield();

    // Blocks the running context until resume() is called on it.
    // `reason` must be a static string; introspection shows it.
    void suspend(const char* reason);

    // Like suspend(), but also wakes up at `deadline`. Returns true when the
    // deadline woke it. A context that times out is taken out of the wait
    // queue it was in, so primitives need no cleanup on timeout.
    bool suspend_until(std::chrono::steady_clock::time_point deadline, const char* reason);

    // Makes a BLOCKED context of this scheduler READY. Owner thread only.
    void resume(FiberContext* ctx) noexcept;

    // Thread-safe resume(): queues `ctx` for the owner thread and wakes the
    // owner if it is idle. `ctx` must be BLOCKED, or about to block without
    // an intervening scheduling point, and have no other wakeup outstanding.
    void resume_remote(FiberContext* ctx);

    // resume() on the owner thread, resume_remote() from anywhere else.
    static void wake(FiberContext* ctx);

    // An event loop that sleeps itself (the reactor's, in epoll) instead of
    // the scheduler's idle wait. park(): owner thread; false if a context is
    // ready or a wakeup from another thread is queued; otherwise, until
    // unpark(), resume_remote() calls `waker(arg)` after it queues a context
    // (on the calling thread, under the scheduler's remote mutex). The
    // waker must not block, nor call back into the scheduler.
    using Waker = void (*)(void* arg) noexcept;
    bool park(Waker waker, void* arg) noexcept;
    void unpark() noexcept;

    // An event source of the thread that the scheduler drives when no
    // context is ready, before its idle wait: the io ring the thread's main
    // context reaps (a main context blocked on a fiber primitive is the
    // ring's only reaper: a fiber's I/O under it was never reaped). Returns
    // true if it delivered something or waited (contexts may be ready, timers
    // due). `timeout_ns`: how long it may wait for an event: 0 not at all, -1
    // without a limit (no timer is pending), else until the earliest timer.
    // A wakeup from another thread must end the wait: the hook parks the
    // scheduler (park()) while it waits (M-R4: it waited for the ring alone,
    // or for the timers alone, and held the other's events). Owner thread.
    using IdleHook = bool (*)(int64_t timeout_ns) noexcept;
    void set_idle_hook(IdleHook hook) noexcept { idle_hook_ = hook; }
    IdleHook idle_hook() const noexcept { return idle_hook_; }

    // The earliest deadline of a suspend_until(), if any. Owner thread.
    std::optional<std::chrono::steady_clock::time_point> next_deadline() const noexcept;

    SchedulerStats stats() const noexcept;

    // Every live context, the main context first.
    std::vector<FiberInfo> snapshot() const;

    // Writes snapshot() as text, one context per line.
    void dump(std::ostream& out) const;

    // Allocates a stack and placement-constructs a fiber control block of
    // `size` bytes and alignment `align` at its top with `make(address)`.
    // The new fiber is READY but not queued: pass it to post() or dispatch().
    template <typename Make>
    FiberContext* create(std::size_t stack_size, std::size_t size, std::size_t align, Make&& make);

    // Puts a new fiber at the back of the ready queue.
    void post(FiberContext* ctx) noexcept;

    // Runs a new fiber now; the running context goes to the back of the
    // ready queue.
    void dispatch(FiberContext* ctx) noexcept;

    // Drops one reference to a fiber control block; the last one destroys
    // the block and returns its stack to the pool.
    void release(FiberContext* ctx) noexcept;

private:
    friend struct FiberEntry;
    friend class fiber_base;
    friend class FiberContext;

    std::thread::id owner_;
    detail::Lifeline* lifeline_;
    SchedulerOptions options_;
    StackPool stack_pool_;

    detail::Registry registry_;
    detail::WaitQueue ready_;
    detail::TimerQueue timers_;

    detail::MainContext main_;
    FiberContext* current_;

    // A finished fiber can't free the stack it runs on. It leaves itself here
    // and the next context to run releases it.
    FiberContext* to_reap_{};
    FiberContext* switched_from_{};

    // Wakeups from other threads.
    std::mutex remote_mutex_;
    std::condition_variable remote_cv_;
    std::vector<FiberContext*> remote_;
    std::atomic<bool> remote_pending_{false};
    bool idle_{false};
    bool parked_{false};
    IdleHook idle_hook_{};
    Waker parked_waker_{};
    void* parked_arg_{};

    SchedulerStats stats_{};

    void start(FiberContext* ctx, std::byte* top) noexcept;

    FiberContext* pick_next();
    void switch_to(FiberContext* next) noexcept;
    void after_switch() noexcept;
    [[noreturn]] void finish_running() noexcept;
    [[noreturn, gnu::cold]] static void function_does_not_fit(std::size_t size, std::size_t stack_size) noexcept;
    void destroy(FiberContext* ctx) noexcept;
    [[noreturn]] void report_unhandled_failure(FiberContext* ctx) noexcept;

    void drain_remote();
    void fire_timers();
    void idle_wait();

    void assert_owner() const noexcept;
};


// Process-wide unique fiber ids.
FiberId next_fiber_id() noexcept;

// Installs a SIGSEGV handler (once per process) and an alternate signal stack
// for the calling thread. A fault inside the guard page of the running fiber
// is reported with the fiber's id and name, then the process aborts. Other
// faults go to the handler installed before.
void install_stack_overflow_handler();


template <typename Make>
FiberContext* Scheduler::create(std::size_t stack_size, std::size_t size, std::size_t align, Make&& make)
{
    assert_owner();

    Stack stack = stack_pool_.acquire(stack_size ? stack_size : options_.default_stack_size);

    // The control block takes the top of the stack. The fiber's frames start
    // below it, 16-byte aligned as both supported ABIs require.
    if (align < 16) {
        align = 16;
    }

    // The block, the fiber's function with its captures, leaves the fiber
    // half of its stack at least (M-R4: a capture larger than the stack was
    // copied below the mapping).
    if (size + align > stack.usable_size() / 2) {
        function_does_not_fit(size, stack.usable_size());
    }

    auto top_addr = reinterpret_cast<std::uintptr_t>(stack.top());
    auto block_addr = (top_addr - size) & ~(std::uintptr_t(align) - 1);
    auto* block = reinterpret_cast<std::byte*>(block_addr);

    // `make` copies the fiber's function into the block. Out of memory there
    // terminates, so nothing has to give the stack back on the way out.
    FiberContext* ctx = make(block);

    ctx->stack_ = std::move(stack);
    start(ctx, block);
    return ctx;
}

}
