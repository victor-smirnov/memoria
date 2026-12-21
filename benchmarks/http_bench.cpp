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

// The HTTP server (runtimes/http) under small GETs: requests per second and
// latency, HTTP/1.1 and HTTP/2 over plain TCP (h2c) and TLS, and HTTP/3, on
// one server CPU and on several.
//
// Servers run on reactor CPUs 0..N-1 (a ServerGroup), the load on CPUs
// N..2N-1: each load CPU keeps its streams busy with one request at a time
// and times each request. HTTP/1.1 has one stream per connection; HTTP/2
// and HTTP/3 run one connection with many streams, and many connections
// with one or several streams each. Client and server share the process and the
// machine, so the numbers are for comparing builds and settings, not a
// capacity claim.
//
//   http_bench [--cpus N] [--connections C] [--streams S] [--seconds S] [--protocol h1|h2|h3|all]
//              [--handler-stack BYTES]
//       the runs; C connections in all (default 64), S streams on the one
//       HTTP/2 connection (default 64), S seconds each; HTTP/2 handler
//       stacks of BYTES (0: the reactor's default, from its stack cache)
//   http_bench --serve PORT [--cpus N] [--tls] [--seconds S]
//       serves 127.0.0.1:PORT for S seconds (default 60), HTTP/1.1 and
//       HTTP/2 on TCP and HTTP/3 on UDP, for an outside load generator, h2spec
//       or a QUIC client: GET /hello, and every other request answered with
//       what the server saw of it.
//       wrk -t4 -c64 -d10s http://127.0.0.1:PORT/hello
//       h2load -c64 -m8 -n1000000 http://127.0.0.1:PORT/hello

#include <memoria/http/client.hpp>
#include <memoria/http/h2_client.hpp>
#include <memoria/http/h3_client.hpp>
#include <memoria/http/server.hpp>

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;
using namespace memoria::http;
using namespace std::chrono_literals;

namespace {

const reactor::IPAddress LOCALHOST(127, 0, 0, 1);

struct Options {
    int cpus{4};
    int connections{64};
    int streams{64};
    long handler_stack{-1};     // HTTP/2 handler stacks; -1: the server's default
    int seconds{3};
    uint16_t serve_port{0};
    bool tls{false};
    bool h1{true};
    bool h2{true};
    bool h3{true};
};
Options options;

std::string cert_dir;
std::shared_ptr<TlsContext> server_tls;
std::shared_ptr<TlsContext> client_tls;
std::shared_ptr<TlsContext> client_tls_h2;
std::shared_ptr<TlsContext> server_tls_h3;
std::shared_ptr<TlsContext> client_tls_h3;

// A self-signed P-256 certificate for localhost in a temporary directory.
Expected<void> make_tls()
{
    char dir[] = "/tmp/memoria-http-bench-XXXXXX";
    if (!::mkdtemp(dir)) {
        return make_error(ErrorCode::IO, "mkdtemp failed");
    }
    cert_dir = dir;
    EVP_PKEY* key = EVP_EC_gen("P-256");
    X509* x = X509_new();
    X509_set_version(x, X509_VERSION_3);
    ASN1_INTEGER_set(X509_get_serialNumber(x), 1);
    X509_gmtime_adj(X509_getm_notBefore(x), -3600);
    X509_gmtime_adj(X509_getm_notAfter(x), 3600 * 24);
    X509_set_pubkey(x, key);
    X509_NAME* name = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_issuer_name(x, name);
    X509_sign(x, key, EVP_sha256());

    std::string cert_file = cert_dir + "/cert.pem", key_file = cert_dir + "/key.pem";
    FILE* f = std::fopen(cert_file.c_str(), "w");
    PEM_write_X509(f, x);
    std::fclose(f);
    f = std::fopen(key_file.c_str(), "w");
    PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr);
    std::fclose(f);
    X509_free(x);
    EVP_PKEY_free(key);

    TlsServerConfig sc;
    sc.certificate = {cert_file, key_file};
    LOGOS_TRY(server_tls, TlsContext::server(sc));
    TlsClientConfig cc;
    cc.verify_peer = false;
    LOGOS_TRY(client_tls, TlsContext::client(cc));
    cc.alpn = {"h2"};
    LOGOS_TRY(client_tls_h2, TlsContext::client(cc));
    sc.alpn = {"h3"};
    sc.min_version = TlsVersion::TLS_1_3;
    LOGOS_TRY(server_tls_h3, TlsContext::server(sc));
    cc.alpn = {"h3"};
    cc.min_version = TlsVersion::TLS_1_3;
    LOGOS_TRY(client_tls_h3, TlsContext::client(cc));
    return {};
}

Routes routes()
{
    Routes r;
    r.add(Method::GET, "/hello", [](Request&) -> Expected<Response> {
        return Response::text(200, "hello\n");
    });
    // What the server saw, for any other request (h2spec sends to "/").
    r.fallback([](Request& q) -> Expected<Response> {
        return Response::text(200, fmt::format("{} {} HTTP/{}.{}, {} header fields, {} body bytes\n", q.method_name(), q.target(),
                                               q.version_major(), q.version_minor(), q.header_count(), q.body().size()));
    });
    return r;
}

struct LoadResult {
    uint64_t requests{};
    std::vector<uint32_t> latency_ns;       // a sample of requests
};

// On the calling CPU: `connections` connections, each sending GET /hello
// one at a time until `until`.
LoadResult load(uint16_t port, int connections, bool tls, std::chrono::steady_clock::time_point warm,
                std::chrono::steady_clock::time_point until)
{
    std::vector<LoadResult> per(static_cast<std::size_t>(connections));
    std::vector<fibers::fiber> fs;
    for (int c = 0; c < connections; c++)
    {
        fs.emplace_back([&, c] {
            ClientConfig config;
            if (tls) {
                config.tls = client_tls;
                config.server_name = "localhost";
            }
            auto client = value_or_terminate(Client::connect(LOCALHOST, port, config));
            LoadResult& r = per[static_cast<std::size_t>(c)];
            r.latency_ns.reserve(1 << 16);
            ClientRequest rq;
            rq.target = "/hello";
            while (true)
            {
                auto t0 = std::chrono::steady_clock::now();
                if (t0 >= until) {
                    break;
                }
                auto response = value_or_terminate(client->request(rq));
                if (response.status != 200) {
                    panic("http_bench: status {}", response.status);
                }
                auto t1 = std::chrono::steady_clock::now();
                if (t0 >= warm) {
                    r.requests++;
                    if (r.latency_ns.size() < (1 << 16)) {
                        r.latency_ns.push_back(static_cast<uint32_t>(std::min<int64_t>(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count(), UINT32_MAX)));
                    }
                }
            }
            (void)client->close();
        });
    }
    for (auto& f: fs) {
        (void)f.join();
    }
    LoadResult total;
    for (auto& r: per) {
        total.requests += r.requests;
        total.latency_ns.insert(total.latency_ns.end(), r.latency_ns.begin(), r.latency_ns.end());
    }
    return total;
}

void record(LoadResult& r, std::chrono::steady_clock::time_point t0, std::chrono::steady_clock::time_point warm)
{
    auto t1 = std::chrono::steady_clock::now();
    if (t0 >= warm) {
        r.requests++;
        if (r.latency_ns.size() < (1 << 16)) {
            r.latency_ns.push_back(static_cast<uint32_t>(std::min<int64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count(), UINT32_MAX)));
        }
    }
}

// On the calling CPU: `connections` HTTP/2 connections with `streams`
// fibers each, every fiber sending GET /hello one at a time until `until`.
LoadResult load_h2(uint16_t port, int connections, int streams, bool tls, std::chrono::steady_clock::time_point warm,
                   std::chrono::steady_clock::time_point until)
{
    std::vector<std::unique_ptr<Http2Client>> clients;
    for (int c = 0; c < connections; c++)
    {
        Http2ClientConfig config;
        if (tls) {
            config.tls = client_tls_h2;
            config.server_name = "localhost";
        }
        clients.push_back(value_or_terminate(Http2Client::connect(LOCALHOST, port, config)));
    }
    std::vector<LoadResult> per(static_cast<std::size_t>(connections * streams));
    std::vector<fibers::fiber> fs;
    for (int c = 0; c < connections; c++)
    {
        for (int s = 0; s < streams; s++)
        {
            fs.emplace_back([&, c, s] {
                LoadResult& r = per[static_cast<std::size_t>(c * streams + s)];
                r.latency_ns.reserve(1 << 14);
                while (true)
                {
                    auto t0 = std::chrono::steady_clock::now();
                    if (t0 >= until) {
                        break;
                    }
                    auto response = value_or_terminate(clients[static_cast<std::size_t>(c)]->get("/hello"));
                    if (response.status != 200) {
                        panic("http_bench: status {}", response.status);
                    }
                    record(r, t0, warm);
                }
            });
        }
    }
    for (auto& f: fs) {
        (void)f.join();
    }
    for (auto& c: clients) {
        (void)c->close();
    }
    LoadResult total;
    for (auto& r: per) {
        total.requests += r.requests;
        total.latency_ns.insert(total.latency_ns.end(), r.latency_ns.begin(), r.latency_ns.end());
    }
    return total;
}

// On the calling CPU: `connections` HTTP/3 connections with `streams`
// fibers each, as load_h2().
LoadResult load_h3(uint16_t port, int connections, int streams, std::chrono::steady_clock::time_point warm,
                   std::chrono::steady_clock::time_point until)
{
    std::vector<std::unique_ptr<Http3Client>> clients;
    for (int c = 0; c < connections; c++)
    {
        Http3ClientConfig config;
        config.tls = client_tls_h3;
        config.server_name = "localhost";
        clients.push_back(value_or_terminate(Http3Client::connect(LOCALHOST, port, config)));
    }
    std::vector<LoadResult> per(static_cast<std::size_t>(connections * streams));
    std::vector<fibers::fiber> fs;
    for (int c = 0; c < connections; c++)
    {
        for (int s = 0; s < streams; s++)
        {
            fs.emplace_back([&, c, s] {
                LoadResult& r = per[static_cast<std::size_t>(c * streams + s)];
                r.latency_ns.reserve(1 << 14);
                while (true)
                {
                    auto t0 = std::chrono::steady_clock::now();
                    if (t0 >= until) {
                        break;
                    }
                    auto response = value_or_terminate(clients[static_cast<std::size_t>(c)]->get("/hello"));
                    if (response.status != 200) {
                        panic("http_bench: status {}", response.status);
                    }
                    record(r, t0, warm);
                }
            });
        }
    }
    for (auto& f: fs) {
        (void)f.join();
    }
    for (auto& c: clients) {
        (void)c->close();
    }
    LoadResult total;
    for (auto& r: per) {
        total.requests += r.requests;
        total.latency_ns.insert(total.latency_ns.end(), r.latency_ns.begin(), r.latency_ns.end());
    }
    return total;
}

void report(const char* protocol, bool tls, int server_cpus, int connections, int streams, LoadResult& all, const ServerStats& stats)
{
    std::sort(all.latency_ns.begin(), all.latency_ns.end());
    auto pct = [&](double p) {
        if (all.latency_ns.empty()) {
            return 0.0;
        }
        std::size_t i = std::min(all.latency_ns.size() - 1, static_cast<std::size_t>(p * static_cast<double>(all.latency_ns.size())));
        return all.latency_ns[i] / 1000.0;
    };
    std::printf("%-5s %-4s %d server CPU%s %4d conns x %3d streams  %10.0f req/s   p50 %7.1f us   p99 %7.1f us   p99.9 %7.1f us   (%llu budget yields)\n",
                protocol, tls ? "TLS" : "TCP", server_cpus, server_cpus == 1 ? " " : "s", connections, streams,
                static_cast<double>(all.requests) / options.seconds, pct(0.5), pct(0.99), pct(0.999),
                static_cast<unsigned long long>(stats.budget_yields));
    std::fflush(stdout);
}

// HTTP/2: `connections` in all, spread over the load CPUs, `streams` each.
void run_h2(int server_cpus, bool tls, int connections, int streams)
{
    ServerConfig config;
    config.tls = tls ? server_tls : nullptr;
    if (options.handler_stack >= 0) {
        config.http2.handler_stack_bytes = static_cast<std::size_t>(options.handler_stack);
    }
    auto group = value_or_terminate(ServerGroup::start(config, routes(), server_cpus));
    uint16_t port = group->port();

    int load_cpus = std::min(server_cpus, connections);
    auto start = std::chrono::steady_clock::now();
    auto warm = start + 500ms;
    auto until = warm + std::chrono::seconds(options.seconds);

    std::vector<LoadResult> results(static_cast<std::size_t>(load_cpus));
    std::vector<fibers::fiber> drivers;
    for (int i = 0; i < load_cpus; i++)
    {
        int cpu = server_cpus + i;
        int n = connections / load_cpus + (i < connections % load_cpus ? 1 : 0);
        drivers.emplace_back([&, i, cpu, n] {
            reactor::engine().run_at_v(cpu, [&] {
                results[static_cast<std::size_t>(i)] = load_h2(port, n, streams, tls, warm, until);
            });
        });
    }
    for (auto& d: drivers) {
        (void)d.join();
    }
    LoadResult all;
    for (auto& r: results) {
        all.requests += r.requests;
        all.latency_ns.insert(all.latency_ns.end(), r.latency_ns.begin(), r.latency_ns.end());
    }
    ServerStats stats = group->total();
    value_or_terminate(group->stop(1s));
    report("h2", tls, server_cpus, connections, streams, all, stats);
}

// HTTP/3: `connections` in all, spread over the load CPUs, `streams` each.
void run_h3(int server_cpus, int connections, int streams)
{
    ServerConfig config;
    config.http3.enabled = true;
    config.http3.tls = server_tls_h3;
    config.http3.retry = Http3Config::Retry::NEVER;
    if (options.handler_stack >= 0) {
        config.http3.handler_stack_bytes = static_cast<std::size_t>(options.handler_stack);
    }
    auto group = value_or_terminate(ServerGroup::start(config, routes(), server_cpus));
    uint16_t port = group->h3_port();

    int load_cpus = std::min(server_cpus, connections);
    auto start = std::chrono::steady_clock::now();
    auto warm = start + 500ms;
    auto until = warm + std::chrono::seconds(options.seconds);

    std::vector<LoadResult> results(static_cast<std::size_t>(load_cpus));
    std::vector<fibers::fiber> drivers;
    for (int i = 0; i < load_cpus; i++)
    {
        int cpu = server_cpus + i;
        int n = connections / load_cpus + (i < connections % load_cpus ? 1 : 0);
        drivers.emplace_back([&, i, cpu, n] {
            reactor::engine().run_at_v(cpu, [&] {
                results[static_cast<std::size_t>(i)] = load_h3(port, n, streams, warm, until);
            });
        });
    }
    for (auto& d: drivers) {
        (void)d.join();
    }
    LoadResult all;
    for (auto& r: results) {
        all.requests += r.requests;
        all.latency_ns.insert(all.latency_ns.end(), r.latency_ns.begin(), r.latency_ns.end());
    }
    ServerStats stats = group->total();
    value_or_terminate(group->stop(1s));
    report("h3", true, server_cpus, connections, streams, all, stats);
    std::printf("      %llu packets in, %llu out in %llu sends, %llu forwarded between CPUs\n",
                static_cast<unsigned long long>(stats.h3_packets_received), static_cast<unsigned long long>(stats.h3_packets_sent),
                static_cast<unsigned long long>(stats.h3_gso_buffers), static_cast<unsigned long long>(stats.h3_forwarded));
    std::fflush(stdout);
}

void run(int server_cpus, bool tls)
{
    ServerConfig config;
    config.tls = tls ? server_tls : nullptr;
    auto group = value_or_terminate(ServerGroup::start(config, routes(), server_cpus));
    uint16_t port = group->port();

    int load_cpus = server_cpus;
    auto start = std::chrono::steady_clock::now();
    auto warm = start + 500ms;
    auto until = warm + std::chrono::seconds(options.seconds);

    std::vector<LoadResult> results(static_cast<std::size_t>(load_cpus));
    std::vector<fibers::fiber> drivers;
    for (int i = 0; i < load_cpus; i++)
    {
        int cpu = server_cpus + i;
        int connections = options.connections / load_cpus + (i < options.connections % load_cpus ? 1 : 0);
        drivers.emplace_back([&, i, cpu, connections] {
            reactor::engine().run_at_v(cpu, [&] {
                results[static_cast<std::size_t>(i)] = load(port, connections, tls, warm, until);
            });
        });
    }
    for (auto& d: drivers) {
        (void)d.join();
    }

    LoadResult all;
    for (auto& r: results) {
        all.requests += r.requests;
        all.latency_ns.insert(all.latency_ns.end(), r.latency_ns.begin(), r.latency_ns.end());
    }
    ServerStats stats = group->total();
    value_or_terminate(group->stop(1s));
    report("h1", tls, server_cpus, options.connections, 1, all, stats);
}

void serve()
{
    ServerConfig config;
    config.address = LOCALHOST;
    config.port = options.serve_port;
    config.tls = options.tls ? server_tls : nullptr;
    config.http3.enabled = true;
    config.http3.tls = server_tls_h3;
    auto group = value_or_terminate(ServerGroup::start(config, routes(), options.cpus));
    std::printf("serving %s://127.0.0.1:%u/hello and HTTP/3 on UDP port %u on %d CPUs for %d s\n",
                options.tls ? "https" : "http", group->port(), group->h3_port(), options.cpus, options.seconds);
    std::fflush(stdout);
    reactor::engine().sleep_for(std::chrono::milliseconds(options.seconds * 1000LL));
    auto total = group->total();
    value_or_terminate(group->stop(1s));
    std::printf("%llu connections, %llu requests\n", static_cast<unsigned long long>(total.connections),
                static_cast<unsigned long long>(total.requests));
}

}

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; i++)
    {
        std::string a = argv[i];
        auto value = [&] {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "http_bench: %s needs a value\n", a.c_str());
                std::exit(2);
            }
            return std::atoi(argv[++i]);
        };
        if (a == "--cpus") options.cpus = value();
        else if (a == "--connections") options.connections = value();
        else if (a == "--streams") options.streams = value();
        else if (a == "--handler-stack") options.handler_stack = value();
        else if (a == "--protocol") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "http_bench: --protocol needs a value\n");
                return 2;
            }
            std::string p = argv[++i];
            options.h1 = p == "h1" || p == "all";
            options.h2 = p == "h2" || p == "all";
            options.h3 = p == "h3" || p == "all";
        }
        else if (a == "--seconds") options.seconds = value();
        else if (a == "--serve") { options.serve_port = static_cast<uint16_t>(value()); options.seconds = 60; }
        else if (a == "--tls") options.tls = true;
        else {
            std::fprintf(stderr, "usage: http_bench [--cpus N] [--connections C] [--streams S] [--seconds S] [--protocol h1|h2|h3|all]"
                                 " | --serve PORT [--cpus N] [--tls] [--seconds S]\n");
            return 2;
        }
    }
    if (options.cpus < 1 || options.connections < 1 || options.streams < 1 || options.seconds < 1) {
        std::fprintf(stderr, "http_bench: --cpus, --connections, --streams and --seconds must be positive\n");
        return 2;
    }

    value_or_terminate(init_tls());
    value_or_terminate(make_tls());

    std::string threads = std::to_string(options.serve_port ? options.cpus : 2 * options.cpus);
    std::vector<char*> args{argv[0], const_cast<char*>("--threads"), threads.data(), nullptr};
    int status = reactor::Application::run(static_cast<int>(args.size() - 1), args.data(), [] {
        reactor::ShutdownOnScopeExit shutdown;
        if (options.serve_port) {
            serve();
        }
        else {
            for (bool tls: {false, true})
            {
                if (options.h1) {
                    run(1, tls);
                    if (options.cpus > 1) {
                        run(options.cpus, tls);
                    }
                }
                if (options.h2) {
                    run_h2(1, tls, 1, options.streams);
                    for (int streams: {1, 8}) {
                        run_h2(1, tls, options.connections, streams);
                        if (options.cpus > 1) {
                            run_h2(options.cpus, tls, options.connections, streams);
                        }
                    }
                }
            }
            if (options.h3) {
                run_h3(1, 1, options.streams);
                for (int streams: {1, 8}) {
                    run_h3(1, options.connections, streams);
                    if (options.cpus > 1) {
                        run_h3(options.cpus, options.connections, streams);
                    }
                }
            }
        }
        return 0;
    });

    std::error_code ec;
    std::filesystem::remove_all(cert_dir, ec);
    return status;
}
