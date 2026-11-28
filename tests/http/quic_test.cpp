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

// The QUIC layer's application registry (docs/hrpc-quic.md, "Refactor",
// step 4): one UDP port serving HTTP/3 and a test protocol by ALPN, each with
// its own transport parameters; an ALPN no application has refused with
// no_application_protocol; a second port with its own TLS context and router.
//
// The test protocol, ALPN "memoria-test/1", echoes: what a client sends on a
// bidirectional stream comes back on it, and the stream ends when the
// client's side has ended.

#include "http_test_support.hpp"

#include <memoria/http/h3_client.hpp>
#include <memoria/http/server.hpp>

#include <memoria/quic/client.hpp>
#include <memoria/quic/endpoint.hpp>
#include <memoria/quic/server.hpp>

#include <memoria/reactor/reactor.hpp>

#include <atomic>
#include <deque>
#include <map>
#include <string>

using namespace memoria;
using namespace memoria::http;
using namespace memoria::http::tests;
using namespace std::chrono_literals;

namespace {

constexpr std::string_view TEST_ALPN = "memoria-test/1";
constexpr uint64_t TEST_NO_ERROR = 0x0;
constexpr uint64_t TEST_EXCESSIVE_LOAD = 0x1;
// RFC 9001, 4.8: a TLS alert as a QUIC transport error; 120 is
// no_application_protocol.
constexpr uint64_t NO_APPLICATION_PROTOCOL = 0x100 + 120;

std::string_view test_error_name(uint64_t code) noexcept
{
    switch (code) {
        case TEST_NO_ERROR:         return "TEST_NO_ERROR";
        case TEST_EXCESSIVE_LOAD:   return "TEST_EXCESSIVE_LOAD";
        default:                    return "unknown error code";
    }
}

// The test protocol's transport parameters: unlike HTTP/3's (100 streams,
// 256 KiB per stream, 1 MiB per connection), so that a client can tell which
// application the server chose.
quic::QuicTransportParams test_params()
{
    quic::QuicTransportParams p;
    p.max_streams_bidi = 7;
    p.max_streams_uni = 0;
    p.max_stream_data_bidi_local = 32 * 1024;
    p.max_stream_data_bidi_remote = 64 * 1024;
    p.max_stream_data_uni = 0;
    p.max_data = 512 * 1024;
    return p;
}

quic::QuicApplicationInfo test_info(quic::QuicTransportParams params, std::string alpn = std::string(TEST_ALPN))
{
    quic::QuicApplicationInfo info;
    info.alpn = std::move(alpn);
    info.params = params;
    info.no_error_code = TEST_NO_ERROR;
    info.excessive_load_code = TEST_EXCESSIVE_LOAD;
    info.error_names = test_error_name;
    return info;
}

// What one direction of a stream sends: pieces that ngtcp2 points into until
// they are acknowledged, by absolute stream offset.
struct OutBuffer {
    std::deque<std::string> pieces;
    uint64_t front{0};          // offset of pieces.front()
    uint64_t sent{0};
    uint64_t end{0};
    bool fin{false};
    bool fin_sent{false};

    void push(std::string_view bytes)
    {
        if (!bytes.empty()) {
            pieces.emplace_back(bytes);
            end += bytes.size();
        }
    }
    bool pending() const noexcept {return sent < end || (fin && !fin_sent);}

    std::size_t unsent(ngtcp2_vec* vec, std::size_t n) const noexcept
    {
        std::size_t count = 0;
        uint64_t offset = front;
        for (const std::string& p: pieces)
        {
            uint64_t p_end = offset + p.size();
            if (count < n && p_end > sent) {
                uint64_t skip = sent > offset ? sent - offset : 0;
                vec[count].base = reinterpret_cast<uint8_t*>(const_cast<char*>(p.data())) + skip;
                vec[count].len = static_cast<std::size_t>(p.size() - skip);
                count++;
            }
            offset = p_end;
        }
        return count;
    }

    void written(uint64_t bytes) noexcept
    {
        sent += bytes;
        if (fin && sent == end) {
            fin_sent = true;
        }
    }

    void acked(uint64_t bytes) noexcept
    {
        uint64_t to = front + bytes;
        while (!pieces.empty() && front + pieces.front().size() <= to) {
            front += pieces.front().size();
            pieces.pop_front();
        }
        // A piece acknowledged in part stays until the rest is.
    }
};

// Stream data both sides send, shared by the server's and the client's
// application.
class EchoBase: public quic::QuicApplication {
protected:
    quic::QuicConnection* c_{};
    struct Stream {
        OutBuffer out;
        std::string in;
        bool in_fin{false};
        bool blocked{false};
        bool reset{false};
    };
    std::map<int64_t, Stream> streams_;

    void consume(int64_t id, std::size_t bytes) noexcept
    {
        if (bytes > 0) {
            ngtcp2_conn_extend_max_stream_offset(c_->conn(), id, bytes);
            ngtcp2_conn_extend_max_offset(c_->conn(), bytes);
        }
    }

public:
    int start() noexcept override {return 0;}

    int acked_stream_data(int64_t id, uint64_t bytes) noexcept override
    {
        if (auto it = streams_.find(id); it != streams_.end()) {
            it->second.out.acked(bytes);
        }
        return 0;
    }

    int extend_max_stream_data(int64_t id, uint64_t) noexcept override
    {
        if (auto it = streams_.find(id); it != streams_.end()) {
            it->second.blocked = false;
        }
        c_->kick();
        return 0;
    }

    ngtcp2_ssize next_data(int64_t& stream_id, bool& fin, ngtcp2_vec* vec, std::size_t veccnt) noexcept override
    {
        for (auto& [id, s]: streams_)
        {
            if (s.blocked || s.reset || !s.out.pending()) {
                continue;
            }
            stream_id = id;
            std::size_t n = s.out.unsent(vec, veccnt);
            uint64_t given = 0;
            for (std::size_t i = 0; i < n; i++) {
                given += vec[i].len;
            }
            // FIN with the last of the data (ngtcp2 sends it once it has
            // written all of it), or alone.
            fin = s.out.fin && s.out.sent + given == s.out.end;
            return static_cast<ngtcp2_ssize>(n);
        }
        return 0;
    }

    int data_written(int64_t stream_id, uint64_t bytes) noexcept override
    {
        if (auto it = streams_.find(stream_id); it != streams_.end()) {
            it->second.out.written(bytes);
        }
        return 0;
    }

    int stream_blocked(int64_t stream_id) noexcept override
    {
        if (auto it = streams_.find(stream_id); it != streams_.end()) {
            it->second.blocked = true;
        }
        return 0;
    }

    int stream_shut_wr(int64_t stream_id) noexcept override
    {
        if (auto it = streams_.find(stream_id); it != streams_.end()) {
            it->second.reset = true;
        }
        return 0;
    }
};

struct EchoCounters {
    std::atomic<int> connections{0};
    std::atomic<int> streams{0};
    std::atomic<uint64_t> bytes{0};
};

EchoCounters& counters()
{
    static EchoCounters c;
    return c;
}

// The server's side: what arrives on a stream goes back on it.
class EchoServer final: public EchoBase {
public:
    explicit EchoServer(quic::QuicConnection& c)
    {
        c_ = &c;
        counters().connections++;
    }

    int recv_stream_data(uint32_t flags, int64_t id, std::span<const uint8_t> data) noexcept override
    {
        consume(id, data.size());
        if (!ngtcp2_is_bidi_stream(id)) {
            return 0;
        }
        Stream& s = streams_[id];
        s.out.push(std::string_view(reinterpret_cast<const char*>(data.data()), data.size()));
        counters().bytes += data.size();
        if (flags & NGTCP2_STREAM_DATA_FLAG_FIN) {
            s.out.fin = true;
        }
        return 0;
    }

    int stream_open(int64_t) noexcept override
    {
        counters().streams++;
        return 0;
    }

    int stream_close(uint32_t, int64_t id, uint64_t) noexcept override
    {
        streams_.erase(id);
        // The credit for another stream comes back.
        if (ngtcp2_is_bidi_stream(id) && !ngtcp2_conn_is_local_stream(c_->conn(), id)) {
            ngtcp2_conn_extend_max_streams_bidi(c_->conn(), 1);
        }
        return 0;
    }
};

quic::QuicApplicationEntry test_entry()
{
    return {test_info(test_params()), [](quic::QuicConnection& c) {
        return std::unique_ptr<quic::QuicApplication>(new EchoServer(c));
    }};
}

// The client's side: one exchange at a time.
class EchoClient final: public EchoBase {
public:
    quic::QuicClientConnection* q{};

    // Before the handshake runs (its fibers run once the caller waits).
    void attach(quic::QuicClientConnection& connection) noexcept
    {
        q = &connection;
        c_ = &connection;
    }

    int recv_stream_data(uint32_t flags, int64_t id, std::span<const uint8_t> data) noexcept override
    {
        consume(id, data.size());
        auto it = streams_.find(id);
        if (it == streams_.end()) {
            return 0;       // another application's control streams (an h3 server)
        }
        it->second.in.append(reinterpret_cast<const char*>(data.data()), data.size());
        if (flags & NGTCP2_STREAM_DATA_FLAG_FIN) {
            it->second.in_fin = true;
        }
        return 0;
    }

    int stream_reset(int64_t id, uint64_t, uint64_t) noexcept override
    {
        if (auto it = streams_.find(id); it != streams_.end()) {
            it->second.reset = true;
        }
        return 0;
    }

    void cancel_all(std::string_view) noexcept override
    {
        for (auto& [id, s]: streams_) {
            s.reset = true;
        }
    }

    Expected<std::string> echo(std::string_view message)
    {
        int64_t id = -1;
        while (true)
        {
            if (q->ended()) {
                return make_error(ErrorCode::CLOSED, "echo: the connection ended: {}", q->close_reason());
            }
            int rv = ngtcp2_conn_open_bidi_stream(q->conn(), &id, nullptr);
            if (rv == 0) {
                break;
            }
            if (rv != NGTCP2_ERR_STREAM_ID_BLOCKED) {
                return make_error(ErrorCode::IO, "echo: open_bidi_stream: {}", ngtcp2_strerror(rv));
            }
            std::unique_lock<fibers::mutex> lock(q->mutex());
            q->state_cv().wait_for(lock, 100ms);
        }
        Stream& s = streams_[id];
        s.out.push(message);
        s.out.fin = true;
        q->kick();
        {
            std::unique_lock<fibers::mutex> lock(q->mutex());
            auto until = std::chrono::steady_clock::now() + 10s;
            while (!s.in_fin && !s.reset && !q->ended() && std::chrono::steady_clock::now() < until) {
                q->state_cv().wait_until(lock, until);
            }
        }
        if (!s.in_fin) {
            return make_error(ErrorCode::CLOSED, "echo on stream {}: no answer ({})", id,
                              q->ended() ? q->close_reason() : std::string("reset or late"));
        }
        // The stream stays in the map until both sides are done; its answer
        // is ours.
        return std::move(s.in);
    }
};

std::shared_ptr<TlsContext> server_tls_for(TlsCertificate cert, std::vector<std::string> alpn)
{
    TlsServerConfig sc;
    sc.certificate = std::move(cert);
    sc.alpn = std::move(alpn);
    sc.min_version = TlsVersion::TLS_1_3;
    return REQUIRE_OK(TlsContext::server(sc));
}

std::shared_ptr<TlsContext> client_tls_for(std::vector<std::string> alpn)
{
    TlsClientConfig cc;
    cc.ca_file = pki().ca_file;
    cc.alpn = std::move(alpn);
    cc.min_version = TlsVersion::TLS_1_3;
    return REQUIRE_OK(TlsContext::client(cc));
}

// A connected test client; the connection goes before its application.
struct TestClient {
    std::unique_ptr<EchoClient> app;
    std::unique_ptr<quic::QuicClientConnection> quic;

    ~TestClient() {
        quic.reset();
    }
};

// A client of ALPN `alpn`, which the client's context offers alone (none if
// empty).
Expected<std::unique_ptr<TestClient>> connect(uint16_t port, std::string alpn, std::string server_name = "localhost")
{
    auto client = std::make_unique<TestClient>();
    client->app = std::make_unique<EchoClient>();
    quic::QuicClientConfig config;
    config.protocol = "test";
    config.tls = client_tls_for(alpn.empty() ? std::vector<std::string>{} : std::vector<std::string>{alpn});
    config.server_name = std::move(server_name);
    config.handshake_timeout = 3s;
    // An h3 server opens three unidirectional streams to its client.
    quic::QuicTransportParams params;
    params.max_streams_uni = 3;
    params.max_stream_data_bidi_local = 256 * 1024;
    params.max_stream_data_uni = 64 * 1024;
    params.max_data = 1024 * 1024;
    LOGOS_TRY(client->quic, quic::QuicClientConnection::start(reactor::IPAddress(127, 0, 0, 1), port, std::move(config),
                                                              test_info(params, alpn), *client->app));
    client->app->attach(*client->quic);
    LOGOS_TRY_VOID(client->quic->wait_connected());
    return client;
}

std::string pattern_text(std::size_t size)
{
    std::string s(size, '\0');
    for (std::size_t i = 0; i < size; i++) {
        s[i] = static_cast<char>('a' + (i * 7 + 3) % 26);
    }
    return s;
}

Routes hello_routes()
{
    Routes routes;
    routes.add(Method::GET, "/hello", [](Request&) -> Expected<Response> {
        return Response::text(200, "hello\n");
    });
    return routes;
}

// HTTP/3 and the test protocol on one port of a two-CPU ServerGroup.
ServerConfig shared_port_config()
{
    ServerConfig config;
    config.http3.enabled = true;
    config.http3.tls = server_tls_for(pki().localhost, {"h3", std::string(TEST_ALPN), "other/1"});
    config.http3.retry = Http3Config::Retry::NEVER;
    config.http3.applications.push_back(test_entry());
    config.on_error = [](const Error& e) {
        note("server error: " + to_string(e));
    };
    return config;
}

Http3ClientConfig h3_client_config()
{
    Http3ClientConfig c;
    c.tls = client_tls_for({"h3"});
    c.server_name = "localhost";
    return c;
}

}

// An HTTP/3 client and a test-protocol client on the same UDP port: each
// gets its own application, with its own transport parameters.
HTTP_TEST_THREADS(quic_alpn_dispatch, 2)
{
    auto group = REQUIRE_OK(ServerGroup::start(shared_port_config(), hello_routes(), 2));
    uint16_t port = group->h3_port();

    auto h3 = REQUIRE_OK(Http3Client::connect(reactor::IPAddress(127, 0, 0, 1), port, h3_client_config()));
    auto r = REQUIRE_OK(h3->get("/hello"));
    CHECK(r.status == 200 && r.body == "hello\n", "HTTP/3 on the shared port: " + r.body);

    int connections_before = counters().connections.load();
    auto test = REQUIRE_OK(connect(port, std::string(TEST_ALPN)));
    CHECK(test->quic->alpn() == TEST_ALPN, "the test protocol's ALPN: " + std::string(test->quic->alpn()));
    CHECK(counters().connections.load() == connections_before + 1, "the server made one test application");

    // The server's transport parameters are the test application's, not
    // HTTP/3's, which the connection started with.
    const ngtcp2_transport_params* remote = ngtcp2_conn_get_remote_transport_params(test->quic->conn());
    CHECK(remote != nullptr, "the server's transport parameters arrived");
    if (remote)
    {
        note(fmt::format("test protocol: {} bidirectional streams, {} uni, {} bytes per stream, {} per connection",
                         remote->initial_max_streams_bidi, remote->initial_max_streams_uni,
                         remote->initial_max_stream_data_bidi_remote, remote->initial_max_data));
        CHECK(remote->initial_max_streams_bidi == 7, "7 bidirectional streams");
        CHECK(remote->initial_max_streams_uni == 0, "no unidirectional stream");
        CHECK(remote->initial_max_stream_data_bidi_remote == 64 * 1024, "64 KiB per stream");
        CHECK(remote->initial_max_stream_data_bidi_local == 32 * 1024, "32 KiB on the server's own streams");
        CHECK(remote->initial_max_data == 512 * 1024, "512 KiB per connection");
    }

    auto small = test->app->echo("hello, echo");
    CHECK(small && *small == "hello, echo", "a short echo");
    // Larger than the stream's window (64 KiB) and the connection's
    // (512 KiB): the credit must come back as the server consumes.
    std::string big = pattern_text(1500 * 1024);
    auto large = test->app->echo(big);
    CHECK(large && *large == big, fmt::format("1.5 MiB echoed through a 64 KiB window: {} bytes", large ? large->size() : 0));
    // More streams than the 7 of the credit, one after another.
    int echoed = 0;
    for (int i = 0; i < 20; i++) {
        auto e = test->app->echo(fmt::format("stream {}", i));
        echoed += e && *e == fmt::format("stream {}", i);
    }
    CHECK(echoed == 20, fmt::format("20 streams over a credit of 7: {} echoed", echoed));

    // The same port, ALPN h3, the test client's code: HTTP/3's transport
    // parameters (its control streams arrive and are dropped).
    auto as_h3 = REQUIRE_OK(connect(port, "h3"));
    const ngtcp2_transport_params* h3_remote = ngtcp2_conn_get_remote_transport_params(as_h3->quic->conn());
    CHECK(h3_remote && h3_remote->initial_max_streams_bidi == 100 &&
          h3_remote->initial_max_stream_data_bidi_remote == 256 * 1024 && h3_remote->initial_max_data == 1024 * 1024,
          fmt::format("HTTP/3's parameters on the same port: {} streams, {} per stream, {} per connection",
                      h3_remote ? h3_remote->initial_max_streams_bidi : 0,
                      h3_remote ? h3_remote->initial_max_stream_data_bidi_remote : 0,
                      h3_remote ? h3_remote->initial_max_data : 0));

    r = REQUIRE_OK(h3->get("/hello"));
    CHECK(r.status == 200, "HTTP/3 still answers");
    as_h3.reset();
    test.reset();
    h3.reset();
    ServerStats st = group->total();
    CHECK(st.h3_connections == 3, fmt::format("three QUIC connections: {}", st.h3_connections));
    CHECK(st.h3_unknown_alpn == 0, "no ALPN refused");
    REQUIRE_OK(group->stop(1s));
}

// A client that offers no ALPN of the port's applications is refused with
// no_application_protocol: a token the TLS context does not offer, one it
// offers but no application has, and none at all.
HTTP_TEST_THREADS(quic_unknown_alpn, 2)
{
    auto group = REQUIRE_OK(ServerGroup::start(shared_port_config(), hello_routes(), 2));
    uint16_t port = group->h3_port();

    for (std::string alpn: {"nope/1", "other/1", ""})
    {
        std::string what = alpn.empty() ? std::string("no ALPN") : "ALPN " + alpn;
        auto client = std::make_unique<TestClient>();
        client->app = std::make_unique<EchoClient>();
        quic::QuicClientConfig config;
        config.protocol = "test";
        config.tls = client_tls_for(alpn.empty() ? std::vector<std::string>{} : std::vector<std::string>{alpn});
        config.server_name = "localhost";
        config.handshake_timeout = 3s;
        quic::QuicApplicationInfo info = test_info({}, alpn);
        auto started = quic::QuicClientConnection::start(reactor::IPAddress(127, 0, 0, 1), port, std::move(config),
                                                         std::move(info), *client->app);
        CHECK(started.has_value(), what + ": the client starts");
        if (!started) {
            continue;
        }
        client->quic = std::move(*started);
        client->app->attach(*client->quic);
        auto connected = client->quic->wait_connected();
        if (connected)
        {
            // Without ALPN OpenSSL does not ask the selector, and the
            // server's TLS completes; the server refuses at its
            // handshake_completed, after the client's side has completed.
            CHECK(alpn.empty(), what + ": the client's handshake completes only without ALPN");
            CHECK(client->quic->wait_ended(3s), what + ": then the server closes the connection");
        }
        note(fmt::format("{}: {} (close code 0x{:x})", what,
                         connected ? client->quic->close_reason() : to_string(connected.error()),
                         client->quic->close_error_code()));
        CHECK(client->quic->ended(), what + ": refused");
        CHECK(client->quic->close_error_code() == NO_APPLICATION_PROTOCOL,
              fmt::format("{}: the server's CONNECTION_CLOSE is CRYPTO_ERROR 0x178, no_application_protocol: 0x{:x}", what,
                          client->quic->close_error_code()));
    }

    // The port still serves both applications.
    auto test = REQUIRE_OK(connect(port, std::string(TEST_ALPN)));
    auto e = test->app->echo("after the refusals");
    CHECK(e && *e == "after the refusals", "the test protocol still answers");
    auto h3 = REQUIRE_OK(Http3Client::connect(reactor::IPAddress(127, 0, 0, 1), port, h3_client_config()));
    CHECK(REQUIRE_OK(h3->get("/hello")).status == 200, "HTTP/3 still answers");
    test.reset();
    h3.reset();

    ServerStats st = group->total();
    CHECK(st.h3_unknown_alpn == 3, fmt::format("three handshakes refused for their ALPN: {}", st.h3_unknown_alpn));
    REQUIRE_OK(group->stop(1s));
}

// Two ports in one process (Decision 6: HTTP/3 and public protocols on one,
// cluster peers on another): a QuicServer with a TLS context of its own
// (another certificate, only the test protocol) and a router of its own,
// next to the ServerGroup's port.
HTTP_TEST_THREADS(quic_two_endpoints, 2)
{
    auto group = REQUIRE_OK(ServerGroup::start(shared_port_config(), hello_routes(), 2));
    uint16_t public_port = group->h3_port();

    // The second port: certificate a.test, ALPN memoria-test/1 alone.
    quic::QuicConfig config;
    config.protocol = "test";
    config.tls = server_tls_for(pki().a_test, {std::string(TEST_ALPN)});
    std::vector<std::string> errors;
    auto make_registry = [] {
        quic::QuicRegistry registry;
        REQUIRE_OK(registry.add(test_entry()));
        return registry;
    };
    auto cluster = REQUIRE_OK(quic::QuicServer::start(config, make_registry(), [&](const Error& e) {
        errors.push_back(to_string(e));
    }));
    uint16_t cluster_port = cluster->port();
    CHECK(cluster_port != public_port, fmt::format("two ports: {} and {}", public_port, cluster_port));

    // Each port with its own certificate.
    auto on_cluster = REQUIRE_OK(connect(cluster_port, std::string(TEST_ALPN), "a.test"));
    auto e = on_cluster->app->echo("cluster");
    CHECK(e && *e == "cluster", "the second port answers as a.test");
    auto on_public = REQUIRE_OK(connect(public_port, std::string(TEST_ALPN), "localhost"));
    e = on_public->app->echo("public");
    CHECK(e && *e == "public", "the first port answers as localhost");

    auto wrong_name = connect(cluster_port, std::string(TEST_ALPN), "localhost");
    CHECK(!wrong_name, "the second port's certificate is not localhost's: " +
          (wrong_name ? std::string("connected") : to_string(wrong_name.error())));
    // HTTP/3 is not an application of the second port.
    auto h3_there = Http3Client::connect(reactor::IPAddress(127, 0, 0, 1), cluster_port, [] {
        Http3ClientConfig c = h3_client_config();
        c.server_name = "a.test";
        c.handshake_timeout = 3s;
        return c;
    }());
    CHECK(!h3_there, "no HTTP/3 on the second port: " + (h3_there ? std::string("connected") : to_string(h3_there.error())));
    CHECK(cluster->stats().unknown_alpn == 1, fmt::format("refused for its ALPN: {}", cluster->stats().unknown_alpn));

    // A port needs a router of its own: a second endpoint on the same
    // router and CPU is refused.
    struct NoHost: quic::QuicHost {
        void report(const Error&) override {}
        void connection_ended() noexcept override {}
    } host;
    auto again = quic::QuicEndpoint::start(host, config, make_registry(), cluster->router());
    CHECK(!again && has_error_code(again.error(), ErrorCode::INVALID_ARGUMENT),
          "a second endpoint on one router and CPU: " + (again ? std::string("started") : to_string(again.error())));
    // An application whose token the TLS context does not offer.
    quic::QuicRegistry h3_only;
    REQUIRE_OK(h3_only.add({test_info({}, "h3"), [](quic::QuicConnection&) { return std::unique_ptr<quic::QuicApplication>(); }}));
    auto not_offered = quic::QuicServer::start(config, std::move(h3_only));
    CHECK(!not_offered && has_error_code(not_offered.error(), ErrorCode::INVALID_ARGUMENT),
          "a registry token the TLS context does not offer: " +
          (not_offered ? std::string("started") : to_string(not_offered.error())));

    on_cluster.reset();
    on_public.reset();
    REQUIRE_OK(cluster->stop(1s));
    CHECK(cluster->stats().live_connections == 0, "the second port's connections ended");
    REQUIRE_OK(group->stop(1s));
    for (auto& err: errors) {
        note("second port: " + err);
    }
}
