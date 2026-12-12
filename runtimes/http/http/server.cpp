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

#include <memoria/fibers/scheduler.hpp>
#include <memoria/http/server.hpp>

#include "h1_connection.hpp"
#include "h2_connection.hpp"
#include "h3_connection.hpp"

#include <memoria/reactor/reactor.hpp>

#include <memoria/fibers/fiber.hpp>

#include <cstring>
#include <ctime>
#include <optional>

namespace memoria::http {

// ---------------------------------------------------------------- ServerCore

void ServerCore::add(Connection* c) noexcept
{
    c->prev = nullptr;
    c->next = first;
    if (first) {
        first->prev = c;
    }
    first = c;
}

void ServerCore::remove(Connection* c) noexcept
{
    if (c->prev) {
        c->prev->next = c->next;
    }
    else {
        first = c->next;
    }
    if (c->next) {
        c->next->prev = c->prev;
    }
    c->prev = c->next = nullptr;
}

void ServerCore::report(const Error& error)
{
    if (config.on_error) {
        config.on_error(error);
    }
}

bool has_alt_svc(const Headers& headers) noexcept
{
    for (auto& [name, value]: headers) {
        if (iequals(name, "alt-svc")) {
            return true;
        }
    }
    return false;
}

std::string_view http_date() noexcept
{
    thread_local std::time_t last = 0;
    thread_local char text[40] = {};
    std::time_t now = std::time(nullptr);
    if (now != last) {
        last = now;
        std::tm tm{};
        gmtime_r(&now, &tm);
        std::strftime(text, sizeof(text), "%a, %d %b %Y %H:%M:%S GMT", &tm);
    }
    return text;
}

// ---------------------------------------------------------------- Routes

Routes& Routes::add(Method method, std::string path, Handler handler, RouteOptions options)
{
    Route r;
    r.method = method;
    r.handler = std::move(handler);
    r.options = options;
    by_path_[std::move(path)].push_back(std::move(r));
    return *this;
}

Routes& Routes::add_streaming(Method method, std::string path, StreamHandler handler, RouteOptions options)
{
    Route r;
    r.method = method;
    r.stream_handler = std::move(handler);
    r.options = options;
    by_path_[std::move(path)].push_back(std::move(r));
    return *this;
}

Routes& Routes::add_session(Method method, std::string path, SessionHandler handler)
{
    Route r;
    r.method = method;
    r.session_handler = std::move(handler);
    by_path_[std::move(path)].push_back(std::move(r));
    sessions_ = true;
    return *this;
}

Routes& Routes::fallback(Handler handler, RouteOptions options)
{
    Route r;
    r.method = Method::OTHER;
    r.handler = std::move(handler);
    r.options = options;
    fallback_ = std::move(r);
    return *this;
}

Routes::Match Routes::find(Method method, std::string_view path) const
{
    Match match = find_exact(method, path);
    if (!match.route && fallback_) {
        match.route = &*fallback_;
    }
    return match;
}

Routes::Match Routes::find_exact(Method method, std::string_view path) const
{
    Match match;
    auto it = by_path_.find(path);
    if (it == by_path_.end()) {
        return match;
    }
    match.path_known = true;

    const Route* get = nullptr;
    for (const Route& r: it->second)
    {
        if (r.method == method) {
            match.route = &r;
            return match;
        }
        if (r.method == Method::GET) {
            get = &r;
        }
    }
    if (method == Method::HEAD && get) {
        match.route = get;
        return match;
    }

    for (const Route& r: it->second) {
        if (!match.allow.empty()) {
            match.allow += ", ";
        }
        match.allow += to_string(r.method);
    }
    if (get) {
        match.allow += ", HEAD";
    }
    return match;
}


ServerStats& ServerStats::operator+=(const ServerStats& other) noexcept
{
    connections += other.connections;
    live_connections += other.live_connections;
    requests += other.requests;
    rejected += other.rejected;
    handler_errors += other.handler_errors;
    timeouts += other.timeouts;
    tls_failures += other.tls_failures;
    io_errors += other.io_errors;
    budget_yields += other.budget_yields;
    sessions += other.sessions;
    live_sessions += other.live_sessions;
    sessions_refused += other.sessions_refused;
    keepalive_pings += other.keepalive_pings;
    keepalive_timeouts += other.keepalive_timeouts;
    h2_connections += other.h2_connections;
    h2_streams += other.h2_streams;
    h2_refused_streams += other.h2_refused_streams;
    h2_resets_received += other.h2_resets_received;
    h2_resets_sent += other.h2_resets_sent;
    h2_goaways += other.h2_goaways;
    h2_max_stream_input = std::max(h2_max_stream_input, other.h2_max_stream_input);
    h2_max_stream_output = std::max(h2_max_stream_output, other.h2_max_stream_output);
    h2_max_session_bytes = std::max(h2_max_session_bytes, other.h2_max_session_bytes);
    h2_max_handlers = std::max(h2_max_handlers, other.h2_max_handlers);
    h3_connections += other.h3_connections;
    h3_streams += other.h3_streams;
    h3_resets_received += other.h3_resets_received;
    h3_resets_sent += other.h3_resets_sent;
    h3_error_closes += other.h3_error_closes;
    h3_idle_closes += other.h3_idle_closes;
    h3_retries += other.h3_retries;
    h3_invalid_tokens += other.h3_invalid_tokens;
    h3_refused += other.h3_refused;
    h3_version_negotiations += other.h3_version_negotiations;
    h3_stateless_resets += other.h3_stateless_resets;
    h3_forwarded += other.h3_forwarded;
    h3_forwarded_in += other.h3_forwarded_in;
    h3_dropped += other.h3_dropped;
    h3_migrations += other.h3_migrations;
    h3_packets_received += other.h3_packets_received;
    h3_packets_sent += other.h3_packets_sent;
    h3_gso_buffers += other.h3_gso_buffers;
    h3_unknown_alpn += other.h3_unknown_alpn;
    h3_max_stream_input = std::max(h3_max_stream_input, other.h3_max_stream_input);
    h3_max_stream_output = std::max(h3_max_stream_output, other.h3_max_stream_output);
    h3_max_session_bytes = std::max(h3_max_session_bytes, other.h3_max_session_bytes);
    h3_max_handlers = std::max(h3_max_handlers, other.h3_max_handlers);
    h3_max_handshakes = std::max(h3_max_handshakes, other.h3_max_handshakes);
    return *this;
}


// ---------------------------------------------------------------- Server

namespace {

// What the QUIC endpoint of HTTP/3 tells the server.
struct H3Host final: quic::QuicHost {
    ServerCore& core;
    explicit H3Host(ServerCore& c) noexcept: core(c) {}
    void report(const Error& error) override {core.report(error);}
    void connection_ended() noexcept override {core.changed.notify_all();}
};

// The QUIC endpoint's counters in the server's: its connections count with
// the TCP ones, and its own as h3_*.
void add_quic(ServerStats& s, const quic::QuicStats& q) noexcept
{
    s.connections += q.connections;
    s.live_connections += q.live_connections;
    s.tls_failures += q.tls_failures;
    s.io_errors += q.io_errors;
    s.timeouts += q.timeouts;
    s.budget_yields += q.budget_yields;
    s.h3_connections += q.connections;
    s.h3_resets_received += q.resets_received;
    s.h3_error_closes += q.error_closes;
    s.h3_idle_closes += q.idle_closes;
    s.h3_retries += q.retries;
    s.h3_invalid_tokens += q.invalid_tokens;
    s.h3_refused += q.refused;
    s.h3_version_negotiations += q.version_negotiations;
    s.h3_stateless_resets += q.stateless_resets;
    s.h3_forwarded += q.forwarded;
    s.h3_forwarded_in += q.forwarded_in;
    s.h3_dropped += q.dropped;
    s.h3_migrations += q.migrations;
    s.h3_packets_received += q.packets_received;
    s.h3_packets_sent += q.packets_sent;
    s.h3_gso_buffers += q.gso_buffers;
    s.h3_unknown_alpn += q.unknown_alpn;
    s.h3_max_session_bytes = std::max(s.h3_max_session_bytes, q.max_session_bytes);
    s.h3_max_handshakes = std::max(s.h3_max_handshakes, q.max_handshakes);
}

}

struct Server::Impl {
    ServerCore core;
    reactor::ServerSocket listener;
    int cpu;
    bool running{false};
    bool accepting{false};

    // After `core`: they are destroyed first.
    H3Host h3_host{core};
    std::unique_ptr<quic::QuicEndpoint> h3;

    // TCP connections and QUIC ones.
    uint64_t live_connections() const noexcept {
        return core.stats.live_connections + (h3 ? h3->stats().live_connections : 0);
    }

    fibers::fiber acceptor;
    fibers::fiber timer;
    fibers::mutex timer_mutex;
    fibers::condition_variable timer_wake;
    bool timer_stop{false};

    Impl(ServerConfig config, Routes routes, reactor::ServerSocket socket):
        core(std::move(config), std::move(routes)),
        listener(std::move(socket)),
        cpu(reactor::engine().cpu())
    {}

    void accept_loop();
    void timer_loop();
    void serve_connection(reactor::ServerSocketConnection conn);
    Expected<void> stop_accepting();
};

void Server::Impl::accept_loop()
{
    while (true)
    {
        auto data = listener.accept();
        if (!data)
        {
            if (!accepting || listener.is_closed()) {
                return;
            }
            // Out of descriptors and the like: report, and don't spin.
            core.stats.io_errors++;
            core.report(data.error());
            fibers::this_fiber::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        auto conn = reactor::ServerSocketConnection::create(std::move(*data));
        if (!conn) {
            core.stats.io_errors++;
            core.report(conn.error());
            continue;
        }
        if (!accepting) {
            (void)conn->close();
            continue;
        }
        core.stats.connections++;
        core.stats.live_connections++;
        fibers::fiber(fibers::attributes{"http connection", core.config.fiber_stack_bytes},
            [this, c = std::move(*conn)]() mutable {
                serve_connection(std::move(c));
            }
        ).detach();
    }
}

namespace {

// A connection before it knows its protocol: the TLS handshake, the first
// bytes on plain TCP. The header timeout covers both.
class Opening final: public Connection {
    Stream& stream_;
    ServerCore& core_;
    Clock::time_point deadline_;
public:
    bool expired{false};
    bool aborted{false};

    Opening(Stream& stream, ServerCore& core):
        stream_(stream), core_(core),
        deadline_(core.config.timeouts.header.count() > 0 ? fibers::detail::deadline_after(core.config.timeouts.header)
                                                           : Clock::time_point::max())
    {}

    void check_deadlines(Clock::time_point now) noexcept override
    {
        if (deadline_ <= now && !expired && !aborted) {
            expired = true;
            core_.stats.timeouts++;
            stream_.abort();
        }
    }
    void drain() noexcept override {abort();}
    void abort() noexcept override {
        aborted = true;
        stream_.abort();
    }
};

enum class Protocol {NONE, HTTP1, HTTP2};

}

void Server::Impl::serve_connection(reactor::ServerSocketConnection conn)
{
    std::unique_ptr<Stream> stream;
    TlsStream* tls = nullptr;
    std::unique_ptr<TcpStream> tcp = TcpStream::accepted(std::move(conn));
    if (core.config.tls)
    {
        auto made = TlsStream::server(core.config.tls, std::move(tcp));
        if (!made) {
            core.stats.tls_failures++;
            core.report(made.error());
        }
        else {
            tls = made->get();
            stream = std::move(*made);
        }
    }
    else {
        stream = std::move(tcp);
    }

    Protocol protocol = Protocol::NONE;
    uint8_t preface[H2_PREFACE.size()];
    std::size_t preread = 0;
    if (stream)
    {
        Opening opening(*stream, core);
        core.add(&opening);
        if (tls)
        {
            auto handshake = tls->handshake();
            if (!handshake) {
                if (!opening.expired && !opening.aborted && !has_error_code(handshake.error(), ErrorCode::END_OF_FILE)) {
                    core.stats.tls_failures++;
                    core.report(handshake.error());
                }
            }
            else
            {
                // ALPN decides; a client that offers none speaks HTTP/1.1.
                std::string_view alpn = tls->alpn();
                if (alpn == "h2" && core.config.http2.enabled) {
                    protocol = Protocol::HTTP2;
                }
                else if (alpn.empty() || alpn == "http/1.1") {
                    protocol = Protocol::HTTP1;
                }
                else {
                    core.stats.io_errors++;
                    core.report(make_error(ErrorCode::UNSUPPORTED, "{}: ALPN selected '{}', which this server does not speak",
                                           stream->peer(), alpn));
                }
            }
        }
        else if (core.config.http2.enabled)
        {
            // h2c with prior knowledge: the connection starts with the
            // HTTP/2 preface; anything else is HTTP/1.1 (RFC 9113, 3.3).
            // No HTTP/1.1 request line starts like it.
            protocol = Protocol::HTTP1;
            while (preread < sizeof(preface))
            {
                auto n = stream->read(preface + preread, sizeof(preface) - preread);
                if (!n || *n == 0) {
                    protocol = Protocol::NONE;
                    break;
                }
                preread += *n;
                if (std::memcmp(preface, H2_PREFACE.data(), preread) != 0) {
                    break;
                }
                if (preread == sizeof(preface)) {
                    protocol = Protocol::HTTP2;
                }
            }
        }
        else {
            protocol = Protocol::HTTP1;
        }
        core.remove(&opening);
        if (opening.expired || opening.aborted) {
            protocol = Protocol::NONE;
        }
    }

    if (protocol == Protocol::HTTP1)
    {
        H1Connection connection(core, *stream, tls, std::span<const uint8_t>(preface, preread));
        core.add(&connection);
        connection.run();
        core.remove(&connection);
    }
    else if (protocol == Protocol::HTTP2)
    {
        H2Connection connection(core, *stream, tls, std::span<const uint8_t>(preface, preread));
        core.add(&connection);
        connection.run();
        core.remove(&connection);
    }
    else if (stream) {
        stream->abort();
    }
    stream.reset();

    core.stats.live_connections--;
    core.changed.notify_all();
}

void Server::Impl::timer_loop()
{
    auto resolution = core.config.timeouts.resolution.count() > 0 ? core.config.timeouts.resolution
                                                                    : std::chrono::milliseconds(100);
    std::unique_lock<fibers::mutex> lock(timer_mutex);
    while (!timer_stop)
    {
        timer_wake.wait_for(lock, resolution);
        if (timer_stop) {
            break;
        }
        auto now = Connection::Clock::now();
        // check_deadlines() closes sockets, resets streams and makes fibers
        // ready; it does not switch, so the list stays as it is here.
        for (Connection* c = core.first; c; c = c->next) {
            c->check_deadlines(now);
        }
        if (h3) {
            h3->check_deadlines(now);
        }
    }
}

Expected<void> Server::Impl::stop_accepting()
{
    if (!accepting) {
        return {};
    }
    accepting = false;
    core.draining = true;
    if (h3) {
        h3->stop_accepting();
    }
    auto closed = listener.close();         // wakes the acceptor
    (void)acceptor.join();
    return closed;
}


Server::Server(std::unique_ptr<Impl> impl) noexcept: impl_(std::move(impl)) {}

Server::~Server() noexcept
{
    if (impl_ && impl_->running) {
        (void)stop(std::chrono::milliseconds(0));
    }
}

Expected<std::unique_ptr<Server>> Server::start(ServerConfig config, Routes routes) {
    return start(std::move(config), std::move(routes), nullptr);
}

Expected<std::unique_ptr<Server>> Server::start(ServerConfig config, Routes routes, std::shared_ptr<QuicRouter> router)
{
    if (config.http3.enabled && !router) {
        MEMORIA_TRY_CONTEXT(router, QuicRouter::make(config.http3.secret, reactor::engine().cpu_num()),
                            "starting HTTP/3 on {}:{}", config.address, config.port);
    }
    // HTTP/3 on the TCP port's number: a free TCP port may have its UDP
    // number taken, and then another free port is tried.
    bool pick_again = config.port == 0 && config.http3.enabled && config.http3.port == 0;
    std::unique_ptr<Impl> impl;
    for (int attempt = 0; ; attempt++)
    {
        reactor::ServerSocketOptions options;
        options.reuse_port = config.reuse_port;
        MEMORIA_TRY_CONTEXT(auto socket, reactor::ServerSocket::create(config.address, config.port, options),
                            "starting an HTTP server on {}:{}", config.address, config.port);
        MEMORIA_TRY_VOID_CONTEXT(socket.listen(), "starting an HTTP server on {}:{}", config.address, config.port);

        impl = std::make_unique<Impl>(config, routes, std::move(socket));
        if (!config.http3.enabled) {
            break;
        }
        Impl* s = impl.get();
        uint16_t port = config.http3.port ? config.http3.port : s->listener.port();
        LOGOS_TRY(auto registry, h3_registry(s->core));
        auto ep = quic::QuicEndpoint::start(s->h3_host, h3_quic_config(s->core.config, port), std::move(registry), router);
        if (ep) {
            s->h3 = std::move(*ep);
            if (config.http3.advertise) {
                s->core.alt_svc = fmt::format("h3=\":{}\"; ma={}", s->h3->port(), config.http3.alt_svc_max_age);
            }
            break;
        }
        impl.reset();
        if (!pick_again || attempt == 7) {
            return std::unexpected(std::move(ep.error()));
        }
    }
    Impl* s = impl.get();
    s->running = true;
    s->accepting = true;
    s->acceptor = fibers::fiber(fibers::attributes{"http acceptor"}, [s] { s->accept_loop(); });
    s->timer = fibers::fiber(fibers::attributes{"http timer"}, [s] { s->timer_loop(); });
    return std::unique_ptr<Server>(new Server(std::move(impl)));
}

uint16_t Server::port() const noexcept {return impl_->listener.port();}
uint16_t Server::h3_port() const noexcept {return impl_->h3 ? impl_->h3->port() : 0;}
int Server::cpu() const noexcept {return impl_->cpu;}
bool Server::running() const noexcept {return impl_->running;}
ServerStats Server::stats() const noexcept
{
    ServerStats stats = impl_->core.stats;
    if (impl_->h3) {
        add_quic(stats, impl_->h3->stats());
    }
    return stats;
}

Expected<void> Server::stop(std::chrono::milliseconds drain)
{
    Impl& s = *impl_;
    if (!s.running) {
        return {};
    }
    s.running = false;
    auto closed = s.stop_accepting();

    // Idle connections close now; busy HTTP/1.1 ones answer with
    // "Connection: close", HTTP/2 ones get GOAWAY.
    for (Connection* c = s.core.first; c; c = c->next) {
        c->drain();
    }
    if (s.h3) {
        s.h3->drain_connections();
    }
    {
        std::unique_lock<fibers::mutex> lock(s.core.mutex);
        auto until = fibers::detail::deadline_after(drain);
        while (s.live_connections() > 0 && std::chrono::steady_clock::now() < until) {
            s.core.changed.wait_until(lock, until);
        }
    }
    for (Connection* c = s.core.first; c; c = c->next) {
        c->abort();
    }
    if (s.h3) {
        s.h3->abort_connections();
    }
    {
        std::unique_lock<fibers::mutex> lock(s.core.mutex);
        while (s.live_connections() > 0) {
            s.core.changed.wait(lock);
        }
    }

    if (s.h3) {
        s.h3->close();      // every QUIC connection has ended
    }
    {
        std::lock_guard<fibers::mutex> lock(s.timer_mutex);
        s.timer_stop = true;
    }
    s.timer_wake.notify_all();
    (void)s.timer.join();
    return closed;
}


// ---------------------------------------------------------------- ServerGroup

ServerGroup::~ServerGroup() noexcept {
    (void)stop(std::chrono::milliseconds(0));
}

Expected<std::unique_ptr<ServerGroup>> ServerGroup::start(ServerConfig config, const Routes& routes, int cpus)
{
    reactor::Reactor& engine = reactor::engine();
    int n = cpus > 0 ? std::min(cpus, engine.cpu_num()) : engine.cpu_num();

    std::unique_ptr<ServerGroup> group(new ServerGroup());
    group->caller_cpu_ = engine.cpu();
    group->servers_.resize(static_cast<std::size_t>(n));
    config.reuse_port = true;
    if (config.http3.enabled) {
        MEMORIA_TRY_CONTEXT(group->router_, QuicRouter::make(config.http3.secret, engine.cpu_num()),
                            "starting HTTP/3 on {}:{}", config.address, config.port);
    }

    for (int cpu = 0; cpu < n; cpu++)
    {
        ServerConfig c = config;
        if (cpu > 0) {
            c.port = group->port_;      // the ports the first one got
            c.http3.port = group->h3_port_;
        }
        std::optional<Expected<std::unique_ptr<Server>>> result;
        engine.run_at_v(cpu, [&] {
            result.emplace(Server::start(std::move(c), routes, group->router_));
        });
        if (!*result) {
            auto error = with_context(std::move(result->error()), "on CPU {}", cpu);
            (void)group->stop(std::chrono::milliseconds(0));
            return error;
        }
        group->servers_[static_cast<std::size_t>(cpu)] = std::move(**result);
        if (cpu == 0) {
            group->port_ = group->servers_[0]->port();
            group->h3_port_ = group->servers_[0]->h3_port();
        }
    }
    return group;
}

std::vector<ServerStats> ServerGroup::stats() const
{
    std::vector<ServerStats> result(servers_.size());
    for (std::size_t cpu = 0; cpu < servers_.size(); cpu++)
    {
        if (servers_[cpu]) {
            reactor::engine().run_at_v(static_cast<int>(cpu), [&] {
                result[cpu] = servers_[cpu]->stats();
            });
        }
    }
    return result;
}

ServerStats ServerGroup::total() const
{
    ServerStats sum;
    for (auto& s: stats()) {
        sum += s;
    }
    return sum;
}

Expected<void> ServerGroup::stop(std::chrono::milliseconds drain)
{
    reactor::Reactor& engine = reactor::engine();
    Expected<void> result;

    // No new connection anywhere before any server drains.
    for (std::size_t cpu = 0; cpu < servers_.size(); cpu++)
    {
        if (!servers_[cpu]) {
            continue;
        }
        engine.run_at_v(static_cast<int>(cpu), [&] {
            auto r = servers_[cpu]->impl_->stop_accepting();
            if (!r && result) {
                result = std::move(r);
            }
        });
    }

    // The servers drain at once, each on its CPU.
    std::vector<fibers::fiber> stoppers;
    for (std::size_t cpu = 0; cpu < servers_.size(); cpu++)
    {
        if (!servers_[cpu]) {
            continue;
        }
        stoppers.emplace_back([&, cpu] {
            reactor::engine().run_at_v(static_cast<int>(cpu), [&] {
                auto r = servers_[cpu]->stop(drain);
                if (!r && result) {
                    result = std::move(r);
                }
                servers_[cpu].reset();
            });
        });
    }
    for (auto& f: stoppers) {
        (void)f.join();
    }
    servers_.clear();
    return result;
}

}
