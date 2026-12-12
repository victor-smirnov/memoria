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

// HRPC over HTTP/2 and HTTP/3 when it goes wrong, for the transport the
// client runs over (--transport; skipped over TCP, which
// hrpc_failures_test.cpp covers): a peer that disconnects or resets the
// stream in the middle of a call, malformed frames inside the body, the
// server's stop with sessions open, many sessions on one connection, a
// session beside ordinary requests. The servers and the broken peers run in
// this process on free ports of 127.0.0.1.

#include "hrpc_tests_common.hpp"
#include "hrpc_test_transport.hpp"

#include <memoria/hrpc/hrpc_impl_session.hpp>
#include <memoria/reactor/hrpc/http.hpp>
#include <memoria/reactor/reactor.hpp>

#include <algorithm>

#include <chrono>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::hrpc;
using namespace std::chrono_literals;

using memoria::reactor::hrpc::HttpConnection;
using memoria::reactor::hrpc::HttpServer;
using memoria::reactor::hrpc::HttpSessionOptions;

namespace {

constexpr UID256 ADD_ENDPOINT   = UID256{21ull, 22ull, 23ull, 24ull};
constexpr UID256 BLOCK_ENDPOINT = UID256{31ull, 32ull, 33ull, 34ull};

// Handlers that ran until their call was cancelled.
int cancelled_handlers = 0;

Expected<Response> add_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t a, params.expect_i64(ARG1));
    LOGOS_TRY(int64_t b, params.expect_i64(ARG2));
    return Response::ok(a + b);
}

// Waits until its call is cancelled (the session ended), at most 5 s.
Expected<Response> block_handler(ContextPtr ctx)
{
    auto until = std::chrono::steady_clock::now() + 5s;
    while (!ctx->is_cancelled() && std::chrono::steady_clock::now() < until) {
        fibers::this_fiber::sleep_for(5ms);
    }
    if (ctx->is_cancelled()) {
        cancelled_handlers++;
    }
    return Response::ok(ctx->is_cancelled());
}

Request add_request(int64_t a, int64_t b)
{
    auto rq = Request::make();
    rq.set_parameter(ARG1, a);
    rq.set_parameter(ARG2, b);
    return rq;
}

// How a session's handle_messages() ended: "ok" or the error's code, as text
// for the checks' messages.
const std::string OK = "ok";

std::string name(ErrorCode code) {
    return std::string(to_string(code));
}

std::string code_of(const Expected<void>& r) {
    return r ? OK : name(error_code(r.error()));
}

U8String peer_of(const PoolSharedPtr<st::Session>& session) {
    return dynamic_cast<st::HRPCSessionImpl&>(*session).peer();
}

// An HRPC server of this process: every session it hands out runs in a
// fiber of its own.
struct LocalServer {
    PoolSharedPtr<HttpServer> server;
    std::vector<PoolSharedPtr<st::Session>> sessions;
    std::vector<fibers::fiber> loops;
    fibers::fiber acceptor;

    explicit LocalServer(http::Routes routes = {})
    {
        auto endpoints = st::EndpointRepository::make();
        endpoints->add_handler(ADD_ENDPOINT, add_handler);
        endpoints->add_handler(BLOCK_ENDPOINT, block_handler);
        server = require_value(reactor::hrpc::make_http_server(test_http_server_config(0), endpoints, std::move(routes)));
        require_value(server->listen());
        acceptor = fibers::fiber([this] {
            while (true) {
                auto session = server->new_session();
                if (!session) {
                    break;
                }
                sessions.push_back(*session);
                loops.emplace_back([s = *session] { return s->handle_messages(); });
            }
        });
    }

    ~LocalServer() {
        stop();
    }

    uint16_t port() const {
        return test_transport().name == "h3" ? server->h3_port() : server->port();
    }

    // The results of the sessions' handle_messages(), once they ended.
    std::vector<std::string> results;

    void stop()
    {
        if (!acceptor.joinable()) {
            return;
        }
        (void)server->stop(2000ms);
        (void)acceptor.join();
        join_loops();
    }

    void join_loops()
    {
        for (auto& loop: loops) {
            results.push_back(code_of(loop.join()));
        }
        loops.clear();
    }

    bool wait_sessions(std::size_t n, std::chrono::milliseconds timeout = 2000ms)
    {
        auto until = std::chrono::steady_clock::now() + timeout;
        while (sessions.size() < n && std::chrono::steady_clock::now() < until) {
            fibers::this_fiber::sleep_for(2ms);
        }
        return sessions.size() >= n;
    }
};

// A client session with its message loop.
struct ClientSession {
    PoolSharedPtr<st::Session> session;
    fibers::fiber loop;

    ClientSession(std::shared_ptr<HttpConnection> connection, const HttpSessionOptions& options = {})
    {
        session = require_value(reactor::hrpc::open_http_session(std::move(connection), st::EndpointRepository::make(), options));
        loop = fibers::fiber([s = session] { return s->handle_messages(); });
    }

    ~ClientSession() {
        if (loop.joinable()) {
            (void)session->close();
            (void)loop.join();
        }
    }

    std::string join() {
        return code_of(loop.join());
    }
};

// Whole frames from the body of a raw HTTP stream (either side).
template <typename Stream>
struct FrameReader {
    Stream& stream;
    std::string buffer{};

    // The next frame; nullopt at the end of the body.
    Expected<std::optional<Bytes>> next()
    {
        while (true)
        {
            if (buffer.size() >= MessageHeader::basic_size()) {
                uint32_t size;
                std::memcpy(&size, buffer.data(), sizeof(size));
                if (buffer.size() >= size) {
                    Bytes frame(buffer.begin(), buffer.begin() + size);
                    buffer.erase(0, size);
                    return std::optional<Bytes>(std::move(frame));
                }
            }
            LOGOS_TRY(auto piece, stream.read());
            if (piece.empty()) {
                return std::optional<Bytes>{};
            }
            buffer.append(reinterpret_cast<const char*>(piece.data()), piece.size());
        }
    }
};

std::string_view as_text(const Bytes& bytes) {
    return std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

http::Headers hrpc_headers() {
    return {{"content-type", std::string(reactor::hrpc::HRPC_CONTENT_TYPE)},
            {std::string(reactor::hrpc::HRPC_VERSION_HEADER), std::to_string(PROTOCOL_VERSION.value())}};
}

// What the broken server peer of /raw does after the client's call: resets
// the stream, sends a frame of a broken size, or keeps the frames (a real
// client's session start and call, for a raw client to send).
enum class RawPeer {RESET, BAD_SIZE, CAPTURE};
RawPeer raw_mode = RawPeer::RESET;
bool raw_saw_call = false;
Bytes captured_start;
Bytes captured_call;

// Plays an HRPC server badly: answers the session, echoes the client's
// session start (it is a valid one for the client too), reads one call and
// then does what raw_mode says.
Expected<void> raw_server_peer(http::Request&, http::SessionStream& s)
{
    LOGOS_TRY_VOID(s.start(200, hrpc_headers()));
    FrameReader<http::SessionStream> reader{s};
    LOGOS_TRY(auto start, reader.next());
    if (!start) {
        return {};
    }
    LOGOS_TRY_VOID(s.write(as_text(*start)));
    LOGOS_TRY(auto call, reader.next());
    if (!call) {
        return {};
    }
    raw_saw_call = true;
    if (raw_mode == RawPeer::RESET) {
        s.close_now();
        return {};
    }
    if (raw_mode == RawPeer::CAPTURE) {
        captured_start = *start;
        captured_call = *call;
    }
    else {
        Bytes bad = header_message(0, MessageType::RETURN, call_id_of(*call));
        uint32_t size = 8;
        std::memcpy(bad.data(), &size, sizeof(size));
        LOGOS_TRY_VOID(s.write(as_text(bad)));
    }
    while (true) {
        auto rest = reader.next();
        if (!rest || !*rest) {
            break;
        }
    }
    return {};
}

// Opens a raw stream to the HRPC route of `connection` and runs `fn` on it.
template <typename Fn>
void with_raw_stream(HttpConnection& connection, Fn&& fn)
{
    http::ClientRequest rq{.method = "POST", .target = "/hrpc", .headers = hrpc_headers()};
    if (auto* h2 = connection.h2()) {
        auto stream = require_value(h2->open(rq));
        REQUIRE(require_value(stream->response()).status == 200);
        fn(*stream);
    }
    else {
        auto stream = require_value(connection.h3()->open(rq));
        REQUIRE(require_value(stream->response()).status == 200);
        fn(*stream);
    }
}

}


TEST_CASE( "HTTP: many sessions on one connection" ) {
    if (!test_transport().is_http()) {
        SKIP("TCP has a session per connection");
    }
    LocalServer server;
    auto connection = require_value(test_http_connect(server.port()));

    constexpr int SESSIONS = 8;
    std::vector<std::unique_ptr<ClientSession>> clients;
    for (int c = 0; c < SESSIONS; c++) {
        clients.push_back(std::make_unique<ClientSession>(connection));
    }
    std::vector<U8String> peers;
    std::vector<PoolSharedPtr<st::Call>> calls;
    for (int round = 0; round < 10; round++) {
        for (int c = 0; c < SESSIONS; c++) {
            calls.push_back(require_value(clients[c]->session->call(ADD_ENDPOINT, add_request(c, round))));
        }
    }
    for (std::size_t i = 0; i < calls.size(); i++) {
        auto rs = require_value(calls[i]->wait());
        int64_t c = static_cast<int64_t>(i % SESSIONS), round = static_cast<int64_t>(i / SESSIONS);
        CHECK(rs.result().value().as_i64().value() == c + round);
    }
    REQUIRE(server.wait_sessions(SESSIONS));
    for (auto& s: server.sessions) {
        U8String peer = peer_of(s);
        CHECK(std::string_view(peer).starts_with(test_transport().name + " 127.0.0.1:"));
        CHECK(std::string_view(peer).find(" stream ") != std::string_view::npos);
        peers.push_back(peer);
    }
    std::sort(peers.begin(), peers.end());
    CHECK(std::unique(peers.begin(), peers.end()) == peers.end());

    for (auto& c: clients) {
        require_value(c->session->close());
        CHECK(c->join() == OK);
    }
    clients.clear();
    server.join_loops();
    for (auto& r: server.results) {
        CHECK(r == OK);       // the client closed its session
    }
    require_value(connection->close());
}


TEST_CASE( "HTTP: a session beside ordinary requests on its connection" ) {
    if (!test_transport().is_http()) {
        SKIP("TCP has no requests");
    }
    http::Routes routes;
    routes.add(http::Method::GET, "/hello", [](http::Request&) -> Expected<http::Response> {
        return http::Response::text(200, "hello\n");
    });
    LocalServer server(std::move(routes));
    auto connection = require_value(test_http_connect(server.port()));
    auto get = [&]() -> Expected<http::ClientResponse> {
        return connection->h2() ? connection->h2()->get("/hello") : connection->h3()->get("/hello");
    };

    CHECK(require_value(get()).body == "hello\n");
    ClientSession client(connection);
    auto call = require_value(client.session->call(ADD_ENDPOINT, add_request(2, 3)));
    CHECK(require_value(get()).body == "hello\n");
    CHECK(require_value(call->wait()).result().value().as_i64().value() == 5);
    for (int i = 0; i < 20; i++) {
        CHECK(require_value(get()).status == 200);
    }
    require_value(client.session->close());
    CHECK(client.join() == OK);
    CHECK(require_value(get()).body == "hello\n");
    require_value(connection->close());
}


TEST_CASE( "HTTP: a peer that disconnects mid-call" ) {
    if (!test_transport().is_http()) {
        SKIP("hrpc_failures_test covers TCP");
    }
    cancelled_handlers = 0;
    LocalServer server;
    auto connection = require_value(test_http_connect(server.port()));
    ClientSession client(connection);

    auto call = require_value(client.session->call(BLOCK_ENDPOINT, Request::make()));
    REQUIRE(server.wait_sessions(1));
    fibers::this_fiber::sleep_for(20ms);     // the call reached its handler

    // The client's connection goes: HTTP/2 loses its socket, HTTP/3 its
    // QUIC connection.
    if (auto* h2 = connection->h2()) {
        h2->stream().abort();
    }
    else {
        (void)connection->h3()->close();
    }

    auto rs = call->wait();
    REQUIRE(!rs);
    CHECK(error_code(rs.error()) == ErrorCode::CLOSED);
    auto client_end = client.join();
    CHECK((client_end == OK || client_end == name(ErrorCode::CLOSED)));
    CHECK(client.session->is_closed());

    // The server's session ends with the stream, and the call's handler is
    // cancelled.
    server.join_loops();
    REQUIRE(server.results.size() == 1);
    CHECK((server.results[0] == OK || server.results[0] == name(ErrorCode::CLOSED)));
    auto until = std::chrono::steady_clock::now() + 2s;
    while (cancelled_handlers == 0 && std::chrono::steady_clock::now() < until) {
        fibers::this_fiber::sleep_for(5ms);
    }
    CHECK(cancelled_handlers == 1);
}


TEST_CASE( "HTTP: a stream reset mid-call" ) {
    if (!test_transport().is_http()) {
        SKIP("TCP has no streams");
    }

    SECTION("by the server") {
        http::Routes routes;
        routes.add_session(http::Method::POST, "/raw", raw_server_peer);
        raw_mode = RawPeer::RESET;
        raw_saw_call = false;
        LocalServer server(std::move(routes));
        auto connection = require_value(test_http_connect(server.port()));
        HttpSessionOptions options;
        options.path = "/raw";
        ClientSession client(connection, options);

        auto call = require_value(client.session->call(ADD_ENDPOINT, add_request(1, 2)));
        auto rs = call->wait();
        REQUIRE(!rs);
        CHECK(error_code(rs.error()) == ErrorCode::CLOSED);
        CHECK(raw_saw_call);
        CHECK(client.join() == name(ErrorCode::CLOSED));
        // The connection outlives the stream.
        ClientSession again(connection);
        auto call2 = require_value(again.session->call(ADD_ENDPOINT, add_request(1, 2)));
        CHECK(require_value(call2->wait()).result().value().as_i64().value() == 3);
    }

    SECTION("by the client") {
        cancelled_handlers = 0;
        http::Routes routes;
        routes.add_session(http::Method::POST, "/raw", raw_server_peer);
        raw_mode = RawPeer::CAPTURE;
        raw_saw_call = false;
        LocalServer server(std::move(routes));
        auto connection = require_value(test_http_connect(server.port()));

        // A real client's session start and call to BLOCK, kept by /raw.
        {
            HttpSessionOptions options;
            options.path = "/raw";
            ClientSession capture(connection, options);
            auto call = require_value(capture.session->call(BLOCK_ENDPOINT, Request::make()));
            auto until = std::chrono::steady_clock::now() + 2s;
            while (!raw_saw_call && std::chrono::steady_clock::now() < until) {
                fibers::this_fiber::sleep_for(2ms);
            }
            REQUIRE(raw_saw_call);
        }
        REQUIRE(message_type_of(captured_start) == MessageType::SESSION_START);
        REQUIRE(message_type_of(captured_call) == MessageType::CALL);

        // A raw client sends them to the real route, then resets the stream
        // while BLOCK's handler runs.
        with_raw_stream(*connection, [&](auto& stream) {
            FrameReader<std::remove_reference_t<decltype(stream)>> reader{stream};
            require_value(stream.write(as_text(captured_start)));
            auto answer = require_value(reader.next());
            REQUIRE(answer);
            CHECK(message_type_of(*answer) == MessageType::SESSION_START);
            require_value(stream.write(as_text(captured_call)));
            fibers::this_fiber::sleep_for(50ms);
            stream.reset();
        });

        REQUIRE(server.wait_sessions(1));       // /raw's are not HRPC sessions
        server.join_loops();
        REQUIRE(server.results.size() == 1);
        CHECK(server.results[0] == name(ErrorCode::CLOSED));
        auto until = std::chrono::steady_clock::now() + 2s;
        while (cancelled_handlers == 0 && std::chrono::steady_clock::now() < until) {
            fibers::this_fiber::sleep_for(5ms);
        }
        CHECK(cancelled_handlers == 1);
    }
}


TEST_CASE( "HTTP: a malformed frame inside the body" ) {
    if (!test_transport().is_http()) {
        SKIP("hrpc_failures_test covers TCP");
    }

    SECTION("to the client") {
        http::Routes routes;
        routes.add_session(http::Method::POST, "/raw", raw_server_peer);
        raw_mode = RawPeer::BAD_SIZE;
        raw_saw_call = false;
        LocalServer server(std::move(routes));
        auto connection = require_value(test_http_connect(server.port()));
        HttpSessionOptions options;
        options.path = "/raw";
        ClientSession client(connection, options);

        auto call = require_value(client.session->call(ADD_ENDPOINT, add_request(1, 2)));
        auto rs = call->wait();
        REQUIRE(!rs);
        CHECK(error_code(rs.error()) == ErrorCode::CLOSED);
        CHECK(client.join() == name(ErrorCode::PARSE_ERROR));
    }

    SECTION("to the server") {
        LocalServer server;
        auto connection = require_value(test_http_connect(server.port()));
        with_raw_stream(*connection, [&](auto& stream) {
            Bytes bad = header_message(0, MessageType::SESSION_START, PROTOCOL_VERSION.value());
            uint32_t size = 8;
            std::memcpy(bad.data(), &size, sizeof(size));
            require_value(stream.write(as_text(bad)));
            // The server ends the session and its stream.
            FrameReader<std::remove_reference_t<decltype(stream)>> reader{stream};
            while (true) {
                auto frame = reader.next();
                if (!frame || !*frame) {
                    break;
                }
            }
        });
        REQUIRE(server.wait_sessions(1));
        server.join_loops();
        REQUIRE(server.results.size() == 1);
        CHECK(server.results[0] == name(ErrorCode::PARSE_ERROR));
    }
}


TEST_CASE( "HTTP: the server stops with sessions open" ) {
    if (!test_transport().is_http()) {
        SKIP("TCP has no server stop");
    }
    LocalServer server;
    auto c1 = require_value(test_http_connect(server.port()));
    auto c2 = require_value(test_http_connect(server.port()));
    std::vector<std::unique_ptr<ClientSession>> clients;
    clients.push_back(std::make_unique<ClientSession>(c1));
    clients.push_back(std::make_unique<ClientSession>(c1));
    clients.push_back(std::make_unique<ClientSession>(c2));
    for (auto& c: clients) {
        auto call = require_value(c->session->call(ADD_ENDPOINT, add_request(4, 5)));
        CHECK(require_value(call->wait()).result().value().as_i64().value() == 9);
    }
    REQUIRE(server.wait_sessions(3));

    auto t0 = std::chrono::steady_clock::now();
    server.stop();
    auto took = std::chrono::steady_clock::now() - t0;
    CHECK(took < 1500ms);

    // Each client session was closed by its peer: SESSION_CLOSE, then the
    // end of the stream.
    for (auto& c: clients) {
        CHECK(c->join() == OK);
        CHECK(c->session->is_closed());
        // The peer drained it first: a call is REFUSED (retry elsewhere), the
        // session closed or not.
        auto after = c->session->call(ADD_ENDPOINT, add_request(1, 1));
        REQUIRE(!after);
        CHECK(error_code(after.error()) == ErrorCode::REFUSED);
    }
    for (auto& r: server.results) {
        CHECK(r == OK);
    }
    auto refused = server.server->new_session();
    REQUIRE(!refused);
    CHECK(error_code(refused.error()) == ErrorCode::CLOSED);
}


// M-R6 (docs/memoria-review.md): the HTTP transport read up to
// MESSAGE_SIZE_LIMIT (256 MiB), not the session's max_message_bytes (64 MiB
// by default), and allocated the declared size for a header alone.
TEST_CASE( "M-R6: HTTP: a message above max_message_bytes ends the session before its body", "[memoria-review][mr6-http]" ) {
    if (!test_transport().is_http()) {
        SKIP("hrpc_failures_test covers TCP");
    }
    LocalServer server;
    auto connection = require_value(test_http_connect(server.port()));
    with_raw_stream(*connection, [&](auto& stream) {
        Bytes big = header_message(0, MessageType::SESSION_START, PROTOCOL_VERSION.value());
        uint32_t size = 100 * 1024 * 1024;
        std::memcpy(big.data(), &size, sizeof(size));
        require_value(stream.write(as_text(big)));
        FrameReader<std::remove_reference_t<decltype(stream)>> reader{stream};
        while (true) {
            auto frame = reader.next();
            if (!frame || !*frame) {
                break;
            }
        }
    });
    REQUIRE(server.wait_sessions(1));
    server.join_loops();
    REQUIRE(server.results.size() == 1);
    CHECK(server.results[0] == name(ErrorCode::PARSE_ERROR));
}
