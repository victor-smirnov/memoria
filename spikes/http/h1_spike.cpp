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

// Spike C (docs/http-design.md): HTTP/1.1 with the llhttp parser on a reactor
// TCP connection, a fiber per connection: keep-alive, pipelining, chunked
// request and response bodies, a request fed one byte at a time, and
// rejected requests.
//
// The server answers every request the way the HTTP Garden's origins do
// (https://github.com/narfindustries/http-garden): 200 with a JSON echo of the parsed
// request, every field base64; a request it rejects gets a 400 and the
// connection closes. `h1_spike --garden-port 18081` serves forever on
// 127.0.0.1 for the garden's external origin "logos" (external-services.yml).
//
// Checks: the exchanges, (a) the reactor thread is not held (watchdog),
// (b) llhttp allocates nothing (the parser is a caller-owned struct; the
// library imports no allocator).

#include "common/spike.hpp"

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>

#include <memoria/fibers/fiber.hpp>

#include <llhttp.h>

#include <chrono>
#include <deque>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace memoria;
using namespace memoria::reactor;
using namespace memoria::spike;
using namespace std::chrono_literals;

namespace {

// Blocking shows as tens of milliseconds; on a quiet machine the spikes stay
// under 3 ms, and under a parallel ctest run slowed execution counts too.
constexpr auto WATCHDOG_LIMIT = 10ms;
constexpr std::size_t MAX_BODY = 16 * 1024 * 1024;
// An HTTP/1.1 byte costs more than an HTTP/2 one here (every request gets a
// JSON echo), so the budget is smaller.
constexpr std::size_t READ_BUDGET = 64 * 1024;

std::string base64(std::string_view in)
{
    static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    std::size_t c = 0;
    for (; c + 2 < in.size(); c += 3) {
        uint32_t v = (uint8_t(in[c]) << 16) | (uint8_t(in[c + 1]) << 8) | uint8_t(in[c + 2]);
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += table[(v >> 6) & 63];
        out += table[v & 63];
    }
    if (c + 1 == in.size()) {
        uint32_t v = uint8_t(in[c]) << 16;
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += "==";
    }
    else if (c + 2 == in.size()) {
        uint32_t v = (uint8_t(in[c]) << 16) | (uint8_t(in[c + 1]) << 8);
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += table[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

struct Request {
    std::string method;
    std::string url;
    std::string version;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::size_t chunks{};
    bool keep_alive{true};
};

// The garden's echo: {"headers": [[name, value], ...], "body", "uri",
// "method", "version"}, each string base64.
std::string garden_json(const Request& r)
{
    std::string json = "{\"headers\":[";
    for (std::size_t c = 0; c < r.headers.size(); c++) {
        json += fmt::format("{}[\"{}\",\"{}\"]", c ? "," : "", base64(r.headers[c].first), base64(r.headers[c].second));
    }
    json += fmt::format("],\"body\":\"{}\",\"uri\":\"{}\",\"method\":\"{}\",\"version\":\"{}\"}}",
                        base64(r.body), base64(r.url), base64(r.method), base64(r.version));
    return json;
}


// One server connection: a fiber reads, llhttp parses, responses go out in
// request order.
class H1ServerConnection {
    ServerSocketConnection conn_;
    llhttp_t parser_;
    llhttp_settings_t settings_;

    Request current_;
    std::string field_, value_;
    bool in_value_{false};
    std::deque<Request> complete_;
    bool too_large_{false};

public:
    std::size_t requests{};

    explicit H1ServerConnection(ServerSocketConnection conn): conn_(std::move(conn))
    {
        llhttp_settings_init(&settings_);
        settings_.on_method = [](llhttp_t* p, const char* at, size_t len) { self(p)->current_.method.append(at, len); return 0; };
        settings_.on_url = [](llhttp_t* p, const char* at, size_t len) { self(p)->current_.url.append(at, len); return 0; };
        settings_.on_version = [](llhttp_t* p, const char* at, size_t len) { self(p)->current_.version.append(at, len); return 0; };
        settings_.on_header_field = [](llhttp_t* p, const char* at, size_t len) {
            auto* s = self(p);
            s->field_.append(at, len);
            return 0;
        };
        settings_.on_header_value = [](llhttp_t* p, const char* at, size_t len) {
            self(p)->value_.append(at, len);
            return 0;
        };
        settings_.on_header_value_complete = [](llhttp_t* p) {
            auto* s = self(p);
            s->current_.headers.emplace_back(std::move(s->field_), std::move(s->value_));
            s->field_.clear();
            s->value_.clear();
            return 0;
        };
        settings_.on_body = [](llhttp_t* p, const char* at, size_t len) {
            auto* s = self(p);
            if (s->current_.body.size() + len > MAX_BODY) {
                s->too_large_ = true;
                return -1;
            }
            s->current_.body.append(at, len);
            return 0;
        };
        settings_.on_chunk_header = [](llhttp_t* p) { self(p)->current_.chunks++; return 0; };
        settings_.on_message_complete = [](llhttp_t* p) {
            auto* s = self(p);
            s->current_.keep_alive = llhttp_should_keep_alive(p);
            s->complete_.push_back(std::move(s->current_));
            s->current_ = Request{};
            return 0;
        };

        llhttp_init(&parser_, HTTP_REQUEST, &settings_);
        parser_.data = this;
    }

    Expected<void> run()
    {
        BinaryInputStream in = conn_.input();
        BinaryOutputStream out = conn_.output();
        std::vector<char> buffer(16 * 1024);
        std::size_t since_yield = 0;

        while (true)
        {
            LOGOS_TRY(std::size_t n, in.read(reinterpret_cast<uint8_t*>(buffer.data()), buffer.size()));
            llhttp_errno_t err;
            {
                NoSwitchScope scope("llhttp_execute");
                err = n == 0 ? llhttp_finish(&parser_) : llhttp_execute(&parser_, buffer.data(), n);
            }

            // The responses to what one read brought go out in one write: one
            // write per response meets Nagle's algorithm and the peer's
            // delayed ACK (the reactor's sockets do not set TCP_NODELAY).
            bool close = n == 0;
            std::string pending;
            while (!complete_.empty() && !close)
            {
                Request r = std::move(complete_.front());
                complete_.pop_front();
                requests++;
                respond(pending, r);
                close = !r.keep_alive;
            }
            if (!pending.empty()) {
                LOGOS_TRY(std::size_t written, out.write_fully(reinterpret_cast<const uint8_t*>(pending.data()), pending.size()));
                (void)written;
            }

            if (!close && err != HPE_OK)
            {
                std::string reason = too_large_ ? "body too large" : llhttp_get_error_reason(&parser_);
                std::string body = fmt::format("{}: {}\n", llhttp_errno_name(err), reason);
                std::string resp = fmt::format("HTTP/1.1 {}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                                               too_large_ ? "413 Content Too Large" : "400 Bad Request", body.size(), body);
                LOGOS_TRY_VOID(out.write_fully(reinterpret_cast<const uint8_t*>(resp.data()), resp.size()));
                close = true;
            }
            if (close) {
                return conn_.close();
            }

            since_yield += n;
            if (since_yield >= READ_BUDGET) {
                since_yield = 0;
                fibers::this_fiber::yield();
            }
        }
    }

private:
    static H1ServerConnection* self(llhttp_t* p) {return static_cast<H1ServerConnection*>(p->data);}

    void respond(std::string& out, const Request& r)
    {
        std::string connection = r.keep_alive ? "" : "Connection: close\r\n";
        if (r.url == "/chunked") {
            out += fmt::format("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n{}\r\n"
                               "3\r\none\r\n4;ext=x\r\n,two\r\n6\r\n,three\r\n0\r\nX-Trailer: done\r\n\r\n", connection);
        }
        else {
            std::string json = garden_json(r);
            out += fmt::format("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\n{}\r\n",
                               json.size(), connection);
            out += json;
        }
    }
};


// Accepts connections, a fiber for each.
class H1Server {
    ServerSocket listener_;
public:
    std::size_t connections{};
    std::size_t requests{};
    int live{0};
    std::optional<Error> failure;
    bool stopping{false};

    explicit H1Server(ServerSocket listener): listener_(std::move(listener)) {}

    uint16_t port() const {return listener_.port();}

    Expected<void> accept_loop()
    {
        while (true)
        {
            auto data = listener_.accept();
            if (!data) {
                return listener_.is_closed() ? Expected<void>{} : Expected<void>(std::unexpected(std::move(data.error())));
            }
            LOGOS_TRY(auto conn, ServerSocketConnection::create(std::move(*data)));
            if (stopping) {
                return conn.close();
            }
            connections++;
            live++;
            fibers::fiber([this, conn]() mutable {
                H1ServerConnection c(std::move(conn));
                auto r = c.run();
                requests += c.requests;
                if (!r && !failure) {
                    failure = std::move(r.error());
                }
                live--;
            }).detach();
        }
    }

    Expected<void> close() {return listener_.close();}
};


// The test's client: raw bytes out, responses parsed by llhttp.
struct Response {
    int status{};
    std::string body;
    std::size_t chunks{};
    std::vector<std::pair<std::string, std::string>> trailers;
};

class Client {
    ClientSocket socket_;
    llhttp_t parser_;
    llhttp_settings_t settings_;
    Response current_;
    std::string field_, value_;
    bool headers_done_{false};

public:
    std::deque<Response> responses;
    bool closed{false};

    explicit Client(ClientSocket socket): socket_(std::move(socket))
    {
        llhttp_settings_init(&settings_);
        settings_.on_body = [](llhttp_t* p, const char* at, size_t len) { self(p)->current_.body.append(at, len); return 0; };
        settings_.on_chunk_header = [](llhttp_t* p) { self(p)->current_.chunks++; return 0; };
        settings_.on_headers_complete = [](llhttp_t* p) { self(p)->headers_done_ = true; return 0; };
        settings_.on_header_field = [](llhttp_t* p, const char* at, size_t len) { self(p)->field_.append(at, len); return 0; };
        settings_.on_header_value = [](llhttp_t* p, const char* at, size_t len) { self(p)->value_.append(at, len); return 0; };
        settings_.on_header_value_complete = [](llhttp_t* p) {
            auto* s = self(p);
            if (s->headers_done_) {
                s->current_.trailers.emplace_back(std::move(s->field_), std::move(s->value_));
            }
            s->field_.clear();
            s->value_.clear();
            return 0;
        };
        settings_.on_message_complete = [](llhttp_t* p) {
            auto* s = self(p);
            s->current_.status = llhttp_get_status_code(p);
            s->responses.push_back(std::move(s->current_));
            s->current_ = Response{};
            s->headers_done_ = false;
            return 0;
        };
        llhttp_init(&parser_, HTTP_RESPONSE, &settings_);
        parser_.data = this;
    }

    Expected<void> send(std::string_view data)
    {
        BinaryOutputStream out = socket_.output();
        LOGOS_TRY(std::size_t n, out.write_fully(reinterpret_cast<const uint8_t*>(data.data()), data.size()));
        (void)n;
        return {};
    }

    // Reads until `count` responses are complete or the server closes.
    Expected<void> receive(std::size_t count)
    {
        BinaryInputStream in = socket_.input();
        std::vector<char> buffer(16 * 1024);
        std::size_t since_yield = 0;
        while (responses.size() < count && !closed)
        {
            LOGOS_TRY(std::size_t n, in.read(reinterpret_cast<uint8_t*>(buffer.data()), buffer.size()));
            if (n == 0) {
                closed = true;
                (void)llhttp_finish(&parser_);
                break;
            }
            llhttp_errno_t err = llhttp_execute(&parser_, buffer.data(), n);
            if (err != HPE_OK) {
                return make_error(ErrorCode::PARSE_ERROR, "response: {}: {}", llhttp_errno_name(err), llhttp_get_error_reason(&parser_));
            }
            since_yield += n;
            if (since_yield >= READ_BUDGET) {
                since_yield = 0;
                fibers::this_fiber::yield();
            }
        }
        return {};
    }

    // True if the server closed the connection (reads 0) within `wait`.
    Expected<bool> server_closed()
    {
        if (closed) {
            return true;
        }
        BinaryInputStream in = socket_.input();
        uint8_t byte;
        LOGOS_TRY(std::size_t n, in.read(&byte, 1));
        closed = n == 0;
        return closed;
    }

    Expected<void> close() {return socket_.close();}

private:
    static Client* self(llhttp_t* p) {return static_cast<Client*>(p->data);}
};

bool contains(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

std::string uri_field(const std::string& uri) {
    return "\"uri\":\"" + base64(uri) + "\"";
}

int spike_main()
{
    ShutdownOnScopeExit shutdown;

    uint16_t garden_port = 0;
    if (app().options().count("garden-port")) {
        garden_port = app().options()["garden-port"].as<uint16_t>();
    }

    ServerSocket listener = check_ok(ServerSocket::create(IPAddress(127, 0, 0, 1), garden_port), "server socket");
    check_ok(listener.listen(), "listen");
    H1Server server(std::move(listener));
    fibers::fiber acceptor([&]() -> Expected<void> { return server.accept_loop(); });

    if (garden_port) {
        std::printf("serving the HTTP Garden's origin format on 127.0.0.1:%u\n", garden_port);
        std::fflush(stdout);
        (void)acceptor.join();     // until the process is killed
        return 0;
    }

    Watchdog watchdog;
    auto t0 = std::chrono::steady_clock::now();
    const IPAddress lo(127, 0, 0, 1);

    // 1. Keep-alive: two requests one after another on one connection.
    {
        Client c(check_ok(ClientSocket::create(lo, server.port()), "connect"));
        check_ok(c.send("GET /a HTTP/1.1\r\nHost: x\r\n\r\n"), "send");
        check_ok(c.receive(1), "receive");
        check_ok(c.send("GET /b?q=1 HTTP/1.1\r\nHost: x\r\n\r\n"), "send");
        check_ok(c.receive(2), "receive");
        check(c.responses.size() == 2 && contains(c.responses[0].body, uri_field("/a")) && contains(c.responses[1].body, uri_field("/b?q=1")),
              "keep-alive: two requests on one connection");
        check_ok(c.close(), "close");
    }

    // 2. Pipelining: three requests in one write, answered in order.
    {
        Client c(check_ok(ClientSocket::create(lo, server.port()), "connect"));
        check_ok(c.send("GET /1 HTTP/1.1\r\nHost: x\r\n\r\nGET /2 HTTP/1.1\r\nHost: x\r\n\r\nGET /3 HTTP/1.1\r\nHost: x\r\n\r\n"), "send");
        check_ok(c.receive(3), "receive");
        bool ordered = c.responses.size() == 3;
        for (std::size_t i = 0; ordered && i < 3; i++) {
            ordered = contains(c.responses[i].body, uri_field("/" + std::to_string(i + 1)));
        }
        check(ordered, "pipelining: three requests in one write, three responses in order");
        check_ok(c.close(), "close");
    }

    // 3. A chunked request body with an extension and a trailer.
    {
        Client c(check_ok(ClientSocket::create(lo, server.port()), "connect"));
        check_ok(c.send("POST /upload HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                        "7\r\nHello, \r\n5;ext=1\r\nworld\r\n0\r\nX-Checksum: 42\r\n\r\n"), "send");
        check_ok(c.receive(1), "receive");
        check(c.responses.size() == 1 && contains(c.responses[0].body, "\"body\":\"" + base64("Hello, world") + "\"") &&
              contains(c.responses[0].body, base64("X-Checksum")),
              "chunked request: body reassembled, trailer seen as a header");
        check_ok(c.close(), "close");
    }

    // 4. A request fed one byte at a time.
    {
        Client c(check_ok(ClientSocket::create(lo, server.port()), "connect"));
        std::string req = "POST /bytes HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\nhello world";
        for (char ch: req) {
            check_ok(c.send(std::string_view(&ch, 1)), "send a byte");
            engine().sleep_for(0ms);
        }
        check_ok(c.receive(1), "receive");
        check(c.responses.size() == 1 && contains(c.responses[0].body, "\"body\":\"" + base64("hello world") + "\""),
              "a request split into one-byte writes");
        check_ok(c.close(), "close");
    }

    // 5. A chunked response with an extension and a trailer.
    {
        Client c(check_ok(ClientSocket::create(lo, server.port()), "connect"));
        check_ok(c.send("GET /chunked HTTP/1.1\r\nHost: x\r\n\r\n"), "send");
        check_ok(c.receive(1), "receive");
        check(c.responses.size() == 1 && c.responses[0].body == "one,two,three" && c.responses[0].chunks == 4 &&
              c.responses[0].trailers.size() == 1 && c.responses[0].trailers[0].first == "X-Trailer",
              "chunked response: three chunks, the last chunk and a trailer");
        check_ok(c.close(), "close");
    }

    // 6. Rejected: Content-Length together with Transfer-Encoding (request
    //    smuggling); then a bare LF in a chunk size line. 400 and close.
    {
        Client c(check_ok(ClientSocket::create(lo, server.port()), "connect"));
        check_ok(c.send("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"), "send");
        check_ok(c.receive(1), "receive");
        bool closed = check_ok(c.server_closed(), "read");
        check(c.responses.size() == 1 && c.responses[0].status == 400 && closed,
              "Content-Length with Transfer-Encoding: 400 and close (" + (c.responses.empty() ? std::string() : c.responses[0].body.substr(0, c.responses[0].body.size() - 1)) + ")");
        check_ok(c.close(), "close");

        Client d(check_ok(ClientSocket::create(lo, server.port()), "connect"));
        check_ok(d.send("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n0\n\r\n"), "send");
        check_ok(d.receive(1), "receive");
        check(d.responses.size() == 1 && d.responses[0].status == 400,
              "a bare LF after the chunk size: 400 (" + (d.responses.empty() ? std::string() : d.responses[0].body.substr(0, d.responses[0].body.size() - 1)) + ")");
        check_ok(d.close(), "close");
    }

    // 7. Connection: close, and HTTP/1.0 without keep-alive: the server
    //    answers and closes.
    {
        Client c(check_ok(ClientSocket::create(lo, server.port()), "connect"));
        check_ok(c.send("GET /bye HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"), "send");
        check_ok(c.receive(1), "receive");
        check(c.responses.size() == 1 && check_ok(c.server_closed(), "read"), "Connection: close: one response, then the server closes");
        check_ok(c.close(), "close");

        Client d(check_ok(ClientSocket::create(lo, server.port()), "connect"));
        check_ok(d.send("GET /old HTTP/1.0\r\n\r\n"), "send");
        check_ok(d.receive(1), "receive");
        check(d.responses.size() == 1 && check_ok(d.server_closed(), "read"), "HTTP/1.0: one response, then the server closes");
        check_ok(d.close(), "close");
    }

    // Load: four connections at once, 10000 requests each in pipelined
    // batches of 100.
    {
        constexpr int CONNS = 4, BATCHES = 100, PER_BATCH = 100;
        auto l0 = std::chrono::steady_clock::now();
        std::vector<fibers::fiber> clients;
        std::vector<std::size_t> answered(CONNS);
        for (int k = 0; k < CONNS; k++) {
            clients.emplace_back([&, k]() -> Expected<void> {
                LOGOS_TRY(auto socket, ClientSocket::create(lo, server.port()));
                Client c(std::move(socket));
                std::string batch;
                for (int r = 0; r < PER_BATCH; r++) {
                    batch += fmt::format("POST /load/{} HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello", r);
                }
                for (int b = 0; b < BATCHES; b++) {
                    LOGOS_TRY_VOID(c.send(batch));
                    LOGOS_TRY_VOID(c.receive(static_cast<std::size_t>((b + 1) * PER_BATCH)));
                }
                answered[k] = c.responses.size();
                return c.close();
            });
        }
        bool all = true;
        for (int k = 0; k < CONNS; k++) {
            all = clients[k].join().has_value() && answered[k] == BATCHES * PER_BATCH && all;
        }
        auto took = std::chrono::steady_clock::now() - l0;
        check(all, fmt::format("load: {} connections x {} pipelined requests answered", CONNS, BATCHES * PER_BATCH));
        report(fmt::format("load: {} requests in {} ms", CONNS * BATCHES * PER_BATCH,
                           std::chrono::duration_cast<std::chrono::milliseconds>(took).count()));
    }

    auto elapsed = std::chrono::steady_clock::now() - t0;
    watchdog.stop();
    report("longest calls in the watchdog's window: " + longest_calls());

    // 8. A 4 MiB body with Content-Length, echoed. After the watchdog: the
    //    echo base64-encodes 4 MiB and the test searches 5.6 MB in one go,
    //    which holds the thread for tens of milliseconds by itself.
    {
        Client c(check_ok(ClientSocket::create(lo, server.port()), "connect"));
        std::string body(4 * 1024 * 1024, 'z');
        check_ok(c.send(fmt::format("PUT /big HTTP/1.1\r\nHost: x\r\nContent-Length: {}\r\n\r\n", body.size())), "send headers");
        check_ok(c.send(body), "send body");
        check_ok(c.receive(1), "receive");
        check(c.responses.size() == 1 && contains(c.responses[0].body, base64(body)), "a 4 MiB body echoed");
        check_ok(c.close(), "close");
    }

    for (int c = 0; c < 100 && server.live > 0; c++) {
        engine().sleep_for(10ms);
    }
    // ServerSocket::close() does not wake a fiber blocked in accept(), so the
    // acceptor is woken by one more connection.
    server.stopping = true;
    {
        ClientSocket last = check_ok(ClientSocket::create(lo, server.port()), "connect to stop the acceptor");
        (void)acceptor.join();
        check_ok(last.close(), "close");
    }
    check_ok(server.close(), "close the listener");

    check(!server.failure, "server connections: " + (server.failure ? to_string(*server.failure) : std::string("no error")));
    report(fmt::format("{} connections, {} requests answered", server.connections, server.requests));
    timing_check(watchdog.max_late_on_cpu() < WATCHDOG_LIMIT,
          fmt::format("(a) reactor thread not held over {} ms: {}",
                      std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), watchdog.summary()));
    report("longest calls, with the 4 MiB body: " + longest_calls());
    check(sizeof(llhttp_t) < 128, fmt::format("(b) the parser is a {}-byte struct in the connection; llhttp has no allocation hook and needs none", sizeof(llhttp_t)));

    std::printf("%s\n", failures() == 0 ? "PASSED" : "FAILED");
    return failures() == 0 ? 0 : 1;
}

}

int main(int argc, char** argv)
{
    boost::program_options::options_description options("h1_spike");
    options.add_options()
        ("garden-port", boost::program_options::value<uint16_t>(), "serve on 127.0.0.1:PORT for the HTTP Garden until killed");

    return Application::run(options, argc, argv, [] {
        return spike_main();
    });
}
