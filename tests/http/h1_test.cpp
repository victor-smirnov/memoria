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

// HTTP/1.1 on one reactor CPU: round trips, keep-alive, pipelining, chunked
// bodies both ways, Expect: 100-continue, HTTP/1.0, malformed requests,
// limits, timeouts, handler errors, TLS.

#include "http_test_support.hpp"

#include <memoria/http/client.hpp>
#include <memoria/http/server.hpp>

#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>
#include <memoria/fibers/fiber.hpp>

#include <optional>

using namespace memoria;
using namespace memoria::http;
using namespace memoria::http::tests;
using namespace std::chrono_literals;

namespace {

const reactor::IPAddress LOCALHOST(127, 0, 0, 1);

std::vector<std::string>& server_errors()
{
    static std::vector<std::string> errors;
    return errors;
}

ServerConfig test_config()
{
    ServerConfig c;
    c.on_error = [](const Error& e) {
        note("server error: " + to_string(e));
        server_errors().push_back(to_string(e));
    };
    return c;
}

Routes test_routes()
{
    Routes routes;
    routes.add(Method::GET, "/hello", [](Request&) -> Expected<Response> {
        return Response::text(200, "hello\n");
    });
    // The body back, with what the server saw of the request.
    routes.add(Method::POST, "/echo", [](Request& r) -> Expected<Response> {
        Response response = Response::text(200, std::string(r.body()));
        response.header("X-Method", std::string(r.method_name()));
        response.header("X-Path", std::string(r.path()));
        response.header("X-Query", std::string(r.query()));
        response.header("X-Trailers", std::to_string(r.trailer_count()));
        if (r.trailer_count() > 0) {
            response.header("X-Trailer-0", fmt::format("{}={}", r.trailer(0).name, r.trailer(0).value));
        }
        return response;
    });
    routes.add(Method::GET, "/headers", [](Request& r) -> Expected<Response> {
        std::string text;
        for (std::size_t c = 0; c < r.header_count(); c++) {
            text += fmt::format("{}: [{}]\n", r.header(c).name, r.header(c).value);
        }
        return Response::text(200, std::move(text));
    });
    // A response of unknown length: chunked for HTTP/1.1.
    routes.add_streaming(Method::GET, "/chunked", [](Request&, BodyReader&, ResponseWriter& w) -> Expected<void> {
        LOGOS_TRY_VOID(w.start(200, {{"Content-Type", "text/plain"}}));
        LOGOS_TRY_VOID(w.write("one,"));
        LOGOS_TRY_VOID(w.write("two,"));
        LOGOS_TRY_VOID(w.write("three"));
        return w.finish({{"X-Done", "yes"}});
    });
    // The body read piece by piece, never held whole.
    routes.add_streaming(Method::POST, "/sum", [](Request&, BodyReader& body, ResponseWriter& w) -> Expected<void> {
        uint64_t bytes = 0, pieces = 0, sum = 0;
        while (true) {
            LOGOS_TRY(auto piece, body.read());
            if (piece.empty()) {
                break;
            }
            pieces++;
            bytes += piece.size();
            for (uint8_t b: piece) {
                sum += b;
            }
        }
        std::string text = fmt::format("bytes={} sum={}", bytes, sum);
        LOGOS_TRY_VOID(w.start(200, {{"X-Pieces", std::to_string(pieces)}}, text.size()));
        LOGOS_TRY_VOID(w.write(text));
        return w.finish();
    }, RouteOptions{.max_body_bytes = 64 * 1024 * 1024});
    // Answers without reading the body.
    routes.add_streaming(Method::POST, "/ignore", [](Request&, BodyReader&, ResponseWriter& w) -> Expected<void> {
        LOGOS_TRY_VOID(w.start(200, {}, 2));
        LOGOS_TRY_VOID(w.write("ok"));
        return w.finish();
    }, RouteOptions{.max_body_bytes = 64 * 1024 * 1024});
    routes.add(Method::GET, "/big", [](Request&) -> Expected<Response> {
        return Response::text(200, std::string(8 * 1024 * 1024, 'b'));
    });
    routes.add(Method::GET, "/fail", [](Request&) -> Expected<Response> {
        return make_error(ErrorCode::NOT_FOUND, "the handler failed on purpose");
    });
    routes.add(Method::GET, "/bad-header", [](Request&) -> Expected<Response> {
        Response r = Response::text(200, "x");
        r.header("X-Split", "a\r\nInjected: yes");
        return r;
    });
    routes.add_streaming(Method::GET, "/fail-late", [](Request&, BodyReader&, ResponseWriter& w) -> Expected<void> {
        LOGOS_TRY_VOID(w.start(200, {}));
        LOGOS_TRY_VOID(w.write("partial"));
        LOGOS_TRY_VOID(w.flush());
        return make_error(ErrorCode::INTERNAL, "the handler failed after it started the response");
    });
    routes.add(Method::GET, "/close", [](Request&) -> Expected<Response> {
        Response r = Response::text(200, "bye\n");
        r.close = true;
        return r;
    });
    routes.add(Method::DELETE, "/hello", [](Request&) -> Expected<Response> {
        return Response(204, "");
    });
    return routes;
}

std::unique_ptr<Server> start(ServerConfig config = test_config(), Routes routes = test_routes())
{
    return REQUIRE_OK(Server::start(std::move(config), std::move(routes)));
}

std::unique_ptr<Client> connect(const Server& server, ClientConfig config = {})
{
    return REQUIRE_OK(Client::connect(LOCALHOST, server.port(), std::move(config)));
}

std::string header_of(const ClientResponse& r, std::string_view name) {
    return std::string(r.find_header(name).value_or("<none>"));
}

// Sends raw bytes on a new connection; the first response and whether the
// server then closed.
struct RawResult {
    std::optional<ClientResponse> response;
    bool closed{false};
};

RawResult raw_exchange(const Server& server, std::string_view bytes)
{
    auto client = connect(server);
    REQUIRE_OK(client->send_raw(bytes));
    RawResult result;
    result.response = REQUIRE_OK(client->receive());
    result.closed = REQUIRE_OK(client->wait_closed());
    return result;
}

void stop(Server& server)
{
    REQUIRE_OK(server.stop(1s));
}

}

// GET and POST round trips on one keep-alive connection; HEAD; 404 and 405.
HTTP_TEST(h1_round_trips)
{
    auto server = start();
    auto client = connect(*server);

    auto r1 = REQUIRE_OK(client->get("/hello"));
    CHECK(r1.status == 200 && r1.body == "hello\n" && header_of(r1, "Content-Length") == "6", "GET /hello: 200, the body, Content-Length");
    CHECK(r1.find_header("Date").has_value(), "a Date header");

    ClientRequest post;
    post.method = "POST";
    post.target = "/echo?x=1&y=2";
    post.body = "the body";
    auto r2 = REQUIRE_OK(client->request(post));
    CHECK(r2.status == 200 && r2.body == "the body", "POST /echo: the body back on the same connection");
    CHECK(header_of(r2, "X-Path") == "/echo" && header_of(r2, "X-Query") == "x=1&y=2", "path and query");

    auto r3 = REQUIRE_OK(client->request(ClientRequest{.method = "HEAD", .target = "/hello"}));
    CHECK(r3.status == 200 && r3.body.empty() && header_of(r3, "Content-Length") == "6",
          "HEAD finds the GET route: Content-Length without a body");

    auto r4 = REQUIRE_OK(client->get("/nothing"));
    CHECK(r4.status == 404, "an unknown path: 404");
    auto r5 = REQUIRE_OK(client->request(ClientRequest{.method = "PUT", .target = "/hello", .body = "x"}));
    CHECK(r5.status == 405 && header_of(r5, "Allow") == "GET, DELETE, HEAD", "a known path, another method: 405 with Allow: " + header_of(r5, "Allow"));
    auto r6 = REQUIRE_OK(client->request(ClientRequest{.method = "DELETE", .target = "/hello"}));
    CHECK(r6.status == 204 && !r6.find_header("Content-Length"), "204 has no Content-Length");

    auto r7 = REQUIRE_OK(client->get("/hello"));
    CHECK(r7.status == 200 && !client->server_closed(), "still the same connection after seven requests");

    auto h = REQUIRE_OK(client->request(ClientRequest{.target = "/headers", .headers = {{"X-Spaces", "  padded value \t"}, {"X-Empty", ""}}}));
    CHECK(contains(h.body, "X-Spaces: [padded value]") && contains(h.body, "X-Empty: []"),
          "header values lose surrounding whitespace; an empty value is kept");

    REQUIRE_OK(client->close());
    stop(*server);
    CHECK(server->stats().connections == 1 && server->stats().requests == 8, fmt::format("one connection, eight requests ({})", server->stats().requests));
}

// Requests in one write are answered in order; a thousand pipelined
// requests in batches.
HTTP_TEST(h1_pipelining)
{
    auto server = start();
    auto client = connect(*server);

    REQUIRE_OK(client->send_raw("GET /hello HTTP/1.1\r\nHost: x\r\n\r\n"
                                "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n\r\nabc"
                                "GET /nothing HTTP/1.1\r\nHost: x\r\n\r\n"));
    auto a = REQUIRE_OK(client->receive());
    auto b = REQUIRE_OK(client->receive());
    auto c = REQUIRE_OK(client->receive());
    CHECK(a && a->status == 200 && a->body == "hello\n" && b && b->body == "abc" && c && c->status == 404,
          "three requests in one write: three responses in order");

    std::string batch;
    for (int i = 0; i < 100; i++) {
        batch += fmt::format("POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: {}\r\n\r\n{}", std::to_string(i).size(), i);
    }
    bool ordered = true;
    for (int round = 0; round < 10; round++)
    {
        REQUIRE_OK(client->send_raw(batch));
        for (int i = 0; i < 100; i++) {
            auto r = REQUIRE_OK(client->receive());
            ordered = ordered && r && r->status == 200 && r->body == std::to_string(i);
        }
    }
    CHECK(ordered, "1000 pipelined requests in batches of 100: every response, in order");

    REQUIRE_OK(client->close());
    stop(*server);
}

// A request fed one byte at a time.
HTTP_TEST(h1_one_byte_at_a_time)
{
    auto server = start();
    auto client = connect(*server);
    std::string request = "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6;ext=1\r\n world\r\n0\r\nX-T: 1\r\n\r\n";
    for (std::size_t i = 0; i < request.size(); i++) {
        REQUIRE_OK(client->send_raw(std::string_view(request).substr(i, 1)));
        reactor::engine().sleep_for(0ms);
    }
    auto r = REQUIRE_OK(client->receive());
    CHECK(r && r->status == 200 && r->body == "hello world" && header_of(*r, "X-Trailers") == "1",
          "a chunked request split into one-byte writes");
    REQUIRE_OK(client->close());
    stop(*server);
}

// Chunked request bodies (with extensions and trailers), chunked responses
// (with trailers), and a streamed body of 4 MiB read in pieces.
HTTP_TEST(h1_chunked_both_ways)
{
    auto server = start();
    auto client = connect(*server);

    REQUIRE_OK(client->send_raw("POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                                "7\r\nHello, \r\n5;name=value\r\nworld\r\n0\r\nX-Checksum: 42\r\n\r\n", "POST"));
    auto r1 = REQUIRE_OK(client->receive());
    CHECK(r1 && r1->body == "Hello, world" && header_of(*r1, "X-Trailers") == "1" && header_of(*r1, "X-Trailer-0") == "X-Checksum=42",
          "a chunked request: the body reassembled, the trailer kept apart from the headers");

    auto r2 = REQUIRE_OK(client->get("/chunked"));
    CHECK(r2.status == 200 && r2.body == "one,two,three" && r2.chunks == 4 && header_of(r2, "Transfer-Encoding") == "chunked",
          fmt::format("a chunked response: three chunks and the last ({} chunk headers)", r2.chunks));
    CHECK(r2.trailers.size() == 1 && r2.trailers[0].first == "X-Done", "the response's trailer");

    ClientRequest big;
    big.method = "POST";
    big.target = "/sum";
    big.chunked = true;
    big.chunk_bytes = 100'000;
    big.body.resize(4 * 1024 * 1024);
    uint64_t sum = 0;
    for (std::size_t i = 0; i < big.body.size(); i++) {
        big.body[i] = static_cast<char>(i * 7);
        sum += static_cast<uint8_t>(big.body[i]);
    }
    auto r3 = REQUIRE_OK(client->request(big));
    CHECK(r3.status == 200 && r3.body == fmt::format("bytes={} sum={}", big.body.size(), sum),
          "4 MiB chunked, read in pieces by a streaming handler: " + r3.body + ", pieces " + header_of(r3, "X-Pieces"));

    big.chunked = false;
    auto r4 = REQUIRE_OK(client->request(big));
    CHECK(r4.status == 200 && r4.body == fmt::format("bytes={} sum={}", big.body.size(), sum), "4 MiB with Content-Length, streamed");

    auto r5 = REQUIRE_OK(client->get("/big"));
    CHECK(r5.status == 200 && r5.body.size() == 8 * 1024 * 1024, "an 8 MiB response");

    REQUIRE_OK(client->close());
    stop(*server);
}

// A body the handler does not read: a small one is dropped and the
// connection stays; one over the discard limit closes it.
HTTP_TEST(h1_unread_body)
{
    auto server = start();
    auto client = connect(*server);
    auto r1 = REQUIRE_OK(client->request(ClientRequest{.method = "POST", .target = "/ignore", .body = std::string(1000, 'x')}));
    auto r2 = REQUIRE_OK(client->get("/hello"));
    CHECK(r1.status == 200 && r2.status == 200 && !client->server_closed(), "a small unread body is dropped; the connection stays");

    auto r3 = REQUIRE_OK(client->request(ClientRequest{.method = "POST", .target = "/ignore", .body = std::string(1024 * 1024, 'x')}));
    CHECK(r3.status == 200 && header_of(r3, "Connection") == "close", "a large unread body: Connection: close");
    CHECK(REQUIRE_OK(client->wait_closed()), "and the server closes");
    stop(*server);
}

// Expect: 100-continue: 100 before the body; a body over the limit is
// refused before it is sent.
HTTP_TEST(h1_expect_continue)
{
    auto server = start();
    {
        auto client = connect(*server);
        REQUIRE_OK(client->send_raw("POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\n", "POST"));
        auto r1 = REQUIRE_OK(client->receive());
        CHECK(r1 && r1->status == 100, "100 Continue before the body");
        REQUIRE_OK(client->send_raw("hello", ""));
        auto r2 = REQUIRE_OK(client->receive());
        CHECK(r2 && r2->status == 200 && r2->body == "hello", "then the response");
        auto r3 = REQUIRE_OK(client->get("/hello"));
        CHECK(r3.status == 200, "and the connection goes on");
        REQUIRE_OK(client->close());
    }
    {
        auto r = raw_exchange(*server, "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 100000000\r\nExpect: 100-continue\r\n\r\n");
        CHECK(r.response && r.response->status == 413 && r.closed, "a body over the limit: 413 instead of 100, then close");
    }
    {
        auto r = raw_exchange(*server, "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nExpect: something-else\r\n\r\nx");
        CHECK(r.response && r.response->status == 417 && r.closed, "an unknown expectation: 417");
    }
    stop(*server);
}

// Connection: close and HTTP/1.0.
HTTP_TEST(h1_connection_close_and_http10)
{
    auto server = start();
    {
        auto r = raw_exchange(*server, "GET /hello HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
        CHECK(r.response && r.response->status == 200 && header_of(*r.response, "Connection") == "close" && r.closed,
              "Connection: close: the answer says close, and the server closes");
    }
    {
        auto r = raw_exchange(*server, "GET /hello HTTP/1.0\r\n\r\n");
        CHECK(r.response && r.response->status == 200 && r.closed, "HTTP/1.0 without keep-alive: one answer, then close");
    }
    {
        auto client = connect(*server);
        REQUIRE_OK(client->send_raw("GET /hello HTTP/1.0\r\nConnection: keep-alive\r\n\r\n"));
        auto r1 = REQUIRE_OK(client->receive());
        REQUIRE_OK(client->send_raw("GET /hello HTTP/1.0\r\nConnection: keep-alive\r\n\r\n"));
        auto r2 = REQUIRE_OK(client->receive());
        CHECK(r1 && r2 && r2->status == 200 && header_of(*r1, "Connection") == "keep-alive" && !client->server_closed(),
              "HTTP/1.0 with keep-alive: the connection stays");
        REQUIRE_OK(client->close());
    }
    {
        auto r = raw_exchange(*server, "GET /chunked HTTP/1.0\r\n\r\n");
        CHECK(r.response && r.response->body == "one,two,three" && r.response->chunks == 0 && r.closed,
              "a body of unknown length to HTTP/1.0: not chunked, ended by the close");
    }
    {
        auto r = raw_exchange(*server, "GET /close HTTP/1.1\r\nHost: x\r\n\r\n");
        CHECK(r.response && header_of(*r.response, "Connection") == "close" && r.closed, "a handler that asks to close");
    }
    stop(*server);
}

// Requests llhttp rejects in its strict mode (the request smuggling
// vectors among them) and the ones the server rejects itself: an answer,
// then the connection closes.
HTTP_TEST(h1_malformed_requests)
{
    auto server = start();
    struct Case {
        const char* what;
        std::string_view request;
        int status;
    };
    const Case cases[] = {
        {"Content-Length with Transfer-Encoding", "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 400},
        {"two different Content-Lengths", "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nab", 400},
        {"two equal Content-Lengths", "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\na", 400},
        {"a sign in Content-Length", "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: +5\r\n\r\nhello", 400},
        {"a bare LF after the chunk size", "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n0\n\r\n", 400},
        {"a space after the chunk size", "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5 \r\nhello\r\n0\r\n\r\n", 400},
        {"chunk data longer than its size", "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhelloXX\r\n0\r\n\r\n", 400},
        {"chunked, then identity", "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked, identity\r\n\r\n0\r\n\r\n", 400},
        {"an unknown transfer coding", "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip\r\n\r\nabc", 400},
        {"Transfer-Encoding twice", "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 400},
        {"Transfer-Encoding in HTTP/1.0", "POST /echo HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 400},
        {"a space before the colon", "GET /hello HTTP/1.1\r\nHost : x\r\n\r\n", 400},
        {"an obsolete line folding", "GET /hello HTTP/1.1\r\nHost: x\r\nX: a\r\n b\r\n\r\n", 400},
        {"bare LF line ends", "GET /hello HTTP/1.1\nHost: x\n\n", 400},
        {"a bare CR in a header", "GET /hello HTTP/1.1\r\nHost: x\rY: z\r\n\r\n", 400},
        {"a NUL in a header value", std::string_view("GET /hello HTTP/1.1\r\nHost: a\0b\r\n\r\n", 34), 400},
        {"a space in the target", "GET /a b HTTP/1.1\r\nHost: x\r\n\r\n", 400},
        {"no Host", "GET /hello HTTP/1.1\r\n\r\n", 400},
        {"two Hosts", "GET /hello HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n", 400},
        {"RTSP, which llhttp parses too", "GET /hello RTSP/1.0\r\nHost: x\r\n\r\n", 400},
        {"HTTP/2.0 in a request line", "GET /hello HTTP/2.0\r\nHost: x\r\n\r\n", 505},
        {"an unknown method", "FOO /hello HTTP/1.1\r\nHost: x\r\n\r\n", 400},
        {"CONNECT", "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n", 501},
    };
    for (auto& c: cases)
    {
        auto r = raw_exchange(*server, c.request);
        int status = r.response ? r.response->status : 0;
        CHECK(status == c.status && r.closed,
              fmt::format("{}: {} and close (got {}{})", c.what, c.status, status,
                          r.response ? ": " + r.response->body.substr(0, r.response->body.find('\n')) : std::string()));
    }
    stop(*server);
    CHECK(server->stats().rejected == std::size(cases), "every one counted as rejected");
    CHECK(server_errors().empty(), "none of them is a server error");
}

// Limits: the target, the head, the number of fields, the body.
HTTP_TEST(h1_limits)
{
    ServerConfig config = test_config();
    config.limits.max_target_bytes = 1000;
    config.limits.max_head_bytes = 4000;
    config.limits.max_headers = 20;
    config.limits.max_body_bytes = 10'000;
    auto server = start(config);

    {
        auto r = raw_exchange(*server, "GET /" + std::string(2000, 'a') + " HTTP/1.1\r\nHost: x\r\n\r\n");
        CHECK(r.response && r.response->status == 414 && r.closed, "a long target: 414");
    }
    {
        auto r = raw_exchange(*server, "GET /hello HTTP/1.1\r\nHost: x\r\nX-Big: " + std::string(5000, 'v') + "\r\n\r\n");
        CHECK(r.response && r.response->status == 431 && r.closed, "a large head: 431");
    }
    {
        std::string many = "GET /hello HTTP/1.1\r\nHost: x\r\n";
        for (int i = 0; i < 30; i++) {
            many += fmt::format("X-{}: v\r\n", i);
        }
        auto r = raw_exchange(*server, many + "\r\n");
        CHECK(r.response && r.response->status == 431 && r.closed, "too many header fields: 431");
    }
    {
        auto client = connect(*server);
        REQUIRE_OK(client->send_raw("POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 20000\r\n\r\n", "POST"));
        auto r = REQUIRE_OK(client->receive());
        CHECK(r && r->status == 413, "Content-Length over the limit: 413 before the body is sent");
        CHECK(REQUIRE_OK(client->wait_closed()), "then close");
    }
    {
        std::string request = "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n";
        for (int i = 0; i < 20; i++) {
            request += "3e8\r\n" + std::string(1000, 'c') + "\r\n";
        }
        auto r = raw_exchange(*server, request + "0\r\n\r\n");
        CHECK(r.response && r.response->status == 413 && r.closed, "a chunked body over the limit: 413");
    }
    {
        auto client = connect(*server);
        auto r = REQUIRE_OK(client->request(ClientRequest{.method = "POST", .target = "/echo", .body = std::string(9000, 'y')}));
        CHECK(r.status == 200 && r.body.size() == 9000, "a body under the limit");
        REQUIRE_OK(client->close());
    }
    stop(*server);
}

// The header deadline and the keep-alive idle deadline close connections
// without an answer; the timer counts them.
HTTP_TEST(h1_timeouts)
{
    ServerConfig config = test_config();
    config.timeouts.header = 300ms;
    config.timeouts.idle = 300ms;
    config.timeouts.body = 300ms;
    config.timeouts.resolution = 20ms;
    auto server = start(config);

    {
        auto client = connect(*server);
        auto t0 = std::chrono::steady_clock::now();
        REQUIRE_OK(client->send_raw("GET /hello HTTP/1.1\r\nHost: x\r\n"));
        auto r = REQUIRE_OK(client->receive());
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(!r && client->server_closed(), "an unfinished head: closed without an answer");
        TIMING_CHECK(ms >= 250 && ms < 3000, fmt::format("after the header timeout (300 ms): {} ms", ms));
    }
    {
        auto client = connect(*server);
        auto r = REQUIRE_OK(client->get("/hello"));
        auto t0 = std::chrono::steady_clock::now();
        bool closed = REQUIRE_OK(client->wait_closed());
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(r.status == 200 && closed, "an idle keep-alive connection is closed");
        TIMING_CHECK(ms >= 250 && ms < 3000, fmt::format("after the idle timeout (300 ms): {} ms", ms));
    }
    {
        auto client = connect(*server);
        REQUIRE_OK(client->send_raw("POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\nabc", "POST"));
        auto r = REQUIRE_OK(client->receive());
        CHECK(!r && client->server_closed(), "a body that stops coming: closed");
    }
    {
        // A connection that sends nothing at all.
        auto client = connect(*server);
        CHECK(REQUIRE_OK(client->wait_closed()), "a silent connection: closed");
    }
    stop(*server);
    CHECK(server->stats().timeouts == 4, fmt::format("four timeouts counted ({})", server->stats().timeouts));
}

// Handler errors: 500 before the response starts; a cut connection after.
HTTP_TEST(h1_handler_errors)
{
    auto server = start();
    auto client = connect(*server);
    auto r1 = REQUIRE_OK(client->get("/fail"));
    CHECK(r1.status == 500 && !client->server_closed(), "a handler error: 500, the connection stays");
    auto r2 = REQUIRE_OK(client->get("/bad-header"));
    CHECK(r2.status == 500 && !r2.find_header("Injected"), "a header with CR LF from a handler: 500, nothing injected");
    REQUIRE_OK(client->close());

    auto late = connect(*server);
    REQUIRE_OK(late->send(ClientRequest{.target = "/fail-late"}));
    auto r3 = late->receive();
    CHECK(!r3 && late->server_closed(), "an error after the response started: the connection is cut (" +
          (r3 ? std::string("a response") : to_string(r3.error())) + ")");
    stop(*server);
    CHECK(server->stats().handler_errors == 3, fmt::format("three handler errors counted ({})", server->stats().handler_errors));
}

// HTTP/1.1 over TLS; a client that does not trust the server is counted as
// a failed handshake.
HTTP_TEST(h1_over_tls)
{
    ServerConfig config = test_config();
    config.tls = server_tls();
    auto server = start(config);

    {
        auto client = connect(*server, ClientConfig{.tls = client_tls(), .server_name = "localhost"});
        CHECK(client->tls() && client->tls()->alpn() == "http/1.1", "TLS with ALPN http/1.1");
        auto r1 = REQUIRE_OK(client->get("/hello"));
        auto r2 = REQUIRE_OK(client->request(ClientRequest{.method = "POST", .target = "/echo", .body = std::string(100'000, 'z')}));
        CHECK(r1.status == 200 && r2.status == 200 && r2.body.size() == 100'000, "GET and POST over TLS");

        std::string batch;
        for (int i = 0; i < 50; i++) {
            batch += "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n";
        }
        REQUIRE_OK(client->send_raw(batch));
        int answered = 0;
        for (int i = 0; i < 50; i++) {
            auto r = REQUIRE_OK(client->receive());
            answered += r && r->status == 200;
        }
        CHECK(answered == 50, "50 pipelined requests over TLS");
        auto r3 = REQUIRE_OK(client->get("/big"));
        CHECK(r3.body.size() == 8 * 1024 * 1024, "8 MiB over TLS");
        REQUIRE_OK(client->close());
    }
    {
        TlsClientConfig cc;
        cc.ca_file = pki().other_ca_file;
        auto untrusting = REQUIRE_OK(TlsContext::client(cc));
        auto client = Client::connect(LOCALHOST, server->port(), ClientConfig{.tls = untrusting, .server_name = "localhost"});
        CHECK(!client && error_code(client.error()) == ErrorCode::TLS, "an untrusting client fails its handshake");
    }
    for (int i = 0; i < 100 && server->stats().tls_failures == 0; i++) {
        reactor::engine().sleep_for(10ms);
    }
    stop(*server);
    CHECK(server->stats().tls_failures == 1, fmt::format("the server counted one failed handshake ({})", server->stats().tls_failures));
}

// A fallback takes what no route matches: any path, any method llhttp knows.
HTTP_TEST(h1_fallback_route)
{
    Routes routes = test_routes();
    routes.fallback([](Request& r) -> Expected<Response> {
        return Response::text(200, fmt::format("{} {}", r.method_name(), r.target()));
    });
    auto server = start(test_config(), routes);
    auto client = connect(*server);
    auto r1 = REQUIRE_OK(client->get("/hello"));
    auto r2 = REQUIRE_OK(client->get("/any/path?q"));
    auto r3 = REQUIRE_OK(client->request(ClientRequest{.method = "PROPFIND", .target = "/dav"}));
    auto r4 = REQUIRE_OK(client->request(ClientRequest{.method = "PUT", .target = "/hello", .body = "x"}));
    CHECK(r1.body == "hello\n", "a route still answers its requests");
    CHECK(r2.status == 200 && r2.body == "GET /any/path?q", "an unknown path goes to the fallback");
    CHECK(r3.status == 200 && r3.body == "PROPFIND /dav", "so does another method");
    CHECK(r4.status == 200 && r4.body == "PUT /hello", "and a known path with another method");
    REQUIRE_OK(client->close());
    stop(*server);
}

// M-R7 (docs/memoria-review.md): a server's response head was kept without
// a limit (1 MiB of header lines here); it fails with OUT_OF_SPACE past the
// client's max_head_bytes.
HTTP_TEST(h1_mr7_client_head_limit)
{
    auto listener = REQUIRE_OK(reactor::ServerSocket::create(reactor::IPAddress(127, 0, 0, 1), 0));
    REQUIRE_OK(listener.listen());
    fibers::fiber server([&]() -> Expected<void> {
        LOGOS_TRY(auto data, listener.accept());
        LOGOS_TRY(auto conn, reactor::ServerSocketConnection::create(std::move(data)));
        auto in = conn.input();
        auto out = conn.output();
        char buf[1024];
        LOGOS_TRY_VOID(in.read(reinterpret_cast<uint8_t*>(buf), sizeof(buf)));
        std::string head = "HTTP/1.1 200 OK\r\n";
        const std::string line = "X-Fill: " + std::string(100, 'f') + "\r\n";
        for (int i = 0; i < 10'000; i++) {
            head += line;
        }
        head += "Content-Length: 0\r\n\r\n";
        (void)out.write_fully(reinterpret_cast<const uint8_t*>(head.data()), head.size());
        return conn.close();
    });

    auto client = REQUIRE_OK(Client::connect(LOCALHOST, listener.port()));
    auto r = client->get("/");
    CHECK(!r && error_code(r.error()) == ErrorCode::OUT_OF_SPACE, "a head of 1 MiB is refused");
    client.reset();
    (void)server.join();
    (void)listener.close();
}

// M-R7: CR LF in a request's field value or target wrote a field, or a
// second request, of the caller's; the client refuses it.
HTTP_TEST(h1_mr7_client_request_injection)
{
    auto server = REQUIRE_OK(Server::start(ServerConfig{}, test_routes()));
    auto client = REQUIRE_OK(Client::connect(LOCALHOST, server->port()));
    auto injected = client->request(ClientRequest{.target = "/hello", .headers = {{"X-A", "1\r\nX-Injected: 1"}}});
    CHECK(!injected && error_code(injected.error()) == ErrorCode::INVALID_ARGUMENT, "CR LF in a value");
    auto target = client->request(ClientRequest{.target = "/hello HTTP/1.1\r\nX-B: 2\r\n\r\nGET /"});
    CHECK(!target && error_code(target.error()) == ErrorCode::INVALID_ARGUMENT, "CR LF in the target");
    auto own = client->request(ClientRequest{.target = "/hello", .headers = {{"Content-Length", "0"}}});
    CHECK(!own && error_code(own.error()) == ErrorCode::INVALID_ARGUMENT, "the client's own field");
    CHECK(REQUIRE_OK(client->get("/hello")).status == 200, "the connection goes on");
    REQUIRE_OK(server->stop());
}
