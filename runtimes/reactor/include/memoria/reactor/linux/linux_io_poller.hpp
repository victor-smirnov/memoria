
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

#include "linux_smp.hpp"
#include "../message/message.hpp"
#include "../ring_buffer.hpp"

#include <memoria/core/io/io_ring.hpp>

#include <memory>
#include <thread>
#include <chrono>

#include <linux/aio_abi.h>

#include <cstdint>

struct epoll_event;


namespace memoria {
namespace reactor {

int io_setup(unsigned nr, aio_context_t *ctxp);
int io_destroy(aio_context_t ctx);
int io_submit(aio_context_t ctx, long nr,  struct iocb **iocbpp); 

using IOBuffer = RingBuffer<Message*>;


class IOPoller {
    
    static constexpr int BATCH_SIZE = 128;
    
    int epoll_fd_{};
    int event_fd_{};
    // Written by a wake-up of the CPU (WakeWord): ends wait().
    int wake_fd_{};
    
    aio_context_t aio_context_{};

    // The thread's io_uring (docs/swmr-aio-design.md, S5 D3): its eventfd is
    // in the epoll set, its completions are delivered in dispatch(). Null
    // where the kernel refuses one (file I/O is synchronous there).
    std::unique_ptr<io::IoRing> ring_;

    const int cpu_;
    IOBuffer& buffer_;

public:
    IOPoller(int cpu, IOBuffer& buffer);
    
    ~IOPoller();
    
    void poll(int timeout);

    // Sleeps until an event of the epoll set, a wake-up (wake_fd()), or
    // `timeout_ns` (negative: none). The events go to the buffer as poll()'s
    // do. Returns the events (the wake-up's not counted).
    int wait(int64_t timeout_ns);
    
    int epoll_fd() const {return epoll_fd_;}
    int event_fd() const {return event_fd_;}
    int wake_fd() const {return wake_fd_;}

    
    aio_context_t aio_context() const {return aio_context_;}

    io::IoRing* ring() noexcept {return ring_.get();}

private:
    int poll_file_events(int buffer_capacity, int other_events);
    int dispatch(const ::epoll_event* events, int n, int buffer_capacity);
    
    // The AIO completions the eventfd counted, its counter cleared.
    uint64_t read_eventfd();
};
    
}}
