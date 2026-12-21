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

// Session routes (docs/http-design.md, "Session routes"): streams exempt from
// the body limit and the body timeout, counted apart from requests, kept
// alive by PINGs, told when the server stops.

#include "http_test_support.hpp"

#include <memoria/http/client.hpp>
#include <memoria/http/h2_client.hpp>
#include <memoria/http/h3_client.hpp>
#include <memoria/http/server.hpp>

#include <memoria/reactor/reactor.hpp>

#include <thread>

using namespace memoria;
using namespace memoria::http;
using namespace memoria::http::tests;
using namespace std::chrono_literals;

namespace {

const reactor::IPAddress LOCALHOST(127, 0, 0, 1);

// What the session handlers saw.
struct SessionSeen {
    int handlers{0};
    int observed{0};
    bool draining{false};
    bool reset{false};
    std::string protocol;
    int64_t stream_id{-1};
};
SessionSeen seen;

// Echoes the request body until it ends, or until the server stops.
Expected<void> echo_session(Request&, SessionStream& s)
{
    seen.handlers++;
    seen.protocol = std::string(s.protocol());
    seen.stream_id = s.stream_id();
    s.set_observer([&s] {
        seen.observed++;
        seen.draining = seen.draining || s.draining();
        seen.reset = seen.reset || s.is_reset();
    });
    LOGOS_TRY_VOID(s.start(200, {{"content-type", "application/octet-stream"}}));
    LOGOS_TRY_VOID(s.flush());
    while (true)
    {
        auto piece = s.read();
        if (!piece) {
            return std::unexpected(std::move(piece.error()));
        }
        if (piece->empty()) {
            break;
        }
        std::string text(reinterpret_cast<const char*>(piece->data()), piece->size());
        if (text == "bye") {
            break;      // the client asks the server to end first
        }
        if (text.size() >= 4096) {
            // Large pieces go back without a copy.
            auto owned = std::make_unique<std::string>(std::move(text));
            const uint8_t* data = reinterpret_cast<const uint8_t*>(owned->data());
            std::size_t size = owned->size();
            LOGOS_TRY_VOID(s.write_owned(OwnedBytes::of(std::move(owned), data, size)));
        }
        else {
            LOGOS_TRY_VOID(s.write(text));
        }
        LOGOS_TRY_VOID(s.flush());
    }
    return s.finish({});
}

Routes session_routes()
{
    Routes routes;
    routes.add_session(Method::POST, "/session", echo_session);
    routes.add(Method::GET, "/hello", [](Request&) -> Expected<Response> {
        return Response::text(200, "hello\n");
    });
    return routes;
}

ServerConfig session_config()
{
    ServerConfig c;
    c.on_error = [](const Error& e) {
        note("server error: " + to_string(e));
    };
    // A session is not held to these.
    c.timeouts.body = 200ms;
    c.limits.max_body_bytes = 1024;
    // Nor counted against these.
    c.http2.max_concurrent_streams = 1;
    c.http3.max_concurrent_streams = 1;
    c.sessions.max_per_connection = 2;
    return c;
}

std::shared_ptr<TlsContext> h3_server_tls()
{
    TlsServerConfig sc;
    sc.certificate = pki().localhost;
    sc.alpn = {"h3"};
    sc.min_version = TlsVersion::TLS_1_3;
    return REQUIRE_OK(TlsContext::server(sc));
}

std::shared_ptr<TlsContext> h3_client_tls()
{
    TlsClientConfig cc;
    cc.ca_file = pki().ca_file;
    cc.alpn = {"h3"};
    cc.min_version = TlsVersion::TLS_1_3;
    return REQUIRE_OK(TlsContext::client(cc));
}

std::string text_of(std::span<const uint8_t> piece) {
    return std::string(reinterpret_cast<const char*>(piece.data()), piece.size());
}

// Writes `data` and reads until as much came back.
template <typename Stream>
std::string echo(Stream& s, const std::string& data)
{
    REQUIRE_OK(s.write(data));
    std::string back;
    while (back.size() < data.size()) {
        auto piece = REQUIRE_OK(s.read());
        if (piece.empty()) {
            break;
        }
        back += text_of(piece);
    }
    return back;
}

template <typename Stream>
bool reads_to_end(Stream& s)
{
    while (true) {
        auto piece = s.read();
        if (!piece) {
            return false;
        }
        if (piece->empty()) {
            return true;
        }
    }
}

template <typename Client>
void check_sessions(Client& c, const char* proto, Server& server)
{
    ClientRequest rq{.method = "POST", .target = "/session"};
    auto s1 = REQUIRE_OK(c.open(rq));
    CHECK(REQUIRE_OK(s1->response()).status == 200, fmt::format("{}: a session starts", proto));
    std::string big(8 * 1024, 'b');
    CHECK(echo(*s1, big) == big, fmt::format("{}: 8 KiB through a session whose route limit is 1 KiB", proto));

    fibers::this_fiber::sleep_for(500ms);
    CHECK(echo(*s1, "after a pause") == "after a pause",
          fmt::format("{}: a session that waits longer than the body timeout goes on", proto));

    auto s2 = REQUIRE_OK(c.open(rq));
    CHECK(REQUIRE_OK(s2->response()).status == 200, fmt::format("{}: a second session", proto));
    auto hello = c.get("/hello");
    CHECK(hello && hello->status == 200,
          fmt::format("{}: a request beside two sessions with a request limit of one", proto));

    auto s3 = REQUIRE_OK(c.open(rq));
    auto refused = s3->response();
    CHECK(refused && refused->status == 503, fmt::format("{}: a third session gets 503", proto));

    CHECK(seen.protocol == proto, fmt::format("{}: the stream says its protocol: {}", proto, seen.protocol));
    CHECK(server.stats().live_sessions == 2, fmt::format("{}: two live sessions", proto));

    // The client ends one, the server the other.
    REQUIRE_OK(s1->finish());
    CHECK(reads_to_end(*s1), fmt::format("{}: the server ends a session the client ended", proto));
    REQUIRE_OK(s2->write("bye"));
    CHECK(reads_to_end(*s2), fmt::format("{}: the server ends its side first", proto));
    // HTTP/2: the server follows its END_STREAM with RST_STREAM NO_ERROR
    // (RFC 9113, 8.1), and the stream is closed already.
    (void)s2->finish();
    fibers::this_fiber::sleep_for(100ms);

    ServerStats stats = server.stats();
    CHECK(stats.sessions == 2 && stats.sessions_refused == 1 && stats.live_sessions == 0,
          fmt::format("{}: sessions {}, refused {}, live {}", proto, stats.sessions, stats.sessions_refused, stats.live_sessions));
}

}


HTTP_TEST(session_h2_routes)
{
    seen = {};
    auto server = REQUIRE_OK(Server::start(session_config(), session_routes()));
    auto c = REQUIRE_OK(Http2Client::connect(LOCALHOST, server->port()));
    REQUIRE_OK(c->get("/hello"));
    CHECK(c->peer_max_concurrent_streams() == 3, fmt::format("SETTINGS_MAX_CONCURRENT_STREAMS is requests + sessions: {}",
                                                             c->peer_max_concurrent_streams()));
    check_sessions(*c, "h2c", *server);
    REQUIRE_OK(c->close());

    // HTTP/1.1 has no sessions.
    auto h1 = REQUIRE_OK(Client::connect(LOCALHOST, server->port()));
    auto r = REQUIRE_OK(h1->request({.method = "POST", .target = "/session", .body = "x"}));
    CHECK(r.status == 505, fmt::format("HTTP/1.1 to a session route: {}", r.status));
    REQUIRE_OK(h1->close());
    REQUIRE_OK(server->stop());
}

HTTP_TEST(session_h3_routes)
{
    seen = {};
    ServerConfig config = session_config();
    config.http3.enabled = true;
    config.http3.tls = h3_server_tls();
    config.http3.retry = Http3Config::Retry::NEVER;
    auto server = REQUIRE_OK(Server::start(config, session_routes()));
    Http3ClientConfig cc;
    cc.tls = h3_client_tls();
    cc.server_name = "localhost";
    auto c = REQUIRE_OK(Http3Client::connect(LOCALHOST, server->h3_port(), cc));
    check_sessions(*c, "h3", *server);
    REQUIRE_OK(c->close());
    REQUIRE_OK(server->stop());
}

// A connection with a session and nothing to say gets PINGs; one that stops
// answering them is closed, and its session handler learns.
HTTP_TEST_THREADS(session_h2_keepalive, 2)
{
    seen = {};
    ServerConfig config = session_config();
    config.sessions.keepalive = 100ms;
    config.sessions.keepalive_timeout = 300ms;
    auto server = REQUIRE_OK(Server::start(config, session_routes()));
    uint16_t port = server->port();

    std::unique_ptr<Http2Client> c;
    std::unique_ptr<Http2Stream> s;
    reactor::engine().run_at_v(1, [&] {
        c = REQUIRE_OK(Http2Client::connect(LOCALHOST, port));
        s = REQUIRE_OK(c->open({.method = "POST", .target = "/session"}));
        REQUIRE_OK(s->response());
        fibers::this_fiber::sleep_for(600ms);
        CHECK(echo(*s, "still here") == "still here", "an idle session stays");
    });
    ServerStats stats = server->stats();
    CHECK(stats.keepalive_pings >= 2, fmt::format("PINGs on the idle connection: {}", stats.keepalive_pings));
    CHECK(stats.keepalive_timeouts == 0, "all answered");

    // The client's thread stops: no ACK comes.
    reactor::engine().run_at_v(1, [&] {
        std::this_thread::sleep_for(1000ms);
    });
    fibers::this_fiber::sleep_for(100ms);
    stats = server->stats();
    CHECK(stats.keepalive_timeouts == 1, fmt::format("the connection without ACKs is closed: {}", stats.keepalive_timeouts));
    CHECK(seen.reset, "the session's handler was told");
    CHECK(stats.live_sessions == 0, "the session ended");

    reactor::engine().run_at_v(1, [&] {
        s.reset();
        c.reset();
    });
    REQUIRE_OK(server->stop());
}

// stop() tells the sessions: they end their streams and stop() does not wait
// for its drain time.
HTTP_TEST(session_drain_on_stop)
{
    for (bool h3: {false, true})
    {
        seen = {};
        ServerConfig config = session_config();
        if (h3) {
            config.http3.enabled = true;
            config.http3.tls = h3_server_tls();
            config.http3.retry = Http3Config::Retry::NEVER;
        }
        auto server = REQUIRE_OK(Server::start(config, session_routes()));
        const char* proto = h3 ? "h3" : "h2c";

        // The handler of this route ends its session when told to.
        bool ended_by_drain = false;
        std::unique_ptr<Http2Client> c2;
        std::unique_ptr<Http3Client> c3;
        std::unique_ptr<Http2Stream> s2;
        std::unique_ptr<Http3Stream> s3;
        if (h3) {
            Http3ClientConfig cc;
            cc.tls = h3_client_tls();
            cc.server_name = "localhost";
            c3 = REQUIRE_OK(Http3Client::connect(LOCALHOST, server->h3_port(), cc));
            s3 = REQUIRE_OK(c3->open({.method = "POST", .target = "/session"}));
            REQUIRE_OK(s3->response());
        }
        else {
            c2 = REQUIRE_OK(Http2Client::connect(LOCALHOST, server->port()));
            s2 = REQUIRE_OK(c2->open({.method = "POST", .target = "/session"}));
            REQUIRE_OK(s2->response());
        }

        auto t0 = std::chrono::steady_clock::now();
        fibers::fiber stopper([&] {
            REQUIRE_OK(server->stop(5000ms));
        });
        // The echo handler reads; its read fails or ends only when the
        // stream does. The observer saw the drain first.
        while (seen.observed == 0) {
            fibers::this_fiber::sleep_for(5ms);
        }
        ended_by_drain = seen.draining;
        if (h3) {
            REQUIRE_OK(s3->finish());
            (void)reads_to_end(*s3);
        }
        else {
            REQUIRE_OK(s2->finish());
            (void)reads_to_end(*s2);
        }
        (void)stopper.join();
        auto took = std::chrono::steady_clock::now() - t0;
        CHECK(ended_by_drain, fmt::format("{}: the session's observer saw the drain", proto));
        CHECK(took < 3000ms, fmt::format("{}: stop() took {} ms of its 5000", proto,
                                         std::chrono::duration_cast<std::chrono::milliseconds>(took).count()));
        s2.reset();
        s3.reset();
        c2.reset();
        c3.reset();
    }
}
