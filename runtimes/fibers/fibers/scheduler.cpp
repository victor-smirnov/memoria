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

#include <memoria/fibers/scheduler.hpp>

#include <cxxabi.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <ostream>
#include <stdexcept>
#include <utility>

#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define MEMORIA_FIBERS_ASAN 1
#  endif
#  if __has_feature(thread_sanitizer)
#    define MEMORIA_FIBERS_TSAN 1
#  endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(MEMORIA_FIBERS_ASAN)
#  define MEMORIA_FIBERS_ASAN 1
#endif
#if defined(__SANITIZE_THREAD__) && !defined(MEMORIA_FIBERS_TSAN)
#  define MEMORIA_FIBERS_TSAN 1
#endif

#if defined(MEMORIA_FIBERS_ASAN)
#  include <sanitizer/common_interface_defs.h>
#endif
#if defined(MEMORIA_FIBERS_TSAN)
#  include <sanitizer/tsan_interface.h>
#endif

#if !defined(__x86_64__)
#  error "memoria::fibers supports x86-64 only"
#endif

extern "C" {
// switch_x86_64.S
void memoria_fibers_switch(void** save_sp, void* load_sp) noexcept;
void memoria_fibers_trampoline() noexcept;

[[noreturn]] void memoria_fibers_entry(memoria::fibers::FiberContext* ctx) noexcept;
}

namespace memoria::fibers {

namespace {

thread_local Scheduler* tl_scheduler = nullptr;
thread_local std::unique_ptr<Scheduler> tl_default_scheduler;

std::atomic<std::uint64_t> fiber_id_counter{0};

detail::EhGlobals* eh_globals() noexcept {
    return reinterpret_cast<detail::EhGlobals*>(abi::__cxa_get_globals());
}

[[noreturn]] void fatal(const FiberContext* ctx, const char* what) noexcept
{
    std::fprintf(
        stderr, "memoria::fibers: %s (fiber %llu '%s', state %s)\n",
        what,
        static_cast<unsigned long long>(ctx->id()),
        ctx->name().c_str(),
        to_string(ctx->state()).data()
    );
    std::abort();
}

// Lays out the initial switch frame of a new fiber below `top` (see the
// frame description in switch_x86_64.S) and returns its stack pointer.
void* prepare_frame(std::byte* top, FiberContext* ctx) noexcept
{
    auto* frame_top = reinterpret_cast<std::uint64_t*>(
        reinterpret_cast<std::uintptr_t>(top) & ~std::uintptr_t(15)
    );

    // The trampoline starts with rsp = frame_top - 2, 16-byte aligned, as at
    // a function's first instruction minus the return address it never has.
    std::uint64_t* sp = frame_top - 2 - 9;
    sp[0] = 0x037F;     // x87 control word: all exceptions masked, extended precision
    sp[1] = 0x1F80;     // MXCSR: all exceptions masked, round to nearest
    sp[2] = 0;          // r15
    sp[3] = 0;          // r14
    sp[4] = 0;          // r13
    sp[5] = reinterpret_cast<std::uint64_t>(ctx);  // r12
    sp[6] = 0;          // rbx
    sp[7] = 0;          // rbp: ends frame-pointer chains
    sp[8] = reinterpret_cast<std::uint64_t>(&memoria_fibers_trampoline);
    return sp;
}

}

std::string_view to_string(FiberState state) noexcept
{
    switch (state) {
        case FiberState::READY:    return "ready";
        case FiberState::RUNNING:  return "running";
        case FiberState::BLOCKED:  return "blocked";
        case FiberState::FINISHED: return "finished";
    }
    return "unknown";
}

FiberId next_fiber_id() noexcept {
    return FiberId{fiber_id_counter.fetch_add(1, std::memory_order_relaxed) + 1};
}


FiberContext::FiberContext(Scheduler* scheduler, std::string_view name):
    scheduler_(scheduler),
    lifeline_(scheduler->lifeline_),
    id_(next_fiber_id()),
    name_(name)
{}

FiberContext::~FiberContext() noexcept = default;

std::size_t FiberContext::stack_depth() const noexcept
{
    if (!stack_ || state_ == FiberState::RUNNING) {
        return 0;
    }
    return static_cast<std::size_t>(stack_.top() - static_cast<std::byte*>(sp_));
}


struct FiberEntry {
    [[noreturn]] static void run(FiberContext* ctx) noexcept
    {
        Scheduler* scheduler = ctx->scheduler_;
        scheduler->after_switch();

        // run() keeps what its function returned or threw in the context.
        ctx->run();

        scheduler->finish_running();
    }
};


void FiberContext::set_exception(std::exception_ptr exception, const char* what)
{
    escaped_ = std::make_unique<detail::EscapedException>(std::move(exception), what);
}


Scheduler::Scheduler(SchedulerOptions options):
    owner_(std::this_thread::get_id()),
    lifeline_(new detail::Lifeline{{}, this}),
    options_(options),
    stack_pool_(options.default_stack_size, options.stack_cache_size),
    main_(this),
    current_(&main_)
{
    if (tl_scheduler) {
        panic("memoria::fibers: this thread already has a scheduler");
    }

    main_.state_ = FiberState::RUNNING;
    registry_.push_back(&main_);

#if defined(MEMORIA_FIBERS_TSAN)
    main_.tsan_fiber_ = __tsan_get_current_fiber();
#endif

    tl_scheduler = this;

    if (options_.report_stack_overflow) {
        install_stack_overflow_handler();
    }
}

Scheduler::~Scheduler() noexcept
{
    if (current_ != &main_) {
        fatal(current_, "a scheduler is destroyed from inside one of its fibers");
    }

    // Fibers that can still make progress get to run until they finish or block.
    while (!ready_.empty() || remote_pending_.load(std::memory_order_acquire)) {
        yield();
    }

    // What is left is blocked, or finished with a fiber handle still holding
    // it. Unwinding a blocked fiber could block again, and a handle may still
    // point at a control block, so both are reported and leaked.
    bool reported{};
    bool leaked{};
    registry_.for_each([&](FiberContext* ctx) {
        if (ctx == &main_) {
            return;
        }

        if (!reported) {
            std::fprintf(stderr, "memoria::fibers: scheduler destroyed with live fibers, leaking them:\n");
            reported = true;
        }

        std::fprintf(
            stderr, "  fiber %llu '%s': %s%s%s\n",
            static_cast<unsigned long long>(ctx->id_),
            ctx->name_.c_str(),
            to_string(ctx->state_).data(),
            ctx->wait_reason_ ? ", waits for " : "",
            ctx->wait_reason_ ? ctx->wait_reason_ : ""
        );

        detail::Registry::erase(ctx);
        if (detail::WaitQueue::is_linked(ctx)) {
            detail::WaitQueue::erase(ctx);
        }
        ctx->stack_.abandon();
        leaked = true;
    });

    // Wakeups from other threads stop here. A leaked fiber may still be
    // woken (a future completed later): the lifeline stays, as the fiber
    // does, and the wakeup does nothing.
    {
        std::lock_guard<std::mutex> lock(lifeline_->mutex);
        lifeline_->scheduler = nullptr;
    }
    if (!leaked) {
        delete lifeline_;
    }

    detail::Registry::erase(&main_);
    tl_scheduler = nullptr;
}

Scheduler& Scheduler::current()
{
    if (!tl_scheduler) {
        tl_default_scheduler = std::make_unique<Scheduler>();
    }
    return *tl_scheduler;
}

Scheduler* Scheduler::current_if_any() noexcept {
    return tl_scheduler;
}

void Scheduler::assert_owner() const noexcept {
    assert(tl_scheduler == this && "memoria::fibers: scheduler used from a thread that does not own it");
}

void Scheduler::start(FiberContext* ctx, std::byte* top) noexcept
{
    ctx->sp_ = prepare_frame(top, ctx);
    ctx->state_ = FiberState::READY;
    ctx->refs_ = 2;     // the fiber handle and the running fiber

    ctx->asan_stack_bottom_ = ctx->stack_.guard_end();
    ctx->asan_stack_size_ = static_cast<std::size_t>(top - ctx->stack_.guard_end());

#if defined(MEMORIA_FIBERS_TSAN)
    ctx->tsan_fiber_ = __tsan_create_fiber(0);
#endif

    registry_.push_back(ctx);
    ++stats_.fibers_created;
    ++stats_.live_fibers;
}

void Scheduler::post(FiberContext* ctx) noexcept
{
    assert_owner();
    assert(ctx->state_ == FiberState::READY);
    ready_.push_back(ctx);
}

void Scheduler::dispatch(FiberContext* ctx) noexcept
{
    assert_owner();
    assert(ctx->state_ == FiberState::READY && !detail::WaitQueue::is_linked(ctx));

    FiberContext* self = current_;
    self->state_ = FiberState::READY;
    ready_.push_back(self);
    switch_to(ctx);
}

void Scheduler::yield()
{
    assert_owner();

    FiberContext* self = current_;
    self->state_ = FiberState::READY;
    ready_.push_back(self);

    FiberContext* next = pick_next();
    if (next != self) {
        switch_to(next);
    }
    else {
        self->state_ = FiberState::RUNNING;
    }
}

void Scheduler::suspend(const char* reason)
{
    assert_owner();

    FiberContext* self = current_;
    self->state_ = FiberState::BLOCKED;
    self->wait_reason_ = reason;

    // pick_next() may return `self` when a timer or a remote wakeup made it
    // ready while no other context was.
    FiberContext* next = pick_next();
    if (next != self) {
        switch_to(next);
    }
    else {
        self->state_ = FiberState::RUNNING;
    }

    self->wait_reason_ = nullptr;
}

bool Scheduler::suspend_until(std::chrono::steady_clock::time_point deadline, const char* reason)
{
    assert_owner();

    FiberContext* self = current_;
    self->timed_out_ = false;
    self->timer_ = timers_.emplace(deadline, self);

    suspend(reason);

    if (self->timer_) {
        timers_.erase(*self->timer_);
        self->timer_.reset();
    }

    return std::exchange(self->timed_out_, false);
}

void Scheduler::resume(FiberContext* ctx) noexcept
{
    assert_owner();

    if (ctx->scheduler_ != this) {
        fatal(ctx, "resume() of a fiber that belongs to another scheduler");
    }
    if (ctx->state_ != FiberState::BLOCKED) {
        fatal(ctx, "resume() of a fiber that is not blocked");
    }
    if (detail::WaitQueue::is_linked(ctx)) {
        fatal(ctx, "resume() of a fiber that is still in a wait queue");
    }

    ctx->state_ = FiberState::READY;
    ready_.push_back(ctx);
}

void Scheduler::resume_remote(FiberContext* ctx)
{
    std::lock_guard<std::mutex> lock(remote_mutex_);
    remote_.push_back(ctx);
    remote_pending_.store(true, std::memory_order_release);

    // Notified under the lock: once the lock is released the woken fiber may
    // run, finish and let its scheduler be destroyed.
    if (idle_) {
        remote_cv_.notify_one();
    }
    else if (parked_) {
        parked_waker_(parked_arg_);
    }
}

bool Scheduler::park(Waker waker, void* arg) noexcept
{
    assert_owner();
    std::lock_guard<std::mutex> lock(remote_mutex_);
    if (!remote_.empty() || !ready_.empty()) {
        return false;
    }
    parked_waker_ = waker;
    parked_arg_ = arg;
    parked_ = true;
    return true;
}

void Scheduler::unpark() noexcept
{
    std::lock_guard<std::mutex> lock(remote_mutex_);
    parked_ = false;
}

std::optional<std::chrono::steady_clock::time_point> Scheduler::next_deadline() const noexcept
{
    if (timers_.empty()) {
        return std::nullopt;
    }
    return timers_.begin()->first;
}

void Scheduler::wake(FiberContext* ctx)
{
    // By the lifeline, not the scheduler's address: a scheduler made later
    // at the address of a destroyed one is not the fiber's.
    detail::Lifeline* lifeline = ctx->lifeline_;
    if (tl_scheduler && tl_scheduler->lifeline_ == lifeline) {
        tl_scheduler->resume(ctx);
        return;
    }
    std::lock_guard<std::mutex> lock(lifeline->mutex);
    if (lifeline->scheduler) {
        lifeline->scheduler->resume_remote(ctx);
    }
}

void Scheduler::drain_remote()
{
    std::vector<FiberContext*> batch;
    {
        std::lock_guard<std::mutex> lock(remote_mutex_);
        batch.swap(remote_);
        remote_pending_.store(false, std::memory_order_relaxed);
    }

    for (FiberContext* ctx: batch) {
        ++stats_.remote_wakeups;
        resume(ctx);
    }
}

void Scheduler::fire_timers()
{
    const auto now = std::chrono::steady_clock::now();
    while (!timers_.empty() && timers_.begin()->first <= now)
    {
        FiberContext* ctx = timers_.begin()->second;
        timers_.erase(timers_.begin());
        ctx->timer_.reset();

        // A context already made ready by its primitive keeps that wakeup.
        if (ctx->state_ == FiberState::BLOCKED)
        {
            ctx->timed_out_ = true;
            if (detail::WaitQueue::is_linked(ctx)) {
                detail::WaitQueue::erase(ctx);
            }
            ++stats_.timer_wakeups;
            resume(ctx);
        }
    }
}

void Scheduler::function_does_not_fit(std::size_t size, std::size_t stack_size) noexcept
{
    panic(
        "memoria::fibers: a fiber's function of {} bytes does not fit its stack of {} bytes "
        "(it takes half of it at most): capture less by value, or give the fiber a larger stack_size",
        size, stack_size
    );
}

void Scheduler::idle_wait()
{
    ++stats_.idle_waits;

    std::unique_lock<std::mutex> lock(remote_mutex_);
    idle_ = true;

    auto has_remote = [this] {return !remote_.empty();};
    if (timers_.empty()) {
        remote_cv_.wait(lock, has_remote);
    }
    else {
        remote_cv_.wait_until(lock, timers_.begin()->first, has_remote);
    }

    idle_ = false;
}

FiberContext* Scheduler::pick_next()
{
    while (true)
    {
        if (remote_pending_.load(std::memory_order_acquire)) {
            drain_remote();
        }

        if (!timers_.empty()) {
            fire_timers();
        }

        if (!ready_.empty()) {
            return ready_.pop_front();
        }

        if (idle_hook_) {
            int64_t timeout_ns = -1;
            if (!timers_.empty()) {
                auto left = timers_.begin()->first - std::chrono::steady_clock::now();
                timeout_ns = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::nanoseconds>(left).count());
            }
            if (idle_hook_(timeout_ns)) {
                continue;
            }
        }

        idle_wait();
    }
}

void Scheduler::switch_to(FiberContext* next) noexcept
{
    FiberContext* prev = current_;

    ++stats_.switches;
    current_ = next;
    next->state_ = FiberState::RUNNING;
    switched_from_ = prev;

    detail::EhGlobals* eh = eh_globals();
    prev->eh_globals_ = *eh;
    *eh = next->eh_globals_;

#if defined(MEMORIA_FIBERS_ASAN)
    // A finished fiber never comes back: a null save slot tells ASan to drop
    // its fake stack.
    __sanitizer_start_switch_fiber(
        prev->state_ == FiberState::FINISHED ? nullptr : &prev->asan_fake_stack_,
        next->asan_stack_bottom_,
        next->asan_stack_size_
    );
#endif
#if defined(MEMORIA_FIBERS_TSAN)
    __tsan_switch_to_fiber(next->tsan_fiber_, 0);
#endif

    memoria_fibers_switch(&prev->sp_, next->sp_);

    // Back in `prev`, switched to by some other context.
    after_switch();
}

void Scheduler::after_switch() noexcept
{
#if defined(MEMORIA_FIBERS_ASAN)
    // Also learns the bounds of the main context's stack, which are not known
    // until the first switch away from it.
    __sanitizer_finish_switch_fiber(
        current_->asan_fake_stack_,
        &switched_from_->asan_stack_bottom_,
        &switched_from_->asan_stack_size_
    );
#endif

    if (FiberContext* dead = std::exchange(to_reap_, nullptr))
    {
#if defined(MEMORIA_FIBERS_TSAN)
        __tsan_destroy_fiber(dead->tsan_fiber_);
        dead->tsan_fiber_ = nullptr;
#endif
        release(dead);
    }
}

void Scheduler::finish_running() noexcept
{
    FiberContext* self = current_;
    self->state_ = FiberState::FINISHED;
    ++stats_.fibers_finished;

    if (self->detached_ && self->failed()) {
        report_unhandled_failure(self);
    }

    while (!self->joiners_.empty()) {
        resume(self->joiners_.pop_front());
    }

    to_reap_ = self;

    // finish_running() is noexcept: a failure in pick_next() (a lock that
    // can't be taken) terminates.
    FiberContext* next = pick_next();

    switch_to(next);
    fatal(self, "a finished fiber was resumed");
}

void Scheduler::release(FiberContext* ctx) noexcept
{
    assert(ctx->refs_ > 0);
    if (--ctx->refs_ == 0) {
        destroy(ctx);
    }
}

void Scheduler::destroy(FiberContext* ctx) noexcept
{
    assert(ctx->state_ == FiberState::FINISHED);

    detail::Registry::erase(ctx);
    --stats_.live_fibers;

    // The control block lives on the stack it owns: take the stack out first.
    Stack stack = std::move(ctx->stack_);
    ctx->~FiberContext();
    stack_pool_.release(std::move(stack));
}

void Scheduler::report_unhandled_failure(FiberContext* ctx) noexcept
{
    if (ctx->escaped_) {
        // TEMPORARY: see FiberContext::set_exception().
        panic(
            "memoria::fibers: unhandled exception in detached fiber {} '{}': {}",
            static_cast<std::uint64_t>(ctx->id_), ctx->name_, ctx->escaped_->what
        );
    }

    panic(
        "memoria::fibers: unhandled error in detached fiber {} '{}':\n{}",
        static_cast<std::uint64_t>(ctx->id_), ctx->name_, describe(ctx->error_)
    );
}

SchedulerStats Scheduler::stats() const noexcept
{
    SchedulerStats ss = stats_;
    ss.stacks = stack_pool_.stats();
    return ss;
}

std::vector<FiberInfo> Scheduler::snapshot() const
{
    std::vector<FiberInfo> infos;
    registry_.for_each([&](FiberContext* ctx) {
        infos.push_back(FiberInfo{
            .id = ctx->id_,
            .name = ctx->name_,
            .state = ctx->state_,
            .wait_reason = ctx->state_ == FiberState::BLOCKED ? ctx->wait_reason_ : nullptr,
            .is_main = ctx->is_main(),
            .stack_size = ctx->stack_size(),
            .stack_depth = ctx->stack_depth()
        });
    });
    return infos;
}

void Scheduler::dump(std::ostream& out) const
{
    for (const FiberInfo& info: snapshot())
    {
        out << "fiber " << static_cast<std::uint64_t>(info.id)
            << " '" << info.name << "' " << to_string(info.state);

        if (info.wait_reason) {
            out << " (" << info.wait_reason << ")";
        }

        if (!info.is_main) {
            out << ", stack " << info.stack_depth << " of " << info.stack_size;
        }

        out << '\n';
    }
}

}

extern "C" void memoria_fibers_entry(memoria::fibers::FiberContext* ctx) noexcept {
    memoria::fibers::FiberEntry::run(ctx);
}
