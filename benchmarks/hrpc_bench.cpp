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

// HRPC over its transports, client and server in one process on one reactor
// CPU, over loopback: TCP, with the HTTP library HTTP/2 over TLS, h2c and
// HTTP/3, and with the QUIC library HRPC directly over QUIC
// (docs/hrpc-transport.md, "Benchmark"; docs/hrpc-quic.md, steps 6 and 11).
//
//   - call round trip: two integer parameters, an integer result, one call
//     at a time on one session;
//   - the same with several sessions (TCP: a connection each; HTTP: one
//     connection; QUIC: a connection each), each session one call at a
//     time, all at once: the time per call over all of them;
//   - many calls at once on one session (`--concurrent` fibers, each one
//     call at a time): the time per call over all, and the latency of each
//     call, p50 and p99;
//   - channel push: messages of one integer through a call's output
//     channel, and messages of 64 KiB (HTTP and QUIC: with the message's
//     buffer handed to the stream, and copied into it);
//   - connection setup: a new connection and session and its first call,
//     closed after it, p50 and p99 (QUIC: a full handshake, a resumed one,
//     and both behind a Retry, the resumed one skipping it with a NEW_TOKEN
//     token; each session's handshake is checked to be what its row says).
//
// QUIC and HTTP/3 rows also print the packets per call at the server, which
// do not depend on the machine's load.
//
// Each line is the best of `--rounds` runs (default 5). Before each line the
// benchmark waits until the machine is quiet, as queues_bench (removed) did: other
// runnable tasks (those of /proc/loadavg less this process's own running
// threads) at most `--quiet` (1.5), for at most `--max-wait` seconds (600);
// after a wait that ran out the next waits are 30 s until a quiet sample.
// Each line ends with the load it ran under: the other runnable tasks and
// the one-minute load average; a "busy" mark when the wait ran out.
//
//   hrpc_bench [--transport tcp|h2|h2c|h3|quic|all] [--sessions N] [--rounds N]
//              [--concurrent N] [--setups N] [--only rows] [--quiet X] [--max-wait S]
//              [--window BYTES]   (TCP's and QUIC's channel window; 0 or
//                                  absent: 64 KiB)
//              [--ack-delay US]   (QUIC's max_ack_delay on both sides;
//                                  absent: the session's default, 0)
//
//   --only: a comma-separated subset of call,push,sessions,concurrent,setup.

#include <memoria/hrpc/hrpc.hpp>
#include <memoria/reactor/hrpc/hrpc.hpp>

#ifdef MEMORIA_HRPC_BENCH_HTTP
#include <memoria/reactor/hrpc/http.hpp>
#include "../tests/http/http_test_support.hpp"
#endif
#ifdef MEMORIA_HRPC_BENCH_QUIC
#include <memoria/reactor/hrpc/quic.hpp>
#endif

#include <memoria/memoria_core.hpp>
#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <string>
#include <unistd.h>
#include <vector>

using namespace memoria;
using namespace memoria::hrpc;
using memoria::reactor::Application;
using memoria::reactor::ShutdownOnScopeExit;

namespace {

using Clock = std::chrono::steady_clock;

constexpr long CALLS = 20'000;
constexpr long MESSAGES = 200'000;
constexpr long BIG_MESSAGES = 2'000;
constexpr std::size_t BIG_MESSAGE_BYTES = 64 * 1024;

constexpr UID256 ADD_ENDPOINT  = UID256{1ull, 2ull, 3ull, 4ull};
constexpr UID256 SINK_ENDPOINT = UID256{5ull, 6ull, 7ull, 8ull};

constexpr NamedCode ARG1 = NamedCode(1, "arg1");
constexpr NamedCode ARG2 = NamedCode(2, "arg2");

struct Options {
    std::string transport{"all"};
    int sessions{4};
    int rounds{5};
    int concurrent{64};
    int setups{200};
    std::string only;
    double quiet{1.5};
    double max_wait{600};
    // The channel window on both sides of a TCP session, in bytes (0: the
    // default, 64 KiB). The pusher waits for credit once a window is in
    // flight, so the window sets how often it waits.
    uint64_t window{0};
    // QUIC: the max_ack_delay of both sides in microseconds (-1: the
    // session's default, 0).
    long ack_delay{-1};
};
Options options;

bool wanted(std::string_view row)
{
    if (options.only.empty()) {
        return true;
    }
    std::string_view list = options.only;
    while (!list.empty()) {
        std::size_t comma = list.find(',');
        if (list.substr(0, comma) == row) {
            return true;
        }
        if (comma == std::string_view::npos) {
            break;
        }
        list.remove_prefix(comma + 1);
    }
    return false;
}

// ---------------------------------------------------------------- the load gate

struct Load {
    double avg1{};      // /proc/loadavg, one minute
    double others{};    // runnable tasks other than this process's, averaged over 1 s
    bool busy{};        // the wait for a quiet machine ran out
};

// This process's threads in state R: the reactor's event loop polls, so its
// thread is always runnable and /proc/loadavg counts it.
int own_running()
{
    int running = 0;
    DIR* dir = opendir("/proc/self/task");
    if (!dir) {
        return 1;
    }
    while (dirent* e = readdir(dir))
    {
        if (e->d_name[0] == '.') {
            continue;
        }
        char path[64];
        std::snprintf(path, sizeof(path), "/proc/self/task/%s/stat", e->d_name);
        FILE* f = std::fopen(path, "r");
        if (!f) {
            continue;
        }
        char buf[512];
        std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
        std::fclose(f);
        buf[n] = 0;
        // pid (comm) state ...: the state follows the last ')'.
        const char* p = std::strrchr(buf, ')');
        if (p && p[1] == ' ' && p[2] == 'R') {
            running++;
        }
    }
    closedir(dir);
    return running;
}

Load read_load()
{
    Load l{};
    double sum = 0;
    int samples = 10;
    for (int i = 0; i < samples; i++)
    {
        FILE* f = std::fopen("/proc/loadavg", "r");
        double a1 = 0, a5, a15;
        int running = 0, total;
        if (f) {
            if (std::fscanf(f, "%lf %lf %lf %d/%d", &a1, &a5, &a15, &running, &total) != 5) {
                running = 0;
            }
            std::fclose(f);
        }
        l.avg1 = a1;
        sum += std::max(0, running - own_running());
        // A fiber's sleep: the open sessions' connections keep running
        // (their timers, keep-alive PINGs), which a sleep of the reactor's
        // thread would stop for as long as the wait, past QUIC's idle
        // timeout.
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(100));
    }
    l.others = sum / samples;
    return l;
}

bool g_busy = false;

Load wait_for_quiet()
{
    auto t0 = Clock::now();
    double limit = g_busy ? std::min(30.0, options.max_wait) : options.max_wait;
    while (true)
    {
        Load l = read_load();
        double waited = std::chrono::duration<double>(Clock::now() - t0).count();
        if (l.others <= options.quiet) {
            g_busy = false;
            return l;
        }
        if (waited >= limit) {
            g_busy = true;
            l.busy = true;
            return l;
        }
        fibers::this_fiber::sleep_for(std::chrono::seconds(5));
    }
}

std::string load_text(const Load& l)
{
    char text[64];
    std::snprintf(text, sizeof(text), "  [load %.1f, avg %.1f%s]", l.others, l.avg1, l.busy ? ", busy" : "");
    return text;
}

// ---------------------------------------------------------------- measuring

template <typename Fn>
double best_of(int rounds, long ops, Fn&& fn)
{
    double best = 1e300;
    for (int r = 0; r < rounds; r++) {
        auto t0 = Clock::now();
        fn();
        auto t1 = Clock::now();
        best = std::min(best, std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(ops));
    }
    return best;
}

double percentile(std::vector<double>& v, double p)
{
    if (v.empty()) {
        return 0;
    }
    std::size_t k = static_cast<std::size_t>(p * static_cast<double>(v.size() - 1));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
    return v[k];
}

void line(const std::string& transport, const char* what, double ns, const Load& load, const std::string& extra = "")
{
    std::printf("%-5s %-50s %10.1f ns/op%s%s\n", transport.c_str(), what, ns, extra.c_str(), load_text(load).c_str());
    std::fflush(stdout);
}

void note(const std::string& transport, const char* what, const std::string& text)
{
    std::printf("%-5s %-50s %s\n", transport.c_str(), what, text.c_str());
    std::fflush(stdout);
}

// ---------------------------------------------------------------- handlers

Expected<Response> add_handler(PoolSharedPtr<st::Context> ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t arg1, params.expect_i64(ARG1));
    LOGOS_TRY(int64_t arg2, params.expect_i64(ARG2));
    return Response::ok(arg1 + arg2);
}

Expected<Response> sink_handler(PoolSharedPtr<st::Context> ctx)
{
    auto ch = ctx->input_channel(0);
    int64_t cnt{};
    Message msg;
    while (true) {
        LOGOS_TRY(bool got, ch->pop(msg));
        if (!got) {
            break;
        }
        cnt++;
    }
    return Response::ok(cnt);
}

PoolSharedPtr<st::EndpointRepository> make_endpoints()
{
    auto endpoints = st::EndpointRepository::make();
    endpoints->add_handler(ADD_ENDPOINT, add_handler);
    endpoints->add_handler(SINK_ENDPOINT, sink_handler);
    return endpoints;
}

using SessionPtr = PoolSharedPtr<st::Session>;

// ---------------------------------------------------------------- servers and clients

#ifdef MEMORIA_HRPC_BENCH_HTTP
const reactor::IPAddress LOCALHOST(127, 0, 0, 1);

std::shared_ptr<http::TlsContext> tls_context(bool server, bool h3)
{
    auto& pki = http::tests::pki();
    if (server) {
        http::TlsServerConfig sc;
        sc.certificate = pki.localhost;
        sc.alpn = {h3 ? "h3" : "h2"};
        if (h3) {
            sc.min_version = http::TlsVersion::TLS_1_3;
        }
        return value_or_terminate(http::TlsContext::server(sc));
    }
    http::TlsClientConfig cc;
    cc.ca_file = pki.ca_file;
    cc.alpn = {h3 ? "h3" : "h2"};
    if (h3) {
        cc.min_version = http::TlsVersion::TLS_1_3;
    }
    return value_or_terminate(http::TlsContext::client(cc));
}
#endif

// How a QUIC client connects (the setup rows).
struct QuicMode {
    bool resume{false};         // a store of tickets and tokens
    bool retry{false};          // the server sends Retry to a client without a token
};

// A server of one transport.
struct ServerSide {
    std::string transport;
    PoolSharedPtr<st::Server> server;
    uint16_t port{0};
#ifdef MEMORIA_HRPC_BENCH_HTTP
    PoolSharedPtr<reactor::hrpc::HttpServer> http_server;
#endif
#ifdef MEMORIA_HRPC_BENCH_QUIC
    PoolSharedPtr<reactor::hrpc::QuicServer> quic_server;
    std::shared_ptr<quic::TlsContext> quic_client_tls;
    reactor::hrpc::QuicSessionOptions quic_session;
#endif

    void stop()
    {
#ifdef MEMORIA_HRPC_BENCH_HTTP
        if (http_server) {
            value_or_terminate(http_server->stop(std::chrono::milliseconds(2000)));
            return;
        }
#endif
#ifdef MEMORIA_HRPC_BENCH_QUIC
        if (quic_server) {
            value_or_terminate(quic_server->stop(std::chrono::milliseconds(2000)));
            return;
        }
#endif
        value_or_terminate(server->stop(std::chrono::milliseconds(2000)));
    }
};

ServerSide make_server(const std::string& transport, std::size_t owned_bytes, const QuicMode& mode = {})
{
    ServerSide side;
    side.transport = transport;
    auto endpoints = make_endpoints();
    (void)mode;
#ifdef MEMORIA_HRPC_BENCH_QUIC
    if (transport == "quic")
    {
        std::string alpn(reactor::hrpc::HRPC_QUIC_ALPN);
        auto& pki = http::tests::pki();
        quic::TlsServerConfig sc;
        sc.certificate = pki.localhost;
        sc.alpn = {alpn};
        sc.min_version = quic::TlsVersion::TLS_1_3;
        quic::TlsClientConfig cc;
        cc.ca_file = pki.ca_file;
        cc.alpn = {alpn};
        cc.min_version = quic::TlsVersion::TLS_1_3;
        side.quic_client_tls = value_or_terminate(quic::TlsContext::client(cc));

        reactor::hrpc::QuicSessionOptions so;
        so.owned_write_bytes = owned_bytes;
        if (options.window) {
            so.channel_window_bytes = options.window;
        }
        if (options.ack_delay >= 0) {
            so.max_ack_delay = std::chrono::microseconds(options.ack_delay);
        }
        side.quic_session = so;
        reactor::hrpc::QuicServerConfig config;
        config.quic.tls = value_or_terminate(quic::TlsContext::server(sc));
        config.quic.retry = mode.retry ? quic::QuicConfig::Retry::ALWAYS : quic::QuicConfig::Retry::NEVER;
        config.session = so;
        side.quic_server = value_or_terminate(reactor::hrpc::make_quic_server(config, endpoints));
        side.server = PoolSharedPtr<st::Server>(side.quic_server);
        value_or_terminate(side.server->listen());
        side.port = side.quic_server->port();
        return side;
    }
#endif
#ifdef MEMORIA_HRPC_BENCH_HTTP
    if (transport != "tcp")
    {
        bool h3 = transport == "h3";
        reactor::hrpc::HttpServerConfig config;
        config.http.address = LOCALHOST;
        config.session.owned_write_bytes = owned_bytes;
        config.http.sessions.max_per_connection = std::max(16, options.sessions);
        if (transport == "h2") {
            config.http.tls = tls_context(true, false);
        }
        if (h3) {
            config.http.http3.enabled = true;
            config.http.http3.tls = tls_context(true, true);
            config.http.http3.retry = http::Http3Config::Retry::NEVER;
        }
        side.http_server = value_or_terminate(reactor::hrpc::make_http_server(config, endpoints));
        side.server = PoolSharedPtr<st::Server>(side.http_server);
        value_or_terminate(side.server->listen());
        side.port = h3 ? side.http_server->h3_port() : side.http_server->port();
        return side;
    }
#endif
    (void)owned_bytes;
    auto server_cfg = TCPServerSocketConfig::of_host("127.0.0.1", 0);
    if (options.window) {
        server_cfg.set_channel_buffer_size(options.window);
    }
    auto tcp = value_or_terminate(reactor::hrpc::make_tcp_server(server_cfg, endpoints));
    side.server = PoolSharedPtr<st::Server>(tcp);
    value_or_terminate(side.server->listen());
    side.port = tcp->port();
    return side;
}

// The client's end of one or more sessions: an HTTP connection carries all
// of a Pair's sessions.
struct ClientSide {
#ifdef MEMORIA_HRPC_BENCH_HTTP
    std::shared_ptr<reactor::hrpc::HttpConnection> connection;
#endif
#ifdef MEMORIA_HRPC_BENCH_QUIC
    std::shared_ptr<quic::QuicResumptionStore> store;
#endif

    void close()
    {
#ifdef MEMORIA_HRPC_BENCH_HTTP
        if (connection) {
            (void)connection->close();
            connection.reset();
        }
#endif
    }
};

// A client session to `side`; TCP's server side must accept it at the same
// time (connect() does not return before the server's new_session()).
Expected<SessionPtr> connect(ServerSide& side, ClientSide& client, std::size_t owned_bytes)
{
    const std::string& transport = side.transport;
    (void)owned_bytes;
#ifdef MEMORIA_HRPC_BENCH_QUIC
    if (transport == "quic")
    {
        reactor::hrpc::QuicClientOptions co;
        co.port = side.port;
        co.quic.tls = side.quic_client_tls;
        co.quic.server_name = "localhost";
        co.quic.resumption = client.store;
        co.session = side.quic_session;
        return reactor::hrpc::open_quic_session(co, st::EndpointRepository::make());
    }
#endif
#ifdef MEMORIA_HRPC_BENCH_HTTP
    if (transport != "tcp")
    {
        if (!client.connection)
        {
            if (transport == "h3") {
                http::Http3ClientConfig cc;
                cc.tls = tls_context(false, true);
                cc.server_name = "localhost";
                LOGOS_TRY(client.connection, reactor::hrpc::HttpConnection::connect_h3(LOCALHOST, side.port, cc));
            }
            else {
                http::Http2ClientConfig cc;
                if (transport == "h2") {
                    cc.tls = tls_context(false, false);
                    cc.server_name = "localhost";
                }
                LOGOS_TRY(client.connection, reactor::hrpc::HttpConnection::connect_h2(LOCALHOST, side.port, cc));
            }
        }
        reactor::hrpc::HttpSessionOptions so;
        so.owned_write_bytes = owned_bytes;
        return reactor::hrpc::open_http_session(client.connection, st::EndpointRepository::make(), so);
    }
#endif
    auto client_cfg = TCPClientSocketConfig::of_host("127.0.0.1", side.port);
    if (options.window) {
        client_cfg.set_channel_buffer_size(options.window);
    }
    return reactor::hrpc::open_tcp_session(client_cfg, st::EndpointRepository::make());
}

// A server, its sessions and the client sessions to them, each with its
// message loop.
struct Pair {
    ServerSide side;
    ClientSide client;
    std::vector<SessionPtr> server_sessions;
    std::vector<SessionPtr> client_sessions;
    std::vector<fibers::fiber> loops;

    void close()
    {
        for (auto& s: client_sessions) {
            value_or_terminate(s->close());
        }
        for (auto& loop: loops) {
            value_or_terminate(loop.join());
        }
        client.close();
        side.stop();
    }
};

Pair make_pair(const std::string& transport, int sessions, std::size_t owned_bytes)
{
    Pair p;
    p.side = make_server(transport, owned_bytes);
    for (int s = 0; s < sessions; s++)
    {
        SessionPtr server_session;
        fibers::fiber acceptor([&]() -> Expected<void> {
            LOGOS_TRY(server_session, p.side.server->new_session());
            return {};
        });
        p.client_sessions.push_back(value_or_terminate(connect(p.side, p.client, owned_bytes)));
        value_or_terminate(acceptor.join());
        p.server_sessions.push_back(server_session);
    }
    for (auto& s: p.server_sessions) {
        p.loops.emplace_back([s] { return s->handle_messages(); });
    }
    for (auto& s: p.client_sessions) {
        p.loops.emplace_back([s] { return s->handle_messages(); });
    }
    return p;
}

// ---------------------------------------------------------------- workloads

void call_once(st::Session& session, long c)
{
    auto rq = Request::make();
    rq.set_parameter(ARG1, c);
    rq.set_parameter(ARG2, 1);
    auto call = value_or_terminate(session.call(ADD_ENDPOINT, rq));
    auto rs = value_or_terminate(call->wait());
    if (rs.result().value().as_i64().value() != c + 1) {
        panic("hrpc_bench: wrong result");
    }
}

void calls(st::Session& session, long first, long count)
{
    for (long c = first; c < first + count; c++) {
        call_once(session, c);
    }
}

template <typename MakeMessage>
void push(st::Session& session, long count, MakeMessage&& make)
{
    auto rq = Request::make();
    rq.set_output_channels(1);
    auto call = value_or_terminate(session.call(SINK_ENDPOINT, rq));
    auto ch = call->output_channel(0);
    for (long c = 0; c < count; c++) {
        value_or_terminate(ch->push(make(c)));
    }
    value_or_terminate(ch->close());
    auto rs = value_or_terminate(call->wait());
    if (rs.result().value().as_i64().value() != count) {
        panic("hrpc_bench: wrong message count");
    }
}

// The packets of `calls` calls at the server, in and out per call.
struct PacketCount {
    uint64_t in{};
    uint64_t out{};
};

PacketCount server_packets(ServerSide& side)
{
#ifdef MEMORIA_HRPC_BENCH_QUIC
    if (side.quic_server) {
        auto s = side.quic_server->stats();
        return {s.packets_received, s.packets_sent};
    }
#endif
#ifdef MEMORIA_HRPC_BENCH_HTTP
    if (side.http_server && side.transport == "h3") {
        auto s = side.http_server->stats();
        return {s.h3_packets_received, s.h3_packets_sent};
    }
#endif
    (void)side;
    return {};
}

bool counts_packets(const std::string& transport) {
    return transport == "quic" || transport == "h3";
}

template <typename Fn>
void packets_per_call(const std::string& transport, ServerSide& side, const char* what, long n, Fn&& fn)
{
    if (!counts_packets(transport)) {
        return;
    }
    PacketCount before = server_packets(side);
    fn();
    PacketCount after = server_packets(side);
    char text[96];
    std::snprintf(text, sizeof(text), "%10.2f in, %.2f out", static_cast<double>(after.in - before.in) / static_cast<double>(n),
                  static_cast<double>(after.out - before.out) / static_cast<double>(n));
    note(transport, what, text);
}

// `n` fibers on one session, each one call at a time, CALLS in all: the
// latency of each call.
void concurrent_calls(st::Session& session, int n, std::vector<double>* latencies)
{
    std::vector<std::vector<double>> per(static_cast<std::size_t>(n));
    std::vector<fibers::fiber> workers;
    long each = CALLS / n;
    for (int i = 0; i < n; i++)
    {
        auto* out = latencies ? &per[static_cast<std::size_t>(i)] : nullptr;
        workers.emplace_back([&session, i, each, out] {
            if (out) {
                out->reserve(static_cast<std::size_t>(each));
            }
            for (long c = i * each; c < (i + 1) * each; c++) {
                auto t0 = Clock::now();
                call_once(session, c);
                if (out) {
                    out->push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
                }
            }
        });
    }
    for (auto& w: workers) {
        value_or_terminate(w.join());
    }
    if (latencies) {
        for (auto& v: per) {
            latencies->insert(latencies->end(), v.begin(), v.end());
        }
    }
}

// New sessions, each with its first call: the time from the connect to the
// response, in microseconds.
std::vector<double> setup_times(const std::string& transport, int count, const QuicMode& mode)
{
    ServerSide side = make_server(transport, 16 * 1024, mode);
    // The server takes each session and runs it until the client closes.
    std::vector<fibers::fiber> server_loops;
    bool accepting = true;
    fibers::fiber acceptor([&]() -> Expected<void> {
        while (accepting) {
            auto session = side.server->new_session();
            if (!session) {
                break;
            }
            SessionPtr s = *session;
            server_loops.emplace_back([s] { return s->handle_messages(); });
        }
        return {};
    });

    ClientSide client;
#ifdef MEMORIA_HRPC_BENCH_QUIC
    if (mode.resume) {
        client.store = quic::QuicResumptionStore::make();
    }
#endif
    std::vector<double> times;
    // The first connections warm the store (a ticket, a token); they are not
    // counted.
    int warm = mode.resume ? 2 : 1;
    for (int i = 0; i < count + warm; i++)
    {
        auto t0 = Clock::now();
        SessionPtr session = value_or_terminate(connect(side, client, 16 * 1024));
        fibers::fiber loop([session] { return session->handle_messages(); });
        call_once(*session, i);
        auto t1 = Clock::now();
        if (i >= warm) {
            times.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
#ifdef MEMORIA_HRPC_BENCH_QUIC
            if (auto st = reactor::hrpc::quic_session_stats(session)) {
                // What each row measures, checked.
                if (st->tls_resumed != mode.resume || (st->retries > 0) != (mode.retry && !mode.resume)) {
                    auto ss = client.store ? client.store->stats() : quic::QuicResumptionStore::Stats{};
                    panic("hrpc_bench: setup {}: resumed {}, retries {}; store: tickets added {} taken {} expired {}, tokens added {} taken {}", i, st->tls_resumed, st->retries, ss.tickets_added, ss.tickets_taken, ss.tickets_expired, ss.tokens_added, ss.tokens_taken);
                }
            }
#endif
        }
        value_or_terminate(session->close());
        value_or_terminate(loop.join());
        client.close();
    }
    accepting = false;
    side.stop();
    value_or_terminate(acceptor.join());
    for (auto& l: server_loops) {
        (void)l.join();
    }
    return times;
}

std::string latency_text(std::vector<double>& us)
{
    double p50 = percentile(us, 0.50);
    double p99 = percentile(us, 0.99);
    char text[96];
    std::snprintf(text, sizeof(text), "  p50 %.1f us, p99 %.1f us", p50, p99);
    return text;
}

void run_setup(const std::string& transport, const char* what, const QuicMode& mode)
{
    Load load = wait_for_quiet();
    std::vector<double> best;
    double best_p50 = 1e300;
    // The best round by its median.
    for (int r = 0; r < std::max(1, options.rounds / 2); r++)
    {
        auto times = setup_times(transport, options.setups, mode);
        auto copy = times;
        double p50 = percentile(copy, 0.5);
        if (p50 < best_p50) {
            best_p50 = p50;
            best = std::move(times);
        }
    }
    double p50 = percentile(best, 0.50);
    line(transport, what, p50 * 1000, load, latency_text(best));
}

void run_transport(const std::string& transport)
{
    bool http = transport != "tcp" && transport != "quic";
    bool quic = transport == "quic";
    if (wanted("call") || wanted("push"))
    {
        Pair p = make_pair(transport, 1, 16 * 1024);
        st::Session& s = *p.client_sessions[0];
        if (wanted("call")) {
            Load load = wait_for_quiet();
            line(transport, "call round trip", best_of(options.rounds, CALLS, [&] { calls(s, 0, CALLS); }), load);
            packets_per_call(transport, p.side, "packets per call at the server", CALLS, [&] { calls(s, 0, CALLS); });
        }
        if (wanted("push"))
        {
            Load load = wait_for_quiet();
            auto small = [&] {
                push(s, MESSAGES, [](long c) {
                    Message msg = Message::empty();
                    msg.set_data(c);
                    return msg;
                });
            };
            line(transport, "channel push, one integer", best_of(options.rounds, MESSAGES, small), load);
            packets_per_call(transport, p.side, "packets per message at the server", MESSAGES, small);
            std::string payload(BIG_MESSAGE_BYTES, 'x');
            auto large = [&] {
                push(s, BIG_MESSAGES, [&](long) {
                    Message msg = Message::empty();
                    msg.set_data(payload);
                    return msg;
                });
            };
            load = wait_for_quiet();
            double big = best_of(options.rounds, BIG_MESSAGES, large);
            char mbs[64];
            std::snprintf(mbs, sizeof(mbs), "  %7.0f MB/s", static_cast<double>(BIG_MESSAGE_BYTES) / big * 1e3);
            line(transport, http || quic ? "channel push, 64 KiB, buffer handed over" : "channel push, 64 KiB", big, load, mbs);
            packets_per_call(transport, p.side, "packets per 64 KiB message at the server", BIG_MESSAGES, large);
        }
        p.close();
    }
    if ((http || quic) && wanted("push"))
    {
        // The same, with every message copied into the stream.
        Pair p = make_pair(transport, 1, SIZE_MAX);
        st::Session& s = *p.client_sessions[0];
        std::string payload(BIG_MESSAGE_BYTES, 'x');
        Load load = wait_for_quiet();
        double big = best_of(options.rounds, BIG_MESSAGES, [&] {
            push(s, BIG_MESSAGES, [&](long) {
                Message msg = Message::empty();
                msg.set_data(payload);
                return msg;
            });
        });
        char mbs[64];
        std::snprintf(mbs, sizeof(mbs), "  %7.0f MB/s", static_cast<double>(BIG_MESSAGE_BYTES) / big * 1e3);
        line(transport, "channel push, 64 KiB, copied", big, load, mbs);
        p.close();
    }
    if (options.sessions > 1 && wanted("sessions"))
    {
        int n = options.sessions;
        Pair p = make_pair(transport, n, 16 * 1024);
        auto run = [&] {
            std::vector<fibers::fiber> workers;
            for (int i = 0; i < n; i++) {
                st::Session* s = p.client_sessions[i].get();
                workers.emplace_back([s, i, n] { calls(*s, i * (CALLS / n), CALLS / n); });
            }
            for (auto& w: workers) {
                value_or_terminate(w.join());
            }
        };
        Load load = wait_for_quiet();
        double ns = best_of(options.rounds, CALLS, run);
        char what[64];
        std::snprintf(what, sizeof(what), "call round trip, %d sessions%s", n,
                      http ? " on one connection" : ", a connection each");
        line(transport, what, ns, load, "  (per call, over all)");
        packets_per_call(transport, p.side, "packets per call at the server, sessions", CALLS, run);
        p.close();
    }
    if (options.concurrent > 1 && wanted("concurrent"))
    {
        Pair p = make_pair(transport, 1, 16 * 1024);
        st::Session& s = *p.client_sessions[0];
        int n = options.concurrent;
        Load load = wait_for_quiet();
        // The best round by its time per call; its latencies.
        double best = 1e300;
        std::vector<double> best_latencies;
        for (int r = 0; r < options.rounds; r++)
        {
            std::vector<double> latencies;
            latencies.reserve(CALLS);
            auto t0 = Clock::now();
            concurrent_calls(s, n, &latencies);
            double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count() /
                        static_cast<double>(latencies.size());
            if (ns < best) {
                best = ns;
                best_latencies = std::move(latencies);
            }
        }
        char what[64];
        std::snprintf(what, sizeof(what), "%d calls at once on one session", n);
        line(transport, what, best, load, "  (per call)" + latency_text(best_latencies));
        packets_per_call(transport, p.side, "packets per call at the server, at once", CALLS,
                         [&] { concurrent_calls(s, n, nullptr); });
        p.close();
    }
    if (wanted("setup"))
    {
        run_setup(transport, "setup: connect and first call", QuicMode{});
#ifdef MEMORIA_HRPC_BENCH_QUIC
        if (quic) {
            run_setup(transport, "setup: resumed", QuicMode{.resume = true});
            run_setup(transport, "setup: Retry, full handshake", QuicMode{.retry = true});
            run_setup(transport, "setup: Retry skipped by NEW_TOKEN, resumed", QuicMode{.resume = true, .retry = true});
        }
#endif
    }
}

bool parse(int& argc, char** argv)
{
    int out = 1;
    for (int i = 1; i < argc; i++)
    {
        std::string_view arg = argv[i];
        bool takes = arg == "--transport" || arg == "--sessions" || arg == "--rounds" || arg == "--window" ||
                     arg == "--concurrent" || arg == "--setups" || arg == "--only" || arg == "--quiet" ||
                     arg == "--max-wait" || arg == "--ack-delay";
        if (takes && i + 1 < argc)
        {
            std::string value = argv[++i];
            if (arg == "--transport") {
                options.transport = value;
            }
            else if (arg == "--window") {
                options.window = std::strtoull(value.c_str(), nullptr, 10);
            }
            else if (arg == "--sessions") {
                options.sessions = std::max(1, std::atoi(value.c_str()));
            }
            else if (arg == "--concurrent") {
                options.concurrent = std::max(1, std::atoi(value.c_str()));
            }
            else if (arg == "--setups") {
                options.setups = std::max(1, std::atoi(value.c_str()));
            }
            else if (arg == "--only") {
                options.only = value;
            }
            else if (arg == "--quiet") {
                options.quiet = std::strtod(value.c_str(), nullptr);
            }
            else if (arg == "--max-wait") {
                options.max_wait = std::strtod(value.c_str(), nullptr);
            }
            else if (arg == "--ack-delay") {
                options.ack_delay = std::atol(value.c_str());
            }
            else {
                options.rounds = std::max(1, std::atoi(value.c_str()));
            }
        }
        else {
            argv[out++] = argv[i];
        }
    }
    argc = out;
    argv[argc] = nullptr;
    return true;
}

}

int main(int argc, char** argv)
{
    InitMemoriaCoreExplicit();
    parse(argc, argv);

    std::vector<std::string> transports;
    if (options.transport == "all") {
        transports = {"tcp"};
#ifdef MEMORIA_HRPC_BENCH_HTTP
        transports.insert(transports.end(), {"h2", "h2c", "h3"});
#endif
#ifdef MEMORIA_HRPC_BENCH_QUIC
        transports.push_back("quic");
#endif
    }
    else {
        transports = {options.transport};
    }

#ifdef MEMORIA_HRPC_BENCH_HTTP
    value_or_terminate(http::init_tls());
    value_or_terminate(http::tests::make_pki());
#endif
    int status = Application::run(argc, argv, [&] {
        ShutdownOnScopeExit shutdown;
        for (auto& t: transports) {
            run_transport(t);
        }
        return 0;
    });
#ifdef MEMORIA_HRPC_BENCH_HTTP
    http::tests::remove_pki();
#endif
    return status;
}
