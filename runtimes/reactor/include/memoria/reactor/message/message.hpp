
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

#include <memoria/core/memory/shared_ptr.hpp>
#include <memoria/core/tools/type_name.hpp>

#include <memoria/fibers/context.hpp>


#include <exception>
#include <string>

namespace memoria {
namespace reactor {

using FiberContext = fibers::FiberContext;

// Runs a message's function. TEMPORARY: the function may still throw (tests,
// the layers not yet converted, docs/error-model.md); in code built with
// exceptions what it throws goes to `exception`, and the sender rethrows it.
// A function that reports failures returns an Expected, which travels back
// as the message's result.
template <typename Fn>
void run_capturing(std::exception_ptr& exception, Fn&& fn) noexcept
{
#if __cpp_exceptions
    try {
        std::forward<Fn>(fn)();
    }
    catch (...) {
        exception = std::current_exception();
    }
#else
    std::forward<Fn>(fn)();
#endif
}


class Message {
protected:

    int cpu_;

    bool one_way_: 1;
    bool return_: 1;
    //bool ow_chainable_: 1;
    bool run_in_fiber_: 1;

    void* data_{};

    std::exception_ptr exception_;

    // The next message in a reactor's overflow list for one destination
    // (Outgoing), or in a CPU's queue of messages from threads that are not
    // reactors (ThreadInbox); see inbox.hpp. Or in a reactor's list of tasks
    // for a shared queue (SharedOutgoing, shared_queue.hpp). A message is in
    // one list or queue at a time.
    Message* next_out_{};

    friend class Outgoing;
    friend class ThreadInbox;
    friend class SharedQueue;
    friend class SharedOutgoing;

public:
    Message(int cpu, bool one_way):
        cpu_(cpu),
        one_way_(one_way),
        return_(false),
        run_in_fiber_(false)
    {}

    virtual ~Message() noexcept {}

    int cpu() const {return cpu_;}
    
    bool is_one_way() const {return one_way_;}
    bool is_return() const {return return_;}
    bool is_exception() const {return exception_ != nullptr;}
    //bool is_ow_chainable() const {return ow_chainable_;}
    bool is_run_in_fiber() const {return run_in_fiber_;}

    void* data() const {return data_;}
    
    void set_data(void* custom_data) {data_ = custom_data;}
    
    void rethrow() const {
        std::rethrow_exception(exception_);
    }
    
    virtual void process() noexcept = 0;
    virtual void finish() = 0;

    // Called by the reactor that processed a one-way message, after
    // process(). A message that owns itself deletes itself here; one whose
    // sender keeps it (Application::run's) does nothing. The message was
    // allocated on the sender's CPU, so the delete is a remote free when the
    // two CPUs differ.
    virtual void dispose() noexcept {}

    // A message that will never be processed: it was left in the queue of a
    // CPU whose event loop ended, or dropped from an overflow list to such a
    // CPU (M-R20, M-R14's open item: it was never disposed). A one-way
    // message is disposed; a call's message is its sender's. A message whose
    // work must happen anyway (a CPU task: a deletion) does it here, on the
    // thread that finds it.
    virtual void undelivered() noexcept
    {
        if (one_way_) {
            dispose();
        }
    }

    virtual std::string describe() = 0;
};


class DummyMessage: public Message {
public:
    DummyMessage(int cpu, bool one_way):
        Message(cpu, one_way)
    {}

    virtual void process() noexcept {}
    virtual void finish() {}

    virtual void dispose() noexcept {
        if (one_way_) {
            delete this;
        }
    }

    virtual std::string describe() {
        return "DummyMessage";
    };

    static DummyMessage* make_instance(int cpu);
};


}}
