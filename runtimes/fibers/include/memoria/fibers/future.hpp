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

#include <memoria/fibers/fiber.hpp>

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

namespace memoria::fibers {

namespace detail {

// The state shared by a promise and its future. Unlike the other fiber
// primitives it is thread-safe: the promise may be satisfied from any thread,
// and the waiting fiber is woken through its scheduler.
template <typename T>
class FutureState {
    std::mutex mutex_;
    bool ready_{false};
    std::optional<Expected<T>> result_;
    FiberContext* waiter_{};

    template <typename... Args>
    void complete(Args&&... args)
    {
        FiberContext* waiter;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (ready_) {
                panic("memoria::fibers::promise: already satisfied");
            }
            result_.emplace(std::forward<Args>(args)...);
            ready_ = true;
            waiter = std::exchange(waiter_, nullptr);
        }

        // A waiter stays blocked until this wakeup, so it is still alive.
        if (waiter) {
            Scheduler::wake(waiter);
        }
    }

public:
    template <typename... Args>
    void set_value(Args&&... args) {
        complete(std::in_place, std::forward<Args>(args)...);
    }

    void set_error(Error&& error) {
        complete(std::unexpect, std::move(error));
    }

    void set_result(Expected<T>&& result) {
        complete(std::move(result));
    }

    bool is_ready()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return ready_;
    }

    void wait()
    {
        Scheduler& scheduler = Scheduler::current();
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (ready_) {
                return;
            }
            assert(waiter_ == nullptr && "memoria::fibers::future: one waiter at a time");
            waiter_ = scheduler.running();
        }

        // A wakeup that arrives before this point is queued by the scheduler
        // and consumed by suspend().
        scheduler.suspend("future");
    }

    Expected<T> take()
    {
        wait();
        return std::move(*result_);
    }
};

}

template <typename T> class promise;

// The receiving end of a promise. get() blocks the calling fiber until the
// value or an error is set, from any thread. Move-only, single use. Using a
// future without a state (default-made, or after get()) terminates.
template <typename T>
class future {
    std::shared_ptr<detail::FutureState<T>> state_;

    friend class promise<T>;

    explicit future(std::shared_ptr<detail::FutureState<T>> state) noexcept:
        state_(std::move(state))
    {}

    detail::FutureState<T>& state() const
    {
        if (!state_) {
            panic("memoria::fibers::future: no state");
        }
        return *state_;
    }

public:
    future() noexcept = default;
    future(future&&) noexcept = default;
    future& operator=(future&&) noexcept = default;

    bool valid() const noexcept {return state_ != nullptr;}

    bool is_ready() const {return state().is_ready();}

    void wait() const {state().wait();}

    // The value or the error. A promise destroyed before it was satisfied
    // gives ErrorCode::INTERNAL ("broken promise").
    [[nodiscard]] Expected<T> get()
    {
        state();
        auto state = std::move(state_);
        return state->take();
    }
};


// The sending end. Setting a result twice, or asking for the future twice,
// terminates.
template <typename T>
class promise {
    std::shared_ptr<detail::FutureState<T>> state_{std::make_shared<detail::FutureState<T>>()};
    bool future_retrieved_{false};

    detail::FutureState<T>& state() const
    {
        if (!state_) {
            panic("memoria::fibers::promise: no state");
        }
        return *state_;
    }

public:
    promise() = default;
    promise(promise&&) noexcept = default;

    promise& operator=(promise&& other) noexcept
    {
        abandon();
        state_ = std::move(other.state_);
        future_retrieved_ = other.future_retrieved_;
        return *this;
    }

    ~promise() noexcept {
        abandon();
    }

    future<T> get_future()
    {
        state();
        if (std::exchange(future_retrieved_, true)) {
            panic("memoria::fibers::promise: the future is already retrieved");
        }
        return future<T>(state_);
    }

    template <typename... Args>
    void set_value(Args&&... args) {
        state().set_value(std::forward<Args>(args)...);
    }

    void set_error(Error&& error) {
        state().set_error(std::move(error));
    }

    void set_result(Expected<T>&& result) {
        state().set_result(std::move(result));
    }

private:
    void abandon() noexcept
    {
        if (state_ && !state_->is_ready()) {
            state_->set_error(make_error(ErrorCode::INTERNAL, "broken promise"));
        }
        state_.reset();
    }
};


// Runs fn(args...) in a new fiber and returns a future of its result. A
// function that returns Expected<T> gives a future<T>. The fiber is detached:
// TEMPORARY, an exception that escapes fn terminates.
template <typename Fn, typename... Args>
requires std::invocable<std::decay_t<Fn>, std::decay_t<Args>...>
auto async(launch policy, Fn&& fn, Args&&... args)
{
    using R = std::invoke_result_t<std::decay_t<Fn>, std::decay_t<Args>...>;
    using T = detail::FiberValue<Fn, Args...>;

    promise<T> pr;
    future<T> fut = pr.get_future();

    fiber(policy, [pr = std::move(pr)](auto&& fn, auto&&... args) mutable {
        if constexpr (std::is_void_v<R>) {
            std::invoke(std::move(fn), std::move(args)...);
            pr.set_value();
        }
        else if constexpr (detail::ExpectedTraits<R>::is_expected) {
            pr.set_result(std::invoke(std::move(fn), std::move(args)...));
        }
        else {
            pr.set_value(std::invoke(std::move(fn), std::move(args)...));
        }
    }, std::forward<Fn>(fn), std::forward<Args>(args)...).detach();

    return fut;
}

template <typename Fn, typename... Args>
requires detail::NotFiberOption<Fn> && std::invocable<std::decay_t<Fn>, std::decay_t<Args>...>
auto async(Fn&& fn, Args&&... args) {
    return async(launch::post, std::forward<Fn>(fn), std::forward<Args>(args)...);
}

}
