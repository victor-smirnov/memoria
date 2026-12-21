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

// docs/session-store-design.md, 7.3.7 (SS6e).

#include <memoria/sql/embedded.hpp>

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>

#include <unistd.h>

namespace memoria::sql::embedded {

namespace {

using reactor::Application;

struct Runtime {
    std::mutex mutex;
    // Ours (started here) or the host's, if the host is a reactor
    // application already.
    std::unique_ptr<Application> own;
    // Published (release) after pid and reactors are written: read without
    // the mutex (acquire). T-R9 (docs/session-store-review.md): a plain
    // pointer, a thread could see it set and pid or reactors not yet (a
    // first msql_open on several threads at once; TSan's data race).
    std::atomic<Application*> app{};
    pid_t pid{};
    int reactors{};
    std::atomic<uint32_t> next{0};
    std::atomic<bool> stopped{false};
};

// Never destroyed: the reactors' threads may outlive static destructors
// that run before the atexit handler (stop_at_exit) is called.
Runtime& runtime()
{
    static Runtime* rt = new Runtime();
    return *rt;
}

void stop_at_exit() noexcept
{
    Runtime& rt = runtime();
    std::lock_guard lock(rt.mutex);
    if (rt.own && !rt.stopped.load() && rt.pid == getpid()) {
        rt.stopped.store(true);
        rt.own->stop();
    }
}

int threads_wanted()
{
    if (const char* e = std::getenv("MSQL_REACTORS"); e && *e) {
        const int n = std::atoi(e);
        if (n > 0) return std::min(n, 256);
    }
    const unsigned hw = std::thread::hardware_concurrency();
    return int(std::clamp(hw, 1u, 4u));
}

// The runtime's application; nullptr: none (forked, stopped).
Application* started()
{
    Runtime& rt = runtime();
    if (Application* app = rt.app.load(std::memory_order_acquire)) {
        if (rt.pid != getpid() || rt.stopped.load(std::memory_order_acquire)) return nullptr;
        return app;
    }
    std::lock_guard lock(rt.mutex);
    if (!rt.app.load(std::memory_order_relaxed)) {
        rt.pid = getpid();
        if (Application* host = Application::current()) {
            rt.reactors = int(host->threads());
            rt.app.store(host, std::memory_order_release);
        }
        else {
            Application::Settings s;
            s.threads = uint32_t(threads_wanted());
            rt.own = std::make_unique<Application>(s);
            rt.own->start_engines(true);
            rt.reactors = int(s.threads);
            rt.app.store(rt.own.get(), std::memory_order_release);
            std::atexit(&stop_at_exit);
        }
    }
    return rt.pid == getpid() && !rt.stopped.load() ? rt.app.load(std::memory_order_relaxed) : nullptr;
}

}

int reactors() noexcept
{
    return runtime().app.load(std::memory_order_acquire) ? runtime().reactors : 0;
}

int place() noexcept
{
    if (!started()) return -1;
    Runtime& rt = runtime();
    return int(rt.next.fetch_add(1, std::memory_order_relaxed) % uint32_t(rt.reactors));
}

bool run(int home, std::function_ref<void(Call&)> fn) noexcept
{
    Application* app = started();
    if (!app || home < 0 || home >= runtime().reactors) return false;
    Call call;
    if (reactor::has_engine()) {
        // A reactor's fiber (the host is a reactor application): on its own
        // CPU in place, else on the home with this fiber waiting.
        if (reactor::engine().cpu() == home) {
            call.in_place_ = true;
            fn(call);
        }
        else {
            (void)reactor::engine().run_at(home, [&] {
                call.in_place_ = true;
                fn(call);
                return 0;
            });
        }
        return true;
    }
    app->send_message(home, reactor::make_one_way_lambda_message(home, [&call, fn]() {
        fn(call);
        // The caller may free `call` once it sees DONE.
        call.state_.store(Call::DONE, std::memory_order_release);
        call.state_.notify_one();
    }));
    while (true) {
        uint32_t s = call.state_.load(std::memory_order_acquire);
        if (s == Call::RUNNING) {
            call.state_.wait(Call::RUNNING, std::memory_order_acquire);
            continue;
        }
        if (s == Call::DONE) break;
        // CALLBACK: the fiber waits for it.
        call.state_.store(Call::RUNNING, std::memory_order_relaxed);
        (*call.callback_)();
        fibers::FiberContext* f = call.fiber_;
        app->send_message(call.cpu_, reactor::make_one_way_lambda_message(call.cpu_, [f]() {
            reactor::engine().resume_fiber(f);
        }));
    }
    return true;
}

void Call::on_caller(std::function_ref<void()> fn) noexcept
{
    if (in_place_) {
        fn();
        return;
    }
    callback_ = &fn;
    reactor::Reactor& r = reactor::engine();
    fiber_ = r.running_fiber();
    cpu_ = r.cpu();
    // The resume is a message: it is taken by the event loop, which runs
    // after this fiber suspends (nothing yields in between).
    state_.store(CALLBACK, std::memory_order_release);
    state_.notify_one();
    r.suspend_fiber("embedded: the caller's callback");
}

}
