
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


#include <memoria/reactor/linux/linux_io_poller.hpp>
#include <memoria/core/memory/ptr_cast.hpp>
#include <memoria/core/tools/perror.hpp>
#include <memoria/reactor/reactor.hpp>

#include "linux_io_messages.hpp"

#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <fcntl.h>
#include <string.h>
#include <stdint.h>

#include <cstring>



namespace memoria {
namespace reactor {

int io_setup(unsigned nr, aio_context_t *ctxp)
{
    return syscall(__NR_io_setup, nr, ctxp);
}    
    
int io_destroy(aio_context_t ctx) 
{
    return syscall(__NR_io_destroy, ctx);
}

int io_submit(aio_context_t ctx, long nr,  struct iocb **iocbpp) 
{
    return syscall(__NR_io_submit, ctx, nr, iocbpp);
}

int io_getevents(aio_context_t ctx, long min_nr, long max_nr, struct io_event *events, struct timespec *timeout)
{
    return syscall(__NR_io_getevents, ctx, min_nr, max_nr, events, timeout);
}    

void assert_ok(int result, const char* msg)
{
    if (result < 0)
    {
        std::cout << msg << " -- " << strerror(errno) << std::endl;
        std::terminate();
    }
}

IOPoller::IOPoller(int cpu, IOBuffer& buffer):
    cpu_(cpu), buffer_(buffer)
{
    int result = io_setup(BATCH_SIZE, &aio_context_);
    if (result < 0)
    {
        std::cout << "Can't initialize file AIO subsystem: " << result << std::endl;
        std::terminate();
    }
    
    epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
    
    assert_ok(epoll_fd_, "Can't initialize file EPOLL subsystem");
    
    event_fd_ = eventfd(0, EFD_NONBLOCK); //
    
    assert_ok(event_fd_, "Can't initialize file EVENTFD subsystem");
    
    // Readable when AIO completes. Not EPOLLOUT: an eventfd is always
    // writable, and the event would end every idle sleep at once.
    epoll_event ev0 = tools::make_zeroed<epoll_event>();
    ev0.events = EPOLLIN;
    ev0.data.ptr = &event_fd_;
    
    assert_ok(
        epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, event_fd_, &ev0),
        "Can't configure EPOLLFD"
    );

    wake_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    assert_ok(wake_fd_, "Can't create the reactor's wake-up eventfd");

    epoll_event ev1 = tools::make_zeroed<epoll_event>();
    ev1.events = EPOLLIN;
    ev1.data.ptr = &wake_fd_;
    assert_ok(epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wake_fd_, &ev1), "Can't add the wake-up eventfd to the epoll set");

    if (auto ring = io::IoRing::make(256)) {
        ring_ = std::move(*ring);
        epoll_event ev2 = tools::make_zeroed<epoll_event>();
        ev2.events = EPOLLIN;
        ev2.data.ptr = ring_.get();
        assert_ok(epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, ring_->event_fd(), &ev2), "Can't add the io_uring's eventfd to the epoll set");
    }
}

IOPoller::~IOPoller() 
{
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, event_fd_, nullptr) == -1) 
    {
        tools::report_perror(SBuf() << "Can't stop watching eventfd events");
    }
    
    ::close(event_fd_);
    (void)epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, wake_fd_, nullptr);
    ::close(wake_fd_);
    if (ring_) {
        (void)epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, ring_->event_fd(), nullptr);
        ring_.reset();
    }
    
    if (io_destroy(aio_context_) < 0) {
        tools::report_perror(SBuf() << "Can't stop watching file AIO events");
    }
    
    ::close(epoll_fd_);    // M-R5: it leaked, one per reactor
}

void IOPoller::poll(int timeout)
{
    int buffer_capacity = buffer_.capacity_i();
    if (buffer_capacity > 0)
    {
        epoll_event eevents[BATCH_SIZE];
        
        // The thread's signal mask stays: programs block SIGINT and SIGTERM
        // in the reactors' threads and take them with sigtimedwait (an empty
        // mask here would let their default action end the process).
        int max_events = std::min(buffer_capacity, (int)BATCH_SIZE);
        int epoll_result = epoll_wait(epoll_fd_, eevents, max_events, timeout);
        
        if (epoll_result >= 0) {
            dispatch(eevents, epoll_result, buffer_capacity);
        }
        else if (errno != EINTR) {
            std::cout << "epoll_pwait failed: " << epoll_result << ": " << strerror(errno) << std::endl;
            std::terminate();
        }
    }
}

int IOPoller::wait(int64_t timeout_ns)
{
    int buffer_capacity = buffer_.capacity_i();
    if (buffer_capacity <= 0) {
        return 0;
    }
    epoll_event eevents[BATCH_SIZE];
    timespec ts{};
    if (timeout_ns >= 0) {
        ts.tv_sec = static_cast<time_t>(timeout_ns / 1'000'000'000);
        ts.tv_nsec = static_cast<long>(timeout_ns % 1'000'000'000);
    }
    int max_events = std::min(buffer_capacity, (int)BATCH_SIZE);
    // The thread's signal mask stays, as in poll().
    int n = epoll_pwait2(epoll_fd_, eevents, max_events, timeout_ns >= 0 ? &ts : nullptr, nullptr);
    if (n < 0) {
        if (errno != EINTR) {
            std::cout << "epoll_pwait2 failed: " << strerror(errno) << std::endl;
            std::terminate();
        }
        return 0;
    }
    return dispatch(eevents, n, buffer_capacity);
}

int IOPoller::dispatch(const epoll_event* eevents, int n, int buffer_capacity)
{
    int events = 0;
    for (int c = 0; c < n; c++)
    {
        if (eevents[c].data.ptr == &wake_fd_) {
            eventfd_t value;
            (void)::eventfd_read(wake_fd_, &value);
        }
        else if (ring_ && eevents[c].data.ptr == ring_.get())
        {
            // Completions resume the fibers waiting for them.
            events++;
            ring_->drain_event_fd();
            ring_->reap(false);
        }
        else if (eevents[c].data.ptr == &event_fd_)
        {
            events++;
            if (uint64_t completed = read_eventfd()) {
                int taken = poll_file_events(buffer_capacity, n - 1);
                // What the buffer had no room for: counted again, so the
                // eventfd stays readable for it.
                if (static_cast<uint64_t>(taken) < completed) {
                    (void)::eventfd_write(event_fd_, completed - static_cast<uint64_t>(taken));
                }
            }
        }
        else if (eevents[c].data.ptr)
        {
            events++;
            EPollIOMessage* msg = reinterpret_cast<EPollIOMessage*>(eevents[c].data.ptr);
            msg->on_receive(eevents[c]);
            buffer_.push_front(msg);
        }
    }
    return events;
}

int IOPoller::poll_file_events(int buffer_capacity, int other_events)
{
    struct io_event events[BATCH_SIZE];

    int max_events = std::min(buffer_capacity - other_events, (int)BATCH_SIZE);
    if (max_events <= 0) {
        return 0;
    }
    
    timespec timeout{0, 0};
    int e_num;
    // A signal handled by the process interrupts the call: asked again. The
    // call is the raw syscall (-1 and errno; M-R5: it compared with -EINTR,
    // libaio's convention).
    do {
        e_num = io_getevents(aio_context_, 1, max_events, events, &timeout);
    } while (e_num < 0 && errno == EINTR);
    
    if (e_num >= 0)
    {
        for (int c = 0; c < e_num; c++)
        {
            FileIOMessage* msg = reinterpret_cast<FileIOMessage*>((void*)events[c].data);
            msg->process();
            msg->report(&events[c]);
            buffer_.push_front(msg);
        }
        return e_num;
    }
    else {
        panic("io_getevents failed: {}", std::strerror(errno));
    }
}
    
uint64_t IOPoller::read_eventfd()
{
    // Level-triggered: a counter never read kept every epoll_wait returning
    // at once after the first AIO completion.
    eventfd_t value{};
    if (::eventfd_read(event_fd_, &value) == 0) {
        return value;
    }
    if (errno == EAGAIN) {
        return 0;
    }
    tools::report_perror(SBuf() << "Can't read the AIO eventfd's counter. Aborting. ");
    std::terminate();
}

}}
