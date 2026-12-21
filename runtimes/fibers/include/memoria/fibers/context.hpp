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

#include <memoria/fibers/detail/intrusive_list.hpp>
#include <memoria/fibers/stack.hpp>

#include <memoria/core/error.hpp>

#include <chrono>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace memoria::fibers {

class Scheduler;
class FiberContext;

// Fiber identity. The value 0 means "no fiber". Ids are unique per process.
enum class FiberId : std::uint64_t {};

enum class FiberState : std::uint8_t {
    READY,      // in the ready queue
    RUNNING,    // the scheduler's current context
    BLOCKED,    // waiting for resume() or a timer
    FINISHED    // its function returned; waiting to be released
};

std::string_view to_string(FiberState state) noexcept;

namespace detail {

// A context is in at most one queue at a time: the ready queue, or the wait
// queue of the primitive it is blocked on.
struct QueueHook: ListNode {};

// Every live context of a scheduler is in its registry.
struct RegistryHook: ListNode {};

using WaitQueue = List<FiberContext, QueueHook>;
using Registry  = List<FiberContext, RegistryHook>;

using TimerQueue = std::multimap<std::chrono::steady_clock::time_point, FiberContext*>;

// What a wakeup from another thread reaches a scheduler through: it outlives
// a scheduler that leaks blocked fibers (M-R20, M-R14's open item: a future
// completed after its scheduler was destroyed woke freed memory). `scheduler`
// is null once the scheduler is gone; a wakeup then finds a leaked fiber and
// does nothing.
struct Lifeline {
    std::mutex mutex;
    Scheduler* scheduler;
};

// The two words of the C++ ABI's per-thread exception state
// (__cxa_eh_globals in libsupc++ and libc++abi): the chain of caught
// exceptions and the uncaught exception count. Saved per fiber.
//
// TEMPORARY: needed while code that runs in fibers still throws (tests, the
// layers not yet converted to Expected, docs/error-model.md). It can go, with
// the swap in Scheduler::switch_to(), once nothing throws inside a fiber.
struct EhGlobals {
    void* caught_exceptions{};
    unsigned int uncaught_exceptions{};
};

// TEMPORARY: an exception that escaped a fiber's function, with its what()
// for the report of a detached fiber (FiberContext::set_exception()).
struct EscapedException {
    std::exception_ptr exception;
    std::string what;
};

}

// The control block of a fiber, or of a thread's main context.
//
// A fiber's control block lives at the top of the fiber's own stack. It is
// reference counted (not atomically: it never leaves its scheduler's thread).
// The fiber handle holds one reference and the running fiber holds one.
class FiberContext: public detail::QueueHook, public detail::RegistryHook {
public:
    FiberContext(const FiberContext&) = delete;
    FiberContext& operator=(const FiberContext&) = delete;

    FiberId id() const noexcept {return id_;}
    const std::string& name() const noexcept {return name_;}
    FiberState state() const noexcept {return state_;}
    Scheduler* scheduler() const noexcept {return scheduler_;}
    bool is_main() const noexcept {return !stack_;}

    // What the context waits for while BLOCKED, for introspection. A static
    // string or nullptr.
    const char* wait_reason() const noexcept {return wait_reason_;}

    std::size_t stack_size() const noexcept {return stack_.usable_size();}
    const Stack& stack() const noexcept {return stack_;}

    // Bytes between the stack top and the stack pointer saved at the last
    // switch. Zero for the running context and the main context.
    std::size_t stack_depth() const noexcept;

protected:
    FiberContext(Scheduler* scheduler, std::string_view name);
    virtual ~FiberContext() noexcept;

    // The fiber's function. Not called for a main context. A failure is
    // stored with set_error(); nothing may escape it.
    virtual void run() noexcept = 0;

    void set_error(Error&& error) noexcept {error_ = std::move(error);}

    // TEMPORARY: an exception that escaped the fiber's function, caught by
    // FiberImpl::run() in code built with exceptions. join() rethrows it.
    void set_exception(std::exception_ptr exception, const char* what);

private:
    friend class Scheduler;
    friend class fiber_base;
    friend struct FiberEntry;

    void* sp_{};                    // saved stack pointer while not RUNNING
    Stack stack_;                   // empty for a main context
    Scheduler* scheduler_;
    detail::Lifeline* lifeline_;    // the scheduler's, for wakeups from other threads
    FiberId id_;
    FiberState state_{FiberState::READY};
    bool detached_{false};
    bool timed_out_{false};
    std::uint32_t refs_{1};
    const char* wait_reason_{};
    std::string name_;

    // What the fiber's function returned, if it failed.
    Error error_;

    // TEMPORARY: see set_exception(). Null unless an exception escaped, so
    // the normal path pays one pointer.
    std::unique_ptr<detail::EscapedException> escaped_;

    bool failed() const noexcept {
        return !error_.empty() || escaped_;
    }

    detail::WaitQueue joiners_;
    std::optional<detail::TimerQueue::iterator> timer_;

    detail::EhGlobals eh_globals_{};

    // Sanitizer bookkeeping, unused when sanitizers are off.
    void* asan_fake_stack_{};
    const void* asan_stack_bottom_{};
    std::size_t asan_stack_size_{};
    void* tsan_fiber_{};
};

}
