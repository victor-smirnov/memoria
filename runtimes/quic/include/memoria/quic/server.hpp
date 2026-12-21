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

// A QUIC server of its own on one CPU (docs/hrpc-quic.md, "Refactor" and
// Decision 6): an endpoint with its applications, a timer for their
// deadlines, and a graceful stop, without an HTTP server around it. A port of
// its own with its own TLS context (cluster peers with mTLS, next to the
// public port of an HTTP ServerGroup); several CPUs share a port when their
// servers share a router.
//
//   QuicRegistry registry;
//   LOGOS_TRY_VOID(registry.add({info, factory}));
//   LOGOS_TRY(auto server, QuicServer::start(config, std::move(registry)));
//   ...
//   LOGOS_TRY_VOID(server->stop());

#include <memoria/quic/endpoint.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>

#include <chrono>
#include <functional>
#include <memory>

namespace memoria::quic {

class QuicServer final: private QuicHost {
    std::function<void(const Error&)> on_error_;
    std::shared_ptr<QuicRouter> router_;
    std::unique_ptr<QuicEndpoint> endpoint_;
    std::chrono::milliseconds resolution_;
    bool running_{false};

    fibers::fiber timer_;
    fibers::mutex mutex_;
    fibers::condition_variable changed_;    // a connection ended, the timer stops
    bool timer_stop_{false};

    QuicServer() = default;
    void report(const Error& error) override;
    void connection_ended() noexcept override;
    void timer_loop();

public:
    ~QuicServer() noexcept override;
    QuicServer(const QuicServer&) = delete;
    QuicServer& operator=(const QuicServer&) = delete;

    // Binds config.address and config.port on the calling CPU. `router`:
    // the router of the port's other CPUs; nullptr makes one for this server
    // (random keys; use QuicRouter::make() for a secret). `on_error` gets
    // failures that are not the peer's (on this CPU). The timer checks the
    // applications' deadlines every `resolution`.
    [[nodiscard]] static Expected<std::unique_ptr<QuicServer>> start(
        QuicConfig config, QuicRegistry registry, std::function<void(const Error&)> on_error = {},
        std::shared_ptr<QuicRouter> router = nullptr,
        std::chrono::milliseconds resolution = std::chrono::milliseconds(100));

    uint16_t port() const noexcept {return endpoint_->port();}
    const QuicStats& stats() const noexcept {return endpoint_->stats();}
    const std::shared_ptr<QuicRouter>& router() const noexcept {return router_;}

    // Refuses new connections, drains the open ones (each application's
    // drain()), after `drain` closes the rest; returns when every connection
    // has ended. The destructor stops with no drain time.
    [[nodiscard]] Expected<void> stop(std::chrono::milliseconds drain = std::chrono::milliseconds(5'000));
};

}
