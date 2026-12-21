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


// A mutex its owner may lock again (a SWMR store's writer and history
// locks, held across I/O that suspends). Owned by a context: a fiber, or the
// thread's main context; FIFO hand-off as mutex's.
class recursive_mutex {
    FiberContext* owner_{};
    size_t depth_{};
    detail::WaitQueue waiters_;
    detail::SchedulerBinding scheduler_;

public:
    recursive_mutex() noexcept = default;
    recursive_mutex(const recursive_mutex&) = delete;
    recursive_mutex& operator=(const recursive_mutex&) = delete;

    ~recursive_mutex() noexcept {
        assert(owner_ == nullptr && waiters_.empty());
    }

    void lock()
    {
        Scheduler& scheduler = scheduler_.get();
        FiberContext* self = scheduler.running();
        if (owner_ == self) {
            depth_++;
            return;
        }
        if (!owner_) {
            owner_ = self;
            depth_ = 1;
            return;
        }
        waiters_.push_back(self);
        scheduler.suspend("recursive mutex");
        assert(owner_ == self && depth_ == 1);
    }

    bool try_lock()
    {
        Scheduler& scheduler = scheduler_.get();
        FiberContext* self = scheduler.running();
        if (owner_ == self) {
            depth_++;
            return true;
        }
        if (!owner_) {
            owner_ = self;
            depth_ = 1;
            return true;
        }
        return false;
    }

    void unlock()
    {
        Scheduler& scheduler = scheduler_.get();
        if (owner_ != scheduler.running()) {
            panic("memoria::fibers::recursive_mutex unlocked by a context that does not own it");
        }
        if (--depth_ > 0) {
            return;
        }
        if (waiters_.empty()) {
            owner_ = nullptr;
        }
        else {
            owner_ = waiters_.pop_front();
            depth_ = 1;
            scheduler.resume(owner_);
        }
    }

    // Whether the running context holds it.
    bool held() const noexcept {
        Scheduler* scheduler = Scheduler::current_if_any();
        return scheduler && owner_ && owner_ == scheduler->running();
    }

    // The running context takes over a lock another context holds once (a
    // lock that belongs to an object handed between fibers: a SWMR writer
    // committed by a fiber other than the one that began it). Held deeper,
    // the owner is inside a call under it: a programming error.
    void adopt() noexcept
    {
        FiberContext* self = scheduler_.get().running();
        if (owner_ == self) {
            return;
        }
        if (!owner_ || depth_ != 1) {
            panic("memoria::fibers::recursive_mutex adopted while {}",
                owner_ ? "its owner is inside a call under it" : "nobody holds it");
        }
        owner_ = self;
    }

    const FiberContext* owner() const noexcept {return owner_;}
};


// Contexts waiting for a state to change, without a mutex: fibers of one
// thread switch only where they block, so a state checked and then waited on
// can't change in between. The one who changes the state calls notify_all().
//
//     while (block_is_loading()) { list.wait("block load"); }
class wait_list {
    detail::WaitQueue waiters_;
    detail::SchedulerBinding scheduler_;

public:
    wait_list() noexcept = default;
    wait_list(const wait_list&) = delete;
    wait_list& operator=(const wait_list&) = delete;

    ~wait_list() noexcept {
        assert(waiters_.empty());
    }

    // Blocks the running context until a notify_all().
    void wait(const char* reason)
    {
        Scheduler& scheduler = scheduler_.get();
        waiters_.push_back(scheduler.running());
        scheduler.suspend(reason);
    }

    void notify_all()
    {
        if (waiters_.empty()) {
            return;
        }
        Scheduler& scheduler = scheduler_.get();
        while (!waiters_.empty()) {
            scheduler.resume(waiters_.pop_front());
        }
    }

    bool empty() const noexcept {return waiters_.empty();}
};

}
