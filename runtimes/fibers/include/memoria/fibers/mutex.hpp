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

#include <memoria/fibers/scheduler.hpp>

#include <cassert>

namespace memoria::fibers {

namespace detail {

// The scheduler that a single-scheduler primitive is bound to: the first one
// that uses it. Debug builds check that no other scheduler touches it.
class SchedulerBinding {
#ifndef NDEBUG
    Scheduler* scheduler_{};
#endif

public:
    Scheduler& get()
    {
        Scheduler& scheduler = Scheduler::current();
#ifndef NDEBUG
        if (!scheduler_) {
            scheduler_ = &scheduler;
        }
        assert(scheduler_ == &scheduler && "memoria::fibers: primitive used from two schedulers");
#endif
        return scheduler;
    }
};

}

// A fiber mutex. Waiters acquire it in FIFO order: unlock() hands the mutex
// to the first waiter, so the unlocking fiber can't take it back before the
// waiter runs. Not recursive. All users must run on one scheduler.
// Meets the Lockable requirements (std::unique_lock, std::lock_guard).
class mutex {
    FiberContext* owner_{};
    detail::WaitQueue waiters_;
    detail::SchedulerBinding scheduler_;

public:
    mutex() noexcept = default;
    mutex(const mutex&) = delete;
    mutex& operator=(const mutex&) = delete;

    ~mutex() noexcept {
        assert(owner_ == nullptr && waiters_.empty());
    }

    void lock()
    {
        Scheduler& scheduler = scheduler_.get();
        FiberContext* self = scheduler.running();
        assert(owner_ != self && "memoria::fibers::mutex is not recursive");

        if (!owner_) {
            owner_ = self;
            return;
        }

        waiters_.push_back(self);
        scheduler.suspend("mutex");
        assert(owner_ == self);
    }

    bool try_lock()
    {
        Scheduler& scheduler = scheduler_.get();
        if (!owner_) {
            owner_ = scheduler.running();
            return true;
        }
        return false;
    }

    void unlock()
    {
        Scheduler& scheduler = scheduler_.get();
        assert(owner_ == scheduler.running() && "memoria::fibers::mutex unlocked by a fiber that does not own it");

        if (waiters_.empty()) {
            owner_ = nullptr;
        }
        else {
            owner_ = waiters_.pop_front();
            scheduler.resume(owner_);
        }
    }

    // The owning context or nullptr, for introspection and assertions.
    const FiberContext* owner() const noexcept {return owner_;}
};

}
