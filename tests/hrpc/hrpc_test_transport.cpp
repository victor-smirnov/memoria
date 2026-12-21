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

#include "hrpc_test_transport.hpp"

#include <memoria/reactor/hrpc/hrpc.hpp>

#ifdef MEMORIA_HRPC_TESTS_HTTP
// The HTTP tests' certificates (make_pki()). Not with Catch: the header has
// its own CHECK.
#include "../http/http_test_support.hpp"
#endif

#include <charconv>
#include <cstring>
#include <string_view>

namespace memoria {

namespace {

TestTransport transport_;

#ifdef MEMORIA_HRPC_TESTS_HTTP
const reactor::IPAddress LOCALHOST(127, 0, 0, 1);

std::shared_ptr<http::TlsContext> server_context(bool h3)
{
    http::TlsServerConfig sc;
    sc.certificate = {transport_.pki + "/localhost.pem", transport_.pki + "/localhost.key"};
    if (h3) {
        sc.alpn = {"h3"};
        sc.min_version = http::TlsVersion::TLS_1_3;
    }
    else {
        sc.alpn = {"h2"};
    }
    return value_or_terminate(http::TlsContext::server(sc));
}

std::shared_ptr<http::TlsContext> client_context(bool h3)
{
    http::TlsClientConfig cc;
    cc.ca_file = transport_.pki + "/ca.pem";
    if (h3) {
        cc.alpn = {"h3"};
        cc.min_version = http::TlsVersion::TLS_1_3;
    }
    else {
        cc.alpn = {"h2"};
    }
    return value_or_terminate(http::TlsContext::client(cc));
}
#endif

}

const TestTransport& test_transport() {
    return transport_;
}

Expected<void> parse_test_transport(int& argc, char** argv)
{
    bool port_given = false;
    int out = 1;
    for (int i = 1; i < argc; i++)
    {
        std::string_view arg = argv[i];
        auto value = [&]() -> Expected<std::string_view> {
            if (i + 1 >= argc) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "{} needs a value", arg);
            }
            return std::string_view(argv[++i]);
        };
        if (arg == "--transport") {
            LOGOS_TRY(auto v, value());
            if (v != "tcp" && v != "h2" && v != "h2c" && v != "h3" && v != "quic") {
                return make_error(ErrorCode::INVALID_ARGUMENT, "--transport {}: tcp, h2, h2c, h3 or quic", v);
            }
#ifndef MEMORIA_HRPC_TESTS_HTTP
            if (v != "tcp" && v != "quic") {
                return make_error(ErrorCode::UNSUPPORTED, "--transport {}: built without the HTTP library", v);
            }
#endif
#ifndef MEMORIA_HRPC_TESTS_QUIC
            if (v == "quic") {
                return make_error(ErrorCode::UNSUPPORTED, "--transport quic: built without the QUIC library", v);
            }
#endif
            transport_.name = std::string(v);
        }
        else if (arg == "--port") {
            LOGOS_TRY(auto v, value());
            uint16_t port{};
            auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), port);
            if (ec != std::errc() || ptr != v.data() + v.size()) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "--port {}: not a port", v);
            }
            transport_.port = port;
            port_given = true;
        }
        else if (arg == "--pki") {
            LOGOS_TRY(auto v, value());
            transport_.pki = std::string(v);
        }
        else {
            argv[out++] = argv[i];
        }
    }
    argc = out;
    argv[argc] = nullptr;

    if (!port_given) {
        transport_.port = transport_.name == "tcp" ? 3145 : transport_.name == "h2" ? 3146 : transport_.name == "h2c" ? 3147
                        : transport_.name == "h3" ? 3148 : 3149;
    }
    if (transport_.needs_pki() && transport_.pki.empty()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "--transport {} needs --pki DIR", transport_.name);
    }
    return {};
}

Expected<void> init_test_transport(bool server)
{
#ifdef MEMORIA_HRPC_TESTS_HTTP
    if (transport_.is_http() || transport_.is_quic()) {
        LOGOS_TRY_VOID(http::init_tls());
        if (server && !transport_.pki.empty()) {
            LOGOS_TRY_VOID(http::tests::make_pki(transport_.pki));
        }
    }
#else
    (void)server;
#endif
    return {};
}

void finish_test_transport(bool server) noexcept
{
#ifdef MEMORIA_HRPC_TESTS_HTTP
    if (server && (transport_.is_http() || transport_.is_quic()) && !transport_.pki.empty()) {
        http::tests::remove_pki();
    }
#else
    (void)server;
#endif
}

#ifdef MEMORIA_HRPC_TESTS_HTTP
reactor::hrpc::HttpServerConfig test_http_server_config(uint16_t port)
{
    reactor::hrpc::HttpServerConfig config;
    config.http.address = LOCALHOST;
    config.http.port = port;
    if (transport_.name == "h2") {
        config.http.tls = server_context(false);
    }
    else if (transport_.name == "h3") {
        config.http.http3.enabled = true;
        config.http.http3.tls = server_context(true);
        config.http.http3.retry = http::Http3Config::Retry::NEVER;
    }
    return config;
}

Expected<std::shared_ptr<reactor::hrpc::HttpConnection>> test_http_connect(uint16_t port)
{
    if (transport_.name == "h3") {
        http::Http3ClientConfig config;
        config.tls = client_context(true);
        config.server_name = "localhost";
        return reactor::hrpc::HttpConnection::connect_h3(LOCALHOST, port, std::move(config));
    }
    http::Http2ClientConfig config;
    if (transport_.name == "h2") {
        config.tls = client_context(false);
        config.server_name = "localhost";
    }
    return reactor::hrpc::HttpConnection::connect_h2(LOCALHOST, port, std::move(config));
}
#endif

#ifdef MEMORIA_HRPC_TESTS_QUIC
std::shared_ptr<quic::TlsContext> test_quic_server_tls(std::vector<std::string> alpn)
{
    quic::TlsServerConfig sc;
    sc.certificate = {transport_.pki + "/localhost.pem", transport_.pki + "/localhost.key"};
    sc.alpn = alpn.empty() ? std::vector<std::string>{std::string(reactor::hrpc::HRPC_QUIC_ALPN)} : std::move(alpn);
    sc.min_version = quic::TlsVersion::TLS_1_3;
    return value_or_terminate(quic::TlsContext::server(sc));
}

std::shared_ptr<quic::TlsContext> test_quic_client_tls(std::vector<std::string> alpn)
{
    quic::TlsClientConfig cc;
    cc.ca_file = transport_.pki + "/ca.pem";
    cc.alpn = alpn.empty() ? std::vector<std::string>{std::string(reactor::hrpc::HRPC_QUIC_ALPN)} : std::move(alpn);
    cc.min_version = quic::TlsVersion::TLS_1_3;
    return value_or_terminate(quic::TlsContext::client(cc));
}

reactor::hrpc::QuicServerConfig test_quic_server_config(uint16_t port)
{
    reactor::hrpc::QuicServerConfig config;
    config.quic.address = reactor::IPAddress(127, 0, 0, 1);
    config.quic.port = port;
    config.quic.tls = test_quic_server_tls();
    config.quic.retry = quic::QuicConfig::Retry::NEVER;
    return config;
}

std::shared_ptr<quic::QuicResumptionStore> test_quic_resumption()
{
    static auto store = quic::QuicResumptionStore::make();
    return store;
}

reactor::hrpc::QuicClientOptions test_quic_client_options(uint16_t port)
{
    reactor::hrpc::QuicClientOptions options;
    options.address = reactor::IPAddress(127, 0, 0, 1);
    options.port = port;
    options.quic.tls = test_quic_client_tls();
    options.quic.server_name = "localhost";
    // The suites run with resumption on: every session after the first to
    // a server resumes TLS with a ticket of an earlier one.
    options.quic.resumption = test_quic_resumption();
    return options;
}
#endif

Expected<PoolSharedPtr<hrpc::st::Server>> make_test_server(
    const PoolSharedPtr<hrpc::st::EndpointRepository>& endpoints, uint16_t port)
{
    return make_test_server(endpoints, port, TestSessionLimits{});
}

Expected<PoolSharedPtr<hrpc::st::Server>> make_test_server(
    const PoolSharedPtr<hrpc::st::EndpointRepository>& endpoints, uint16_t port, const TestSessionLimits& limits)
{
#ifdef MEMORIA_HRPC_TESTS_QUIC
    if (transport_.is_quic()) {
        auto config = test_quic_server_config(port);
        config.session.max_concurrent_calls = limits.max_concurrent_calls;
        LOGOS_TRY(auto server, reactor::hrpc::make_quic_server(std::move(config), endpoints));
        return PoolSharedPtr<hrpc::st::Server>(server);
    }
#endif
#ifdef MEMORIA_HRPC_TESTS_HTTP
    if (transport_.is_http()) {
        auto config = test_http_server_config(port);
        config.session.max_concurrent_calls = limits.max_concurrent_calls;
        LOGOS_TRY(auto server, reactor::hrpc::make_http_server(std::move(config), endpoints));
        return PoolSharedPtr<hrpc::st::Server>(server);
    }
#endif
    auto config = hrpc::TCPServerSocketConfig::of_host("127.0.0.1", port);
    config.set_max_concurrent_calls(limits.max_concurrent_calls);
    LOGOS_TRY(auto server, reactor::hrpc::make_tcp_server(config, endpoints));
    return PoolSharedPtr<hrpc::st::Server>(server);
}

Expected<PoolSharedPtr<hrpc::st::Session>> open_test_session(
    const PoolSharedPtr<hrpc::st::EndpointRepository>& endpoints, uint16_t port)
{
#ifdef MEMORIA_HRPC_TESTS_QUIC
    if (transport_.is_quic()) {
        return reactor::hrpc::open_quic_session(test_quic_client_options(port), endpoints);
    }
#endif
#ifdef MEMORIA_HRPC_TESTS_HTTP
    if (transport_.is_http()) {
        LOGOS_TRY(auto connection, test_http_connect(port));
        return reactor::hrpc::open_http_session(std::move(connection), endpoints);
    }
#endif
    return reactor::hrpc::open_tcp_session(hrpc::TCPClientSocketConfig::of_host("127.0.0.1", port), endpoints);
}

Expected<void> stop_test_server(hrpc::st::Server& server)
{
    return server.stop(std::chrono::milliseconds(2'000));
}

uint16_t test_server_port(hrpc::st::Server& server)
{
#ifdef MEMORIA_HRPC_TESTS_HTTP
    if (auto* http = dynamic_cast<reactor::hrpc::HttpServer*>(&server)) {
        return transport_.name == "h3" ? http->h3_port() : http->port();
    }
#endif
#ifdef MEMORIA_HRPC_TESTS_QUIC
    if (auto* q = dynamic_cast<reactor::hrpc::QuicServer*>(&server)) {
        return q->port();
    }
#endif
    if (auto* tcp = dynamic_cast<reactor::hrpc::TCPServer*>(&server)) {
        return tcp->port();
    }
    return 0;
}

}
