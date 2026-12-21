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

// reactor::Timer (the review M-R4, docs/memoria-review.md): a start of 0, a
// repeating timer whose firings were missed while the thread was busy, a
// timer destroyed while its function runs.

#include <memoria/tests/tests.hpp>
#include <memoria/tests/assertions.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/timer.hpp>

#include <chrono>
#include <memory>
#include <optional>
#include <thread>

namespace memoria {
namespace tests {

using namespace std::chrono_literals;
using reactor::Timer;
using reactor::engine;

// A timerfd armed with 0 is disarmed: such a timer never fired, and stayed
// running.
auto timer_zero_start_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "TimerZeroStartTest", [](auto& state){
    bool fired = false;
    Timer t = assert_ok(Timer::schedule_one(0ms, [&]{ fired = true; }));
    engine().sleep_for(50ms);
    assert_equals(true, fired, "a timer of start 0 fired");
    assert_equals(false, t.is_running(), "a one-shot timer that fired is not running");

    auto negative = Timer::schedule_one(-5ms, []{});
    assert_equals(true, !negative.has_value(), "a negative start is refused");
    assert_equals(true, ErrorCode::INVALID_ARGUMENT == error_code(negative.error()), "INVALID_ARGUMENT");
});

// Firings missed while the thread was busy come as one timerfd count: the
// function ran once for them all, and the timer stopped short of its count.
auto timer_missed_firings_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "TimerMissedFiringsTest", [](auto& state){
    int n = 0;
    Timer t = assert_ok(Timer::schedule(1ms, 5, [&]{ ++n; }));
    std::this_thread::sleep_for(20ms);    // the reactor's thread busy: no yield
    engine().sleep_for(50ms);
    assert_equals(5, n, "a timer of count 5 ran its function 5 times");
});

// The timer's function, destroyed with the timer while it sleeps: its
// captures were freed under it.
auto timer_destroyed_while_running_test = register_test_in_suite<FnTest<TestState>>("ReactorSuite", "TimerDestroyedWhileRunningTest", [](auto& state){
    struct Alive {
        std::shared_ptr<bool> flag;
        ~Alive() { if (flag) { *flag = false; } }
    };
    auto alive = std::make_shared<bool>(true);
    bool seen_alive = false;
    bool done = false;

    auto guard = std::make_shared<Alive>();
    guard->flag = alive;

    std::optional<Timer> t = assert_ok(Timer::schedule_one(1ms, [guard = std::move(guard), alive, &seen_alive, &done]{
        engine().sleep_for(20ms);
        seen_alive = *alive;
        done = true;
    }));
    engine().sleep_for(5ms);
    t.reset();
    engine().sleep_for(50ms);
    assert_equals(true, done, "the function ran to its end");
    assert_equals(true, seen_alive, "its captures lived while it ran");
});

}}
