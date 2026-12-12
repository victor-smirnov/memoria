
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


#include "linux/linux_timer.hpp"


#include <memoria/reactor/reactor.hpp>


namespace memoria {
namespace reactor {

Expected<Timer> Timer::schedule(TimeUnit start_after, TimeUnit repeat_after, uint64_t count, TimerFn fn)
{
    // M-R4: a negative time made timerfd_settime() fail as an I/O error, and
    // a repeat of 0 disarmed the timer after its first firing.
    if (start_after < TimeUnit::zero() || repeat_after < TimeUnit::zero()) {
        return make_error(ErrorCode::INVALID_ARGUMENT,
            "a timer starts after {} ms and repeats after {} ms: neither may be negative",
            start_after.count(), repeat_after.count()
        );
    }
    if (repeat_after == TimeUnit::zero() && count > 1) {
        return make_error(ErrorCode::INVALID_ARGUMENT,
            "a timer that fires {} times repeats after 0 ms: a repeating timer needs a period", count
        );
    }
    LOGOS_TRY(auto impl, make_local_shared_init<TimerImpl>(start_after, repeat_after, count, fn));
    return Timer(std::move(impl));
}


bool Timer::is_running() const {
    return this->ptr_->is_running();
}

void Timer::cancel() {
    return this->ptr_->cancel();
}


}}
