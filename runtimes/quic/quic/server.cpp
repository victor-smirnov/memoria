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

#include <memoria/fibers/scheduler.hpp>
#include <memoria/quic/server.hpp>

#include <memoria/reactor/reactor.hpp>

namespace memoria::quic {

Expected<std::unique_ptr<QuicServer>> QuicServer::start(QuicConfig config, QuicRegistry registry,
                                                        std::function<void(const Error&)> on_error,
                                                        std::shared_ptr<QuicRouter> router,
                                                        std::chrono::milliseconds resolution)
{
    std::unique_ptr<QuicServer> s(new QuicServer());
    s->on_error_ = std::move(on_error);
    s->resolution_ = resolution.count() > 0 ? resolution : std::chrono::milliseconds(100);
    if (!router) {
        LOGOS_TRY(router, QuicRouter::make({}, reactor::engine().cpu_num()));
    }
    s->router_ = router;
    LOGOS_TRY(s->endpoint_, QuicEndpoint::start(*s, std::move(config), std::move(registry), std::move(router)));
    s->running_ = true;
    QuicServer* p = s.get();
    s->timer_ = fibers::fiber(fibers::attributes{"quic timer"}, [p] { p->timer_loop(); });
    return s;
}

QuicServer::~QuicServer() noexcept {
    (void)stop(std::chrono::milliseconds(0));
}

void QuicServer::report(const Error& error)
{
    if (on_error_) {
        on_error_(error);
    }
}

void QuicServer::connection_ended() noexcept {
    changed_.notify_all();
}

void QuicServer::timer_loop()
{
    std::unique_lock<fibers::mutex> lock(mutex_);
    while (!timer_stop_)
    {
        changed_.wait_for(lock, resolution_);
        if (timer_stop_) {
            break;
        }
        // check_deadlines() resets streams and makes fibers ready; it does
        // not switch, so the endpoint's list stays as it is.
        endpoint_->check_deadlines(std::chrono::steady_clock::now());
    }
}

Expected<void> QuicServer::stop(std::chrono::milliseconds drain)
{
    if (!running_) {
        return {};
    }
    running_ = false;
    endpoint_->stop_accepting();
    endpoint_->drain_connections();
    {
        std::unique_lock<fibers::mutex> lock(mutex_);
        auto until = fibers::detail::deadline_after(drain);
        while (endpoint_->live_connections() > 0 && std::chrono::steady_clock::now() < until) {
            changed_.wait_until(lock, until);
        }
    }
    endpoint_->abort_connections();
    {
        std::unique_lock<fibers::mutex> lock(mutex_);
        while (endpoint_->live_connections() > 0) {
            changed_.wait(lock);
        }
        timer_stop_ = true;
    }
    changed_.notify_all();
    (void)timer_.join();
    endpoint_->close();
    return {};
}

}
