
// Copyright 2017 Victor Smirnov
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

#include "linux/linux_timer.hpp"

#include <memoria/core/tools/pimpl_base.hpp>

#include <limits>

namespace memoria {
namespace reactor {

using TimerFn = std::function<void(void)>;

class TimerImpl;

class Timer: public PimplBase<TimerImpl> {
    using Base = PimplBase<TimerImpl>;
public:
    using TimeUnit = std::chrono::milliseconds;

    MMA_PIMPL_DECLARE_DEFAULT_FUNCTIONS(Timer)

    // Runs fn in a new fiber of the calling reactor after start_after (0: at
    // once), then every repeat_after, count times; firings missed while the
    // reactor was busy run fn as many times, in one fiber. The fiber keeps fn
    // alive: the timer may be destroyed while fn runs. INVALID_ARGUMENT for a
    // negative time, or a repeat of 0 with count > 1. ErrorCode::IO if the timerfd can't be
    // set up.
    [[nodiscard]] static Expected<Timer> schedule(TimeUnit start_after, TimeUnit repeat_after, uint64_t count, TimerFn fn);

    [[nodiscard]] static Expected<Timer> schedule(TimeUnit start_after, TimeUnit repeat_after, TimerFn fn) {
        return Timer::schedule(start_after, repeat_after, std::numeric_limits<uint64_t>::max(), fn);
    }

    [[nodiscard]] static Expected<Timer> schedule(TimeUnit repeat_after, uint64_t count, TimerFn fn) {
        return Timer::schedule(repeat_after, repeat_after, count, fn);
    }

    [[nodiscard]] static Expected<Timer> schedule(TimeUnit repeat_after, TimerFn fn) {
        return Timer::schedule(repeat_after, repeat_after, std::numeric_limits<uint64_t>::max(), fn);
    }

    [[nodiscard]] static Expected<Timer> schedule_one(TimeUnit start_after, TimerFn fn) {
        return Timer::schedule(start_after, start_after, 1, fn);
    }

    bool is_running() const;
    void cancel();
};

}}
