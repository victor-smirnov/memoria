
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


#include <memoria/reactor/message/fiber_io_message.hpp>
#include <memoria/reactor/reactor.hpp>

#include "linux_io_messages.hpp"
#include "linux_timer.hpp"

#include <boost/assert.hpp>

#include <algorithm>
#include <iostream>

namespace memoria {
namespace reactor {


void SocketIOMessage::finish()
{
    wake_all();
}

void SocketIOMessage::wake_all()
{
    FiberContext* waiters[MAX_WAITERS];
    std::copy(std::begin(waiters_), std::end(waiters_), std::begin(waiters));
    std::fill(std::begin(waiters_), std::end(waiters_), nullptr);
    for (auto* ctx: waiters) {
        if (ctx) {
            engine().resume_fiber(ctx);
        }
    }
}    




void SocketIOMessage::wait_for()
{
    reset();

    auto* ctx = engine().running_fiber();
    auto slot = std::find(std::begin(waiters_), std::end(waiters_), nullptr);
    if (slot == std::end(waiters_)) {
        std::cout << "More than " << MAX_WAITERS << " fibers wait on " << describe() << ". Aborting." << std::endl;
        std::terminate();
    }
    *slot = ctx;
    engine().suspend_fiber(id_);

    // FIXME: Currently we use only read() == 0 for closed connection indication
    //connection_closed_ = connection_closed_ || (flags_ & ~(EPOLLRDHUP | EPOLLHUP | EPOLLERR));
}


void TimerMessage::finish()
{
    timer_->on_firing(fired_times_);
}

void TimerMessage::on_receive(const epoll_event& event)
{
    // A spurious readiness reads nothing (EAGAIN): no firings (M-R4: the
    // count was read uninitialised).
    uint64_t counts = 0;
    ssize_t rr = ::read(fd_, &counts, sizeof (counts));
    fired_times_ = rr == static_cast<ssize_t>(sizeof(counts)) ? counts : 0;
}
    
}}
