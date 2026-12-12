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

// HTTP/2: round trips over h2c and TLS, ALPN and h2c next to HTTP/1.1,
// concurrent streams, large bodies and flow control, trailers, resets,
// GOAWAY on stop, timeouts, protocol errors, the known attacks (each with
// raw frames), fairness, the handler stack, and curl.

#include "http_test_support.hpp"

#include <memoria/http/client.hpp>
#include <memoria/http/h2_client.hpp>
#include <memoria/http/server.hpp>

#include <memoria/reactor/reactor.hpp>

#include <memoria/fibers/scheduler.hpp>

#include <nghttp2/nghttp2.h>

#include <atomic>
#include <cstring>
#include <fstream>
#include <optional>
#include <sstream>
#include <thread>

#include <fcntl.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

using namespace memoria;
using namespace memoria::http;
using namespace memoria::http::tests;
using namespace std::chrono_literals;

namespace {

const reactor::IPAddress LOCALHOST(127, 0, 0, 1);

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

// What handlers saw, for the tests that cut them off.
struct Seen {
    std::optional<ErrorCode> read_error;
    std::optional<ErrorCode> write_error;
    bool read_done{false};
    bool write_done{false};
    std::size_t stack_bytes{0};
    std::size_t error_stack_bytes{0};
};
Seen seen;

// The bytes of the calling fiber's stack that were ever touched: its fresh
// mapping is faulted in page by page from the top.
std::size_t stack_used()
{
    const fibers::Stack& stack = fibers::Scheduler::current().running()->stack();
    std::size_t page = fibers::Stack::page_size();
    std::byte* lo = stack.guard_end();
    std::byte* hi = stack.top();
    std::size_t pages = static_cast<std::size_t>(hi - lo) / page;
    std::vector<unsigned char> resident(pages);
    if (::mincore(lo, static_cast<std::size_t>(hi - lo), resident.data()) != 0) {
        return 0;
    }
    for (std::size_t i = 0; i < pages; i++) {
        if (resident[i] & 1) {
            return static_cast<std::size_t>(hi - (lo + i * page));
        }
    }
    return 0;
}

std::size_t query_size(std::string_view query, std::size_t fallback)
{
    if (query.starts_with("n=")) {
        return static_cast<std::size_t>(std::stoull(std::string(query.substr(2))));
    }
    return fallback;
}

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
    routes.add(Method::GET, "/", [](Request&) -> Expected<Response> {
        return Response::text(200, "root\n");
    });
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
    // The pattern, written in 16 KiB pieces, with a length.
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
    routes.add(Method::GET, "/sleep", [](Request&) -> Expected<Response> {
        fibers::this_fiber::sleep_for(50ms);
        return Response::text(200, "slept\n");
    });
    routes.add(Method::GET, "/slow", [](Request&) -> Expected<Response> {
        fibers::this_fiber::sleep_for(300ms);
        return Response::text(200, "slow\n");
    });
    // Reads until the body fails, and records how.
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
    // Holds its body unread for a while, then answers.
    routes.add_streaming(Method::POST, "/hold", [](Request&, BodyReader&, ResponseWriter& w) -> Expected<void> {
        fibers::this_fiber::sleep_for(200ms);
        LOGOS_TRY_VOID(w.start(200, {}, 2));
        LOGOS_TRY_VOID(w.write("ok"));
        return w.finish();
    }, RouteOptions{.max_body_bytes = 64 * 1024 * 1024});
    routes.add(Method::GET, "/kib", [](Request&) -> Expected<Response> {
        return Response::text(200, std::string(1024, 'k'));
    });
    routes.add(Method::GET, "/big", [](Request&) -> Expected<Response> {
        return Response::text(200, std::string(8 * 1024 * 1024, 'b'));
    });
    routes.add(Method::GET, "/fail", [](Request&) -> Expected<Response> {
        return make_error(ErrorCode::NOT_FOUND, "the handler failed on purpose");
    });
    routes.add_streaming(Method::GET, "/fail-after-start", [](Request&, BodyReader&, ResponseWriter& w) -> Expected<void> {
        LOGOS_TRY_VOID(w.start(200, {}));
        LOGOS_TRY_VOID(w.write("part"));
        LOGOS_TRY_VOID(w.flush());
        return make_error(ErrorCode::INTERNAL, "the handler failed after the head");
    });
    routes.add(Method::GET, "/bad-header", [](Request&) -> Expected<Response> {
        Response r = Response::text(200, "x");
        r.header("X-Split", "a\r\nInjected: yes");
        return r;
    });
    routes.add(Method::POST, "/small", [](Request& r) -> Expected<Response> {
        return Response::text(200, std::to_string(r.body().size()));
    }, RouteOptions{.max_body_bytes = 1000});
    routes.add_streaming(Method::POST, "/small-stream", [](Request&, BodyReader& body, ResponseWriter& w) -> Expected<void> {
        return sum_body(body, w, false);
    }, RouteOptions{.max_body_bytes = 1000});
    // What a handler needs of its stack: a body read, a response written,
    // and an error made (an Error captures a stack trace in this build).
    routes.add_streaming(Method::POST, "/stack", [](Request& r, BodyReader& body, ResponseWriter& w) -> Expected<void> {
        std::string all;
        LOGOS_TRY_VOID(body.read_all(all));
        LOGOS_TRY_VOID(w.start(200, {{"X-Path", std::string(r.path())}}));
        LOGOS_TRY_VOID(w.write(all));
        LOGOS_TRY_VOID(w.write(fmt::format(" {} {}", all.size(), r.header_count())));
        LOGOS_TRY_VOID(w.flush());
        LOGOS_TRY_VOID(w.finish({{"X-End", "1"}}));
        seen.stack_bytes = stack_used();
        return {};
    });
    routes.add(Method::GET, "/stack-error", [](Request&) -> Expected<Response> {
        auto e = make_error(ErrorCode::NOT_FOUND, "an error with a {} and its {}", "stack trace", 42);
        std::string text = describe(e.error());
        seen.error_stack_bytes = stack_used();
        return Response::text(200, std::to_string(text.size()));
    });
    return routes;
}

// Waits on a condition, polling: the fibers it depends on run meanwhile.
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

std::unique_ptr<Http2Client> h2c(uint16_t port, Http2ClientConfig config = {}) {
    return REQUIRE_OK(Http2Client::connect(LOCALHOST, port, std::move(config)));
}

Http2ClientConfig tls_config()
{
    Http2ClientConfig c;
    c.tls = client_tls_h2();
    c.server_name = "localhost";
    return c;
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
    return "";
}


// ---------------------------------------------------------------- raw frames

struct Frame {
    uint8_t type{};
    uint8_t flags{};
    int32_t stream{};
    std::string payload;
};

std::string frame(uint8_t type, uint8_t flags, int32_t stream, std::string_view payload)
{
    std::string f;
    std::size_t n = payload.size();
    f.push_back(static_cast<char>(n >> 16));
    f.push_back(static_cast<char>(n >> 8));
    f.push_back(static_cast<char>(n));
    f.push_back(static_cast<char>(type));
    f.push_back(static_cast<char>(flags));
    f.push_back(static_cast<char>((stream >> 24) & 0x7F));
    f.push_back(static_cast<char>(stream >> 16));
    f.push_back(static_cast<char>(stream >> 8));
    f.push_back(static_cast<char>(stream));
    f.append(payload);
    return f;
}

std::string u32(uint32_t v)
{
    std::string s(4, '\0');
    for (int i = 0; i < 4; i++) {
        s[static_cast<std::size_t>(i)] = static_cast<char>(v >> (24 - 8 * i));
    }
    return s;
}

std::string setting(uint16_t id, uint32_t value) {
    return std::string{static_cast<char>(id >> 8), static_cast<char>(id)} + u32(value);
}

uint32_t be32(std::string_view s, std::size_t at)
{
    uint32_t v = 0;
    for (std::size_t i = 0; i < 4; i++) {
        v = (v << 8) | static_cast<uint8_t>(s[at + i]);
    }
    return v;
}

// An h2c client that speaks in frames: for what a well-behaved client never
// sends.
class Raw {
    std::unique_ptr<TcpStream> tcp_;
    std::string in_;
    nghttp2_hd_deflater* deflater_{};
    nghttp2_hd_inflater* inflater_{};
public:
    bool closed{false};
    std::string authority;

    explicit Raw(uint16_t port, bool preface = true):
        tcp_(REQUIRE_OK(TcpStream::connect(LOCALHOST, port))),
        authority(fmt::format("127.0.0.1:{}", port))
    {
        nghttp2_hd_deflate_new(&deflater_, 4096);
        nghttp2_hd_inflate_new(&inflater_);
        if (preface) {
            send("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" + frame(NGHTTP2_SETTINGS, 0, 0, ""));
        }
    }
    ~Raw() {
        nghttp2_hd_deflate_del(deflater_);
        nghttp2_hd_inflate_del(inflater_);
    }

    // Write errors are expected once the server closed.
    bool send(std::string_view bytes) {
        return static_cast<bool>(tcp_->write(bytes));
    }

    std::string block(const std::vector<std::pair<std::string, std::string>>& fields)
    {
        std::vector<nghttp2_nv> nva;
        for (auto& [n, v]: fields) {
            nva.push_back(nghttp2_nv{reinterpret_cast<uint8_t*>(const_cast<char*>(n.data())),
                                     reinterpret_cast<uint8_t*>(const_cast<char*>(v.data())),
                                     n.size(), v.size(), NGHTTP2_NV_FLAG_NONE});
        }
        std::string out(nghttp2_hd_deflate_bound(deflater_, nva.data(), nva.size()), '\0');
        auto n = nghttp2_hd_deflate_hd2(deflater_, reinterpret_cast<uint8_t*>(out.data()), out.size(), nva.data(), nva.size());
        out.resize(static_cast<std::size_t>(std::max<nghttp2_ssize>(n, 0)));
        return out;
    }

    std::string request(std::string path, std::string method = "GET",
                        std::vector<std::pair<std::string, std::string>> extra = {})
    {
        std::vector<std::pair<std::string, std::string>> fields{
            {":method", std::move(method)}, {":scheme", "http"}, {":authority", authority}, {":path", std::move(path)}};
        fields.insert(fields.end(), extra.begin(), extra.end());
        return block(fields);
    }

    // The next frame, or nullopt at the end of the connection or after
    // `timeout` (which closes it).
    std::optional<Frame> next(std::chrono::milliseconds timeout = 5000ms)
    {
        while (true)
        {
            if (in_.size() >= 9)
            {
                std::size_t n = (static_cast<uint8_t>(in_[0]) << 16) | (static_cast<uint8_t>(in_[1]) << 8) | static_cast<uint8_t>(in_[2]);
                if (in_.size() >= 9 + n) {
                    Frame f;
                    f.type = static_cast<uint8_t>(in_[3]);
                    f.flags = static_cast<uint8_t>(in_[4]);
                    f.stream = static_cast<int32_t>(be32(in_, 5) & 0x7FFFFFFF);
                    f.payload = in_.substr(9, n);
                    in_.erase(0, 9 + n);
                    if (std::getenv("MEMORIA_H2_TRACE")) {
                        note(fmt::format("frame: type {} flags {} stream {} length {}{}", f.type, f.flags, f.stream, n,
                                         f.type == NGHTTP2_GOAWAY && n >= 8 ? fmt::format(" code {} '{}'", be32(f.payload, 4), f.payload.substr(8)) : ""));
                    }
                    return f;
                }
            }
            if (closed) {
                return std::nullopt;
            }
            bool done = false;
            fibers::fiber guard([&] {
                auto until = std::chrono::steady_clock::now() + timeout;
                while (!done && std::chrono::steady_clock::now() < until) {
                    fibers::this_fiber::sleep_for(5ms);
                }
                if (!done) {
                    tcp_->abort();
                }
            });
            char buf[16 * 1024];
            auto r = tcp_->read(reinterpret_cast<uint8_t*>(buf), sizeof(buf));
            done = true;
            (void)guard.join();
            if (!r || *r == 0) {
                closed = true;
                continue;
            }
            in_.append(buf, *r);
        }
    }

    // Frames until one matches; nullopt if the connection ends first.
    template <typename Pred>
    std::optional<Frame> until(Pred pred, std::chrono::milliseconds timeout = 5000ms)
    {
        auto end = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < end)
        {
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now());
            auto f = next(std::max(left, 1ms));
            if (!f) {
                return std::nullopt;
            }
            if (pred(*f)) {
                return f;
            }
        }
        return std::nullopt;
    }

    // GOAWAY's error code, or nullopt if none came before the end.
    std::optional<uint32_t> goaway(std::chrono::milliseconds timeout = 5000ms)
    {
        auto f = until([](const Frame& f) { return f.type == NGHTTP2_GOAWAY; }, timeout);
        if (!f || f->payload.size() < 8) {
            return std::nullopt;
        }
        return be32(f->payload, 4);
    }

    // The connection ends (reads past everything).
    bool wait_end(std::chrono::milliseconds timeout = 5000ms)
    {
        auto end = std::chrono::steady_clock::now() + timeout;
        while (!closed && std::chrono::steady_clock::now() < end) {
            in_.clear();
            (void)next(std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()) + 1ms);
        }
        return closed;
    }

    // The :status of a HEADERS frame from the server.
    int status(const Frame& f)
    {
        int status = 0;
        auto* in = reinterpret_cast<const uint8_t*>(f.payload.data());
        std::size_t left = f.payload.size();
        while (true)
        {
            nghttp2_nv nv;
            int flags = 0;
            auto n = nghttp2_hd_inflate_hd3(inflater_, &nv, &flags, in, left, 1);
            if (n < 0) {
                return -1;
            }
            in += n;
            left -= static_cast<std::size_t>(n);
            if (flags & NGHTTP2_HD_INFLATE_EMIT) {
                std::string_view name(reinterpret_cast<const char*>(nv.name), nv.namelen);
                if (name == ":status") {
                    status = std::atoi(std::string(reinterpret_cast<const char*>(nv.value), nv.valuelen).c_str());
                }
            }
            if (flags & NGHTTP2_HD_INFLATE_FINAL) {
                nghttp2_hd_inflate_end_headers(inflater_);
                break;
            }
            if (n == 0 && left == 0) {
                break;
            }
        }
        return status;
    }

    // The status of the response on `stream`; -1 if the stream was reset
    // (its code in `reset`), 0 if nothing came.
    int response_status(int32_t stream, uint32_t* reset = nullptr, std::chrono::milliseconds timeout = 5000ms)
    {
        auto f = until([&](const Frame& f) {
            return f.stream == stream && (f.type == NGHTTP2_HEADERS || f.type == NGHTTP2_RST_STREAM);
        }, timeout);
        if (!f) {
            return 0;
        }
        if (f->type == NGHTTP2_RST_STREAM) {
            if (reset) {
                *reset = be32(f->payload, 0);
            }
            return -1;
        }
        return status(*f);
    }
};

}


// ---------------------------------------------------------------- round trips

// The handlers of HTTP/1.1 over h2c: bodies, HEAD, 404, 405, 204, Host from
// :authority, handler errors.
HTTP_TEST(h2_round_trips)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    auto c = h2c(server->port());

    auto hello = REQUIRE_OK(c->get("/hello"));
    CHECK(hello.status == 200 && hello.body == "hello\n", "GET /hello");
    CHECK(header(hello, "content-type").starts_with("text/plain") && header(hello, "content-length") == "6" &&
          !header(hello, "date").empty(), "Content-Type, Content-Length, Date");

    auto version = REQUIRE_OK(c->get("/version"));
    CHECK(version.body == "2.0", "the handler sees HTTP/2.0: " + version.body);

    auto echo = REQUIRE_OK(c->request({.method = "POST", .target = "/echo?x=1", .body = "abc"}));
    CHECK(echo.status == 200 && echo.body == "abc" && header(echo, "x-path") == "/echo" && header(echo, "x-query") == "x=1",
          "POST /echo?x=1");

    auto head = REQUIRE_OK(c->request({.method = "HEAD", .target = "/hello"}));
    CHECK(head.status == 200 && head.body.empty() && header(head, "content-length") == "6", "HEAD: the length, no body");

    auto missing = REQUIRE_OK(c->get("/nope"));
    CHECK(missing.status == 404, "404");
    auto wrong = REQUIRE_OK(c->request({.method = "PUT", .target = "/hello", .body = "x"}));
    CHECK(wrong.status == 405 && header(wrong, "allow") == "GET, HEAD", "405 with Allow: " + header(wrong, "allow"));
    auto empty = REQUIRE_OK(c->get("/no-content"));
    CHECK(empty.status == 204 && empty.body.empty() && header(empty, "content-length").empty(), "204, no body, no length");

    auto host = REQUIRE_OK(c->get("/host"));
    CHECK(host.body == fmt::format("127.0.0.1:{}", server->port()), "Host from :authority: " + host.body);

    auto chunked = REQUIRE_OK(c->get("/chunked"));
    CHECK(chunked.body == "one,two,three" && header(chunked, "content-length").empty(), "a streamed response without a length");

    std::size_t errors = server_errors().size();
    auto fail = REQUIRE_OK(c->get("/fail"));
    CHECK(fail.status == 500, "a handler error is 500");
    auto bad = REQUIRE_OK(c->get("/bad-header"));
    CHECK(bad.status == 500, "a header with CR LF is 500");
    CHECK(server_errors().size() == errors + 2, "both reported");

    auto after = REQUIRE_OK(Http2Client::connect(LOCALHOST, server->port()));
    auto s = REQUIRE_OK(after->open({.target = "/fail-after-start"}, true));
    auto r = REQUIRE_OK(s->response());
    CHECK(r.status == 200, "the head of a response whose handler fails later");
    std::string body;
    Expected<std::span<const uint8_t>> piece;
    while ((piece = s->read()) && !piece->empty()) {
        body.append(reinterpret_cast<const char*>(piece->data()), piece->size());
    }
    CHECK(!piece && error_code(piece.error()) == ErrorCode::CLOSED && s->reset_code() == NGHTTP2_INTERNAL_ERROR,
          fmt::format("then RST_STREAM INTERNAL_ERROR (code {}, after '{}')", s->reset_code(), body));
    s.reset();

    auto stats = server->stats();
    CHECK(stats.h2_connections == 2 && stats.h2_streams >= 12, fmt::format("{} HTTP/2 connections, {} streams", stats.h2_connections, stats.h2_streams));
    REQUIRE_OK(after->close());
    REQUIRE_OK(c->close());
    REQUIRE_OK(server->stop());
}

// The same over TLS, ALPN h2.
HTTP_TEST(h2_over_tls)
{
    ServerConfig config = test_config();
    config.tls = server_tls();
    auto server = REQUIRE_OK(Server::start(config, test_routes()));
    auto c = REQUIRE_OK(Http2Client::connect(LOCALHOST, server->port(), tls_config()));
    CHECK(c->tls() && c->tls()->alpn() == "h2", "ALPN selected h2");

    auto hello = REQUIRE_OK(c->get("/hello"));
    CHECK(hello.status == 200 && hello.body == "hello\n", "GET /hello over TLS");
    auto version = REQUIRE_OK(c->get("/version"));
    CHECK(version.body == "2.0", "HTTP/2.0 over TLS");
    std::string body = make_body(1024 * 1024);
    auto echo = REQUIRE_OK(c->request({.method = "POST", .target = "/echo", .body = body}));
    CHECK(echo.status == 200 && echo.body == body, "1 MiB both ways over TLS");
    auto big = REQUIRE_OK(c->get("/stream-big?n=8388608"));
    bool same = big.body.size() == 8388608;
    for (std::size_t i = 0; same && i < big.body.size(); i += 4093) {
        same = static_cast<uint8_t>(big.body[i]) == pattern(i);
    }
    CHECK(same, "8 MiB streamed over TLS");
    REQUIRE_OK(c->close());
    REQUIRE_OK(server->stop());
}

// One TLS server, three kinds of clients: h2 by ALPN, http/1.1 by ALPN,
// and no ALPN at all (HTTP/1.1). With HTTP/2 off and a context without h2,
// an h2-only client is refused in the handshake.
HTTP_TEST(h2_alpn_fallback)
{
    ServerConfig config = test_config();
    config.tls = server_tls();
    auto server = REQUIRE_OK(Server::start(config, test_routes()));

    auto h2 = REQUIRE_OK(Http2Client::connect(LOCALHOST, server->port(), tls_config()));
    CHECK(REQUIRE_OK(h2->get("/version")).body == "2.0", "ALPN h2: HTTP/2");
    REQUIRE_OK(h2->close());

    ClientConfig h1;
    h1.tls = client_tls();
    h1.server_name = "localhost";
    auto c1 = REQUIRE_OK(Client::connect(LOCALHOST, server->port(), h1));
    CHECK(c1->tls()->alpn() == "http/1.1" && REQUIRE_OK(c1->get("/version")).body == "1.1", "ALPN http/1.1: HTTP/1.1");
    REQUIRE_OK(c1->close());

    TlsClientConfig none;
    none.ca_file = pki().ca_file;
    none.alpn = {};
    ClientConfig h1_none = h1;
    h1_none.tls = REQUIRE_OK(TlsContext::client(none));
    auto c0 = REQUIRE_OK(Client::connect(LOCALHOST, server->port(), h1_none));
    CHECK(c0->tls()->alpn().empty() && REQUIRE_OK(c0->get("/version")).body == "1.1", "no ALPN: HTTP/1.1");
    REQUIRE_OK(c0->close());
    REQUIRE_OK(server->stop());

    ServerConfig off = test_config();
    off.tls = server_tls_h1();
    off.http2.enabled = false;
    auto server1 = REQUIRE_OK(Server::start(off, test_routes()));
    auto refused = Http2Client::connect(LOCALHOST, server1->port(), tls_config());
    CHECK(!refused && error_code(refused.error()) == ErrorCode::TLS,
          "an h2-only client and an HTTP/1.1 server: " + (refused ? std::string("connected") : to_string(refused.error())));
    REQUIRE_OK(server1->stop());
}

// h2c with prior knowledge and HTTP/1.1 on one plain TCP port; with HTTP/2
// off the preface is an HTTP/1.1 request the server rejects.
HTTP_TEST(h2c_prior_knowledge)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    auto c1 = REQUIRE_OK(Client::connect(LOCALHOST, server->port()));
    CHECK(REQUIRE_OK(c1->get("/version")).body == "1.1", "HTTP/1.1 on the port");
    auto c2 = h2c(server->port());
    CHECK(REQUIRE_OK(c2->get("/version")).body == "2.0", "h2c with prior knowledge on the same port");
    CHECK(REQUIRE_OK(c1->get("/hello")).status == 200 && REQUIRE_OK(c2->get("/hello")).status == 200, "both at once");

    // A connection that starts like the preface and turns out not to be one
    // is HTTP/1.1 (llhttp rejects the PRI method there).
    auto cp = REQUIRE_OK(Client::connect(LOCALHOST, server->port()));
    REQUIRE_OK(cp->send_raw("PRI * HTTP/2.0\r\n\r\nXX\r\n\r\n", "PRI"));
    auto pri = REQUIRE_OK(cp->receive());
    CHECK(pri && pri->status == 400, fmt::format("a broken preface is an HTTP/1.1 request: {}", pri ? pri->status : 0));
    REQUIRE_OK(c1->close());
    REQUIRE_OK(c2->close());
    REQUIRE_OK(server->stop());

    ServerConfig off = test_config();
    off.http2.enabled = false;
    auto server1 = REQUIRE_OK(Server::start(off, test_routes()));
    auto c3 = h2c(server1->port());
    auto r = c3->get("/hello");
    CHECK(!r, "HTTP/2 off: the preface gets an HTTP/1.1 rejection, not a response: " + (r ? std::string("answered") : to_string(r.error())));
    c3.reset();
    REQUIRE_OK(server1->stop());
}


// ---------------------------------------------------------------- streams and flow control

// 100 streams at once on one connection run their handlers at once; 250
// wait in the client beyond the server's SETTINGS_MAX_CONCURRENT_STREAMS.
HTTP_TEST(h2_concurrent_streams)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    auto c = h2c(server->port());
    REQUIRE_OK(c->get("/hello"));       // the server's SETTINGS are in
    CHECK(c->peer_max_concurrent_streams() == 100, fmt::format("the server allows {} streams", c->peer_max_concurrent_streams()));

    for (int round: {100, 250})
    {
        std::vector<fibers::fiber> fs;
        int ok = 0;
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < round; i++) {
            fs.emplace_back([&] {
                auto r = c->get("/sleep");
                if (r && r->status == 200 && r->body == "slept\n") {
                    ok++;
                }
            });
        }
        for (auto& f: fs) {
            (void)f.join();
        }
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(ok == round, fmt::format("{} of {} streams of 50 ms each answered", ok, round));
        TIMING_CHECK(ms < (round / 100 + 1) * 50 * 4, fmt::format("in {} ms: they ran at once, 100 at a time", ms));
    }
    auto stats = server->stats();
    CHECK(stats.h2_max_handlers <= 100 && stats.h2_max_handlers >= 50,
          fmt::format("at most {} handler fibers at once (limit 100)", stats.h2_max_handlers));
    CHECK(stats.h2_refused_streams == 0, "none refused: the client kept to the limit");
    note(fmt::format("nghttp2's memory for the connection: at most {} bytes over 100 streams in flight, {} bytes per stream",
                     stats.h2_max_session_bytes, stats.h2_max_session_bytes / 100));
    REQUIRE_OK(c->close());
    REQUIRE_OK(server->stop());
}

// 32 MiB up and down; a slow handler holds no more than its window; a client
// that does not read holds the server's buffer at its limit.
HTTP_TEST(h2_large_bodies)
{
    ServerConfig config = test_config();
    auto server = REQUIRE_OK(Server::start(config, test_routes()));
    auto c = h2c(server->port());

    constexpr std::size_t UP = 32 * 1024 * 1024;
    {
        auto s = REQUIRE_OK(c->open({.method = "POST", .target = "/sum"}));
        std::string piece(64 * 1024, '\0');
        for (std::size_t pos = 0; pos < UP; pos += piece.size()) {
            for (std::size_t i = 0; i < piece.size(); i++) {
                piece[i] = static_cast<char>(pattern(pos + i));
            }
            REQUIRE_OK(s->write(piece));
        }
        REQUIRE_OK(s->finish());
        auto head = REQUIRE_OK(s->response());
        std::string body;
        while (true) {
            auto p = REQUIRE_OK(s->read());
            if (p.empty()) break;
            body.append(reinterpret_cast<const char*>(p.data()), p.size());
        }
        CHECK(head.status == 200 && body == fmt::format("bytes={} sum={}", UP, pattern_sum(UP)), "32 MiB up, read in pieces: " + body);
        note("the upload's pieces: " + header(head, "x-pieces"));
    }
    auto stats = server->stats();
    CHECK(stats.h2_max_stream_input <= config.http2.stream_window_bytes,
          fmt::format("unconsumed request bytes of a stream at most {} (window {})", stats.h2_max_stream_input, config.http2.stream_window_bytes));

    auto down = REQUIRE_OK(c->get("/stream-big?n=33554432"));
    bool same = down.body.size() == 33554432;
    for (std::size_t i = 0; same && i < down.body.size(); i += 4093) {
        same = static_cast<uint8_t>(down.body[i]) == pattern(i);
    }
    CHECK(same, "32 MiB down");

    // A handler that takes 1 ms per piece: the client's sending follows it.
    auto slow = REQUIRE_OK(c->request({.method = "POST", .target = "/slow-sum", .body = make_body(4 * 1024 * 1024)}));
    CHECK(slow.body == fmt::format("bytes={} sum={}", 4 * 1024 * 1024, pattern_sum(4 * 1024 * 1024)), "4 MiB to a slow handler");
    stats = server->stats();
    CHECK(stats.h2_max_stream_input <= config.http2.stream_window_bytes,
          fmt::format("a slow handler held at most {} unconsumed bytes (window {})", stats.h2_max_stream_input, config.http2.stream_window_bytes));

    // A client that does not read for a while: the handler blocks.
    seen = {};
    auto s = REQUIRE_OK(c->open({.target = "/stream-big?n=8388608"}, true));
    reactor::engine().sleep_for(300ms);
    CHECK(!seen.write_done, "the handler waits while the client does not read");
    std::size_t total = 0;
    REQUIRE_OK(s->response());
    while (true) {
        auto p = REQUIRE_OK(s->read());
        if (p.empty()) break;
        total += p.size();
    }
    CHECK(total == 8388608, "then all 8 MiB arrive");
    stats = server->stats();
    CHECK(stats.h2_max_stream_output <= config.http2.stream_output_bytes + 16 * 1024 && stats.h2_max_stream_output > 0,
          fmt::format("queued response bytes of a stream at most {} (limit {} and one 16 KiB write)",
                      stats.h2_max_stream_output, config.http2.stream_output_bytes));
    s.reset();
    REQUIRE_OK(c->close());
    REQUIRE_OK(server->stop());
}

// Streams reset with body bytes unconsumed give the connection's window
// back: 10 x 256 KiB left behind is more than the 1 MiB connection window.
HTTP_TEST(h2_reset_returns_window)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    auto c = h2c(server->port());
    for (int i = 0; i < 10; i++)
    {
        auto s = REQUIRE_OK(c->open({.method = "POST", .target = "/hold"}));
        REQUIRE_OK(s->write(std::string(200 * 1024, 'x')));
        reactor::engine().sleep_for(20ms);
        s->reset();
    }
    bool done = false;
    std::optional<ClientResponse> r;
    fibers::fiber upload([&] {
        auto got = c->request({.method = "POST", .target = "/sum", .body = make_body(4 * 1024 * 1024)});
        if (got) {
            r = std::move(*got);
        }
        done = true;
    });
    bool in_time = wait_until([&] { return done; }, 10s);
    CHECK(in_time, "an upload after the resets does not stall");
    if (!in_time) {
        c.reset();      // aborts the connection, which ends the upload
    }
    (void)upload.join();
    CHECK(r && r->body == fmt::format("bytes={} sum={}", 4 * 1024 * 1024, pattern_sum(4 * 1024 * 1024)), "and it arrives whole");
    if (c) {
        REQUIRE_OK(c->close());
    }
    REQUIRE_OK(server->stop());
}

// Trailers both ways.
HTTP_TEST(h2_trailers)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    auto c = h2c(server->port());

    auto s = REQUIRE_OK(c->open({.method = "POST", .target = "/echo"}));
    REQUIRE_OK(s->write("abc"));
    REQUIRE_OK(s->finish({{"x-check", "42"}}));
    auto head = REQUIRE_OK(s->response());
    std::string body;
    while (true) {
        auto p = REQUIRE_OK(s->read());
        if (p.empty()) break;
        body.append(reinterpret_cast<const char*>(p.data()), p.size());
    }
    CHECK(body == "abc" && header(head, "x-trailers") == "1" && header(head, "x-trailer-0") == "x-check=42",
          "request trailers reach the handler: " + header(head, "x-trailer-0"));

    auto only = REQUIRE_OK(c->request({.method = "POST", .target = "/echo", .trailers = {{"x-only", "t"}}}));
    CHECK(only.body.empty() && header(only, "x-trailer-0") == "x-only=t", "trailers without a body");

    auto chunked = REQUIRE_OK(c->get("/chunked"));
    CHECK(chunked.body == "one,two,three" && trailer(chunked.trailers, "x-done") == "yes", "response trailers reach the client");
    REQUIRE_OK(c->close());
    REQUIRE_OK(server->stop());
}


// ---------------------------------------------------------------- lifecycle

// RST_STREAM from the client: the handler's next read or write fails with
// ErrorCode::CLOSED, and the connection goes on.
HTTP_TEST(h2_rst_cancels_handler)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    auto c = h2c(server->port());

    seen = {};
    auto s = REQUIRE_OK(c->open({.method = "POST", .target = "/wait-body"}));
    REQUIRE_OK(s->write("some"));
    reactor::engine().sleep_for(50ms);
    CHECK(!seen.read_done, "the handler waits for more body");
    s->reset();
    CHECK(wait_until([] { return seen.read_done; }, 2s), "the reset wakes it");
    CHECK(seen.read_error == ErrorCode::CLOSED, "its read() fails with ErrorCode::CLOSED");

    // A handler blocked in write() by a client whose window stays shut.
    Http2ClientConfig shut;
    shut.stream_window_bytes = 0;
    auto c0 = h2c(server->port(), shut);
    seen = {};
    auto w = REQUIRE_OK(c0->open({.target = "/stream-big?n=1048576"}, true));
    REQUIRE_OK(w->response());
    reactor::engine().sleep_for(50ms);
    CHECK(!seen.write_done, "the handler waits in write()");
    w->reset();
    CHECK(wait_until([] { return seen.write_done; }, 2s), "the reset wakes it");
    CHECK(seen.write_error == ErrorCode::CLOSED, "its write() fails with ErrorCode::CLOSED");
    w.reset();
    c0.reset();

    CHECK(REQUIRE_OK(c->get("/hello")).status == 200, "the connection still serves");
    auto stats = server->stats();
    CHECK(stats.h2_resets_received >= 2, fmt::format("{} resets from clients", stats.h2_resets_received));
    s.reset();
    REQUIRE_OK(c->close());
    REQUIRE_OK(server->stop());
}

// stop(): GOAWAY, the stream in flight finishes, a new one is refused, an
// idle connection closes at once, stop() returns when they are gone.
HTTP_TEST(h2_goaway_drain)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    auto idle = h2c(server->port());
    REQUIRE_OK(idle->get("/hello"));
    auto c = h2c(server->port());
    auto s = REQUIRE_OK(c->open({.target = "/slow"}, true));
    reactor::engine().sleep_for(50ms);

    auto t0 = std::chrono::steady_clock::now();
    std::optional<Error> stop_error;
    fibers::fiber stopper([&] {
        auto r = server->stop(5s);
        if (!r) {
            stop_error = std::move(r.error());
        }
    });

    CHECK(wait_until([&] { return c->goaway_received(); }, 2s), "GOAWAY reaches the busy connection");
    auto refused = c->open({.target = "/hello"}, true);
    CHECK(!refused && error_code(refused.error()) == ErrorCode::CLOSED, "no new stream after GOAWAY");
    auto head = REQUIRE_OK(s->response());
    auto piece = REQUIRE_OK(s->read());
    CHECK(head.status == 200 && std::string_view(reinterpret_cast<const char*>(piece.data()), piece.size()) == "slow\n",
          "the stream in flight is answered");
    CHECK(c->goaway_error() == NGHTTP2_NO_ERROR && c->goaway_last_stream() == s->id(),
          fmt::format("the last GOAWAY: NO_ERROR, last stream {} (the slow one is {})", c->goaway_last_stream(), s->id()));
    CHECK(c->wait_closed(3s), "then the connection closes");
    CHECK(idle->wait_closed(3s) && idle->goaway_received(), "the idle connection got GOAWAY and closed");

    (void)stopper.join();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(!stop_error, "stop() succeeded");
    TIMING_CHECK(ms < 2000, fmt::format("stop() returned once the streams drained ({} ms; the drain limit was 5 s)", ms));
    s.reset();
}

// The header timeout (a connection with no request; a header block that
// never ends), the idle timeout (GOAWAY), the body timeout (RST_STREAM).
HTTP_TEST(h2_timeouts)
{
    ServerConfig config = test_config();
    config.timeouts.header = 300ms;
    config.timeouts.idle = 300ms;
    config.timeouts.body = 300ms;
    config.timeouts.resolution = 50ms;
    auto server = REQUIRE_OK(Server::start(config, test_routes()));

    {
        Raw raw(server->port());
        auto t0 = std::chrono::steady_clock::now();
        CHECK(raw.wait_end(3s), "a connection with no request closes");
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        TIMING_CHECK(ms >= 250 && ms < 1500, fmt::format("after the header timeout ({} ms)", ms));
    }
    {
        Raw raw(server->port());
        raw.send(frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_NONE, 1, raw.request("/hello")));
        CHECK(raw.wait_end(3s), "a header block without END_HEADERS closes the connection");
    }
    {
        auto c = h2c(server->port());
        REQUIRE_OK(c->get("/hello"));
        reactor::engine().sleep_for(100ms);
        REQUIRE_OK(c->get("/hello"));       // the idle time starts again
        CHECK(c->wait_closed(3s), "an idle connection closes");
        CHECK(c->goaway_received() && c->goaway_error() == NGHTTP2_NO_ERROR, "with GOAWAY NO_ERROR");
    }
    {
        auto c = h2c(server->port());
        auto s = REQUIRE_OK(c->open({.method = "POST", .target = "/sum"}));
        REQUIRE_OK(s->write("x"));
        auto r = s->response();
        CHECK(!r && s->reset_code() == NGHTTP2_CANCEL, fmt::format("a body that stops coming: RST_STREAM CANCEL (code {})", s->reset_code()));
        CHECK(REQUIRE_OK(c->get("/hello")).status == 200, "and the connection goes on");
        s.reset();
        REQUIRE_OK(c->close());
    }
    CHECK(server->stats().timeouts >= 4, fmt::format("{} timeouts", server->stats().timeouts));
    REQUIRE_OK(server->stop());
}

// Connection errors are GOAWAY with the code; a stream error is RST_STREAM
// and the connection goes on.
HTTP_TEST(h2_protocol_errors)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    {
        Raw raw(server->port());
        raw.send(frame(NGHTTP2_DATA, 0, 0, "x"));
        auto code = raw.goaway();
        CHECK(code == NGHTTP2_PROTOCOL_ERROR, fmt::format("DATA on stream 0: GOAWAY PROTOCOL_ERROR ({})", code.value_or(999)));
        CHECK(raw.wait_end(), "and the close");
    }
    {
        Raw raw(server->port());
        raw.send(frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 2, raw.request("/hello")));
        auto code = raw.goaway();
        CHECK(code == NGHTTP2_PROTOCOL_ERROR, fmt::format("a client stream with an even ID: GOAWAY PROTOCOL_ERROR ({})", code.value_or(999)));
    }
    {
        Raw raw(server->port());
        raw.send(frame(NGHTTP2_SETTINGS, 0, 0, "12345"));
        auto code = raw.goaway();
        CHECK(code == NGHTTP2_FRAME_SIZE_ERROR, fmt::format("SETTINGS of 5 bytes: GOAWAY FRAME_SIZE_ERROR ({})", code.value_or(999)));
    }
    {
        Raw raw(server->port());
        raw.send(frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 1, raw.request("/hello")));
        raw.send(frame(NGHTTP2_DATA, 0, 3, std::string(20000, 'x')));
        auto code = raw.goaway();
        CHECK(code == NGHTTP2_FRAME_SIZE_ERROR || code == NGHTTP2_PROTOCOL_ERROR,
              fmt::format("a frame over SETTINGS_MAX_FRAME_SIZE: GOAWAY ({})", code.value_or(999)));
    }
    {
        Raw raw(server->port());
        raw.send(frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 1,
                       raw.request("/hello", "GET", {{"X-Upper", "no"}})));
        // A malformed request is a stream error (RFC 9113, 8.1.1), which an
        // endpoint may treat as a connection error; nghttp2 1.68 does.
        auto f = raw.until([](const Frame& f) {
            return (f.stream == 1 && f.type == NGHTTP2_RST_STREAM) || f.type == NGHTTP2_GOAWAY;
        });
        uint32_t code = f && f->payload.size() >= 4 ? be32(f->payload, f->type == NGHTTP2_GOAWAY ? 4 : 0) : 999;
        CHECK(f && code == NGHTTP2_PROTOCOL_ERROR,
              fmt::format("an upper-case field name: {} PROTOCOL_ERROR ({})", f && f->type == NGHTTP2_GOAWAY ? "GOAWAY" : "RST_STREAM", code));
        if (f && f->type == NGHTTP2_RST_STREAM) {
            raw.send(frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 3, raw.request("/hello")));
            CHECK(raw.response_status(3) == 200, "and the next stream is answered");
        }
    }
    {
        // Stream errors of the RFC that nghttp2 1.68 makes connection
        // errors: a WINDOW_UPDATE past 2^31-1 on a stream (6.9.1).
        Raw raw(server->port());
        raw.send(frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 1, raw.request("/slow")));
        raw.send(frame(NGHTTP2_WINDOW_UPDATE, 0, 1, u32(0x7FFFFFFF)));
        auto code = raw.goaway();
        CHECK(code == NGHTTP2_FLOW_CONTROL_ERROR, fmt::format("a stream window past 2^31-1: GOAWAY FLOW_CONTROL_ERROR ({})", code.value_or(999)));
    }
    CHECK(server->stats().h2_goaways >= 4, fmt::format("{} GOAWAYs with an error", server->stats().h2_goaways));
    REQUIRE_OK(server->stop());
}

// The limits of ServerLimits: the header list (431), the body (413, before
// it when the length says so, or when it goes over).
HTTP_TEST(h2_limits)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    auto c = h2c(server->port());

    auto big = REQUIRE_OK(c->request({.target = "/hello", .headers = {{"x-big", std::string(40 * 1024, 'h')}}}));
    CHECK(big.status == 431, fmt::format("a 40 KiB header field: {}", big.status));
    Headers many;
    for (int i = 0; i < 120; i++) {
        many.emplace_back(fmt::format("x-h{}", i), "v");
    }
    auto lots = REQUIRE_OK(c->request({.target = "/hello", .headers = many}));
    CHECK(lots.status == 431, fmt::format("120 header fields: {}", lots.status));

    auto declared = REQUIRE_OK(c->request({.method = "POST", .target = "/small", .headers = {{"content-length", "5000"}},
                                           .body = std::string(5000, 'b')}));
    CHECK(declared.status == 413, fmt::format("Content-Length over the route's limit: {}", declared.status));
    auto undeclared = REQUIRE_OK(c->request({.method = "POST", .target = "/small", .body = std::string(5000, 'b')}));
    CHECK(undeclared.status == 413, fmt::format("a body that goes over the limit: {}", undeclared.status));
    auto streamed = REQUIRE_OK(c->request({.method = "POST", .target = "/small-stream", .body = std::string(5000, 'b')}));
    CHECK(streamed.status == 413, fmt::format("the same to a streaming handler: {}", streamed.status));
    auto fits = REQUIRE_OK(c->request({.method = "POST", .target = "/small", .body = std::string(900, 'b')}));
    CHECK(fits.status == 200 && fits.body == "900", "a body within it");
    CHECK(REQUIRE_OK(c->get("/hello")).status == 200, "the connection goes on");
    REQUIRE_OK(c->close());
    REQUIRE_OK(server->stop());
}


// ---------------------------------------------------------------- attacks

// CVE-2023-44487: streams opened and reset at once. The handler fibers stay
// at the stream limit (more are refused), and the reset rate limit ends the
// connection with ENHANCE_YOUR_CALM.
HTTP_TEST(h2_rapid_reset)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    {
        Raw raw(server->port());
        std::string batch;
        for (int i = 0; i < 3000; i++)
        {
            int32_t id = 2 * i + 1;
            batch += frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, id, raw.request("/slow"));
            batch += frame(NGHTTP2_RST_STREAM, 0, id, u32(NGHTTP2_CANCEL));
            if (i % 100 == 99) {
                raw.send(batch);
                batch.clear();
            }
        }
        auto code = raw.goaway();
        CHECK(code == NGHTTP2_ENHANCE_YOUR_CALM, fmt::format("GOAWAY ENHANCE_YOUR_CALM ({})", code.value_or(999)));
        CHECK(raw.wait_end(), "and the connection closes");
    }
    auto stats = server->stats();
    note(fmt::format("{} streams, {} handlers at most, {} refused, {} resets", stats.h2_streams, stats.h2_max_handlers,
                     stats.h2_refused_streams, stats.h2_resets_received));
    CHECK(stats.h2_max_handlers <= 100, fmt::format("at most {} handler fibers at once", stats.h2_max_handlers));
    // nghttp2 goes on with the rest of the read it found the limit in.
    CHECK(stats.h2_resets_received <= 1000 + 500, fmt::format("the limit held at the burst of 1000 ({} resets)", stats.h2_resets_received));
    auto c = h2c(server->port());
    CHECK(REQUIRE_OK(c->get("/hello")).status == 200, "the server still serves");
    REQUIRE_OK(c->close());
    REQUIRE_OK(server->stop());
}

// CVE-2024-27316 and kin: a header block that never ends, in CONTINUATION
// frames. nghttp2 stops after 8; the server answers GOAWAY ENHANCE_YOUR_CALM.
HTTP_TEST(h2_continuation_flood)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    {
        Raw raw(server->port());
        std::string out = frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_NONE, 1, raw.request("/hello"));
        for (int i = 0; i < 1000; i++) {
            out += frame(NGHTTP2_CONTINUATION, 0, 1, raw.block({{fmt::format("x-c{}", i % 10), "v"}}));
        }
        raw.send(out);
        auto t0 = std::chrono::steady_clock::now();
        auto code = raw.goaway();
        CHECK(code == NGHTTP2_ENHANCE_YOUR_CALM, fmt::format("GOAWAY ENHANCE_YOUR_CALM ({})", code.value_or(999)));
        CHECK(raw.wait_end(), "and the connection closes");
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        TIMING_CHECK(ms < 1000, fmt::format("at once ({} ms)", ms));
    }
    {
        // Within the frame count, a block over the header list size is 431.
        Raw raw(server->port());
        std::string out = frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_STREAM, 1, raw.request("/hello"));
        for (int i = 0; i < 5; i++) {
            uint8_t flags = i == 4 ? NGHTTP2_FLAG_END_HEADERS : 0;
            out += frame(NGHTTP2_CONTINUATION, flags, 1, raw.block({{fmt::format("x-c{}", i), std::string(12000, 'c')}}));
        }
        raw.send(out);
        CHECK(raw.response_status(1) == 431, "five 12 KB fields in CONTINUATION frames: 431");
    }
    REQUIRE_OK(server->stop());
}

// SETTINGS without end from a client that does not read: the control frame
// limit (or nghttp2's limit on queued ACKs) ends it with ENHANCE_YOUR_CALM.
HTTP_TEST(h2_settings_flood)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    {
        Raw raw(server->port());
        std::string batch;
        for (int i = 0; i < 1000; i++) {
            batch += frame(NGHTTP2_SETTINGS, 0, 0, setting(NGHTTP2_SETTINGS_ENABLE_PUSH, 0));
        }
        for (int i = 0; i < 5; i++) {
            raw.send(batch);
        }
        auto code = raw.goaway();
        CHECK(code == NGHTTP2_ENHANCE_YOUR_CALM, fmt::format("GOAWAY ENHANCE_YOUR_CALM ({})", code.value_or(999)));
        CHECK(raw.wait_end(), "and the connection closes");
    }
    auto c = h2c(server->port());
    CHECK(REQUIRE_OK(c->get("/hello")).status == 200, "the server still serves");
    REQUIRE_OK(c->close());
    REQUIRE_OK(server->stop());
}

// PINGs without end, from a client that reads the ACKs: the control frame
// limit ends it.
HTTP_TEST(h2_ping_flood)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    {
        Raw raw(server->port());
        // A reader fiber takes the ACKs as they come, and the GOAWAY.
        std::optional<uint32_t> code;
        uint64_t acks = 0;
        bool reading = true;
        fibers::fiber reader([&] {
            while (auto f = raw.next(10s)) {
                if (f->type == NGHTTP2_PING) {
                    acks++;
                }
                if (f->type == NGHTTP2_GOAWAY) {
                    code = be32(f->payload, 4);
                    break;
                }
            }
            reading = false;
        });
        for (int round = 0; round < 100 && reading; round++)
        {
            std::string batch;
            for (int i = 0; i < 100; i++) {
                batch += frame(NGHTTP2_PING, 0, 0, "pingpong");
            }
            raw.send(batch);
            fibers::this_fiber::sleep_for(2ms);
        }
        (void)reader.join();
        note(fmt::format("{} PING ACKs before the GOAWAY", acks));
        CHECK(code == NGHTTP2_ENHANCE_YOUR_CALM, fmt::format("GOAWAY ENHANCE_YOUR_CALM ({})", code.value_or(999)));
        CHECK(acks > 0 && acks <= 1200, "the ACKs stopped near the limit (1000 at once, 100 per second)");
    }
    auto c = h2c(server->port());
    CHECK(REQUIRE_OK(c->get("/hello")).status == 200, "the server still serves");
    REQUIRE_OK(c->close());
    REQUIRE_OK(server->stop());
}

// An HPACK bomb: a 3000-byte field in the dynamic table, then a 4000-byte
// block that names it 4000 times (12 MB decoded). The server keeps nothing
// past the header list limit and answers 431; the connection goes on.
HTTP_TEST(h2_hpack_bomb)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    {
        Raw raw(server->port());
        // Hand-made HPACK, so the dynamic table is known: :method GET,
        // :scheme http, :path / (static), :authority with indexing, then
        // x-bomb with indexing (the newest entry, index 62).
        std::string b1 = "\x82\x86\x84";
        b1 += '\x41';
        b1 += static_cast<char>(raw.authority.size());
        b1 += raw.authority;
        b1 += '\x40';
        b1 += '\x06';
        b1 += "x-bomb";
        b1 += "\x7f\xb9\x16";           // 3000 = 127 + 2873
        b1 += std::string(3000, 'B');
        raw.send(frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 1, b1));
        CHECK(raw.response_status(1) == 200, "a request with the field: 200");

        std::string b2 = "\x82\x86\x84\xbf";     // :authority is index 63 now
        b2 += std::string(4000, '\xbe');        // x-bomb, 4000 times
        raw.send(frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 3, b2));
        CHECK(raw.response_status(3) == 431, "the bomb: 431");

        std::string b3 = "\x82\x86\x84\xbf";
        raw.send(frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 5, b3));
        CHECK(raw.response_status(5) == 200, "the next request on the connection: 200");
    }
    auto stats = server->stats();
    CHECK(stats.h2_max_session_bytes < 1024 * 1024, fmt::format("nghttp2 held at most {} bytes", stats.h2_max_session_bytes));
    REQUIRE_OK(server->stop());
}

// A client whose window stays shut, and one that stops reading the socket:
// the write timeout resets the stream, and closes the connection.
HTTP_TEST(h2_zero_window_stall)
{
    ServerConfig config = test_config();
    config.timeouts.write = 300ms;
    config.timeouts.resolution = 50ms;
    auto server = REQUIRE_OK(Server::start(config, test_routes()));
    {
        Http2ClientConfig shut;
        shut.stream_window_bytes = 0;
        auto c = h2c(server->port(), shut);
        seen = {};
        auto s = REQUIRE_OK(c->open({.target = "/stream-big?n=1048576"}, true));
        auto head = REQUIRE_OK(s->response());
        CHECK(head.status == 200, "the head is not flow-controlled");
        auto t0 = std::chrono::steady_clock::now();
        auto piece = s->read();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(!piece && s->reset_code() == NGHTTP2_CANCEL, fmt::format("a shut window: RST_STREAM CANCEL (code {})", s->reset_code()));
        TIMING_CHECK(ms >= 250 && ms < 1500, fmt::format("after the write timeout ({} ms)", ms));
        CHECK(wait_until([] { return seen.write_done; }, 2s) && seen.write_error == ErrorCode::CLOSED, "the handler's write() failed with CLOSED");
        s.reset();
    }
    {
        Raw raw(server->port(), false);
        raw.send("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" + frame(NGHTTP2_SETTINGS, 0, 0, setting(NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, 0x7FFFFFFF)) +
                 frame(NGHTTP2_WINDOW_UPDATE, 0, 0, u32(0x7FFFFFFF - 65535)));
        raw.send(frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 1, raw.request("/big")));
        // It never reads: the server's writer blocks on the socket.
        uint64_t before = server->stats().timeouts;
        CHECK(wait_until([&] { return server->stats().live_connections == 0; }, 5s), "a client that does not read is closed");
        CHECK(server->stats().timeouts > before, "by the write timeout");
    }
    REQUIRE_OK(server->stop());
}


// ---------------------------------------------------------------- fairness, stacks, curl

namespace {

struct FloodResult {
    ServerStats stats;
    std::chrono::microseconds max_late{};
    bool ok{false};
};

// The server and a watchdog on CPU 0; a client on CPU 1 that sends one
// 128 MiB body as fast as it can, so the server's reader always has data.
FloodResult upload_flood(std::size_t yield_bytes)
{
    ServerConfig config = test_config();
    config.yield_after_bytes = yield_bytes;
    config.http2.stream_window_bytes = 16 * 1024 * 1024;
    config.http2.connection_window_bytes = 64 * 1024 * 1024;
    auto server = REQUIRE_OK(Server::start(config, test_routes()));
    uint16_t port = server->port();
    Watchdog watchdog;

    constexpr std::size_t SIZE = 128 * 1024 * 1024;
    bool ok = false;
    reactor::engine().run_at_v(1, [&] {
        Http2ClientConfig cc;
        cc.yield_after_bytes = 0;
        auto c = REQUIRE_OK(Http2Client::connect(LOCALHOST, port, cc));
        auto s = REQUIRE_OK(c->open({.method = "POST", .target = "/sum"}));
        std::string piece = make_body(256 * 1024);
        for (std::size_t pos = 0; pos < SIZE; pos += piece.size()) {
            REQUIRE_OK(s->write(piece));
        }
        REQUIRE_OK(s->finish());
        REQUIRE_OK(s->response());
        auto body = REQUIRE_OK(s->read());
        ok = std::string_view(reinterpret_cast<const char*>(body.data()), body.size()).starts_with(fmt::format("bytes={}", SIZE));
        s.reset();
        REQUIRE_OK(c->close());
    });
    watchdog.stop();
    FloodResult r{server->stats(), watchdog.max_late(), ok};
    REQUIRE_OK(server->stop());
    return r;
}

}

// The budget counts per connection: a connection whose socket always has
// data yields to the other fibers of its CPU.
HTTP_TEST_THREADS(h2_fairness_budget, 2)
{
    FloodResult with = upload_flood(64 * 1024);
    FloodResult without = upload_flood(0);
    note(fmt::format("with the budget: {} yields, the watchdog at most {} us late", with.stats.budget_yields, with.max_late.count()));
    note(fmt::format("without: {} yields, the watchdog at most {} us late", without.stats.budget_yields, without.max_late.count()));
    CHECK(with.ok && without.ok, "128 MiB arrived both times");
    // How often depends on how far the client runs ahead of the server.
    CHECK(with.stats.budget_yields >= 10, fmt::format("the budget made the connection yield ({} times)", with.stats.budget_yields));
    CHECK(without.stats.budget_yields == 0, "no budget, no budget yields");
    TIMING_CHECK(with.max_late < 10ms, fmt::format("with the budget the watchdog was at most {} us late (limit 10 ms)", with.max_late.count()));
}

// What a handler fiber uses of its stack, over TLS (OpenSSL's calls run in
// the reader and writer, not here).
HTTP_TEST(h2_handler_stack)
{
    ServerConfig config = test_config();
    config.tls = server_tls();
    auto server = REQUIRE_OK(Server::start(config, test_routes()));
    auto c = REQUIRE_OK(Http2Client::connect(LOCALHOST, server->port(), tls_config()));
    seen = {};
    auto r = REQUIRE_OK(c->request({.method = "POST", .target = "/stack", .body = make_body(100 * 1000)}));
    CHECK(r.status == 200 && r.body.size() > 100 * 1000, "a streaming exchange");
    auto e = REQUIRE_OK(c->get("/stack-error"));
    CHECK(e.status == 200, "an error made and described");
    note(fmt::format("handler stack used: {} bytes in a streaming exchange, {} bytes making an Error with its stack trace "
                     "(the default stack is {} bytes)", seen.stack_bytes, seen.error_stack_bytes, config.http2.handler_stack_bytes));
    CHECK(seen.stack_bytes > 0 && seen.stack_bytes * 2 <= config.http2.handler_stack_bytes, "within half the default stack");
    // ASan's redzones make frames larger: GCC 16.2's build needs 53 KB of the
    // 64 KB for the error, so there it only has to fit.
#if defined(__SANITIZE_ADDRESS__)
    constexpr size_t error_margin = 1;
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer)
    constexpr size_t error_margin = 1;
#  else
    constexpr size_t error_margin = 2;
#  endif
#else
    constexpr size_t error_margin = 2;
#endif
    CHECK(seen.error_stack_bytes * error_margin <= config.http2.handler_stack_bytes, "an error too");
    REQUIRE_OK(c->close());
    REQUIRE_OK(server->stop());
}

namespace {

struct CurlRun {
    int status{-1};
    std::string out;
};

// Runs curl on a thread of its own (the reactor goes on serving) and waits
// for it without blocking the reactor.
CurlRun curl(std::vector<std::string> args)
{
    std::string out_file = pki().dir + "/curl.out";
    std::atomic<bool> done{false};
    CurlRun result;
    std::thread t([&] {
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>("curl"));
        for (auto& a: args) {
            argv.push_back(a.data());
        }
        argv.push_back(nullptr);
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addopen(&actions, 1, out_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        pid_t pid;
        if (posix_spawn(&pid, "/usr/bin/curl", &actions, nullptr, argv.data(), environ) == 0) {
            int ws = 0;
            waitpid(pid, &ws, 0);
            result.status = WIFEXITED(ws) ? WEXITSTATUS(ws) : -1;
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
    result.out = ss.str();
    return result;
}

}

// The system's curl as the client: --http2 over TLS (ALPN), --http2 on
// plain TCP (an Upgrade: h2c the server does not take: HTTP/1.1), and
// --http2-prior-knowledge.
HTTP_TEST(h2_curl_interop)
{
    if (::access("/usr/bin/curl", X_OK) != 0) {
        note("skipped: no /usr/bin/curl");
        return;
    }
    ServerConfig tls_config = test_config();
    tls_config.tls = server_tls();
    auto tls_server = REQUIRE_OK(Server::start(tls_config, test_routes()));
    auto plain = REQUIRE_OK(Server::start(test_config(), test_routes()));

    std::string tls_url = fmt::format("https://localhost:{}", tls_server->port());
    std::string url = fmt::format("http://127.0.0.1:{}", plain->port());
    std::string w = "\n%{http_version} %{response_code}";

    auto a = curl({"-sS", "--http2", "--cacert", pki().ca_file, "-w", w, tls_url + "/version"});
    CHECK(a.status == 0 && a.out == "2.0\n2 200", fmt::format("curl --http2 over TLS: exit {}, '{}'", a.status, a.out));

    auto b = curl({"-sS", "--http2", "-w", w, url + "/version"});
    CHECK(b.status == 0 && b.out == "1.1\n1.1 200", fmt::format("curl --http2 on plain TCP (no h2c Upgrade): exit {}, '{}'", b.status, b.out));

    auto c = curl({"-sS", "--http2-prior-knowledge", "-w", w, url + "/version"});
    CHECK(c.status == 0 && c.out == "2.0\n2 200", fmt::format("curl --http2-prior-knowledge: exit {}, '{}'", c.status, c.out));

    std::string body_file = pki().dir + "/body.bin";
    std::string body = make_body(1024 * 1024);
    {
        std::ofstream f(body_file, std::ios::binary);
        f << body;
    }
    auto d = curl({"-sS", "--http2-prior-knowledge", "--data-binary", "@" + body_file, url + "/sum"});
    CHECK(d.status == 0 && d.out == fmt::format("bytes={} sum={}", body.size(), pattern_sum(body.size())),
          fmt::format("curl --http2-prior-knowledge, 1 MiB up: exit {}, '{}'", d.status, d.out));

    auto e = curl({"-sS", "--http2", "--cacert", pki().ca_file, tls_url + "/chunked"});
    CHECK(e.status == 0 && e.out == "one,two,three", fmt::format("a streamed response with trailers over TLS: '{}'", e.out));

    auto f = curl({"-sS", "--http2", "--cacert", pki().ca_file, "-o", "/dev/null", "-w", "%{size_download}", tls_url + "/stream-big?n=16777216"});
    CHECK(f.status == 0 && f.out == "16777216", fmt::format("16 MiB down over TLS: '{}'", f.out));

    auto g = curl({"-sS", "--http2", "--cacert", pki().ca_file, "-w", w, "-Z",
                   tls_url + "/sleep", tls_url + "/sleep", tls_url + "/sleep", tls_url + "/sleep"});
    CHECK(g.status == 0 && contains(g.out, "slept"), "four requests in parallel (-Z)");

    REQUIRE_OK(tls_server->stop());
    REQUIRE_OK(plain->stop());
}


// M-R7 (docs/memoria-review.md): a response that ended (END_STREAM) before
// the client read its body closed the stream, and neither the close nor the
// read gave the body's bytes back to the connection window: with a window of
// 64 KiB, the 64th request of 1 KiB stalled.
HTTP_TEST(h2_mr7_connection_window_returned)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    auto c = h2c(server->port(), Http2ClientConfig{.connection_window_bytes = 65535});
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
        c.reset();      // aborts the connection, which ends the requests
    }
    (void)client.join();
    CHECK(in_time && ok == 200, fmt::format("200 responses of 1 KiB through a window of 64 KiB: {}", ok));
    if (c) {
        REQUIRE_OK(c->close());
    }
    REQUIRE_OK(server->stop());
}

// M-R7: timeouts of milliseconds::max() ("none") overflowed now + timeout
// into the past: every connection timed out at once.
HTTP_TEST(h2_mr7_infinite_timeouts)
{
    ServerConfig config = test_config();
    config.timeouts.header = std::chrono::milliseconds::max();
    config.timeouts.body = std::chrono::milliseconds::max();
    config.timeouts.idle = std::chrono::milliseconds::max();
    config.timeouts.write = std::chrono::milliseconds::max();
    auto server = REQUIRE_OK(Server::start(config, test_routes()));
    auto c = h2c(server->port());
    reactor::engine().sleep_for(300ms);     // a few rounds of the deadline checks
    auto r = c->request({.method = "GET", .target = "/hello"});
    CHECK(r && r->status == 200, "a request after the deadline checks ran");
    (void)c->close();
    REQUIRE_OK(server->stop());
}

// M-R20 (M-R7's open item): a request body cut short by the client after an
// early response must not read as a clean end in the handler.
HTTP_TEST(h2_mr20_body_cut_after_early_response)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    auto c = h2c(server->port());
    seen = {};
    auto s = REQUIRE_OK(c->open({.method = "POST", .target = "/answer-then-read"}));
    REQUIRE_OK(s->write(std::string(1000, 'x')));
    auto head = s->response();
    CHECK(head && head->status == 200, "the early response arrives");
    // The client drops the rest of its body: the stream ends without the
    // body's end.
    s.reset();
    CHECK(wait_until([] { return seen.read_done; }, 2s), "the handler's read ends");
    CHECK(seen.read_error == ErrorCode::CLOSED,
          fmt::format("the cut body is an error, not a clean end: {}", seen.read_error ? int(*seen.read_error) : -1));
    REQUIRE_OK(c->close());
    REQUIRE_OK(server->stop());
}

// M-R20 (M-R7's open item): a stream held its client by a raw pointer; one
// used after the client was destroyed read freed memory. Each operation
// fails with ErrorCode::CLOSED.
HTTP_TEST(h2_mr20_stream_outlives_client)
{
    auto server = REQUIRE_OK(Server::start(test_config(), test_routes()));
    auto c = h2c(server->port());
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
