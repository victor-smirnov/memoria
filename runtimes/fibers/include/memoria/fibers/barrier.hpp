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

// A cyclic barrier for `count` fibers. wait() blocks until `count` fibers
// have called it, then releases them all and starts the next generation. It
// returns true in exactly one fiber of each generation, the last to arrive.
// All users must run on one scheduler.
class barrier {
    std::size_t count_;
    std::size_t remaining_;
    detail::WaitQueue waiters_;
    detail::SchedulerBinding scheduler_;

public:
    explicit barrier(std::size_t count):
        count_(count), remaining_(count)
    {
        if (count == 0) {
            panic("memoria::fibers::barrier: count must be positive");
        }
    }

    barrier(const barrier&) = delete;
    barrier& operator=(const barrier&) = delete;

    ~barrier() noexcept {
        assert(waiters_.empty());
    }

    bool wait()
    {
        Scheduler& scheduler = scheduler_.get();

        if (--remaining_ == 0)
        {
            remaining_ = count_;
            while (!waiters_.empty()) {
                scheduler.resume(waiters_.pop_front());
            }
            return true;
        }

        waiters_.push_back(scheduler.running());
        scheduler.suspend("barrier");
        return false;
    }
};

}
