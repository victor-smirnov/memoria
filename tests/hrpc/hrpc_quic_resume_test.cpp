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

// Resumption over QUIC (docs/hrpc-quic.md, step 12): TLS session tickets
// keyed from the port's secret and rotated, the client's store of tickets
// and tokens, NEW_TOKEN tokens that let a returning client skip a Retry.
// Each check reads what OpenSSL and ngtcp2 did: SSL_session_reused() on both
// sides (QuicSessionStats::tls_resumed, QuicStats::resumed_handshakes), the
// Retry packets the client took, the tokens the server took and refused.

#include "hrpc_tests_common.hpp"
#include "hrpc_test_transport.hpp"

#include <memoria/hrpc/hrpc_impl_session.hpp>
#include <memoria/reactor/hrpc/quic.hpp>
#include <memoria/reactor/reactor.hpp>

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <cstdlib>
#include <string_view>
#include <vector>

using namespace memoria;
using namespace memoria::hrpc;
using namespace std::chrono_literals;

using memoria::reactor::hrpc::QuicServer;
using memoria::reactor::hrpc::QuicServerConfig;
using memoria::reactor::hrpc::QuicClientOptions;
using memoria::reactor::hrpc::QuicSessionStats;

namespace {

constexpr UID256 ADD = UID256{401ull, 402ull, 403ull, 404ull};

// A configured secret of 32 bytes, as a cluster would set one.
const std::string SECRET = "memoria resumption test secret 0123456789";

bool skip_unless_quic() {
    return !test_transport().is_quic();
}

Expected<Response> add_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t a, params.expect_i64(ARG1));
    LOGOS_TRY(int64_t b, params.expect_i64(ARG2));
    return Response::ok(a + b);
}

std::string code_of(const Expected<void>& r) {
    return r ? std::string("ok") : std::string(to_string(error_code(r.error())));
}

struct ServerSetup {
    uint16_t port{0};
    std::string secret;
    std::chrono::milliseconds rotation{std::chrono::hours(12)};
    quic::QuicConfig::Retry retry{quic::QuicConfig::Retry::NEVER};
    uint32_t retry_above_handshakes{64};
    std::chrono::milliseconds new_token_lifetime{std::chrono::hours(1)};
};

// A server in this process, its sessions each in a fiber of its own.
struct Server {
    PoolSharedPtr<QuicServer> server;
    std::vector<PoolSharedPtr<st::Session>> sessions;
    std::vector<std::string> results;
    std::vector<fibers::fiber> loops;
    fibers::fiber acceptor;

    explicit Server(const ServerSetup& setup)
    {
        auto endpoints = st::EndpointRepository::make();
        endpoints->add_handler(ADD, add_handler);
        quic::TlsServerConfig sc;
        sc.certificate = {test_transport().pki + "/localhost.pem", test_transport().pki + "/localhost.key"};
        sc.alpn = {std::string(reactor::hrpc::HRPC_QUIC_ALPN)};
        sc.min_version = quic::TlsVersion::TLS_1_3;
        sc.ticket_rotation = setup.rotation;
        QuicServerConfig config = test_quic_server_config(setup.port);
        config.quic.tls = require_value(quic::TlsContext::server(sc));
        config.quic.retry = setup.retry;
        config.quic.retry_above_handshakes = setup.retry_above_handshakes;
        config.quic.new_token_lifetime = setup.new_token_lifetime;
        config.secret = setup.secret;
        server = require_value(reactor::hrpc::make_quic_server(std::move(config), endpoints));
        require_value(server->listen());
        acceptor = fibers::fiber([this] {
            while (true) {
                auto session = server->new_session();
                if (!session) {
                    break;
                }
                sessions.push_back(*session);
                loops.emplace_back([this, s = *session] {
                    results.push_back(code_of(s->handle_messages()));
                });
            }
        });
    }

    ~Server() {
        stop();
    }

    void stop()
    {
        if (!acceptor.joinable()) {
            return;
        }
        (void)server->stop(500ms);
        (void)acceptor.join();
        for (auto& l: loops) {
            if (l.joinable()) {
                (void)l.join();
            }
        }
    }

    uint16_t port() const {return server->port();}
    quic::QuicStats stats() const {return server->stats();}
    QuicSessionStats session_stats(std::size_t i) const {
        return reactor::hrpc::quic_session_stats(sessions.at(i)).value();
    }
};

QuicClientOptions client_options(uint16_t port, std::shared_ptr<quic::QuicResumptionStore> store)
{
    QuicClientOptions o = test_quic_client_options(port);
    o.quic.resumption = std::move(store);
    o.quic.handshake_timeout = 3'000ms;
    return o;
}

// A session that makes one call and closes: what its handshake was.
struct Visit {
    QuicSessionStats stats;
    std::chrono::steady_clock::duration setup{};
};

Visit visit(const QuicClientOptions& options)
{
    auto t0 = std::chrono::steady_clock::now();
    auto session = require_value(reactor::hrpc::open_quic_session(options, st::EndpointRepository::make()));
    fibers::fiber loop([&] { (void)session->handle_messages(); });
    auto rq = Request::make();
    rq.set_parameter(ARG1, 2);
    rq.set_parameter(ARG2, 3);
    auto rs = require_value(require_value(session->call(ADD, rq))->wait());
    Visit v;
    v.setup = std::chrono::steady_clock::now() - t0;
    CHECK(rs.result().value().as_i64().value() == 5);
    v.stats = reactor::hrpc::quic_session_stats(session).value();
    (void)session->close();
    (void)loop.join();
    return v;
}

std::string key_of(uint16_t port) {
    return quic::QuicResumptionStore::key("localhost", port, "");
}

double median_us(std::vector<double> v)
{
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// Sleeps until the ticket rotation's period is `period` or later.
void sleep_until_period(std::chrono::milliseconds rotation, uint64_t period)
{
    while (quic::tls_ticket_period(rotation) < period) {
        fibers::this_fiber::sleep_for(10ms);
    }
}

}


TEST_CASE( "QUIC resumption: a returning client resumes TLS with a ticket of its last session", "[resume]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    Server server(ServerSetup{});
    auto store = quic::QuicResumptionStore::make();
    auto options = client_options(server.port(), store);

    Visit first = visit(options);
    CHECK(!first.stats.ticket_offered);
    CHECK(!first.stats.tls_resumed);
    // OpenSSL's server sends two tickets after a full handshake.
    CHECK(store->tickets(key_of(server.port())) == 2);

    for (int i = 0; i < 4; i++) {
        Visit again = visit(options);
        CHECK(again.stats.ticket_offered);
        CHECK(again.stats.tls_resumed);
    }
    // The server's side: OpenSSL resumed the sessions, and renewed the
    // tickets each time (a ticket is used once).
    CHECK(server.stats().resumed_handshakes == 4);
    REQUIRE(server.sessions.size() == 5);
    CHECK(!server.session_stats(0).tls_resumed);
    CHECK(server.session_stats(4).tls_resumed);
    CHECK(store->tickets(key_of(server.port())) >= 1);
    CHECK(store->stats().tickets_taken == 4);
    CHECK(server.stats().tls_failures == 0);

    // Another client context with the same CA and no certificate shares the
    // store's tickets (the same key); a store of its own has none.
    Visit fresh = visit(client_options(server.port(), quic::QuicResumptionStore::make()));
    CHECK(!fresh.stats.tls_resumed);
}


TEST_CASE( "QUIC resumption: a resumed handshake is faster than a full one", "[resume]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    Server server(ServerSetup{});
    auto store = quic::QuicResumptionStore::make();
    auto resuming = client_options(server.port(), store);
    auto full = client_options(server.port(), nullptr);
    (void)visit(resuming);
    (void)visit(full);

    // Alternated, so that the machine's load falls on both alike.
    std::vector<double> full_us, resumed_us;
    for (int i = 0; i < 21; i++)
    {
        Visit f = visit(full);
        CHECK(!f.stats.tls_resumed);
        full_us.push_back(std::chrono::duration<double, std::micro>(f.setup).count());
        Visit r = visit(resuming);
        CHECK(r.stats.tls_resumed);
        resumed_us.push_back(std::chrono::duration<double, std::micro>(r.setup).count());
    }
    // The best of each, which a loaded machine moves least; the medians
    // for the log.
    double f = *std::min_element(full_us.begin(), full_us.end());
    double r = *std::min_element(resumed_us.begin(), resumed_us.end());
    WARN("setup and first call: full " << f << " us best, " << median_us(full_us) << " us median; resumed "
         << r << " us best, " << median_us(resumed_us) << " us median");
    // The resumption itself is checked above (tls_resumed); the timing is
    // strict only on request, as the spikes' timing checks are, because a
    // loaded machine can reorder two setups that differ by about 16%.
    const char* strict = std::getenv("MEMORIA_SPIKE_STRICT_TIMING");
    if (strict && std::string_view(strict) == "1") {
        CHECK(r < f);
    }
    else if (!(r < f)) {
        WARN("a resumed setup was not faster than a full one on this run");
    }
}


TEST_CASE( "QUIC resumption: tickets of rotated-out keys and of other secrets fall back to a full handshake", "[resume]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    SECTION("the previous period's key is taken, the one before it is not") {
        // One second per period: a ticket made in period p is taken in p and
        // p + 1, not in p + 2; its lifetime is two periods.
        constexpr auto ROTATION = 1'000ms;
        Server server(ServerSetup{.rotation = ROTATION});
        auto store = quic::QuicResumptionStore::make();
        auto options = client_options(server.port(), store);

        // A ticket made early in its period, used in the next one: taken.
        sleep_until_period(ROTATION, quic::tls_ticket_period(ROTATION) + 1);
        uint64_t made = quic::tls_ticket_period(ROTATION);
        (void)visit(options);
        sleep_until_period(ROTATION, made + 1);
        Visit next = visit(options);
        CHECK(next.stats.ticket_offered);
        CHECK(next.stats.tls_resumed);

        // A ticket made late in its period, used two periods on and within
        // its lifetime: the client offers it, the server's key for it is
        // gone, and the handshake is a full one.
        auto into_period = [&] {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            return ms % ROTATION.count();
        };
        while (into_period() < 800) {
            fibers::this_fiber::sleep_for(10ms);
        }
        uint64_t late_made = quic::tls_ticket_period(ROTATION);
        Visit renew = visit(options);
        CHECK(renew.stats.tls_resumed);
        CHECK(quic::tls_ticket_period(ROTATION) == late_made);
        sleep_until_period(ROTATION, late_made + 2);
        Visit late = visit(options);
        CHECK(late.stats.ticket_offered);
        CHECK(!late.stats.tls_resumed);
        CHECK(server.stats().tls_failures == 0);
        // The full handshake gave new tickets of the current key.
        Visit after = visit(options);
        CHECK(after.stats.tls_resumed);
    }
    SECTION("a server with another secret takes none; one with the same secret takes them all") {
        auto store = quic::QuicResumptionStore::make();
        uint16_t port;
        {
            Server first(ServerSetup{.secret = SECRET});
            port = first.port();
            (void)visit(client_options(port, store));
        }
        {
            // The same port, another secret (random): the ticket's name is
            // not of its keys.
            Server other(ServerSetup{.port = port});
            Visit v = visit(client_options(port, store));
            CHECK(v.stats.ticket_offered);
            CHECK(!v.stats.tls_resumed);
            CHECK(other.stats().tls_failures == 0);
        }
        // Tickets of the server with the secret, then a server restarted with
        // it: another process with the same configured secret is the same.
        store->clear();
        {
            Server first(ServerSetup{.port = port, .secret = SECRET});
            (void)visit(client_options(port, store));
        }
        {
            Server restarted(ServerSetup{.port = port, .secret = SECRET});
            Visit v = visit(client_options(port, store));
            CHECK(v.stats.tls_resumed);
            CHECK(restarted.stats().resumed_handshakes == 1);
        }
    }
}


TEST_CASE( "QUIC NEW_TOKEN: a returning client skips the Retry of a server under load", "[resume]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    // Under load from the first handshake on (retry_above_handshakes 0): a
    // client without a token gets a Retry.
    ServerSetup setup{.retry = quic::QuicConfig::Retry::UNDER_LOAD, .retry_above_handshakes = 0};

    SECTION("the token of the last connection validates the address") {
        Server server(setup);
        auto store = quic::QuicResumptionStore::make();
        auto options = client_options(server.port(), store);
        Visit first = visit(options);
        CHECK(first.stats.retries == 1);
        CHECK(!first.stats.token_sent);
        CHECK(server.stats().new_tokens_sent == 1);
        CHECK(store->has_token(key_of(server.port())));

        for (int i = 0; i < 3; i++) {
            Visit again = visit(options);
            CHECK(again.stats.token_sent);
            CHECK(again.stats.retries == 0);
            CHECK(again.stats.tls_resumed);
        }
        CHECK(server.stats().new_tokens_taken == 3);
        // A Retry for each datagram of the first ClientHello (with OpenSSL
        // 3.5's X25519MLKEM768 key share it is 1.5 KB, two Initials); the
        // client takes one.
        CHECK(server.stats().retries >= 1);
        CHECK(server.stats().invalid_tokens == 0);
    }
    SECTION("a token from another address is refused: a Retry") {
        Server server(setup);
        auto store = quic::QuicResumptionStore::make();
        (void)visit(client_options(server.port(), store));
        REQUIRE(store->has_token(key_of(server.port())));
        // 127.0.0.2 is the loopback too, another address for the token.
        auto moved = client_options(server.port(), store);
        moved.quic.bind_address = reactor::IPAddress(127, 0, 0, 2);
        Visit v = visit(moved);
        CHECK(v.stats.token_sent);
        CHECK(v.stats.retries == 1);
        // Once for each Initial datagram of the ClientHello.
        CHECK(server.stats().invalid_tokens >= 1);
        CHECK(server.stats().new_tokens_taken == 0);
        // Its new token is for 127.0.0.2; from there it is taken.
        Visit back = visit(moved);
        CHECK(back.stats.token_sent);
        CHECK(back.stats.retries == 0);
    }
    SECTION("an expired token is refused: a Retry") {
        setup.new_token_lifetime = 300ms;
        Server server(setup);
        auto store = quic::QuicResumptionStore::make();
        auto options = client_options(server.port(), store);
        (void)visit(options);
        Visit soon = visit(options);
        CHECK(soon.stats.token_sent);
        CHECK(soon.stats.retries == 0);
        fibers::this_fiber::sleep_for(500ms);
        Visit late = visit(options);
        CHECK(late.stats.token_sent);
        CHECK(late.stats.retries == 1);
        CHECK(server.stats().invalid_tokens >= 1);
    }
    SECTION("a server without Retry sends no token") {
        Server server(ServerSetup{});
        auto store = quic::QuicResumptionStore::make();
        (void)visit(client_options(server.port(), store));
        CHECK(server.stats().new_tokens_sent == 0);
        CHECK(!store->has_token(key_of(server.port())));
    }
}


TEST_CASE( "QUIC resumption: the suites' sessions resume", "[resume]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    // open_test_session() keeps its tickets in test_quic_resumption().
    Server server(ServerSetup{});
    for (int i = 0; i < 3; i++)
    {
        auto session = require_value(open_test_session(st::EndpointRepository::make(), server.port()));
        fibers::fiber loop([&] { (void)session->handle_messages(); });
        auto rq = Request::make();
        rq.set_parameter(ARG1, i);
        rq.set_parameter(ARG2, 1);
        CHECK(require_value(require_value(session->call(ADD, rq))->wait()).result().value().as_i64().value() == i + 1);
        CHECK(reactor::hrpc::quic_session_stats(session).value().tls_resumed == (i > 0));
        (void)session->close();
        (void)loop.join();
    }
}
