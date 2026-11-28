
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


#include <memoria/reactor/reactor.hpp>


#include "linux_timer.hpp"
#include "linux_fd.hpp"

#include <sys/timerfd.h>


namespace memoria {
namespace reactor {


TimerImpl::TimerImpl(Error& err, Timer::TimeUnit start_after, Timer::TimeUnit repeat_after, uint64_t count, TimerFn timer_fn):
    timer_fn_(timer_fn),
    epoll_message_(engine().cpu(), -1, this),
    count_(count)
{
    MEMORIA_CTOR_TRY_VOID(err, start(start_after, repeat_after));
}

Expected<void> TimerImpl::start(Timer::TimeUnit start_after, Timer::TimeUnit repeat_after)
{
    timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    if (timer_fd_ < 0) {
        int err = errno;
        return make_io_error(err, "can't create a timerfd");
    }
    epoll_message_.set_fd(timer_fd_);

    itimerspec ts = tools::make_zeroed<itimerspec>();

    ts.it_interval.tv_sec   = repeat_after.count() / 1000;
    ts.it_interval.tv_nsec  = (repeat_after.count() % 1000) * 1000000;

    ts.it_value.tv_sec  = start_after.count() / 1000;
    ts.it_value.tv_nsec = (start_after.count() % 1000) * 1000000;

    if (timerfd_settime(timer_fd_, 0, &ts, nullptr) < 0) {
        int err = errno;
        return make_io_error(err, "can't set timerfd {}", timer_fd_);
    }

    MEMORIA_TRY_VOID_CONTEXT(epoll_add(timer_fd_, EPOLLIN, &epoll_message_), "timer {}", timer_fd_);
    registered_ = true;

    return {};
}

TimerImpl::~TimerImpl() noexcept
{
    cancel();
}

// Removing a registered timerfd from the epoll set fails only for a
// programming error, so cancel() can't fail.
void TimerImpl::cancel()
{
    if (!stopped_)
    {
        stopped_ = true;
        if (registered_)
        {
            registered_ = false;
            if (auto removed = epoll_remove(timer_fd_); !removed) {
                panic("timer {}: {}", timer_fd_, removed.error());
            }
            engine().drain_pending_io_events(&epoll_message_);
        }

        if (timer_fd_ >= 0) {
            ::close(std::exchange(timer_fd_, -1));
        }
    }
}


void TimerImpl::on_firing(uint64_t fired_times)
{
    if (!stopped_ && (count_ > 0))
    {
        fibers::fiber([&]{
            timer_fn_();
        }).detach();

        if (fired_times <= count_) {
            count_ -= fired_times;
        }
        else {
            count_ = 0;
        }

        if (count_ == 0) {
            cancel();
        }
    }
}

}}
