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

#pragma once

// The transport the HRPC test programs run over (run_client_server.sh):
//
//   --transport tcp|h2|h2c|h3|quic   (default tcp)
//   --port N                    (default: the transport's own, 3145 for tcp)
//   --pki DIR                   the certificates of h2, h3 and quic: the
//                               server makes them there, the client trusts
//                               its CA
//
// The tests' sessions (session()) and the HTTP and QUIC tests' own servers
// and clients are made for that transport.

#include <memoria/hrpc/hrpc.hpp>

#include <memoria/core/error.hpp>

#include <cstdint>
#include <string>

namespace memoria {

struct TestTransport {
    std::string name{"tcp"};
    uint16_t port{3145};
    std::string pki;

    bool is_http() const noexcept {return name == "h2" || name == "h2c" || name == "h3";}
    bool is_quic() const noexcept {return name == "quic";}
    // The server makes certificates, the client trusts them.
    bool needs_pki() const noexcept {return name == "h2" || name == "h3" || name == "quic";}
};

const TestTransport& test_transport();

// Takes the options above out of argv (the rest goes to the reactor).
[[nodiscard]] Expected<void> parse_test_transport(int& argc, char** argv);

// Before the reactors start: OpenSSL, and on the server the certificates.
[[nodiscard]] Expected<void> init_test_transport(bool server);
void finish_test_transport(bool server) noexcept;

// What the tests' servers may set on their sessions.
struct TestSessionLimits {
    // The peer's calls a session runs at once (QUIC: max_concurrent_calls,
    // the call streams' credit).
    uint64_t max_concurrent_calls{hrpc::ProtocolConfigDefaults::MAX_CONCURRENT_CALLS};
};

// A server on 127.0.0.1 at test_transport().port (0: any port), or a session
// to it.
[[nodiscard]] Expected<PoolSharedPtr<hrpc::st::Server>> make_test_server(
    const PoolSharedPtr<hrpc::st::EndpointRepository>& endpoints, uint16_t port);
[[nodiscard]] Expected<PoolSharedPtr<hrpc::st::Server>> make_test_server(
    const PoolSharedPtr<hrpc::st::EndpointRepository>& endpoints, uint16_t port, const TestSessionLimits& limits);
[[nodiscard]] Expected<PoolSharedPtr<hrpc::st::Session>> open_test_session(
    const PoolSharedPtr<hrpc::st::EndpointRepository>& endpoints, uint16_t port);

// Ends what the server serves: Server::stop() with a drain of 2 s.
[[nodiscard]] Expected<void> stop_test_server(hrpc::st::Server& server);

// The port a client of the transport connects to (HTTP/3: the UDP port).
uint16_t test_server_port(hrpc::st::Server& server);

}

#ifdef MEMORIA_HRPC_TESTS_HTTP

#include <memoria/reactor/hrpc/http.hpp>

#include <memory>

namespace memoria {

// For an HTTP test_transport(): the HRPC server's configuration on
// 127.0.0.1:port (TLS and HTTP/3 as the transport needs), and a connection
// to it.
reactor::hrpc::HttpServerConfig test_http_server_config(uint16_t port);
[[nodiscard]] Expected<std::shared_ptr<reactor::hrpc::HttpConnection>> test_http_connect(uint16_t port);

}

#endif

#ifdef MEMORIA_HRPC_TESTS_QUIC

#include <memoria/reactor/hrpc/quic.hpp>

namespace memoria {

// The test certificates' TLS contexts for HRPC over QUIC (ALPN hrpc/1, or
// `alpn`): a server for localhost and a client that trusts the test CA.
std::shared_ptr<quic::TlsContext> test_quic_server_tls(std::vector<std::string> alpn = {});
std::shared_ptr<quic::TlsContext> test_quic_client_tls(std::vector<std::string> alpn = {});

// A server's configuration on 127.0.0.1:port, and a client's to it. The
// client's keeps its tickets and tokens in test_quic_resumption(), which all
// of them share: sessions resume TLS with tickets of earlier ones.
reactor::hrpc::QuicServerConfig test_quic_server_config(uint16_t port);
reactor::hrpc::QuicClientOptions test_quic_client_options(uint16_t port);
std::shared_ptr<quic::QuicResumptionStore> test_quic_resumption();

}

#endif
