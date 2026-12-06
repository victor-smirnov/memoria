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

// msqld (docs/msql-design.md, M3, M4): one database served over PostgreSQL's
// protocol. One reactor thread, a fiber per connection; the engine is called
// between socket reads. Connections share the database as SQLite's do: a
// connection takes the transaction lock at its first statement and keeps it
// until it is idle at a Sync (or the end of a simple query); a transaction
// keeps it to its end. Others wait, or fail with 55P03 after lock_timeout.

#include <memoria/http/stream.hpp>
#include <memoria/http/tls.hpp>
#include <memoria/pgwire/scram.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/mutex.hpp>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace memoria::msqld {

class Session;

struct ServerOptions {
    std::string db;                                    // a file; empty: in memory
    std::map<std::string, pgwire::ScramVerifier> users;   // none: trust
    std::shared_ptr<http::TlsContext> tls;             // none: SSLRequest answered 'N'
    std::chrono::milliseconds lock_timeout{30000};     // when the session's lock_timeout is 0
    std::chrono::seconds checkpoint_interval{60};
};

class Server {
public:
    Server(sql::Database db, ServerOptions options);

    // A connection's life, on its fiber.
    void serve(std::unique_ptr<http::TcpStream> tcp);

    // Every `checkpoint_interval`, a file database with changes is written
    // when no transaction holds it; at stop too.
    void tick();
    void checkpoint_now();
    void stop();

    size_t sessions() const noexcept { return sessions_.size(); }

private:
    friend class Session;

    // The transaction lock: waits while another session holds it.
    // ErrorCode as 55P03 at the timeout, 57014 when the waiter is canceled.
    Expected<void> acquire(Session& s);
    void release(Session& s);
    void cancel(int32_t pid, int32_t key);
    void checkpoint_if_due(bool force);

    sql::Database db_;
    ServerOptions options_;
    fibers::mutex mutex_;
    fibers::condition_variable cv_;
    Session* owner_{};
    std::map<int32_t, Session*> sessions_;            // by their process id (BackendKeyData)
    int32_t next_pid_{1000};
    bool dirty_{};                                    // changes since the last checkpoint
    std::chrono::steady_clock::time_point last_checkpoint_{std::chrono::steady_clock::now()};
    bool stopping_{};
};

}
