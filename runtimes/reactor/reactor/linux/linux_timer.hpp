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

#include <memoria/core/construct.hpp>
#include <memoria/core/tools/bzero_struct.hpp>
#include <memoria/reactor/message/fiber_io_message.hpp>
#include <memoria/reactor/timer.hpp>
#include <memoria/reactor/linux/linux_io_poller.hpp>
#include <memoria/reactor/reactor.hpp>

#include <memoria/fibers/fiber.hpp>


#include "linux_io_messages.hpp"


#include <memory>

namespace memoria {
namespace reactor {


// Made by make_local_shared_init() (core/construct.hpp): the epoll
// registration points at epoll_message_.
class TimerImpl {
    friend struct memoria::Construct;

    int timer_fd_{-1};
    // Shared with the fibers that run it: the timer may be destroyed while
    // one does (M-R4: the fiber called it through `this`).
    std::shared_ptr<TimerFn> timer_fn_;

    TimerMessage epoll_message_;

    bool stopped_{false};
    bool registered_{false};

    uint64_t count_;

    TimerImpl(Error& err, Timer::TimeUnit start_after, Timer::TimeUnit repeat_after, uint64_t count, TimerFn fn);

    Expected<void> start(Timer::TimeUnit start_after, Timer::TimeUnit repeat_after);

public:
    ~TimerImpl() noexcept;

    void cancel();

    bool is_running() const {
        return !stopped_;
    }

    void on_firing(uint64_t firing_times);
};

}}
