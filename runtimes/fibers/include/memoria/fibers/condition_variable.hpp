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

#include <memoria/fibers/mutex.hpp>

#include <chrono>
#include <concepts>
#include <condition_variable>
#include <mutex>

namespace memoria::fibers {

using std::cv_status;

// A condition variable for fibers::mutex. notify_one() wakes the longest
// waiting fiber. There are no spurious wakeups, but the predicate overloads
// are still the ones to use. All users must run on one scheduler.
class condition_variable {
    detail::WaitQueue waiters_;
    detail::SchedulerBinding scheduler_;

public:
    condition_variable() noexcept = default;
    condition_variable(const condition_variable&) = delete;
    condition_variable& operator=(const condition_variable&) = delete;

    ~condition_variable() noexcept {
        assert(waiters_.empty());
    }

    void notify_one() noexcept
    {
        if (!waiters_.empty()) {
            scheduler_.get().resume(waiters_.pop_front());
        }
    }

    void notify_all() noexcept
    {
        if (!waiters_.empty())
        {
            Scheduler& scheduler = scheduler_.get();
            while (!waiters_.empty()) {
                scheduler.resume(waiters_.pop_front());
            }
        }
    }

    void wait(std::unique_lock<mutex>& lock)
    {
        assert(lock.owns_lock());
        Scheduler& scheduler = scheduler_.get();

        waiters_.push_back(scheduler.running());
        lock.unlock();
        scheduler.suspend("condition_variable");
        lock.lock();
    }

    template <std::predicate Predicate>
    void wait(std::unique_lock<mutex>& lock, Predicate pred)
    {
        while (!pred()) {
            wait(lock);
        }
    }

    cv_status wait_until(std::unique_lock<mutex>& lock, std::chrono::steady_clock::time_point deadline)
    {
        assert(lock.owns_lock());
        Scheduler& scheduler = scheduler_.get();

        waiters_.push_back(scheduler.running());
        lock.unlock();
        bool timed_out = scheduler.suspend_until(deadline, "condition_variable");
        lock.lock();

        return timed_out ? cv_status::timeout : cv_status::no_timeout;
    }

    template <typename Clock, typename Duration>
    cv_status wait_until(std::unique_lock<mutex>& lock, const std::chrono::time_point<Clock, Duration>& deadline)
    {
        if constexpr (std::same_as<Clock, std::chrono::steady_clock>) {
            return wait_until(lock, std::chrono::time_point_cast<std::chrono::steady_clock::duration>(deadline));
        }
        else {
            return wait_until(lock, std::chrono::steady_clock::now() + (deadline - Clock::now()));
        }
    }

    template <typename Clock, typename Duration, std::predicate Predicate>
    bool wait_until(std::unique_lock<mutex>& lock, const std::chrono::time_point<Clock, Duration>& deadline, Predicate pred)
    {
        while (!pred()) {
            if (wait_until(lock, deadline) == cv_status::timeout) {
                return pred();
            }
        }
        return true;
    }

    template <typename Rep, typename Period>
    cv_status wait_for(std::unique_lock<mutex>& lock, const std::chrono::duration<Rep, Period>& duration)
    {
        return wait_until(lock, std::chrono::steady_clock::now() + std::chrono::ceil<std::chrono::steady_clock::duration>(duration));
    }

    template <typename Rep, typename Period, std::predicate Predicate>
    bool wait_for(std::unique_lock<mutex>& lock, const std::chrono::duration<Rep, Period>& duration, Predicate pred)
    {
        return wait_until(
            lock,
            std::chrono::steady_clock::now() + std::chrono::ceil<std::chrono::steady_clock::duration>(duration),
            std::move(pred)
        );
    }
};

}
