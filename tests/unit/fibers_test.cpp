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

// Unit tests of memoria::fibers (runtimes/fibers, docs/fibers-design.md).

#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/lsan_interface.h>
#endif
#include <memoria/fibers/fibers.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <concepts>
#include <memory>
#include <chrono>
#include <cmath>
#include <csignal>
#include <exception>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

using namespace memoria::fibers;
using namespace std::chrono_literals;

using memoria::ErrorCode;
using memoria::Expected;
using memoria::make_error;
using memoria::tests::require_ok;

namespace {

struct TestError: std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::size_t live_fibers() {
    return Scheduler::current().stats().live_fibers;
}

// Runs fn() in a child process, which must abort; returns what the child
// wrote to stdout and stderr.
template <typename Fn>
std::string run_dying(Fn&& fn)
{
    int pipe_fds[2];
    REQUIRE(::pipe(pipe_fds) == 0);

    pid_t pid = ::fork();
    REQUIRE(pid >= 0);

    if (pid == 0)
    {
        // Catch2's own fatal-signal reporting is not wanted in the child.
        ::signal(SIGABRT, SIG_DFL);
        ::dup2(pipe_fds[1], STDOUT_FILENO);
        ::dup2(pipe_fds[1], STDERR_FILENO);
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);

        fn();
        ::_exit(0);
    }

    ::close(pipe_fds[1]);

    std::string output;
    char buf[512];
    ssize_t rr;
    while ((rr = ::read(pipe_fds[0], buf, sizeof(buf))) > 0) {
        output.append(buf, static_cast<std::size_t>(rr));
    }
    ::close(pipe_fds[0]);

    int status{};
    REQUIRE(::waitpid(pid, &status, 0) == pid);

    INFO(output);
    CHECK(WIFSIGNALED(status));
    CHECK(WTERMSIG(status) == SIGABRT);
    return output;
}

}


TEST_CASE("fibers: yield interleaves fibers in FIFO order", "[fibers]")
{
    std::vector<std::string> trace;

    fiber a([&] {
        for (int c = 0; c < 3; c++) {
            trace.push_back("a" + std::to_string(c));
            this_fiber::yield();
        }
    });

    fiber b([&] {
        for (int c = 0; c < 3; c++) {
            trace.push_back("b" + std::to_string(c));
            this_fiber::yield();
        }
    });

    REQUIRE_OK(a.join());
    REQUIRE_OK(b.join());

    CHECK(trace == std::vector<std::string>{"a0", "b0", "a1", "b1", "a2", "b2"});
    CHECK(live_fibers() == 0);
}

TEST_CASE("fibers: launch::dispatch runs the new fiber first", "[fibers]")
{
    std::vector<int> trace;

    fiber posted([&] {trace.push_back(1);});
    trace.push_back(0);

    fiber dispatched(launch::dispatch, [&] {trace.push_back(2);});
    trace.push_back(3);

    REQUIRE_OK(posted.join());
    REQUIRE_OK(dispatched.join());

    // The posted fiber is still queued ahead of the creator when the
    // dispatched one runs.
    CHECK(trace == std::vector<int>{0, 2, 1, 3});
}

TEST_CASE("fibers: arguments are copied into the fiber", "[fibers]")
{
    int result{};
    std::string text = "abc";

    fiber ff([&result](std::string str, int n) {
        result = static_cast<int>(str.size()) + n;
    }, text, 10);

    text.clear();
    REQUIRE_OK(ff.join());

    CHECK(result == 13);
}

TEST_CASE("fibers: many fibers", "[fibers]")
{
    constexpr int fibers_num = 5000;
    constexpr int yields = 10;

    auto stats0 = Scheduler::current().stats();

    long counter{};
    std::vector<fiber> fibers;
    fibers.reserve(fibers_num);

    for (int c = 0; c < fibers_num; c++) {
        fibers.emplace_back([&] {
            for (int y = 0; y < yields; y++) {
                ++counter;
                this_fiber::yield();
            }
        });
    }

    CHECK(live_fibers() == fibers_num);

    for (auto& ff: fibers) {
        REQUIRE_OK(ff.join());
    }

    CHECK(counter == long(fibers_num) * yields);
    CHECK(live_fibers() == 0);

    auto stats1 = Scheduler::current().stats();
    CHECK(stats1.fibers_finished - stats0.fibers_finished == fibers_num);
    CHECK(stats1.switches - stats0.switches >= std::uint64_t(fibers_num) * yields);

    // Sequential fibers reuse cached stacks instead of mapping new ones.
    for (int c = 0; c < 100; c++) {
        REQUIRE_OK(fiber([]{}).join());
    }
    CHECK(Scheduler::current().stats().stacks.reused - stats1.stacks.reused >= 99);
}

TEST_CASE("fibers: detached fibers free themselves", "[fibers]")
{
    int done{};
    for (int c = 0; c < 100; c++) {
        fiber([&] {
            this_fiber::yield();
            ++done;
        }).detach();
    }

    while (done < 100) {
        this_fiber::yield();
    }

    // The last fiber is released by the context that runs after it.
    this_fiber::yield();
    CHECK(live_fibers() == 0);
}

TEST_CASE("fibers: join returns the error of the fiber's function", "[fibers]")
{
    fiber ff([]() -> Expected<void> {
        this_fiber::yield();
        return make_error(ErrorCode::IO, "boom");
    });

    auto result = ff.join();
    REQUIRE_ERROR(result, ErrorCode::IO);
    CHECK(memoria::to_string(result.error()) == "boom");
    CHECK_FALSE(ff.joinable());
    CHECK(live_fibers() == 0);

    fiber ok([]() -> Expected<void> {return {};});
    REQUIRE_OK(ok.join());
}

TEST_CASE("fibers: spawn gives the fiber's value", "[fibers]")
{
    auto value = spawn([](int a, int b) -> Expected<int> {
        this_fiber::yield();
        return a * b;
    }, 6, 7);
    static_assert(std::same_as<decltype(value), basic_fiber<int>>);
    CHECK(require_ok(value.join()) == 42);

    auto plain = spawn([] {return std::string("text");});
    CHECK(require_ok(plain.join()) == "text");

    auto failing = spawn([]() -> Expected<std::string> {
        return make_error(ErrorCode::NOT_FOUND, "nothing");
    });
    REQUIRE_ERROR(failing.join(), ErrorCode::NOT_FOUND);

    // A move-only value.
    basic_fiber<std::unique_ptr<int>> owner([] {return std::make_unique<int>(5);});
    CHECK(*require_ok(owner.join()) == 5);

    CHECK(live_fibers() == 0);
}

// TEMPORARY: exceptions that escape a fiber, while code in fibers still throws.
TEST_CASE("fibers: join rethrows the fiber's exception", "[fibers]")
{
    fiber ff([] {
        this_fiber::yield();
        throw TestError("boom");
    });

    CHECK_THROWS_AS(ff.join(), TestError);
    CHECK_FALSE(ff.joinable());
    CHECK(live_fibers() == 0);
}

TEST_CASE("fibers: misuse of a handle terminates", "[fibers]")
{
    auto joined = run_dying([] {
        fiber empty;
        (void)empty.join();
    });
    CHECK(joined.find("join() of a fiber that is not joinable") != std::string::npos);

    auto detached = run_dying([] {
        fiber empty;
        empty.detach();
    });
    CHECK(detached.find("detach() of a fiber that is not joinable") != std::string::npos);

    auto dropped = run_dying([] {
        fiber ff([]{});
    });
    CHECK(dropped.find("a joinable fiber handle is destroyed") != std::string::npos);
}

TEST_CASE("fibers: a detached fiber that fails terminates", "[fibers]")
{
    auto output = run_dying([] {
        fiber ff({.name = "lost"}, []() -> Expected<void> {
            return make_error(ErrorCode::IO, "nobody hears this");
        });
        ff.detach();
        this_fiber::yield();
    });
    CHECK(output.find("unhandled error in detached fiber") != std::string::npos);
    CHECK(output.find("'lost'") != std::string::npos);
    CHECK(output.find("nobody hears this") != std::string::npos);
}

TEST_CASE("fibers: exception state is per fiber", "[fibers]")
{
    // A fiber that yields inside a catch block must find its own exception
    // there afterwards, not the one another fiber was handling meanwhile.
    std::string first_seen, second_seen;

    fiber first([&] {
        try {
            throw TestError("first");
        }
        catch (...) {
            this_fiber::yield();
            this_fiber::yield();
            try {
                throw;
            }
            catch (const TestError& ex) {
                first_seen = ex.what();
            }
        }
    });

    fiber second([&] {
        try {
            throw TestError("second");
        }
        catch (...) {
            this_fiber::yield();
            try {
                throw;
            }
            catch (const TestError& ex) {
                second_seen = ex.what();
            }
        }
    });

    // A fiber that yields in a destructor during unwinding counts one
    // uncaught exception; a fiber that runs meanwhile counts none.
    int uncaught_unwinding{-1}, uncaught_observer{-1};

    fiber unwinding([&] {
        struct YieldOnDestruction {
            int* out;
            ~YieldOnDestruction() {
                this_fiber::yield();
                *out = std::uncaught_exceptions();
            }
        };

        try {
            YieldOnDestruction guard{&uncaught_unwinding};
            throw TestError("unwinding");
        }
        catch (const TestError&) {}
    });

    fiber observer([&] {
        uncaught_observer = std::uncaught_exceptions();
    });

    REQUIRE_OK(first.join());
    REQUIRE_OK(second.join());
    REQUIRE_OK(unwinding.join());
    REQUIRE_OK(observer.join());

    CHECK(first_seen == "first");
    CHECK(second_seen == "second");
    CHECK(uncaught_unwinding == 1);
    CHECK(uncaught_observer == 0);
    CHECK(std::current_exception() == nullptr);
}

TEST_CASE("fibers: mutex hands ownership over in FIFO order", "[fibers]")
{
    mutex mtx;
    std::vector<char> order;

    auto worker = [&](char name, int rounds) {
        for (int c = 0; c < rounds; c++) {
            mtx.lock();
            order.push_back(name);
            this_fiber::yield();    // others queue up on the mutex meanwhile
            mtx.unlock();
        }
    };

    fiber a(worker, 'a', 3);
    fiber b(worker, 'b', 3);
    fiber c(worker, 'c', 3);

    REQUIRE_OK(a.join());
    REQUIRE_OK(b.join());
    REQUIRE_OK(c.join());

    // An unlocking fiber that locks again queues behind the waiters.
    CHECK(order == std::vector<char>{'a', 'b', 'c', 'a', 'b', 'c', 'a', 'b', 'c'});
    CHECK(mtx.owner() == nullptr);
}

TEST_CASE("fibers: mutex try_lock and lock_guard", "[fibers]")
{
    mutex mtx;
    bool other_got_it{true};
    {
        std::lock_guard<mutex> guard(mtx);
        fiber ff([&] {other_got_it = mtx.try_lock();});
        REQUIRE_OK(ff.join());
    }

    CHECK_FALSE(other_got_it);
    CHECK(mtx.try_lock());
    mtx.unlock();
}

TEST_CASE("fibers: condition_variable wakes waiters in FIFO order", "[fibers]")
{
    mutex mtx;
    condition_variable cv;
    std::vector<int> woken;
    int waiting{};

    std::vector<fiber> waiters;
    for (int c = 0; c < 4; c++) {
        waiters.emplace_back([&, c] {
            std::unique_lock<mutex> lock(mtx);
            ++waiting;
            cv.wait(lock);
            woken.push_back(c);
        });
    }

    while (waiting < 4) {
        this_fiber::yield();
    }

    for (int c = 0; c < 4; c++) {
        cv.notify_one();
        this_fiber::yield();
    }

    for (auto& ff: waiters) {
        REQUIRE_OK(ff.join());
    }

    CHECK(woken == std::vector<int>{0, 1, 2, 3});
}

TEST_CASE("fibers: condition_variable with a predicate and notify_all", "[fibers]")
{
    mutex mtx;
    condition_variable cv;
    bool go{false};
    int passed{};

    std::vector<fiber> waiters;
    for (int c = 0; c < 5; c++) {
        waiters.emplace_back([&] {
            std::unique_lock<mutex> lock(mtx);
            cv.wait(lock, [&] {return go;});
            ++passed;
        });
    }

    this_fiber::yield();
    cv.notify_all();        // go is false: everyone waits again
    this_fiber::yield();
    CHECK(passed == 0);

    {
        std::lock_guard<mutex> lock(mtx);
        go = true;
    }
    cv.notify_all();

    for (auto& ff: waiters) {
        REQUIRE_OK(ff.join());
    }
    CHECK(passed == 5);
}

TEST_CASE("fibers: condition_variable timeouts", "[fibers]")
{
    mutex mtx;
    condition_variable cv;

    SECTION("a wait times out and leaves the wait queue")
    {
        cv_status status{cv_status::no_timeout};
        auto t0 = std::chrono::steady_clock::now();

        fiber ff([&] {
            std::unique_lock<mutex> lock(mtx);
            status = cv.wait_for(lock, 20ms);
        });
        REQUIRE_OK(ff.join());

        CHECK(status == cv_status::timeout);
        CHECK(std::chrono::steady_clock::now() - t0 >= 20ms);

        // The timed-out waiter is gone: notifying finds nobody.
        cv.notify_one();
    }

    SECTION("a notify before the deadline wins")
    {
        cv_status status{cv_status::timeout};
        bool flag{false};

        fiber ff([&] {
            std::unique_lock<mutex> lock(mtx);
            status = cv.wait_for(lock, 10s);
            flag = true;
        });

        this_fiber::yield();
        cv.notify_one();
        REQUIRE_OK(ff.join());

        CHECK(status == cv_status::no_timeout);
        CHECK(flag);
    }

    SECTION("a predicate wait reports the predicate at the deadline")
    {
        bool result{true};
        fiber ff([&] {
            std::unique_lock<mutex> lock(mtx);
            result = cv.wait_for(lock, 5ms, [] {return false;});
        });
        REQUIRE_OK(ff.join());
        CHECK_FALSE(result);
    }
}

TEST_CASE("fibers: sleep_for", "[fibers]")
{
    std::vector<int> order;
    auto t0 = std::chrono::steady_clock::now();

    fiber slow([&] {
        this_fiber::sleep_for(30ms);
        order.push_back(30);
    });

    fiber fast([&] {
        this_fiber::sleep_for(10ms);
        order.push_back(10);
    });

    // The main context sleeps too, through the idle wait.
    this_fiber::sleep_for(5ms);
    order.push_back(5);

    REQUIRE_OK(slow.join());
    REQUIRE_OK(fast.join());

    CHECK(order == std::vector<int>{5, 10, 30});
    CHECK(std::chrono::steady_clock::now() - t0 >= 30ms);
}

TEST_CASE("fibers: barrier", "[fibers]")
{
    barrier bar(3);
    int last_arrivals{};
    std::vector<int> phases;

    auto worker = [&](int id) {
        for (int gen = 0; gen < 2; gen++) {
            phases.push_back(gen * 10 + id);
            if (bar.wait()) {
                ++last_arrivals;
            }
        }
    };

    fiber a(worker, 0), b(worker, 1), c(worker, 2);
    REQUIRE_OK(a.join());
    REQUIRE_OK(b.join());
    REQUIRE_OK(c.join());

    CHECK(last_arrivals == 2);
    REQUIRE(phases.size() == 6);
    // No fiber starts generation 1 before all have finished generation 0.
    for (int c = 0; c < 3; c++) {
        CHECK(phases[c] < 10);
        CHECK(phases[c + 3] >= 10);
    }
}

TEST_CASE("fibers: latch", "[fibers]")
{
    latch done(3);
    int finished{};

    std::vector<fiber> workers;
    for (int c = 0; c < 3; c++) {
        workers.emplace_back([&] {
            this_fiber::yield();
            ++finished;
            done.count_down();
        });
    }

    CHECK_FALSE(done.try_wait());
    done.wait();
    CHECK(finished == 3);
    CHECK(done.try_wait());

    for (auto& ff: workers) {
        REQUIRE_OK(ff.join());
    }
}

TEST_CASE("fibers: promise and future on one thread", "[fibers]")
{
    SECTION("value")
    {
        promise<int> pr;
        future<int> fut = pr.get_future();

        fiber ff([&] {
            this_fiber::yield();
            pr.set_value(42);
        });

        CHECK(fut.get() == 42);
        CHECK_FALSE(fut.valid());
        REQUIRE_OK(ff.join());
    }

    SECTION("error")
    {
        promise<void> pr;
        future<void> fut = pr.get_future();
        pr.set_error(make_error(ErrorCode::IO, "err"));
        REQUIRE_ERROR(fut.get(), ErrorCode::IO);
    }

    SECTION("broken promise")
    {
        future<std::string> fut;
        {
            promise<std::string> pr;
            fut = pr.get_future();
        }
        auto result = fut.get();
        REQUIRE_ERROR(result, ErrorCode::INTERNAL);
        CHECK(memoria::to_string(result.error()) == "broken promise");
    }

    SECTION("misuse terminates")
    {
        auto twice = run_dying([] {
            promise<int> pr;
            auto fut = pr.get_future();
            auto again = pr.get_future();
        });
        CHECK(twice.find("the future is already retrieved") != std::string::npos);

        auto satisfied = run_dying([] {
            promise<int> pr;
            pr.set_value(1);
            pr.set_value(2);
        });
        CHECK(satisfied.find("already satisfied") != std::string::npos);
    }

    SECTION("async")
    {
        auto fut = async([](int a, int b) {
            this_fiber::yield();
            return a * b;
        }, 6, 7);
        CHECK(fut.get() == 42);

        auto failing = async([]() -> Expected<int> {
            return make_error(ErrorCode::CONFLICT, "async");
        });
        REQUIRE_ERROR(failing.get(), ErrorCode::CONFLICT);
    }
}

namespace {
// Allocations of this thread while it lives are not leaks to LeakSanitizer.
struct LsanDisabled {
#if defined(__SANITIZE_ADDRESS__)
    LsanDisabled() { __lsan_disable(); }
    ~LsanDisabled() { __lsan_enable(); }
#else
    LsanDisabled() {}
    ~LsanDisabled() {}
#endif
};
}

TEST_CASE("fibers: a future completed after its waiter's scheduler is gone wakes nothing", "[fibers]")
{
    // M-R20 (M-R14's open item): the scheduler leaks a fiber blocked on the
    // future when it is destroyed; the promise set later reached the freed
    // scheduler. It reaches its lifeline now, which says the scheduler is gone.
    // The leak is the case tested: LeakSanitizer is told (X-R10).
    LsanDisabled quiet;
    auto pr = std::make_unique<promise<int>>();
    std::thread owner([&] {
        LsanDisabled quiet_owner;
        Scheduler scheduler;
        fiber waiter([fut = pr->get_future()]() mutable {
            (void)fut.get();
        });
        waiter.detach();
        scheduler.yield();      // the waiter blocks on the future
    });                         // the scheduler is destroyed, the waiter leaked
    owner.join();
    pr->set_value(1);           // a wakeup of the leaked fiber: nothing happens
    pr.reset();
    // A scheduler made later on this thread (perhaps at the same address) is
    // not woken either.
    std::thread other([] {
        Scheduler scheduler;
        CHECK(scheduler.stats().remote_wakeups == 0);
    });
    other.join();
}

TEST_CASE("fibers: cross-thread wakeup", "[fibers]")
{
    SECTION("the main context waits for another thread")
    {
        promise<int> pr;
        future<int> fut = pr.get_future();

        std::thread setter([&] {
            std::this_thread::sleep_for(20ms);
            pr.set_value(7);
        });

        // No fiber is ready: the scheduler idles until the remote wakeup.
        CHECK(fut.get() == 7);
        setter.join();
    }

    SECTION("many fibers woken from another thread")
    {
        constexpr int count = 1000;
        std::vector<promise<int>> promises(count);
        std::vector<future<int>> futures;
        for (auto& pr: promises) {
            futures.push_back(pr.get_future());
        }

        long sum{};
        std::vector<fiber> waiters;
        for (int c = 0; c < count; c++) {
            waiters.emplace_back([&, c] {
                sum += *futures[c].get();
            });
        }

        auto stats0 = Scheduler::current().stats();

        std::thread setter([&] {
            for (int c = 0; c < count; c++) {
                promises[c].set_value(c);
            }
        });

        for (auto& ff: waiters) {
            REQUIRE_OK(ff.join());
        }
        setter.join();

        CHECK(sum == long(count) * (count - 1) / 2);
        CHECK(Scheduler::current().stats().remote_wakeups - stats0.remote_wakeups <= std::uint64_t(count));
    }

    SECTION("two schedulers ping-pong")
    {
        constexpr int rounds = 200;
        std::vector<promise<int>> to_b(rounds), to_a(rounds);
        std::vector<future<int>> from_a, from_b;
        for (int c = 0; c < rounds; c++) {
            from_a.push_back(to_b[c].get_future());
            from_b.push_back(to_a[c].get_future());
        }

        bool pong_joined{};
        std::thread thread_b([&] {
            Scheduler scheduler;    // explicit, for this thread
            fiber ff({.name = "pong"}, [&] {
                for (int c = 0; c < rounds; c++) {
                    to_a[c].set_value(*from_a[c].get() + 1);
                }
            });
            pong_joined = ff.join().has_value();    // Catch2 checks only on the test's thread
        });

        int value{};
        for (int c = 0; c < rounds; c++) {
            to_b[c].set_value(value);
            value = *from_b[c].get();
        }
        thread_b.join();

        CHECK(pong_joined);
        CHECK(value == rounds);
    }
}

TEST_CASE("fibers: introspection", "[fibers]")
{
    mutex mtx;
    mtx.lock();

    fiber blocked({.name = "blocked-on-mutex"}, [&] {
        std::lock_guard<mutex> lock(mtx);
    });
    fiber ready({.name = "ready-one"}, [] {});

    this_fiber::yield();    // `blocked` blocks, `ready` finishes

    auto infos = Scheduler::current().snapshot();
    REQUIRE(infos.size() >= 3);
    CHECK(infos.front().is_main);
    CHECK(infos.front().state == FiberState::RUNNING);

    bool seen_blocked{}, seen_finished{};
    for (const auto& info: infos)
    {
        if (info.name == "blocked-on-mutex") {
            seen_blocked = true;
            CHECK(info.state == FiberState::BLOCKED);
            CHECK(std::string(info.wait_reason) == "mutex");
            CHECK(info.stack_depth > 0);
            CHECK(info.stack_depth < info.stack_size);
        }
        else if (info.name == "ready-one") {
            seen_finished = true;
            CHECK(info.state == FiberState::FINISHED);
        }
    }
    CHECK(seen_blocked);
    CHECK(seen_finished);

    std::ostringstream text;
    Scheduler::current().dump(text);
    CHECK(text.str().find("'blocked-on-mutex' blocked (mutex)") != std::string::npos);

    CHECK(blocked.get_id() != ready.get_id());
    CHECK(this_fiber::get_id() == Scheduler::current().main_context()->id());

    mtx.unlock();
    REQUIRE_OK(blocked.join());
    REQUIRE_OK(ready.join());
}

namespace {

volatile int recursion_sink;

[[gnu::noinline]] int recurse_forever(int depth)
{
    volatile char frame[512];
    frame[0] = static_cast<char>(depth);
    if (recursion_sink == -1) {     // never true; keeps the recursion alive
        return 0;
    }
    return recurse_forever(depth + 1) + frame[0];
}

}

TEST_CASE("fibers: stack overflow hits the guard page", "[fibers]")
{
    int pipe_fds[2];
    REQUIRE(::pipe(pipe_fds) == 0);

    pid_t pid = ::fork();
    REQUIRE(pid >= 0);

    if (pid == 0)
    {
        // Catch2's own fatal-signal reporting is not wanted in the child.
        ::signal(SIGABRT, SIG_DFL);
        ::dup2(pipe_fds[1], STDERR_FILENO);
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);

        install_stack_overflow_handler();
        fiber ff({.name = "deep", .stack_size = 64 * 1024}, [] {
            recursion_sink = recurse_forever(0);
        });
        REQUIRE_OK(ff.join());
        ::_exit(0);     // not reached
    }

    ::close(pipe_fds[1]);

    std::string output;
    char buf[512];
    ssize_t rr;
    while ((rr = ::read(pipe_fds[0], buf, sizeof(buf))) > 0) {
        output.append(buf, static_cast<std::size_t>(rr));
    }
    ::close(pipe_fds[0]);

    int status{};
    REQUIRE(::waitpid(pid, &status, 0) == pid);

    INFO(output);
    CHECK(WIFSIGNALED(status));
    CHECK(WTERMSIG(status) == SIGABRT);
    CHECK(output.find("stack overflow in fiber") != std::string::npos);
    CHECK(output.find("'deep'") != std::string::npos);
}

TEST_CASE("fibers: recursive_mutex", "[fibers]")
{
    SECTION("fibers of one thread exclude each other across suspensions; the owner recurses")
    {
        recursive_mutex m;
        int inside{};
        int max_inside{};
        std::vector<fiber> ff;
        for (int c = 0; c < 10; c++) {
            ff.emplace_back([&] {
                for (int r = 0; r < 20; r++) {
                    std::lock_guard l1(m);
                    std::lock_guard l2(m);
                    CHECK(m.held());
                    inside++;
                    max_inside = std::max(max_inside, inside);
                    this_fiber::yield();    // a writer suspends on I/O holding it
                    inside--;
                }
            });
        }
        for (auto& f: ff) {
            REQUIRE_OK(f.join());
        }
        CHECK(max_inside == 1);
        CHECK_FALSE(m.held());
    }

    SECTION("the main context holds it; a fiber waits; FIFO hand-off")
    {
        recursive_mutex m;
        std::vector<int> order;
        m.lock();
        std::vector<fiber> ff;
        for (int c = 0; c < 3; c++) {
            ff.emplace_back([&, c] {
                std::lock_guard l(m);
                order.push_back(c);
            });
        }
        this_fiber::yield();    // they queue on the mutex
        CHECK(order.empty());
        CHECK(m.try_lock());   // recursive for its owner
        m.unlock();
        m.unlock();
        for (auto& f: ff) {
            REQUIRE_OK(f.join());
        }
        CHECK(order == std::vector<int>{0, 1, 2});
    }

    SECTION("try_lock fails for another context")
    {
        recursive_mutex m;
        m.lock();
        bool other{true};
        fiber f([&] { other = m.try_lock(); });
        REQUIRE_OK(f.join());
        CHECK_FALSE(other);
        m.unlock();
    }
}

TEST_CASE("fibers: wait_list", "[fibers]")
{
    // A ring of fibers, each waiting for its predecessor's turn.
    constexpr int n = 20;
    wait_list list;
    int turn{0};
    std::vector<int> order;
    std::vector<fiber> ff;
    for (int c = n - 1; c >= 0; c--) {
        ff.emplace_back([&, c] {
            while (turn != c) {
                list.wait("turn");
            }
            order.push_back(c);
            turn++;
            list.notify_all();
        });
    }
    for (auto& f: ff) {
        REQUIRE_OK(f.join());
    }
    REQUIRE(order.size() == n);
    for (int c = 0; c < n; c++) {
        CHECK(order[c] == c);
    }
    CHECK(list.empty());
}


// --------------------------------------- M-R4 (docs/memoria-review.md)

namespace {

// Larger than the default stack of 1 MiB (a smaller stack_size is raised to
// it), smaller than the stack and its guard: the frame's bottom lands in the
// guard of 64 KiB, beyond a guard of one page.
[[gnu::noinline]] int big_frame()
{
    volatile char frame[1024 * 1024 + 32 * 1024];
    frame[0] = 1;
    return frame[0];
}

}

TEST_CASE("M-R4: a frame larger than a page overflows into the guard, not the next stack", "[fibers][memoria-review]")
{
    std::string output = run_dying([] {
        install_stack_overflow_handler();
        fiber victim({.name = "victim"}, [] { this_fiber::yield(); });
        fiber ff({.name = "big"}, [] {
            recursion_sink = big_frame();
        });
        (void)ff.join();
        (void)victim.join();
    });
    CHECK(output.find("stack overflow in fiber") != std::string::npos);
    CHECK(output.find("'big'") != std::string::npos);
}

TEST_CASE("M-R4: a fiber's function larger than its stack is refused", "[fibers][memoria-review]")
{
    std::string output = run_dying([] {
        auto big = std::make_shared<std::array<char, 2 * 1024 * 1024>>();
        std::array<char, 2 * 1024 * 1024>& ref = *big;
        fiber ff({.name = "fat", .stack_size = 64 * 1024}, [copy = ref] { recursion_sink = copy[0]; });
        (void)ff.join();
    });
    CHECK(output.find("does not fit") != std::string::npos);
}

TEST_CASE("M-R4: a timeout of the duration's maximum waits", "[fibers][memoria-review]")
{
    mutex m;
    condition_variable cv;
    bool ready = false;
    bool result = false;
    std::chrono::steady_clock::duration waited{};

    fiber waiter([&] {
        std::unique_lock<mutex> lock(m);
        auto t0 = std::chrono::steady_clock::now();
        result = cv.wait_for(lock, std::chrono::nanoseconds::max(), [&]{ return ready; });
        waited = std::chrono::steady_clock::now() - t0;
    });
    fiber notifier([&] {
        this_fiber::sleep_for(20ms);
        {
            std::unique_lock<mutex> lock(m);
            ready = true;
        }
        cv.notify_all();
    });
    REQUIRE_OK(waiter.join());
    REQUIRE_OK(notifier.join());
    CHECK(result);
    CHECK(waited >= 15ms);

    // A sleep of hours::max() is cut by nothing: only its deadline is
    // checked, saturated.
    CHECK(detail::deadline_after(std::chrono::hours::max()) == std::chrono::steady_clock::time_point::max());
    auto passed = detail::deadline_after(-5s);
    CHECK(passed <= std::chrono::steady_clock::now());
}
