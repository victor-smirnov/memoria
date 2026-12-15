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

#include <memoria/fibers/scheduler.hpp>

#include <chrono>
#include <concepts>
#include <exception>
#include <expected>
#include <functional>
#include <new>
#include <optional>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace memoria::fibers {

template <typename T> class basic_fiber;

enum class launch {
    post,       // the new fiber goes to the back of the ready queue
    dispatch    // the new fiber runs now, its creator goes to the ready queue
};

struct attributes {
    std::string_view name{};
    std::size_t stack_size{0};     // 0: the scheduler's default
};

namespace detail {

template <typename R>
struct ExpectedTraits {
    static constexpr bool is_expected = false;
    using value_type = R;
};

template <typename T>
struct ExpectedTraits<logos::expected<T, Error>> {
    static constexpr bool is_expected = true;
    using value_type = T;
};

template <typename T>
struct ExpectedTraits<std::expected<T, Error>> {
    static constexpr bool is_expected = true;
    using value_type = T;
};

// The value a fiber running fn(args...) gives its joiner: T for a function
// that returns Expected<T>, R for one that returns any other R.
template <typename Fn, typename... Args>
using FiberValue = typename ExpectedTraits<
    std::invoke_result_t<std::decay_t<Fn>, std::decay_t<Args>...>
>::value_type;

// The control block with a slot for the fiber's value.
template <typename T>
class ResultContext: public FiberContext {
protected:
    using FiberContext::FiberContext;
    std::optional<T> value_;

    template <typename> friend class fibers::basic_fiber;
};

template <>
class ResultContext<void>: public FiberContext {
protected:
    using FiberContext::FiberContext;
};

template <typename T, typename Fn, typename... Args>
class FiberImpl final: public ResultContext<T> {
    std::tuple<std::decay_t<Fn>, std::decay_t<Args>...> call_;

public:
    template <typename F, typename... A>
    FiberImpl(Scheduler* scheduler, std::string_view name, F&& fn, A&&... args):
        ResultContext<T>(scheduler, name),
        call_(std::forward<F>(fn), std::forward<A>(args)...)
    {}

    ~FiberImpl() noexcept override = default;

private:
    void run() noexcept override
    {
#if __cpp_exceptions
        // TEMPORARY: code that runs in fibers still throws (tests, layers not
        // yet converted); join() rethrows what escapes. Goes with the last
        // throwing caller (docs/error-model.md).
        try {
            invoke();
        }
        catch (const std::exception& ex) {
            this->set_exception(std::current_exception(), ex.what());
        }
        catch (...) {
            this->set_exception(std::current_exception(), "unknown exception");
        }
#else
        invoke();
#endif
    }

    void invoke()
    {
        using R = std::invoke_result_t<std::decay_t<Fn>, std::decay_t<Args>...>;
        auto call = [](auto& fn, auto&... args) -> R {
            return std::invoke(std::move(fn), std::move(args)...);
        };

        if constexpr (std::is_void_v<R>) {
            std::apply(call, call_);
        }
        else {
            R result = std::apply(call, call_);
            if constexpr (ExpectedTraits<R>::is_expected) {
                if (!result) {
                    this->set_error(std::move(result.error()));
                }
                else if constexpr (!std::is_void_v<T>) {
                    this->value_.emplace(std::move(*result));
                }
            }
            else if constexpr (!std::is_void_v<T>) {
                this->value_.emplace(std::move(result));
            }
        }
    }
};

template <typename T>
concept NotFiberOption = !std::same_as<std::remove_cvref_t<T>, launch> &&
                         !std::same_as<std::remove_cvref_t<T>, attributes>;

}

// The part of a fiber handle that does not depend on the fiber's value.
class fiber_base {
protected:
    FiberContext* ctx_{};

    fiber_base() noexcept = default;

    fiber_base(fiber_base&& other) noexcept:
        ctx_(std::exchange(other.ctx_, nullptr))
    {}

    fiber_base& operator=(fiber_base&& other) noexcept
    {
        if (joinable()) {
            misuse("a joinable fiber handle is assigned to");
        }
        ctx_ = std::exchange(other.ctx_, nullptr);
        return *this;
    }

    ~fiber_base() noexcept
    {
        if (joinable()) {
            misuse("a joinable fiber handle is destroyed");
        }
    }

    template <typename Impl, typename Fn, typename... Args>
    void start(launch policy, const attributes& attrs, Fn&& fn, Args&&... args)
    {
        Scheduler& scheduler = Scheduler::current();
        ctx_ = scheduler.create(attrs.stack_size, sizeof(Impl), alignof(Impl), [&](std::byte* addr) {
            return new (addr) Impl(&scheduler, attrs.name, std::forward<Fn>(fn), std::forward<Args>(args)...);
        });

        if (policy == launch::dispatch) {
            scheduler.dispatch(ctx_);
        }
        else {
            scheduler.post(ctx_);
        }
    }

    // Blocks until the fiber finishes, then hands its control block over to
    // the caller, which takes the result and releases it. Terminates when
    // the handle is not joinable, is used from another thread, or names the
    // calling fiber: those are programming errors.
    FiberContext* wait_for_finish();

    static bool failed(const FiberContext* ctx) noexcept {
        return ctx->failed();
    }

    // The error of a failed fiber; releases the control block. TEMPORARY:
    // rethrows the exception that escaped the fiber's function, if one did.
    [[gnu::noinline, gnu::cold]]
    static Error take_failure(FiberContext* ctx)
    {
        if (ctx->escaped_) {
            std::exception_ptr ex = std::move(ctx->escaped_->exception);
            release(ctx);
            std::rethrow_exception(std::move(ex));
        }

        Error error = std::move(ctx->error_);
        release(ctx);
        return error;
    }

    static void release(FiberContext* ctx) noexcept {
        ctx->scheduler_->release(ctx);
    }

    [[noreturn]] static void misuse(const char* what) noexcept;

public:
    using id = FiberId;

    fiber_base(const fiber_base&) = delete;
    fiber_base& operator=(const fiber_base&) = delete;

    bool joinable() const noexcept {return ctx_ != nullptr;}

    id get_id() const noexcept {
        return ctx_ ? ctx_->id() : id{};
    }

    // Lets the fiber run on its own; it frees itself when it finishes. A
    // detached fiber that finishes with an error (or, TEMPORARY, an
    // exception) terminates the program, since nobody can receive it.
    // Terminates when the handle is not joinable.
    void detach();

    // The control block, for introspection. Valid while joinable().
    const FiberContext* context() const noexcept {return ctx_;}
};


// A handle to a fiber, shaped after std::thread; join() gives the fiber's
// result as Expected<T>.
//
// The callable and its arguments are decay-copied into the fiber, which runs
// on the calling thread's scheduler. The function may return void, a value
// or an Expected; for basic_fiber<T> its value (or the value of its Expected)
// must convert to T. basic_fiber<void>, which is `fiber`, keeps only the
// error of an Expected.
//
// A joinable handle must be joined or detached before it is destroyed or
// assigned to; otherwise the program terminates, as with std::thread.
// Handles are confined to their fiber's thread.
template <typename T>
class basic_fiber: public fiber_base {
    template <typename Fn, typename... Args>
    static constexpr bool gives_value =
        std::is_void_v<T> || std::is_convertible_v<detail::FiberValue<Fn, Args...>, T>;

public:
    using value_type = T;

    basic_fiber() noexcept = default;
    basic_fiber(basic_fiber&&) noexcept = default;
    basic_fiber& operator=(basic_fiber&&) noexcept = default;

    template <typename Fn, typename... Args>
    requires detail::NotFiberOption<Fn> &&
             (!std::same_as<std::remove_cvref_t<Fn>, basic_fiber>) &&
             std::invocable<std::decay_t<Fn>, std::decay_t<Args>...> &&
             gives_value<Fn, Args...>
    explicit basic_fiber(Fn&& fn, Args&&... args):
        basic_fiber(launch::post, attributes{}, std::forward<Fn>(fn), std::forward<Args>(args)...)
    {}

    template <typename Fn, typename... Args>
    requires std::invocable<std::decay_t<Fn>, std::decay_t<Args>...> && gives_value<Fn, Args...>
    basic_fiber(launch policy, Fn&& fn, Args&&... args):
        basic_fiber(policy, attributes{}, std::forward<Fn>(fn), std::forward<Args>(args)...)
    {}

    template <typename Fn, typename... Args>
    requires std::invocable<std::decay_t<Fn>, std::decay_t<Args>...> && gives_value<Fn, Args...>
    basic_fiber(const attributes& attrs, Fn&& fn, Args&&... args):
        basic_fiber(launch::post, attrs, std::forward<Fn>(fn), std::forward<Args>(args)...)
    {}

    template <typename Fn, typename... Args>
    requires std::invocable<std::decay_t<Fn>, std::decay_t<Args>...> && gives_value<Fn, Args...>
    basic_fiber(launch policy, const attributes& attrs, Fn&& fn, Args&&... args)
    {
        this->template start<detail::FiberImpl<T, Fn, Args...>>(
            policy, attrs, std::forward<Fn>(fn), std::forward<Args>(args)...
        );
    }

    // Blocks until the fiber finishes and returns its result: the value, or
    // the error its function returned. TEMPORARY: rethrows an exception that
    // escaped the fiber's function. Terminates when the handle is not
    // joinable or names the calling fiber.
    [[nodiscard]] Expected<T> join()
    {
        FiberContext* ctx = wait_for_finish();

        if (failed(ctx)) [[unlikely]] {
            return std::unexpected(take_failure(ctx));
        }

        if constexpr (std::is_void_v<T>) {
            release(ctx);
            return {};
        }
        else {
            auto* rc = static_cast<detail::ResultContext<T>*>(ctx);
            Expected<T> result(std::move(*rc->value_));
            release(ctx);
            return result;
        }
    }
};

// A fiber whose function returns void or Expected<void>, or whose value is
// not wanted.
using fiber = basic_fiber<void>;

// Starts a fiber and returns a handle typed by its function's value:
//   auto ff = spawn([]() -> Expected<int> {...});
//   LOGOS_TRY(int value, ff.join());
template <typename Fn, typename... Args>
requires detail::NotFiberOption<Fn> && std::invocable<std::decay_t<Fn>, std::decay_t<Args>...>
auto spawn(Fn&& fn, Args&&... args)
{
    using T = detail::FiberValue<Fn, Args...>;
    return basic_fiber<T>(launch::post, attributes{}, std::forward<Fn>(fn), std::forward<Args>(args)...);
}

template <typename Fn, typename... Args>
requires std::invocable<std::decay_t<Fn>, std::decay_t<Args>...>
auto spawn(launch policy, const attributes& attrs, Fn&& fn, Args&&... args)
{
    using T = detail::FiberValue<Fn, Args...>;
    return basic_fiber<T>(policy, attrs, std::forward<Fn>(fn), std::forward<Args>(args)...);
}


namespace this_fiber {

inline fiber::id get_id() noexcept
{
    Scheduler* scheduler = Scheduler::current_if_any();
    return scheduler ? scheduler->running()->id() : fiber::id{};
}

inline void yield() {
    Scheduler::current().yield();
}

// The lowest address the code running now may use for its stack: a fiber's
// stack's end above its guard page, else (a thread's own stack, no fiber)
// the thread's stack's lowest address; null if the thread's is not known. A
// recursion compares it with its frame's address to stop before it overflows
// (the SQL engine's 54001).
const void* stack_limit() noexcept;

void sleep_until(std::chrono::steady_clock::time_point deadline);

template <typename Clock, typename Duration>
void sleep_until(const std::chrono::time_point<Clock, Duration>& deadline)
{
    if constexpr (std::same_as<Clock, std::chrono::steady_clock>) {
        sleep_until(std::chrono::time_point_cast<std::chrono::steady_clock::duration>(deadline));
    }
    else {
        sleep_until(detail::deadline_after(deadline - Clock::now()));
    }
}

template <typename Rep, typename Period>
void sleep_for(const std::chrono::duration<Rep, Period>& duration)
{
    sleep_until(detail::deadline_after(duration));
}

// The running context of the calling thread, creating the thread's scheduler
// if it has none.
inline FiberContext* context() {
    return Scheduler::current().running();
}

}

}
