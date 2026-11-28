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

#include <cstddef>

namespace memoria::fibers {

// A single-use countdown, shaped after std::latch. All users must run on one
// scheduler.
class latch {
    std::ptrdiff_t count_;
    detail::WaitQueue waiters_;
    detail::SchedulerBinding scheduler_;

public:
    explicit latch(std::ptrdiff_t count) noexcept:
        count_(count)
    {
        assert(count >= 0);
    }

    latch(const latch&) = delete;
    latch& operator=(const latch&) = delete;

    ~latch() noexcept {
        assert(waiters_.empty());
    }

    void count_down(std::ptrdiff_t n = 1)
    {
        assert(n >= 0 && n <= count_);
        count_ -= n;

        if (count_ == 0 && !waiters_.empty())
        {
            Scheduler& scheduler = scheduler_.get();
            while (!waiters_.empty()) {
                scheduler.resume(waiters_.pop_front());
            }
        }
    }

    bool try_wait() const noexcept {
        return count_ == 0;
    }

    void wait()
    {
        if (count_ > 0)
        {
            Scheduler& scheduler = scheduler_.get();
            waiters_.push_back(scheduler.running());
            scheduler.suspend("latch");
        }
    }

    void arrive_and_wait(std::ptrdiff_t n = 1)
    {
        count_down(n);
        wait();
    }
};

}
