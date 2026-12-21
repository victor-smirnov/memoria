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

#include <memoria/fibers/fiber.hpp>

#include <pthread.h>

namespace memoria::fibers {

void fiber_base::misuse(const char* what) noexcept
{
    panic("memoria::fibers: {}", what);
}

FiberContext* fiber_base::wait_for_finish()
{
    if (!ctx_) {
        misuse("join() of a fiber that is not joinable");
    }

    Scheduler& scheduler = *ctx_->scheduler_;
    if (Scheduler::current_if_any() != &scheduler) {
        misuse("join() from a thread that does not own the fiber");
    }

    FiberContext* self = scheduler.running();
    if (self == ctx_) {
        misuse("a fiber can't join itself");
    }

    if (ctx_->state_ != FiberState::FINISHED)
    {
        ctx_->joiners_.push_back(self);
        scheduler.suspend("join");
    }

    return std::exchange(ctx_, nullptr);
}

void fiber_base::detach()
{
    if (!ctx_) {
        misuse("detach() of a fiber that is not joinable");
    }

    FiberContext* ctx = std::exchange(ctx_, nullptr);
    ctx->detached_ = true;

    if (ctx->state_ == FiberState::FINISHED && ctx->failed()) {
        ctx->scheduler_->report_unhandled_failure(ctx);
    }

    ctx->scheduler_->release(ctx);
}


namespace this_fiber {

const void* stack_limit() noexcept
{
    if (Scheduler* scheduler = Scheduler::current_if_any()) {
        if (const FiberContext* ctx = scheduler->running(); ctx && !ctx->is_main()) {
            return ctx->stack().guard_end();
        }
    }
    // The thread's own stack, its bounds asked once: the main thread's grows
    // to its rlimit below the attribute's address (glibc reports the rlimit
    // as its size).
    thread_local const void* low = [] () -> const void* {
        pthread_attr_t attr;
        if (pthread_getattr_np(pthread_self(), &attr) != 0) {
            return nullptr;
        }
        void* addr = nullptr;
        size_t size = 0;
        const bool ok = pthread_attr_getstack(&attr, &addr, &size) == 0;
        pthread_attr_destroy(&attr);
        return ok ? addr : nullptr;
    }();
    return low;
}

void sleep_until(std::chrono::steady_clock::time_point deadline)
{
    Scheduler& scheduler = Scheduler::current();
    while (std::chrono::steady_clock::now() < deadline) {
        scheduler.suspend_until(deadline, "sleep");
    }
}

}

}
