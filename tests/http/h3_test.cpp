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

// HTTP/3: round trips, many streams, large bodies both ways and flow
// control, trailers, resets, Retry, version negotiation, stateless reset,
// the idle timeout, the graceful stop, migration, packets forwarded between
// CPUs, the flood limits, GSO and GRO off, and curl when it speaks HTTP/3.

#include "http_test_support.hpp"

#include <memoria/http/client.hpp>
#include <memoria/http/h2_client.hpp>
#include <memoria/http/h3_client.hpp>
#include <memoria/http/server.hpp>

#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/udp_socket.hpp>

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>

#include <openssl/rand.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <optional>
#include <sstream>
#include <thread>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

using namespace memoria;
using namespace memoria::http;
using namespace memoria::http::tests;
using namespace std::chrono_literals;

namespace {

const reactor::IPAddress LOCALHOST(127, 0, 0, 1);

constexpr uint64_t H3_NO_ERROR = 0x100;
constexpr uint64_t H3_EXCESSIVE_LOAD = 0x107;
constexpr uint64_t H3_REQUEST_CANCELLED = 0x10c;

uint8_t pattern(std::size_t i) {
    return static_cast<uint8_t>((i * 7 + 3) & 0xFF);
}

std::string make_body(std::size_t size)
{
    std::string body(size, '\0');
    for (std::size_t c = 0; c < size; c++) {
        body[c] = static_cast<char>(pattern(c));
    }
    return body;
}

uint64_t pattern_sum(std::size_t size)
{
    uint64_t sum = 0;
    for (std::size_t c = 0; c < size; c++) {
        sum += pattern(c);
    }
    return sum;
}

std::shared_ptr<TlsContext> h3_server_tls()
{
    static std::shared_ptr<TlsContext> context = [] {
        TlsServerConfig sc;
        sc.certificate = pki().localhost;
        sc.alpn = {"h3"};
        sc.min_version = TlsVersion::TLS_1_3;
        return REQUIRE_OK(TlsContext::server(sc));
    }();
    return context;
}

std::shared_ptr<TlsContext> h3_client_tls()
{
    static std::shared_ptr<TlsContext> context = [] {
        TlsClientConfig cc;
        cc.ca_file = pki().ca_file;
        cc.alpn = {"h3"};
        cc.min_version = TlsVersion::TLS_1_3;
        return REQUIRE_OK(TlsContext::client(cc));
    }();
    return context;
}

std::vector<std::string>& server_errors()
{
    static std::vector<std::string> errors;
    return errors;
}

ServerConfig h3_config()
{
    ServerConfig c;
    c.http3.enabled = true;
    c.http3.tls = h3_server_tls();
    c.http3.retry = Http3Config::Retry::NEVER;
    c.on_error = [](const Error& e) {
        note("server error: " + to_string(e));
        server_errors().push_back(to_string(e));
    };
    return c;
}

Http3ClientConfig client_config()
{
    Http3ClientConfig c;
    c.tls = h3_client_tls();
    c.server_name = "localhost";
    return c;
}

std::unique_ptr<Http3Client> h3(uint16_t port, Http3ClientConfig config = client_config()) {
    return REQUIRE_OK(Http3Client::connect(LOCALHOST, port, std::move(config)));
}

std::string header(const ClientResponse& r, std::string_view name) {
    return std::string(r.find_header(name).value_or(""));
}

std::string trailer(const Headers& trailers, std::string_view name)
{
    for (auto& [n, v]: trailers) {
        if (iequals(n, name)) {
            return v;
        }
    }
    return {};
}

std::size_t query_size(std::string_view query, std::size_t fallback)
{
    if (query.starts_with("n=")) {
        return static_cast<std::size_t>(std::stoull(std::string(query.substr(2))));
    }
    return fallback;
}

// What handlers saw, for the tests that cut them off.
struct Seen {
    std::optional<ErrorCode> read_error;
    std::optional<ErrorCode> write_error;
    bool read_done{false};
    bool write_done{false};
    int running{0};
    int max_running{0};
};
Seen seen;

Expected<void> sum_body(BodyReader& body, ResponseWriter& w, bool slow)
{
    uint64_t bytes = 0, sum = 0, pieces = 0;
    while (true)
    {
        LOGOS_TRY(auto piece, body.read());
        if (piece.empty()) {
            break;
        }
        pieces++;
        bytes += piece.size();
        for (uint8_t b: piece) {
            sum += b;
        }
        if (slow) {
            fibers::this_fiber::sleep_for(1ms);
        }
    }
    std::string text = fmt::format("bytes={} sum={}", bytes, sum);
    LOGOS_TRY_VOID(w.start(200, {{"X-Pieces", std::to_string(pieces)}}, text.size()));
    LOGOS_TRY_VOID(w.write(text));
    return w.finish();
}

Routes test_routes()
{
    Routes routes;
    routes.add(Method::GET, "/hello", [](Request&) -> Expected<Response> {
        return Response::text(200, "hello\n");
    });
    routes.add(Method::GET, "/version", [](Request& r) -> Expected<Response> {
        return Response::text(200, fmt::format("{}.{}", r.version_major(), r.version_minor()));
    });
    routes.add(Method::GET, "/host", [](Request& r) -> Expected<Response> {
        return Response::text(200, std::string(r.find_header("Host").value_or("(none)")));
    });
    routes.add(Method::POST, "/echo", [](Request& r) -> Expected<Response> {
        Response response = Response::text(200, std::string(r.body()));
        response.header("X-Path", std::string(r.path()));
        response.header("X-Query", std::string(r.query()));
        response.header("X-Trailers", std::to_string(r.trailer_count()));
        if (r.trailer_count() > 0) {
            response.header("X-Trailer-0", fmt::format("{}={}", r.trailer(0).name, r.trailer(0).value));
        }
        return response;
    }, RouteOptions{.max_body_bytes = 8 * 1024 * 1024});
    routes.add(Method::GET, "/no-content", [](Request&) -> Expected<Response> {
        return Response(204, "");
    });
    routes.add_streaming(Method::GET, "/chunked", [](Request&, BodyReader&, ResponseWriter& w) -> Expected<void> {
        LOGOS_TRY_VOID(w.start(200, {{"Content-Type", "text/plain"}}));
        LOGOS_TRY_VOID(w.write("one,"));
        LOGOS_TRY_VOID(w.write("two,"));
        LOGOS_TRY_VOID(w.write("three"));
        return w.finish({{"X-Done", "yes"}});
    });
    routes.add_streaming(Method::POST, "/sum", [](Request&, BodyReader& body, ResponseWriter& w) -> Expected<void> {
        return sum_body(body, w, false);
    }, RouteOptions{.max_body_bytes = 256 * 1024 * 1024});
    routes.add_streaming(Method::POST, "/slow-sum", [](Request&, BodyReader& body, ResponseWriter& w) -> Expected<void> {
        return sum_body(body, w, true);
    }, RouteOptions{.max_body_bytes = 64 * 1024 * 1024});
    routes.add_streaming(Method::GET, "/stream-big", [](Request& r, BodyReader&, ResponseWriter& w) -> Expected<void> {
        std::size_t n = query_size(r.query(), 32 * 1024 * 1024);
        LOGOS_TRY_VOID(w.start(200, {}, n));
        std::string piece(16 * 1024, '\0');
        for (std::size_t pos = 0; pos < n; pos += piece.size())
        {
            std::size_t size = std::min(piece.size(), n - pos);
            for (std::size_t c = 0; c < size; c++) {
                piece[c] = static_cast<char>(pattern(pos + c));
            }
            auto written = w.write(std::string_view(piece.data(), size));
            if (!written) {
                seen.write_error = error_code(written.error());
                seen.write_done = true;
                return written;
            }
        }
        seen.write_done = true;
        return w.finish();
    });
    routes.add(Method::GET, "/slow", [](Request&) -> Expected<Response> {
        seen.running++;
        seen.max_running = std::max(seen.max_running, seen.running);
        fibers::this_fiber::sleep_for(300ms);
        seen.running--;
        return Response::text(200, "slow\n");
    });
    routes.add(Method::GET, "/sleep", [](Request&) -> Expected<Response> {
        seen.running++;
        seen.max_running = std::max(seen.max_running, seen.running);
        fibers::this_fiber::sleep_for(50ms);
        seen.running--;
        return Response::text(200, "slept\n");
    });
    routes.add_streaming(Method::POST, "/wait-body", [](Request&, BodyReader& body, ResponseWriter&) -> Expected<void> {
        while (true)
        {
            auto piece = body.read();
            if (!piece) {
                seen.read_error = error_code(piece.error());
                seen.read_done = true;
                return std::unexpected(std::move(piece.error()));
            }
            if (piece->empty()) {
                seen.read_done = true;
                return make_error(ErrorCode::INTERNAL, "the body ended");
            }
        }
    }, RouteOptions{.max_body_bytes = 64 * 1024 * 1024});
    routes.add(Method::GET, "/kib", [](Request&) -> Expected<Response> {
        return Response::text(200, std::string(1024, 'k'));
    });
    // Answers at once, then reads its body to the end and records how it
    // ended (M-R7's open item).
    routes.add_streaming(Method::POST, "/answer-then-read", [](Request&, BodyReader& body, ResponseWriter& w) -> Expected<void> {
        LOGOS_TRY_VOID(w.start(200, {}, 2));
        LOGOS_TRY_VOID(w.write("ok"));
        LOGOS_TRY_VOID(w.finish());
        while (true)
        {
            auto piece = body.read();
            if (!piece) {
                seen.read_error = error_code(piece.error());
                seen.read_done = true;
                return {};
            }
            if (piece->empty()) {
                seen.read_done = true;
                return {};
            }
        }
    }, RouteOptions{.max_body_bytes = 64 * 1024 * 1024});
    routes.add(Method::GET, "/big", [](Request&) -> Expected<Response> {
        return Response::text(200, std::string(8 * 1024 * 1024, 'b'));
    });
    routes.add(Method::GET, "/fail", [](Request&) -> Expected<Response> {
        return make_error(ErrorCode::NOT_FOUND, "the handler failed on purpose");
    });
    routes.add(Method::POST, "/small", [](Request& r) -> Expected<Response> {
        return Response::text(200, std::to_string(r.body().size()));
    }, RouteOptions{.max_body_bytes = 1000});
    return routes;
}

template <typename Pred>
bool wait_until(Pred pred, std::chrono::milliseconds timeout)
{
    auto until = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= until) {
            return false;
        }
        fibers::this_fiber::sleep_for(2ms);
    }
    return true;
}

}


HTTP_TEST(h3_round_trips)
{
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    CHECK(server->h3_port() == server->port(), "the UDP port is the TCP port's number");
    auto client = h3(server->h3_port());

    auto r = REQUIRE_OK(client->get("/hello"));
    CHECK(r.status == 200 && r.body == "hello\n", "GET /hello");
    CHECK(!header(r, "date").empty(), "a Date field");

    r = REQUIRE_OK(client->get("/version"));
    CHECK(r.body == "3.0", "the handler sees HTTP/3.0: " + r.body);

    r = REQUIRE_OK(client->get("/host"));
    CHECK(r.body == "localhost", "Host from :authority: " + r.body);

    ClientRequest post;
    post.method = "POST";
    post.target = "/echo?x=1";
    post.body = make_body(100 * 1000);
    r = REQUIRE_OK(client->request(post));
    CHECK(r.status == 200 && r.body == post.body, "POST /echo, 100 KB");
    CHECK(header(r, "x-path") == "/echo" && header(r, "x-query") == "x=1", "path and query");

    ClientRequest head;
    head.method = "HEAD";
    head.target = "/hello";
    r = REQUIRE_OK(client->request(head));
    CHECK(r.status == 200 && r.body.empty() && header(r, "content-length") == "6", "HEAD keeps the length, no body");

    r = REQUIRE_OK(client->get("/nowhere"));
    CHECK(r.status == 404, "404");
    ClientRequest put;
    put.method = "PUT";
    put.target = "/hello";
    r = REQUIRE_OK(client->request(put));
    CHECK(r.status == 405 && header(r, "allow") == "GET, HEAD", "405 with Allow: " + header(r, "allow"));
    r = REQUIRE_OK(client->get("/no-content"));
    CHECK(r.status == 204 && r.body.empty(), "204");
    r = REQUIRE_OK(client->get("/fail"));
    CHECK(r.status == 500, "a handler error is 500");
    r = REQUIRE_OK(client->get("/chunked"));
    CHECK(r.body == "one,two,three" && trailer(r.trailers, "x-done") == "yes", "a streamed response with trailers");

    ClientRequest large_head;
    large_head.target = "/hello";
    large_head.headers = {{"X-Large", std::string(40 * 1024, 'h')}};
    r = REQUIRE_OK(client->request(large_head));
    CHECK(r.status == 431, fmt::format("431 for a 40 KB field section: {}", r.status));

    ClientRequest small;
    small.method = "POST";
    small.target = "/small";
    small.body = std::string(5000, 's');
    r = REQUIRE_OK(client->request(small));
    CHECK(r.status == 413, fmt::format("413 over the route's limit: {}", r.status));

    REQUIRE_OK(client->close());
    CHECK(wait_until([&] { return server->stats().live_connections == 0; }, 5s), "the server's connection ends after the client's close");
    ServerStats st = server->stats();
    CHECK(st.h3_connections == 1, fmt::format("one QUIC connection: {}", st.h3_connections));
    CHECK(st.h3_streams >= 10, fmt::format("streams: {}", st.h3_streams));
    note(fmt::format("server: {} packets in {} GSO buffers, {} received; ngtcp2+nghttp3 peak {} bytes",
                     st.h3_packets_sent, st.h3_gso_buffers, st.h3_packets_received, st.h3_max_session_bytes));
    REQUIRE_OK(server->stop());
    CHECK(server_errors().size() == 1, fmt::format("one server error, the handler's: {}", server_errors().size()));
}


namespace {

// Runs `fn` in `n` fibers at once and waits for them.
template <typename Fn>
void in_parallel(std::size_t n, Fn fn)
{
    std::vector<fibers::fiber> fibers;
    for (std::size_t i = 0; i < n; i++) {
        fibers.emplace_back([&fn, i] { fn(i); });
    }
    for (auto& f: fibers) {
        (void)f.join();
    }
}

// The first flight of a real client: its Initial packets with the
// ClientHello (two with a post-quantum key share), each padded to 1200
// bytes, made by an ngtcp2 client that is then dropped. `token` goes in the
// Initial (a Retry token), `dcid_bytes` is its destination ID (the Retry's).
std::vector<std::vector<uint8_t>> client_flight(const reactor::SocketAddress& local, const reactor::SocketAddress& remote,
                                                std::span<const uint8_t> token = {}, std::span<const uint8_t> dcid_bytes = {})
{
    struct Parts {
        ngtcp2_conn* conn{};
        SSL* ssl{};
        ngtcp2_crypto_ossl_ctx* ossl{};
        ngtcp2_crypto_conn_ref ref{};
        ~Parts() {
            SslCall call(nullptr);
            if (conn) ngtcp2_conn_del(conn);
            if (ssl) SSL_free(ssl);
            if (ossl) ngtcp2_crypto_ossl_ctx_del(ossl);
        }
    } p;
    p.ref.get_conn = [](ngtcp2_crypto_conn_ref* ref) { return static_cast<Parts*>(ref->user_data)->conn; };
    p.ref.user_data = &p;

    ngtcp2_callbacks cb{};
    cb.client_initial = ngtcp2_crypto_client_initial_cb;
    cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    cb.recv_retry = ngtcp2_crypto_recv_retry_cb;
    cb.encrypt = ngtcp2_crypto_encrypt_cb;
    cb.decrypt = ngtcp2_crypto_decrypt_cb;
    cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
    cb.update_key = ngtcp2_crypto_update_key_cb;
    cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    cb.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
    cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    cb.rand = [](uint8_t* dest, size_t len, const ngtcp2_rand_ctx*) { RAND_bytes(dest, static_cast<int>(len)); };
    cb.get_new_connection_id = [](ngtcp2_conn*, ngtcp2_cid* cid, uint8_t* t, size_t len, void*) -> int {
        cid->datalen = len;
        RAND_bytes(cid->data, static_cast<int>(len));
        RAND_bytes(t, NGTCP2_STATELESS_RESET_TOKENLEN);
        return 0;
    };

    ngtcp2_cid dcid, scid;
    dcid.datalen = 16;
    RAND_bytes(dcid.data, 16);
    if (!dcid_bytes.empty()) {
        ngtcp2_cid_init(&dcid, dcid_bytes.data(), dcid_bytes.size());
    }
    scid.datalen = 8;
    RAND_bytes(scid.data, 8);
    ngtcp2_settings settings;
    ngtcp2_settings_default(&settings);
    settings.initial_ts = static_cast<ngtcp2_tstamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    settings.token = token.data();
    settings.tokenlen = token.size();
    ngtcp2_transport_params params;
    ngtcp2_transport_params_default(&params);
    params.initial_max_streams_uni = 3;
    params.initial_max_data = 1 << 20;
    params.initial_max_stream_data_bidi_local = 1 << 20;
    ngtcp2_path path{};
    path.local.addr = const_cast<sockaddr*>(local.sockaddr_ptr());
    path.local.addrlen = local.length();
    path.remote.addr = const_cast<sockaddr*>(remote.sockaddr_ptr());
    path.remote.addrlen = remote.length();

    SslCall call(nullptr);
    if (ngtcp2_conn_client_new(&p.conn, &dcid, &scid, &path, NGTCP2_PROTO_VER_V1, &cb, &settings, &params, nullptr, &p) != 0 ||
        ngtcp2_crypto_ossl_ctx_new(&p.ossl, nullptr) != 0) {
        return {};
    }
    p.ssl = SSL_new(h3_client_tls()->get());
    ngtcp2_crypto_ossl_ctx_set_ssl(p.ossl, p.ssl);
    ngtcp2_crypto_ossl_configure_client_session(p.ssl);
    SSL_set_app_data(p.ssl, &p.ref);
    SSL_set_connect_state(p.ssl);
    SSL_set_tlsext_host_name(p.ssl, "localhost");
    ngtcp2_conn_set_tls_native_handle(p.conn, p.ossl);

    std::vector<std::vector<uint8_t>> flight;
    while (flight.size() < 8)
    {
        std::vector<uint8_t> buf(1500);
        ngtcp2_ssize n = ngtcp2_conn_write_pkt(p.conn, nullptr, nullptr, buf.data(), buf.size(), settings.initial_ts);
        if (n <= 0) {
            break;
        }
        buf.resize(static_cast<std::size_t>(n));
        flight.push_back(std::move(buf));
    }
    (void)call.errors();
    return flight;
}

// The whole first flight's size.
std::size_t flight_bytes(const std::vector<std::vector<uint8_t>>& flight)
{
    std::size_t n = 0;
    for (auto& d: flight) {
        n += d.size();
    }
    return n;
}

// A plain UDP socket for raw packets, and what comes back to it.
struct RawUdp {
    reactor::UdpSocket socket;
    std::vector<uint8_t> storage;
    std::vector<reactor::RecvDatagram> datagrams;

    RawUdp(): socket(REQUIRE_OK(reactor::UdpSocket::create(LOCALHOST, 0))), storage(16 * 2048), datagrams(16)
    {
        for (std::size_t c = 0; c < datagrams.size(); c++) {
            datagrams[c].buffer = std::span<uint8_t>(storage.data() + c * 2048, 2048);
        }
    }

    void send(std::span<const uint8_t> data, const reactor::SocketAddress& to)
    {
        reactor::SendDatagram dg{.data = data, .peer = &to};
        REQUIRE_OK(socket.send_all(std::span(&dg, 1)));
    }

    void send(const std::vector<std::vector<uint8_t>>& flight, const reactor::SocketAddress& to)
    {
        for (auto& d: flight) {
            send(d, to);
        }
    }

    // Datagrams until `until`; fn(span) for each.
    template <typename Fn>
    void receive_until(std::chrono::steady_clock::time_point until, Fn fn)
    {
        while (std::chrono::steady_clock::now() < until)
        {
            auto n = socket.receive(datagrams, until);
            if (!n || *n == 0) {
                continue;
            }
            for (std::size_t c = 0; c < *n; c++) {
                fn(std::span<const uint8_t>(datagrams[c].buffer.data(), datagrams[c].size));
            }
        }
    }
};

}


HTTP_TEST(h3_many_streams)
{
    {
        auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
        auto client = h3(server->h3_port());
        seen = {};
        std::size_t ok = 0;
        in_parallel(250, [&](std::size_t) {
            auto r = client->get("/sleep");
            if (r && r->status == 200 && r->body == "slept\n") {
                ok++;
            }
        });
        CHECK(ok == 250, fmt::format("250 streams at once on one connection: {} answered", ok));
        ServerStats st = server->stats();
        CHECK(st.h3_max_handlers <= 100 && seen.max_running <= 100,
              fmt::format("handler fibers bounded by the stream credit (100): {} at most", st.h3_max_handlers));
        note(fmt::format("handlers at most {}, ngtcp2+nghttp3 peak {} bytes", st.h3_max_handlers, st.h3_max_session_bytes));
        REQUIRE_OK(client->close());
        REQUIRE_OK(server->stop());
    }
    {
        ServerConfig config = h3_config();
        config.http3.max_concurrent_streams = 10;
        auto server = REQUIRE_OK(Server::start(config, test_routes()));
        auto client = h3(server->h3_port());
        seen = {};
        std::size_t ok = 0;
        in_parallel(50, [&](std::size_t) {
            auto r = client->get("/sleep");
            if (r && r->status == 200) {
                ok++;
            }
        });
        CHECK(ok == 50, fmt::format("50 streams with a credit of 10: {} answered", ok));
        CHECK(seen.max_running <= 10 && server->stats().h3_max_handlers <= 10,
              fmt::format("at most 10 handlers ran at once: {}", seen.max_running));
        REQUIRE_OK(client->close());
        REQUIRE_OK(server->stop());
    }
}

HTTP_TEST(h3_large_bodies)
{
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    auto client = h3(server->h3_port());

    constexpr std::size_t UP = 32 * 1024 * 1024;
    ClientRequest post;
    post.method = "POST";
    post.target = "/sum";
    post.body = make_body(UP);
    auto t0 = std::chrono::steady_clock::now();
    auto r = REQUIRE_OK(client->request(post));
    auto up_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(r.body == fmt::format("bytes={} sum={}", UP, pattern_sum(UP)), "32 MiB up, read in pieces: " + r.body);

    t0 = std::chrono::steady_clock::now();
    r = REQUIRE_OK(client->get(fmt::format("/stream-big?n={}", 32 * 1024 * 1024)));
    auto down_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    bool same = r.body.size() == 32 * 1024 * 1024;
    for (std::size_t c = 0; same && c < r.body.size(); c += 4093) {
        same = static_cast<uint8_t>(r.body[c]) == pattern(c);
    }
    CHECK(same, fmt::format("32 MiB down: {} bytes", r.body.size()));
    note(fmt::format("32 MiB up in {} ms, down in {} ms", up_ms, down_ms));

    // A slow handler: the client's sending follows its pace.
    post.target = "/slow-sum";
    post.body = make_body(4 * 1024 * 1024);
    r = REQUIRE_OK(client->request(post));
    CHECK(r.body == fmt::format("bytes={} sum={}", post.body.size(), pattern_sum(post.body.size())), "4 MiB to a slow handler");
    ServerStats st = server->stats();
    CHECK(st.h3_max_stream_input <= 256 * 1024,
          fmt::format("a stream held at most its window unread: {} bytes", st.h3_max_stream_input));

    // A client that does not read: the handler's writes wait.
    auto stream = REQUIRE_OK(client->open({.target = "/stream-big?n=8388608"}, true));
    fibers::this_fiber::sleep_for(300ms);
    auto head = REQUIRE_OK(stream->response());
    std::size_t got = 0;
    while (true) {
        auto piece = REQUIRE_OK(stream->read());
        if (piece.empty()) {
            break;
        }
        got += piece.size();
    }
    CHECK(head.status == 200 && got == 8 * 1024 * 1024, fmt::format("8 MiB after a 300 ms stall: {}", got));
    st = server->stats();
    CHECK(st.h3_max_stream_output <= 64 * 1024 + 16 * 1024,
          fmt::format("a response held at most stream_output_bytes plus a piece unacknowledged: {}", st.h3_max_stream_output));
    note(fmt::format("peak unread input {} bytes, peak unacknowledged output {} bytes, ngtcp2+nghttp3 peak {} bytes",
                     st.h3_max_stream_input, st.h3_max_stream_output, st.h3_max_session_bytes));
    REQUIRE_OK(client->close());
    REQUIRE_OK(server->stop());
}

HTTP_TEST(h3_trailers)
{
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    auto client = h3(server->h3_port());
    ClientRequest post;
    post.method = "POST";
    post.target = "/echo";
    post.body = "with trailers";
    post.trailers = {{"X-Checksum", "42"}};
    auto r = REQUIRE_OK(client->request(post));
    CHECK(r.body == "with trailers" && header(r, "x-trailers") == "1" && header(r, "x-trailer-0") == "x-checksum=42",
          "request trailers reach the handler: " + header(r, "x-trailer-0"));
    r = REQUIRE_OK(client->get("/chunked"));
    CHECK(trailer(r.trailers, "x-done") == "yes", "response trailers");
    REQUIRE_OK(client->close());
    REQUIRE_OK(server->stop());
}

HTTP_TEST(h3_reset_cancels_handler)
{
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    auto client = h3(server->h3_port());

    seen = {};
    auto stream = REQUIRE_OK(client->open({.method = "POST", .target = "/wait-body"}));
    REQUIRE_OK(stream->write(std::string(1000, 'x')));
    fibers::this_fiber::sleep_for(50ms);
    stream->reset();
    CHECK(wait_until([] { return seen.read_done; }, 3s), "the handler in read() returned");
    CHECK(seen.read_error == ErrorCode::CLOSED, "read() returned CLOSED");
    stream.reset();

    seen = {};
    stream = REQUIRE_OK(client->open({.target = "/stream-big?n=33554432"}, true));
    REQUIRE_OK(stream->response());
    REQUIRE_OK(stream->read());
    stream->reset();
    CHECK(wait_until([] { return seen.write_done; }, 3s), "the handler in write() returned");
    CHECK(seen.write_error == ErrorCode::CLOSED, "write() returned CLOSED");
    stream.reset();

    auto r = REQUIRE_OK(client->get("/hello"));
    CHECK(r.status == 200, "the connection goes on");
    ServerStats st = server->stats();
    CHECK(st.h3_resets_received >= 1, fmt::format("the server saw the resets: {}", st.h3_resets_received));
    REQUIRE_OK(client->close());
    REQUIRE_OK(server->stop());
}

HTTP_TEST(h3_retry)
{
    ServerConfig config = h3_config();
    config.http3.retry = Http3Config::Retry::ALWAYS;
    auto server = REQUIRE_OK(Server::start(config, test_routes()));
    auto client = h3(server->h3_port());
    auto r = REQUIRE_OK(client->get("/hello"));
    CHECK(r.status == 200, "a request after a Retry");
    CHECK(client->stats().retries == 1, fmt::format("the client took one Retry: {}", client->stats().retries));
    // One per Initial: a ClientHello with a post-quantum key share takes
    // two of them.
    CHECK(server->stats().h3_retries >= 1, fmt::format("the server sent Retry: {}", server->stats().h3_retries));
    REQUIRE_OK(client->close());

    // A Retry token is bound to the address it was sent to: from another
    // port it gets CONNECTION_CLOSE with INVALID_TOKEN, and no state.
    RawUdp a, b;
    reactor::SocketAddress to(LOCALHOST, server->h3_port());
    a.send(client_flight(a.socket.local_address(), to), to);
    std::vector<uint8_t> token, retry_scid;
    a.receive_until(std::chrono::steady_clock::now() + 300ms, [&](std::span<const uint8_t> pkt) {
        // A Retry: long header, type 3; then the IDs, the token and a
        // 16-byte integrity tag.
        if (pkt.size() < 7 || (pkt[0] & 0xF0) != 0xF0 || !token.empty()) {
            return;
        }
        std::size_t p = 5;
        p += 1 + pkt[p];                    // its DCID: our SCID
        std::size_t scid_len = pkt[p];
        retry_scid.assign(pkt.begin() + static_cast<long>(p + 1), pkt.begin() + static_cast<long>(p + 1 + scid_len));
        p += 1 + scid_len;
        token.assign(pkt.begin() + static_cast<long>(p), pkt.end() - 16);
    });
    CHECK(!token.empty(), fmt::format("a Retry with a token of {} bytes", token.size()));
    b.send(client_flight(b.socket.local_address(), to, token, retry_scid), to);
    std::size_t answers = 0;
    b.receive_until(std::chrono::steady_clock::now() + 300ms, [&](std::span<const uint8_t> pkt) {
        if (!pkt.empty() && (pkt[0] & 0x80)) {
            answers++;
        }
    });
    ServerStats st = server->stats();
    CHECK(st.h3_invalid_tokens >= 1 && answers >= 1,
          fmt::format("the token from another address is refused: {} refused, {} answers", st.h3_invalid_tokens, answers));
    CHECK(st.h3_connections == 1, fmt::format("no state for it: {} connections", st.h3_connections));
    REQUIRE_OK(server->stop());
}

HTTP_TEST(h3_version_negotiation)
{
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    reactor::SocketAddress to(LOCALHOST, server->h3_port());

    // A long header of an unknown version, 1200 bytes (RFC 9000, 14.1).
    std::vector<uint8_t> pkt(1200, 0);
    uint8_t dcid[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t scid[8] = {9, 10, 11, 12, 13, 14, 15, 16};
    pkt[0] = 0xC0;
    pkt[1] = 0x0a; pkt[2] = 0x0a; pkt[3] = 0x0a; pkt[4] = 0x0a;
    pkt[5] = 8;
    std::memcpy(&pkt[6], dcid, 8);
    pkt[14] = 8;
    std::memcpy(&pkt[15], scid, 8);
    RawUdp raw;
    raw.send(pkt, to);
    bool vn = false;
    std::vector<uint32_t> versions;
    raw.receive_until(std::chrono::steady_clock::now() + 300ms, [&](std::span<const uint8_t> r) {
        if (r.size() < 7 || !(r[0] & 0x80) || r[1] || r[2] || r[3] || r[4]) {
            return;
        }
        // Its DCID is our SCID and its SCID our DCID.
        std::size_t p = 5;
        if (r[p] != 8 || std::memcmp(&r[p + 1], scid, 8) != 0) {
            return;
        }
        p += 9;
        if (r[p] != 8 || std::memcmp(&r[p + 1], dcid, 8) != 0) {
            return;
        }
        p += 9;
        for (; p + 4 <= r.size(); p += 4) {
            versions.push_back((uint32_t{r[p]} << 24) | (uint32_t{r[p + 1]} << 16) | (uint32_t{r[p + 2]} << 8) | r[p + 3]);
        }
        vn = true;
    });
    CHECK(vn, "a Version Negotiation packet came back with the IDs swapped");
    CHECK(std::find(versions.begin(), versions.end(), 1u) != versions.end() &&
          std::find(versions.begin(), versions.end(), 0x6b3343cfu) != versions.end(),
          fmt::format("it offers QUIC v1 and v2 ({} versions)", versions.size()));
    CHECK(server->stats().h3_version_negotiations == 1, "counted");

    // QUIC v2 (RFC 9369) works.
    Http3ClientConfig v2 = client_config();
    v2.version = 0x6b3343cf;
    auto client = h3(server->h3_port(), v2);
    auto r = REQUIRE_OK(client->get("/hello"));
    CHECK(r.status == 200, "a request over QUIC v2");
    REQUIRE_OK(client->close());
    REQUIRE_OK(server->stop());
}

HTTP_TEST(h3_stateless_reset)
{
    // A server that restarts with the same secret knows its old connection
    // IDs as its own and resets what the client still sends on them.
    ServerConfig config = h3_config();
    config.http3.secret = std::string(32, 's');
    config.reuse_port = true;
    auto server = REQUIRE_OK(Server::start(config, test_routes()));
    uint16_t port = server->h3_port();
    auto client = h3(port);
    REQUIRE_OK(client->get("/hello"));

    client->set_drop_incoming(true);        // the server's close is lost
    REQUIRE_OK(server->stop(std::chrono::milliseconds(100)));
    config.port = port;
    server = REQUIRE_OK(Server::start(config, test_routes()));
    fibers::this_fiber::sleep_for(50ms);   // the client's reader drops what is left
    client->set_drop_incoming(false);

    auto r = client->get("/hello");
    CHECK(!r && has_error_code(r.error(), ErrorCode::CLOSED), "the request fails: " + (r ? std::string("it did not") : to_string(r.error())));
    CHECK(client->stateless_reset(), "a stateless reset ended the connection: " + client->close_reason());
    CHECK(server->stats().h3_stateless_resets >= 1, fmt::format("the new server sent it: {}", server->stats().h3_stateless_resets));
    REQUIRE_OK(server->stop());
}

HTTP_TEST(h3_idle_timeout)
{
    ServerConfig config = h3_config();
    config.timeouts.idle = 300ms;
    auto server = REQUIRE_OK(Server::start(config, test_routes()));
    auto client = h3(server->h3_port());
    REQUIRE_OK(client->get("/hello"));
    CHECK(client->wait_closed(3s), "the connection ends when it is idle");
    CHECK(client->idle_closed(), "by the idle timeout: " + client->close_reason());
    CHECK(wait_until([&] { return server->stats().live_connections == 0; }, 3s), "on the server too");
    CHECK(server->stats().h3_idle_closes == 1, fmt::format("counted: {}", server->stats().h3_idle_closes));
    REQUIRE_OK(server->stop());
}

HTTP_TEST(h3_graceful_stop)
{
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    auto client = h3(server->h3_port());
    REQUIRE_OK(client->get("/hello"));

    std::optional<Expected<ClientResponse>> slow;
    fibers::fiber request([&] { slow = client->get("/slow"); });
    fibers::this_fiber::sleep_for(50ms);
    bool stopped = false;
    fibers::fiber stopper([&] {
        REQUIRE_OK(server->stop(std::chrono::milliseconds(5000)));
        stopped = true;
    });
    CHECK(wait_until([&] { return client->goaway_received(); }, 2s), "GOAWAY came");
    (void)request.join();
    CHECK(slow && *slow && (*slow)->status == 200 && (*slow)->body == "slow\n", "the request in flight completed");
    auto late = client->get("/hello");
    CHECK(!late, "no new request after GOAWAY");
    (void)stopper.join();
    CHECK(stopped, "stop() returned");
    CHECK(client->wait_closed(2s), "the server closed the connection");
    CHECK(client->closed_by_application() && client->close_error_code() == H3_NO_ERROR,
          "with H3_NO_ERROR: " + client->close_reason());
}

HTTP_TEST(h3_connection_migration)
{
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    auto client = h3(server->h3_port());
    for (bool nat: {false, true})
    {
        auto stream = REQUIRE_OK(client->open({.target = "/stream-big?n=8388608"}, true));
        REQUIRE_OK(stream->response());
        std::size_t got = 0;
        bool moved = false, same = true;
        uint16_t before = client->local_port();
        while (true)
        {
            auto piece = stream->read();
            if (!piece) {
                CHECK(false, "the transfer failed: " + to_string(piece.error()));
                break;
            }
            if (piece->empty()) {
                break;
            }
            for (std::size_t c = 0; c < piece->size() && same; c += 997) {
                same = (*piece)[c] == pattern(got + c);
            }
            got += piece->size();
            if (!moved && got >= 1024 * 1024) {
                REQUIRE_OK(client->migrate(nat));
                moved = true;
            }
        }
        CHECK(got == 8 * 1024 * 1024 && same, fmt::format("8 MiB across a {}: {} bytes", nat ? "NAT rebinding" : "migration", got));
        CHECK(client->local_port() != before, "the client's port changed");
        auto r = REQUIRE_OK(client->get("/hello"));
        CHECK(r.status == 200, "a request on the new path");
    }
    CHECK(server->stats().h3_migrations >= 2, fmt::format("the server followed the client: {}", server->stats().h3_migrations));
    REQUIRE_OK(client->close());
    REQUIRE_OK(server->stop());
}

HTTP_TEST_THREADS(h3_wrong_cpu_forwarding, 4)
{
    auto group = REQUIRE_OK(ServerGroup::start(h3_config(), test_routes(), 4));
    // The kernel hashes a client's new port to some CPU's socket; the other
    // CPUs forward its packets to the owner. Three of four new ports land
    // elsewhere. One client moves by NAT rebindings, one by migrations: one
    // connection that does both within a few seconds trips ngtcp2 1.16 (see
    // docs/http-design.md, "HTTP/3").
    uint64_t forwarded_before = 0;
    for (bool nat: {true, false})
    {
        auto client = h3(group->h3_port());
        REQUIRE_OK(client->get("/hello"));
        std::size_t ok = 0, rounds = 0;
        while (rounds < 24)
        {
            REQUIRE_OK(client->migrate(nat));
            rounds++;
            auto r = client->get("/hello");
            if (r && r->status == 200) {
                ok++;
            }
            if (rounds >= 4 && group->total().h3_forwarded > forwarded_before + 20) {
                break;
            }
        }
        ServerStats st = group->total();
        CHECK(ok == rounds, fmt::format("{}: every request after a move answered: {} of {}",
                                        nat ? "NAT rebindings" : "migrations", ok, rounds));
        CHECK(st.h3_forwarded > forwarded_before, fmt::format("packets forwarded: {}", st.h3_forwarded - forwarded_before));
        note(fmt::format("{}: {} moves, {} packets forwarded", nat ? "NAT rebindings" : "migrations", rounds,
                         st.h3_forwarded - forwarded_before));
        forwarded_before = st.h3_forwarded;
        REQUIRE_OK(client->close());
    }
    // The counters of the CPUs are read one after another: once nothing
    // moves they agree.
    fibers::this_fiber::sleep_for(200ms);
    ServerStats st = group->total();
    CHECK(st.h3_forwarded_in > 0 && st.h3_forwarded_in <= st.h3_forwarded,
          fmt::format("the owners took them: {} out, {} in, {} dropped", st.h3_forwarded, st.h3_forwarded_in, st.h3_dropped));
    CHECK(st.h3_connections == 2, "two connections");
    REQUIRE_OK(group->stop());
}

HTTP_TEST(h3_initial_flood)
{
    ServerConfig config = h3_config();
    config.http3.retry = Http3Config::Retry::UNDER_LOAD;
    config.http3.retry_above_handshakes = 8;
    config.timeouts.header = 1000ms;
    auto server = REQUIRE_OK(Server::start(config, test_routes()));
    reactor::SocketAddress to(LOCALHOST, server->h3_port());
    RawUdp raw;
    constexpr uint64_t FLIGHTS = 200;
    // The flights go in batches, each sent once the server has taken the
    // ones before: 400 datagrams at once overflow a socket's default receive
    // buffer (net.core.rmem_default, 208 KiB on many hosts), and the kernel
    // drops the rest. A batch of 16 flights is 32 datagrams, about 75 KiB
    // with the kernel's per-datagram overhead.
    constexpr uint64_t BATCH = 16;
    auto flood_start = std::chrono::steady_clock::now();
    uint64_t sent = 0, per_flight = 0;
    bool taken = true;
    for (uint64_t i = 0; i < FLIGHTS && taken; i++) {
        auto flight = client_flight(raw.socket.local_address(), to);
        per_flight = flight.size();
        sent += flight.size();
        raw.send(flight, to);
        // The server takes the packets between other fibers, and on a loaded
        // machine it may not get through them in any fixed time: wait for
        // all of them before the next batch, and before counting.
        if ((i + 1) % BATCH == 0 || i + 1 == FLIGHTS) {
            taken = wait_until([&] { return server->stats().h3_packets_received >= sent; }, 30s);
        }
    }
    CHECK(taken, fmt::format("the server took the {} packets", sent));
    ServerStats st = server->stats();
    CHECK(st.h3_max_handshakes <= 8, fmt::format("at most 8 handshakes held state: {}", st.h3_max_handshakes));
    // A flight that began a handshake sends the rest of its packets to that
    // connection; every packet of the other flights gets a Retry. If the
    // first handshakes reach their timeout before the server is through,
    // more flights begin handshakes (never more than 8 at once): count those
    // as handshakes too.
    CHECK(st.h3_connections >= 8 && st.h3_retries >= per_flight * (FLIGHTS - st.h3_connections),
          fmt::format("the rest got Retry: {} Retries for {} packets of {} flights, {} handshakes begun, {} dropped",
                      st.h3_retries, st.h3_packets_received, FLIGHTS, st.h3_connections, st.h3_dropped));
    TIMING_CHECK(st.h3_connections == 8, fmt::format("no handshake timed out during the flood: {} begun", st.h3_connections));

    // A real client still gets in, through a Retry while the 8 half-open
    // handshakes hold their places. They began after flood_start; once
    // their timeout may have passed, the client may find a free place and
    // need no Retry.
    auto client = h3(server->h3_port());
    auto r = REQUIRE_OK(client->get("/hello"));
    bool held = std::chrono::steady_clock::now() < flood_start + config.timeouts.header;
    CHECK(r.status == 200, "a real client connects");
    if (held) {
        CHECK(client->stats().retries == 1, "a real client connects through a Retry");
    }
    else {
        TIMING_CHECK(client->stats().retries == 1, "a real client connects through a Retry (the half-open ones may be gone)");
    }
    bool ended = wait_until([&] { return server->stats().live_connections == 1; }, 3s);
    CHECK(ended, fmt::format("the half-open ones end at the handshake timeout: {} left", server->stats().live_connections));
    REQUIRE_OK(client->close());
    REQUIRE_OK(server->stop());
}

HTTP_TEST(h3_connection_limit)
{
    ServerConfig config = h3_config();
    config.http3.max_connections = 2;
    auto server = REQUIRE_OK(Server::start(config, test_routes()));
    auto a = h3(server->h3_port());
    auto b = h3(server->h3_port());
    auto c = Http3Client::connect(LOCALHOST, server->h3_port(), client_config());
    CHECK(!c && has_error_code(c.error(), ErrorCode::CLOSED), "a third is refused: " + (c ? std::string("it connected") : to_string(c.error())));
    CHECK(server->stats().h3_refused >= 1, fmt::format("counted (once per Initial): {}", server->stats().h3_refused));
    REQUIRE_OK(a->close());
    REQUIRE_OK(b->close());
    REQUIRE_OK(server->stop());
}

HTTP_TEST(h3_amplification_limit)
{
    // Before the client's address is validated the server sends at most
    // three times what it received (RFC 9000, 8.1), however often it
    // retransmits.
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    reactor::SocketAddress to(LOCALHOST, server->h3_port());
    RawUdp raw;
    auto flight = client_flight(raw.socket.local_address(), to);
    raw.send(flight, to);
    std::size_t received = 0, datagrams = 0;
    raw.receive_until(std::chrono::steady_clock::now() + 2s, [&](std::span<const uint8_t> pkt) {
        received += pkt.size();
        datagrams++;
    });
    std::size_t sent = flight_bytes(flight);
    CHECK(received > sent && received <= 3 * sent,
          fmt::format("{} bytes back in {} datagrams for {} bytes in {} Initials, retransmissions included",
                      received, datagrams, sent, flight.size()));
    REQUIRE_OK(server->stop(std::chrono::milliseconds(0)));
}

HTTP_TEST(h3_stream_reset_flood)
{
    ServerConfig config = h3_config();
    config.http3.reset_burst = 200;
    config.http3.reset_rate = 10;
    auto server = REQUIRE_OK(Server::start(config, test_routes()));
    auto client = h3(server->h3_port());
    // Batches of 100 streams whose requests reach their handlers, then
    // reset: the handler fibers stay bounded by the credit, and the resets
    // run out of tokens.
    std::size_t opened = 0;
    bool closed = false;
    while (opened < 3000 && !closed)
    {
        std::vector<std::unique_ptr<Http3Stream>> batch;
        for (int i = 0; i < 100; i++) {
            auto stream = client->open({.target = "/slow"}, true);
            if (!stream) {
                closed = true;
                break;
            }
            batch.push_back(std::move(*stream));
            opened++;
        }
        fibers::this_fiber::sleep_for(5ms);
        for (auto& s: batch) {
            s->reset();
        }
        batch.clear();
        fibers::this_fiber::sleep_for(5ms);
    }
    CHECK(client->wait_closed(3s), fmt::format("the server closed the connection after {} streams", opened));
    CHECK(client->closed_by_application() && client->close_error_code() == H3_EXCESSIVE_LOAD,
          "with H3_EXCESSIVE_LOAD: " + client->close_reason());
    ServerStats st = server->stats();
    CHECK(st.h3_max_handlers > 0 && st.h3_max_handlers <= 100, fmt::format("handler fibers stayed bounded: {}", st.h3_max_handlers));
    CHECK(st.h3_error_closes == 1, "counted");
    note(fmt::format("{} streams opened and reset, {} resets seen, {} handlers at most", opened,
                     st.h3_resets_received, st.h3_max_handlers));
    REQUIRE_OK(server->stop());
}

HTTP_TEST(h3_ping_flood)
{
    ServerConfig config = h3_config();
    config.http3.ping_burst = 100;
    config.http3.ping_rate = 20;
    auto server = REQUIRE_OK(Server::start(config, test_routes()));

    // A client that PINGs every millisecond.
    Http3ClientConfig flood = client_config();
    flood.keep_alive = 1ms;
    auto client = h3(server->h3_port(), flood);
    REQUIRE_OK(client->get("/hello"));
    CHECK(client->wait_closed(5s), "the server closed the connection");
    CHECK(client->closed_by_application() && client->close_error_code() == H3_EXCESSIVE_LOAD,
          "with H3_EXCESSIVE_LOAD: " + client->close_reason());

    // An ordinary keep-alive is far from the limit.
    Http3ClientConfig calm = client_config();
    calm.keep_alive = 100ms;
    auto other = h3(server->h3_port(), calm);
    fibers::this_fiber::sleep_for(1s);
    auto r = REQUIRE_OK(other->get("/hello"));
    CHECK(r.status == 200 && !other->connection_closed(), "a client that PINGs every 100 ms stays");
    REQUIRE_OK(other->close());
    REQUIRE_OK(server->stop());
}

HTTP_TEST(h3_qpack_bomb)
{
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    Http3ClientConfig config = client_config();
    config.qpack_index_all = true;
    auto client = h3(server->h3_port(), config);

    // One 3000-byte field in the dynamic table, named 4000 times: a field
    // section of a few KB on the wire that decodes to 12 MB.
    ClientRequest bomb;
    bomb.target = "/hello";
    std::string value(3000, 'q');
    for (int i = 0; i < 4000; i++) {
        bomb.headers.emplace_back("x-bomb", value);
    }
    auto stats_before = client->stats();
    auto r = REQUIRE_OK(client->request(bomb));
    auto sent = client->stats().bytes_sent - stats_before.bytes_sent;
    CHECK(r.status == 431, fmt::format("431: {}", r.status));
    CHECK(sent < 64 * 1024, fmt::format("the request was small on the wire: {} bytes", sent));
    ServerStats st = server->stats();
    CHECK(st.h3_max_session_bytes < 1024 * 1024,
          fmt::format("ngtcp2 and nghttp3 held less than 1 MiB: {} bytes", st.h3_max_session_bytes));
    r = REQUIRE_OK(client->get("/hello"));
    CHECK(r.status == 200, "the connection goes on");
    REQUIRE_OK(client->close());
    REQUIRE_OK(server->stop());
}

HTTP_TEST(h3_gso_gro_off)
{
    ServerConfig config = h3_config();
    config.http3.gso = false;
    config.http3.gro = false;
    auto server = REQUIRE_OK(Server::start(config, test_routes()));
    Http3ClientConfig cc = client_config();
    cc.gso = false;
    cc.gro = false;
    auto client = h3(server->h3_port(), cc);
    auto r = REQUIRE_OK(client->get("/stream-big?n=4194304"));
    CHECK(r.body.size() == 4 * 1024 * 1024, "4 MiB down without GSO and GRO");
    ClientRequest post;
    post.method = "POST";
    post.target = "/sum";
    post.body = make_body(4 * 1024 * 1024);
    r = REQUIRE_OK(client->request(post));
    CHECK(r.body == fmt::format("bytes={} sum={}", post.body.size(), pattern_sum(post.body.size())), "4 MiB up");
    ServerStats st = server->stats();
    note(fmt::format("off: {} packets in {} buffers", st.h3_packets_sent, st.h3_gso_buffers));
    REQUIRE_OK(client->close());
    REQUIRE_OK(server->stop());

    // With them on, the same transfer goes in buffers of many packets.
    server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    client = h3(server->h3_port());
    r = REQUIRE_OK(client->get("/stream-big?n=4194304"));
    CHECK(r.body.size() == 4 * 1024 * 1024, "4 MiB down with GSO and GRO");
    st = server->stats();
    CHECK(st.h3_packets_sent > 2 * st.h3_gso_buffers,
          fmt::format("GSO buffers of several packets: {} packets in {} buffers", st.h3_packets_sent, st.h3_gso_buffers));
    REQUIRE_OK(client->close());
    REQUIRE_OK(server->stop());
}

HTTP_TEST(h3_alt_svc)
{
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    std::string expected = fmt::format("h3=\":{}\"; ma=86400", server->h3_port());

    auto h1 = REQUIRE_OK(Client::connect(LOCALHOST, server->port()));
    auto r = REQUIRE_OK(h1->get("/hello"));
    CHECK(header(r, "alt-svc") == expected, "HTTP/1.1 advertises HTTP/3: " + header(r, "alt-svc"));

    auto h2 = REQUIRE_OK(Http2Client::connect(LOCALHOST, server->port()));
    r = REQUIRE_OK(h2->get("/hello"));
    CHECK(header(r, "alt-svc") == expected, "HTTP/2 advertises HTTP/3: " + header(r, "alt-svc"));
    REQUIRE_OK(h2->close());
    h1.reset();

    auto client = h3(server->h3_port());
    r = REQUIRE_OK(client->get("/hello"));
    CHECK(header(r, "alt-svc").empty(), "HTTP/3 does not");
    REQUIRE_OK(client->close());
    REQUIRE_OK(server->stop());

    // Without HTTP/3 there is nothing to advertise.
    ServerConfig plain;
    server = REQUIRE_OK(Server::start(plain, test_routes()));
    h1 = REQUIRE_OK(Client::connect(LOCALHOST, server->port()));
    r = REQUIRE_OK(h1->get("/hello"));
    CHECK(header(r, "alt-svc").empty(), "no Alt-Svc without HTTP/3");
    h1.reset();
    REQUIRE_OK(server->stop());
}

namespace {

// Runs a program on a thread of its own (the reactor goes on serving) and
// waits for it without blocking the reactor; its stdout, and the exit status.
std::pair<int, std::string> run_program(const char* path, std::vector<std::string> args)
{
    std::string out_file = pki().dir + "/program.out";
    std::atomic<bool> done{false};
    int status = -1;
    std::thread t([&] {
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>(path));
        for (auto& a: args) {
            argv.push_back(a.data());
        }
        argv.push_back(nullptr);
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addopen(&actions, 1, out_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
        pid_t pid;
        if (posix_spawn(&pid, path, &actions, nullptr, argv.data(), environ) == 0) {
            int ws = 0;
            waitpid(pid, &ws, 0);
            status = WIFEXITED(ws) ? WEXITSTATUS(ws) : -1;
        }
        posix_spawn_file_actions_destroy(&actions);
        done = true;
    });
    while (!done) {
        fibers::this_fiber::sleep_for(5ms);
    }
    t.join();
    std::ifstream f(out_file);
    std::stringstream ss;
    ss << f.rdbuf();
    return {status, ss.str()};
}

}

// curl with HTTP/3 (`curl -V` lists HTTP3) is the external client. The
// system curl (8.18) is built without it, and the test says so.
HTTP_TEST(h3_curl_interop)
{
    if (::access("/usr/bin/curl", X_OK) != 0) {
        note("skipped: no /usr/bin/curl");
        return;
    }
    auto [vs, version] = run_program("/usr/bin/curl", {"-V"});
    if (version.find("HTTP3") == std::string::npos) {
        note("skipped: the system curl has no HTTP/3 (curl -V does not list HTTP3)");
        return;
    }
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    std::string url = fmt::format("https://localhost:{}", server->h3_port());
    auto [status, out] = run_program("/usr/bin/curl", {"-sS", "--http3-only", "--cacert", pki().ca_file,
                                                        "-w", "\n%{http_version}", url + "/version"});
    CHECK(status == 0 && out == "3.0\n3", fmt::format("curl --http3-only: exit {}, '{}'", status, out));
    REQUIRE_OK(server->stop());
}


// M-R7 (docs/memoria-review.md): as h2_mr7_connection_window_returned, over
// QUIC's connection flow control.
HTTP_TEST(h3_mr7_connection_window_returned)
{
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    Http3ClientConfig config = client_config();
    config.connection_window_bytes = 64 * 1024;
    auto c = h3(server->h3_port(), std::move(config));
    int ok = 0;
    bool done = false;
    fibers::fiber client([&] {
        for (int i = 0; i < 200; i++) {
            auto r = c->request({.method = "GET", .target = "/kib"});
            if (!r || r->body.size() != 1024) {
                break;
            }
            ok++;
        }
        done = true;
    });
    bool in_time = wait_until([&] { return done; }, 20s);
    if (!in_time) {
        c.reset();
    }
    (void)client.join();
    CHECK(in_time && ok == 200, fmt::format("200 responses of 1 KiB through a window of 64 KiB: {}", ok));
    if (c) {
        (void)c->close();
    }
    REQUIRE_OK(server->stop());
}

// M-R20 (M-R7's open item): a request body cut short by the client after an
// early response must not read as a clean end in the handler.
HTTP_TEST(h3_mr20_body_cut_after_early_response)
{
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    auto client = h3(server->h3_port());
    seen = {};
    auto stream = REQUIRE_OK(client->open({.method = "POST", .target = "/answer-then-read"}));
    REQUIRE_OK(stream->write(std::string(1000, 'x')));
    auto head = stream->response();
    CHECK(head && head->status == 200, "the early response arrives");
    stream.reset();
    CHECK(wait_until([] { return seen.read_done; }, 3s), "the handler's read ends");
    CHECK(seen.read_error == ErrorCode::CLOSED,
          fmt::format("the cut body is an error, not a clean end: {}", seen.read_error ? int(*seen.read_error) : -1));
    REQUIRE_OK(client->close());
    REQUIRE_OK(server->stop());
}

// M-R20 (M-R7's open item): a stream held its client by a raw pointer; one
// used after the client was destroyed read freed memory. Each operation
// fails with ErrorCode::CLOSED.
HTTP_TEST(h3_mr20_stream_outlives_client)
{
    auto server = REQUIRE_OK(Server::start(h3_config(), test_routes()));
    auto c = h3(server->h3_port());
    seen = {};
    auto s = REQUIRE_OK(c->open({.method = "POST", .target = "/wait-body"}));
    REQUIRE_OK(s->write("some"));
    fibers::this_fiber::sleep_for(50ms);
    CHECK(!seen.read_done, "the handler waits for more body");
    c.reset();
    auto w = s->write("more");
    auto f = s->finish();
    auto h = s->response();
    auto r = s->read();
    CHECK(!w && error_code(w.error()) == ErrorCode::CLOSED, "write() after the client: CLOSED");
    CHECK(!f && error_code(f.error()) == ErrorCode::CLOSED, "finish() after the client: CLOSED");
    CHECK(!h && error_code(h.error()) == ErrorCode::CLOSED, "response() after the client: CLOSED");
    CHECK(!r && error_code(r.error()) == ErrorCode::CLOSED, "read() after the client: CLOSED");
    s->reset();
    s.reset();
    CHECK(wait_until([] { return seen.read_done; }, 3s), "the handler's read ends");
    REQUIRE_OK(server->stop());
}
