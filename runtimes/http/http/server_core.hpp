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

// What the connections of one Server share, and what the server's timer fiber
// and stop() see of a connection of either protocol. Private to the library.

#include <memoria/http/server.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/mutex.hpp>
#include <memoria/fibers/scheduler.hpp>

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace memoria::http {

// A live connection as the server sees it. The three calls come from other
// fibers of the connection's CPU (the timer fiber, stop()); none of them may
// switch fibers, so the server's list of connections stays as it is while it
// walks it.
class Connection {
public:
    using Clock = std::chrono::steady_clock;

    Connection* prev{};
    Connection* next{};

    virtual ~Connection() noexcept = default;

    // Closes or resets what ran out of time.
    virtual void check_deadlines(Clock::time_point now) noexcept = 0;

    // stop() began: an idle connection closes, a busy one finishes what it
    // has (HTTP/1.1: the current request; HTTP/2: the open streams, after
    // GOAWAY).
    virtual void drain() noexcept = 0;

    // Closes at once; blocked fibers wake with an error.
    virtual void abort() noexcept = 0;
};

struct ServerCore {
    ServerConfig config;
    Routes routes;
    ServerStats stats;
    bool draining{false};
    // Alt-Svc for HTTP/1.1 and HTTP/2 responses when HTTP/3 runs
    // (h3=":port"; ma=...), empty otherwise.
    std::string alt_svc;

    Connection* first{};            // live connections, an intrusive list
    fibers::mutex mutex;
    fibers::condition_variable changed;     // a connection ended

    ServerCore(ServerConfig c, Routes r): config(std::move(c)), routes(std::move(r)) {}

    void add(Connection* c) noexcept;
    void remove(Connection* c) noexcept;
    void report(const Error& error);
};

inline uint64_t switch_count() noexcept {
    return fibers::Scheduler::current().stats().switches;
}

// The Date header field's value, formatted once a second per thread.
std::string_view http_date() noexcept;

// A handler set its own Alt-Svc: the server's is not added.
bool has_alt_svc(const Headers& headers) noexcept;

}
