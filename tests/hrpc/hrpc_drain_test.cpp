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

// The graceful end of a session (docs/hrpc-quic.md, "Graceful end", steps 7
// and 8) and the session's limit on declared channels, over the transport
// the client program runs on (tcp, h2, h2c, h3, quic): a server in this
// process on a free port, stopped while calls run. Server::stop() drains:
// SESSION_DRAIN, calls that arrive later are refused (ErrorCode::REFUSED at
// the caller), running calls finish, and what runs past the deadline fails
// with CLOSED.

#include "hrpc_tests_common.hpp"
#include "hrpc_test_transport.hpp"

#include <memoria/reactor/reactor.hpp>

#include <chrono>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::hrpc;
using namespace std::chrono_literals;

namespace {

constexpr UID256 SLEEP    = UID256{81ull, 82ull, 83ull, 84ull};
constexpr UID256 QUICK    = UID256{85ull, 86ull, 87ull, 88ull};
constexpr UID256 CHANNELS = UID256{89ull, 90ull, 91ull, 92ull};

int handlers_run = 0;
int handlers_done = 0;

void sleep_ms(int64_t ms) {
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(ms));
}

// Sleeps ARG1 ms, or until it is cancelled.
Expected<Response> sleep_handler(ContextPtr ctx)
{
    handlers_run++;
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t ms, params.expect_i64(ARG1));
    auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!ctx->is_cancelled() && std::chrono::steady_clock::now() < until) {
        sleep_ms(5);
    }
    handlers_done++;
    return Response::ok(ms);
}

Expected<Response> quick_handler(ContextPtr ctx)
{
    handlers_run++;
    handlers_done++;
    return Response::ok(true);
}

// Counts its channels.
Expected<Response> channels_handler(ContextPtr ctx)
{
    handlers_run++;
    handlers_done++;
    return Response::ok(static_cast<int64_t>(ctx->input_channels() + ctx->output_channels()));
}

Request sleep_request(int64_t ms)
{
    auto rq = Request::make();
    rq.set_parameter(ARG1, ms);
    return rq;
}

struct DrainServer {
    PoolSharedPtr<st::Server> server;
    std::vector<PoolSharedPtr<st::Session>> sessions;
    std::vector<std::string> results;
    std::vector<fibers::fiber> loops;
    fibers::fiber acceptor;

    DrainServer()
    {
        auto endpoints = st::EndpointRepository::make();
        endpoints->add_handler(SLEEP, sleep_handler);
        endpoints->add_handler(QUICK, quick_handler);
        endpoints->add_handler(CHANNELS, channels_handler);
        server = require_value(make_test_server(endpoints, 0));
        require_value(server->listen());
        acceptor = fibers::fiber([this] {
            while (true) {
                auto session = server->new_session();
                if (!session) {
                    break;
                }
                sessions.push_back(*session);
                loops.emplace_back([this, s = *session] {
                    auto r = s->handle_messages();
                    results.push_back(r ? std::string("ok") : std::string(to_string(error_code(r.error()))));
                });
            }
        });
    }

    ~DrainServer() {
        stop(0ms);
    }

    uint16_t port() {return test_server_port(*server);}

    // Stops with `drain`; how long it took.
    std::chrono::milliseconds stop(std::chrono::milliseconds drain)
    {
        auto t0 = std::chrono::steady_clock::now();
        if (acceptor.joinable()) {
            require_value(server->stop(drain));
            (void)acceptor.join();
            for (auto& l: loops) {
                if (l.joinable()) {
                    (void)l.join();
                }
            }
        }
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    }
};

struct DrainClient {
    PoolSharedPtr<st::Session> session;
    fibers::fiber loop;
    std::string result;
    bool drained{false};

    explicit DrainClient(uint16_t port)
    {
        session = require_value(open_test_session(st::EndpointRepository::make(), port));
        session->set_drain_listener([this] { drained = true; });
        loop = fibers::fiber([this] {
            auto r = session->handle_messages();
            result = r ? std::string("ok") : std::string(to_string(error_code(r.error())));
        });
    }

    ~DrainClient() {
        finish();
    }

    void finish()
    {
        if (loop.joinable()) {
            (void)session->close();
            (void)loop.join();
        }
    }
};

template <typename Pred>
bool eventually(Pred pred, std::chrono::milliseconds timeout = 3s)
{
    auto until = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= until) {
            return false;
        }
        sleep_ms(5);
    }
    return true;
}

ErrorCode code_of(const Error& e) {
    return error_code(e);
}

}


TEST_CASE( "Drain: the server's stop lets running calls finish and refuses new ones" ) {
    handlers_run = handlers_done = 0;
    DrainServer server;
    DrainClient client(server.port());

    // A call so that the session is negotiated and the server has seen one.
    REQUIRE(require_value(require_value(client.session->call(QUICK, Request::make()))->wait()).status_code() == StatusCode::OK);

    std::vector<PoolSharedPtr<st::Call>> running;
    for (int i = 0; i < 3; i++) {
        running.push_back(require_value(client.session->call(SLEEP, sleep_request(300))));
    }
    REQUIRE(eventually([] { return handlers_run == 4; }));

    std::chrono::milliseconds took{};
    fibers::fiber stopper([&] { took = server.stop(5s); });

    // The drain reaches the client: it reports it, and makes no new calls.
    REQUIRE(eventually([&] { return client.drained; }));
    CHECK(client.session->peer_draining());
    auto late = client.session->call(QUICK, Request::make());
    REQUIRE(!late);
    CHECK(code_of(late.error()) == ErrorCode::REFUSED);

    // The running calls finish with their responses.
    for (auto& c: running) {
        auto rs = require_value(c->wait());
        CHECK(rs.status_code() == StatusCode::OK);
        CHECK(rs.result().value().as_i64().value() == 300);
    }
    (void)stopper.join();
    CHECK(handlers_done == 4);
    CHECK(took < 3s);

    // The server closed the session when the calls had ended: an orderly end
    // on both sides.
    REQUIRE(eventually([&] { return client.session->is_closed(); }));
    client.finish();
    CHECK(client.result == "ok");
    REQUIRE(server.results.size() == 1);
    CHECK(server.results[0] == "ok");
}


TEST_CASE( "Drain: calls made while the drain is under way either run or are refused" ) {
    handlers_run = handlers_done = 0;
    DrainServer server;
    DrainClient client(server.port());
    REQUIRE(require_value(require_value(client.session->call(QUICK, Request::make()))->wait()).status_code() == StatusCode::OK);
    // A call that holds the session open while the drain goes on.
    auto holder = require_value(client.session->call(SLEEP, sleep_request(400)));

    int ok = 0, refused = 0, other = 0;
    bool done = false;
    fibers::fiber caller([&] {
        while (!done) {
            auto call = client.session->call(QUICK, Request::make());
            if (!call) {
                if (code_of(call.error()) == ErrorCode::REFUSED) {
                    refused++;
                }
                else {
                    other++;
                }
                break;
            }
            auto rs = (*call)->wait();
            if (rs) {
                ok++;
            }
            else if (code_of(rs.error()) == ErrorCode::REFUSED) {
                refused++;
            }
            else {
                other++;
            }
        }
    });
    sleep_ms(30);
    fibers::fiber stopper([&] { (void)server.stop(5s); });
    (void)caller.join();
    done = true;
    (void)stopper.join();

    CHECK(require_value(holder->wait()).status_code() == StatusCode::OK);
    CHECK(refused >= 1);
    CHECK(other == 0);
    // Every call that got a response ran; none ran without the caller
    // knowing.
    CHECK(handlers_run == ok + 2);
}


TEST_CASE( "Drain: calls still running at the deadline fail with CLOSED" ) {
    handlers_run = handlers_done = 0;
    DrainServer server;
    DrainClient client(server.port());
    REQUIRE(require_value(require_value(client.session->call(QUICK, Request::make()))->wait()).status_code() == StatusCode::OK);

    auto slow = require_value(client.session->call(SLEEP, sleep_request(10'000)));
    REQUIRE(eventually([] { return handlers_run == 2; }));

    auto took = server.stop(300ms);
    CHECK(took >= 250ms);
    CHECK(took < 5s);

    auto rs = slow->wait();
    REQUIRE(!rs);
    CHECK(code_of(rs.error()) == ErrorCode::CLOSED);
    // The handler was cancelled with the session.
    CHECK(eventually([] { return handlers_done == 2; }));
    CHECK(eventually([&] { return client.session->is_closed(); }));
}


TEST_CASE( "Drain: a session drained by this side refuses the peer's calls and closes when idle" ) {
    handlers_run = handlers_done = 0;
    DrainServer server;
    DrainClient client(server.port());
    REQUIRE(require_value(require_value(client.session->call(QUICK, Request::make()))->wait()).status_code() == StatusCode::OK);
    REQUIRE(eventually([&] { return server.sessions.size() == 1; }));

    // The client drains its own side: it makes no new calls, and with none
    // running it closes.
    require_value(client.session->drain());
    CHECK(client.session->is_draining());
    auto late = client.session->call(QUICK, Request::make());
    REQUIRE(!late);
    CHECK(code_of(late.error()) == ErrorCode::REFUSED);
    CHECK(eventually([&] { return client.session->is_closed(); }));
    CHECK(eventually([&] { return server.results.size() == 1; }));
    client.finish();
    CHECK(client.result == "ok");
}


TEST_CASE( "Limits: a call that declares more channels than the limit is not run" ) {
    handlers_run = handlers_done = 0;
    DrainServer server;
    DrainClient client(server.port());

    auto at_limit = Request::make();
    at_limit.set_input_channels(16);
    at_limit.set_output_channels(16);
    auto rs = require_value(require_value(client.session->call(CHANNELS, at_limit))->wait());
    CHECK(rs.status_code() == StatusCode::OK);
    CHECK(rs.result().value().as_i64().value() == 32);
    CHECK(handlers_run == 1);

    auto past = Request::make();
    past.set_output_channels(17);
    auto refused = require_value(require_value(client.session->call(CHANNELS, past))->wait());
    REQUIRE(refused.status_code() == StatusCode::ERROR);
    CHECK(refused.error().type() == ErrorType::HRPC);
    CHECK(refused.error().get(HrpcError::CODE).value().as_i64().value() == static_cast<int64_t>(HrpcErrors::LIMIT));
    CHECK(refused.error().description().find("the limit is 16") != std::string::npos);
    CHECK(handlers_run == 1);

    // The session goes on.
    CHECK(require_value(require_value(client.session->call(QUICK, Request::make()))->wait()).status_code() == StatusCode::OK);
}
