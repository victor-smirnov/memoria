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

// HRPC over QUIC between cluster peers with mTLS (docs/hrpc-quic.md,
// "Security", decision 6, step 10): a port whose TLS context requires client
// certificates from the cluster's CA, the peer's verified identity on the
// session on both sides and in peer(), the refusals of a client without a
// certificate, with one from another CA and with an expired one, and a public
// port without client certificates beside the cluster port in one process.
// The certificates are made when the tests start, in a temporary directory
// that is removed after them.

#include "hrpc_tests_common.hpp"
#include "hrpc_test_transport.hpp"

#include <memoria/hrpc/hrpc_impl_session.hpp>
#include <memoria/reactor/hrpc/quic.hpp>
#include <memoria/reactor/reactor.hpp>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::hrpc;
using namespace std::chrono_literals;

using memoria::reactor::hrpc::QuicServer;
using memoria::reactor::hrpc::QuicServerConfig;
using memoria::reactor::hrpc::QuicClientOptions;

namespace {

constexpr UID256 WHOAMI = UID256{301ull, 302ull, 303ull, 304ull};

bool skip_unless_quic() {
    return !test_transport().is_quic();
}

// ---------------------------------------------------------------- certificates

using KeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using CertPtr = std::unique_ptr<X509, decltype(&X509_free)>;

void add_ext(X509* cert, X509* issuer, int nid, const char* value)
{
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, issuer, cert, nullptr, nullptr, 0);
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);
    REQUIRE(ext);
    X509_add_ext(cert, ext, -1);
    X509_EXTENSION_free(ext);
}

KeyPtr make_key()
{
    KeyPtr key(EVP_EC_gen("P-256"), EVP_PKEY_free);
    REQUIRE(key);
    return key;
}

struct CertSpec {
    std::string cn;
    const char* san{nullptr};           // a leaf's
    const char* usage{nullptr};         // extended key usage, a leaf's
    long not_before{-3600};             // seconds from now
    long not_after{3600L * 24};
    bool ca{false};
    long serial{1};
};

CertPtr make_cert(const CertSpec& spec, EVP_PKEY* key, X509* issuer, EVP_PKEY* issuer_key)
{
    CertPtr cert(X509_new(), X509_free);
    X509* x = cert.get();
    X509_set_version(x, X509_VERSION_3);
    ASN1_INTEGER_set(X509_get_serialNumber(x), spec.serial);
    X509_gmtime_adj(X509_getm_notBefore(x), spec.not_before);
    X509_gmtime_adj(X509_getm_notAfter(x), spec.not_after);
    X509_set_pubkey(x, key);
    X509_NAME* name = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(name, "O", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("Memoria cluster"), -1, -1, 0);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(spec.cn.c_str()), -1, -1, 0);
    X509_set_issuer_name(x, issuer ? X509_get_subject_name(issuer) : name);
    X509* iss = issuer ? issuer : x;
    if (spec.ca) {
        add_ext(x, iss, NID_basic_constraints, "critical,CA:TRUE");
        add_ext(x, iss, NID_key_usage, "critical,keyCertSign,cRLSign");
    }
    else {
        add_ext(x, iss, NID_basic_constraints, "critical,CA:FALSE");
        add_ext(x, iss, NID_key_usage, "critical,digitalSignature");
        if (spec.usage) {
            add_ext(x, iss, NID_ext_key_usage, spec.usage);
        }
        if (spec.san) {
            add_ext(x, iss, NID_subject_alt_name, spec.san);
        }
    }
    REQUIRE(X509_sign(x, issuer_key, EVP_sha256()) != 0);
    return cert;
}

void write_cert(const std::string& path, X509* cert)
{
    FILE* f = std::fopen(path.c_str(), "w");
    REQUIRE(f);
    int ok = PEM_write_X509(f, cert);
    std::fclose(f);
    REQUIRE(ok);
}

void write_key(const std::string& path, EVP_PKEY* key)
{
    FILE* f = std::fopen(path.c_str(), "w");
    REQUIRE(f);
    int ok = PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr);
    std::fclose(f);
    REQUIRE(ok);
}

std::string sha256_hex(X509* cert)
{
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned size = 0;
    REQUIRE(X509_digest(cert, EVP_sha256(), md, &size) == 1);
    std::string text;
    for (unsigned c = 0; c < size; c++) {
        text += fmt::format("{:02x}", md[c]);
    }
    return text;
}

// The cluster's CA and its nodes, another CA, and the bad certificates.
struct ClusterPki {
    std::string dir;
    std::string cluster_ca;         // trust anchors of the cluster
    std::string other_ca;
    quic::TlsCertificate node1;     // the server: DNS:node-1.cluster, IP:127.0.0.1
    quic::TlsCertificate node3;     // a client: DNS:node-3.cluster, URI:spiffe://memoria/node-3
    quic::TlsCertificate stranger;  // a client from other_ca
    quic::TlsCertificate expired;   // a client of the cluster CA, expired an hour ago
    quic::TlsCertificate server_only;   // a client of the cluster CA for serverAuth only
    std::string node1_fingerprint;
    std::string node3_fingerprint;

    ClusterPki()
    {
        const char* tmp = std::getenv("TMPDIR");
        std::string pattern = std::string(tmp && *tmp ? tmp : "/tmp") + "/memoria-hrpc-mtls-XXXXXX";
        std::vector<char> buf(pattern.begin(), pattern.end());
        buf.push_back('\0');
        REQUIRE(::mkdtemp(buf.data()));
        dir = buf.data();
        std::string d = dir + "/";

        KeyPtr ca_key = make_key();
        CertPtr ca = make_cert({.cn = "Memoria cluster CA", .ca = true, .serial = 1}, ca_key.get(), nullptr, ca_key.get());
        KeyPtr other_key = make_key();
        CertPtr other = make_cert({.cn = "Another CA", .ca = true, .serial = 2}, other_key.get(), nullptr, other_key.get());

        auto leaf = [&](const CertSpec& spec, X509* issuer, EVP_PKEY* issuer_key, const std::string& base,
                        std::string* fingerprint = nullptr) {
            KeyPtr key = make_key();
            CertPtr cert = make_cert(spec, key.get(), issuer, issuer_key);
            write_cert(d + base + ".pem", cert.get());
            write_key(d + base + ".key", key.get());
            if (fingerprint) {
                *fingerprint = sha256_hex(cert.get());
            }
            return quic::TlsCertificate{d + base + ".pem", d + base + ".key"};
        };

        cluster_ca = d + "cluster-ca.pem";
        other_ca = d + "other-ca.pem";
        write_cert(cluster_ca, ca.get());
        write_cert(other_ca, other.get());
        node1 = leaf({.cn = "node-1", .san = "DNS:node-1.cluster,IP:127.0.0.1", .usage = "serverAuth,clientAuth", .serial = 10},
                     ca.get(), ca_key.get(), "node-1", &node1_fingerprint);
        node3 = leaf({.cn = "node-3", .san = "DNS:node-3.cluster,URI:spiffe://memoria/node-3", .usage = "serverAuth,clientAuth",
                      .serial = 11}, ca.get(), ca_key.get(), "node-3", &node3_fingerprint);
        stranger = leaf({.cn = "stranger", .san = "DNS:stranger.example", .usage = "clientAuth", .serial = 12},
                        other.get(), other_key.get(), "stranger");
        expired = leaf({.cn = "node-old", .san = "DNS:node-old.cluster", .usage = "clientAuth",
                        .not_before = -3600L * 48, .not_after = -3600, .serial = 13}, ca.get(), ca_key.get(), "expired");
        server_only = leaf({.cn = "node-web", .san = "DNS:node-web.cluster", .usage = "serverAuth", .serial = 14},
                           ca.get(), ca_key.get(), "server-only");
        ERR_clear_error();
    }

    ~ClusterPki()
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

const ClusterPki& pki()
{
    static ClusterPki instance;
    return instance;
}

// ---------------------------------------------------------------- servers and clients

// What a handler saw of its caller.
struct Seen {
    bool identity{false};
    std::string name;
    std::string subject;
    std::string fingerprint;
    std::vector<std::string> names;
};
Seen seen;

// Returns the caller's name as the server's session knows it ("" without one).
Expected<Response> whoami_handler(ContextPtr ctx)
{
    auto id = ctx->session()->peer_identity();
    seen = {};
    seen.identity = id.has_value();
    if (id) {
        seen.name = id->display_name();
        seen.subject = id->subject;
        seen.fingerprint = id->fingerprint;
        seen.names = id->names;
    }
    return Response::ok(format_u8("{}", seen.name));
}

std::shared_ptr<quic::TlsContext> cluster_server_tls()
{
    quic::TlsServerConfig sc;
    sc.certificate = pki().node1;
    sc.alpn = {std::string(reactor::hrpc::HRPC_QUIC_ALPN)};
    sc.min_version = quic::TlsVersion::TLS_1_3;
    sc.client_ca_file = pki().cluster_ca;
    return require_value(quic::TlsContext::server(sc));
}

std::shared_ptr<quic::TlsContext> client_tls(const std::string& ca_file, const quic::TlsCertificate& cert = {})
{
    quic::TlsClientConfig cc;
    cc.ca_file = ca_file;
    cc.alpn = {std::string(reactor::hrpc::HRPC_QUIC_ALPN)};
    cc.min_version = quic::TlsVersion::TLS_1_3;
    cc.certificate = cert;
    return require_value(quic::TlsContext::client(cc));
}

std::string code_of(const Expected<void>& r) {
    return r ? std::string("ok") : std::string(to_string(error_code(r.error())));
}

struct Server {
    PoolSharedPtr<QuicServer> server;
    std::vector<PoolSharedPtr<st::Session>> sessions;
    std::vector<std::string> results;
    std::vector<fibers::fiber> loops;
    fibers::fiber acceptor;

    explicit Server(std::shared_ptr<quic::TlsContext> tls, std::string secret = {})
    {
        auto endpoints = st::EndpointRepository::make();
        endpoints->add_handler(WHOAMI, whoami_handler);
        QuicServerConfig config;
        config.quic.address = reactor::IPAddress(127, 0, 0, 1);
        config.quic.port = 0;
        config.quic.tls = std::move(tls);
        config.quic.retry = quic::QuicConfig::Retry::NEVER;
        config.secret = std::move(secret);
        server = require_value(reactor::hrpc::make_quic_server(std::move(config), endpoints));
        require_value(server->listen());
        acceptor = fibers::fiber([this] {
            while (true) {
                auto session = server->new_session();
                if (!session) {
                    break;
                }
                sessions.push_back(*session);
                loops.emplace_back([this, s = *session] {
                    results.push_back(code_of(s->handle_messages()));
                });
            }
        });
    }

    ~Server()
    {
        if (acceptor.joinable()) {
            (void)server->stop(500ms);
            (void)acceptor.join();
            for (auto& l: loops) {
                if (l.joinable()) {
                    (void)l.join();
                }
            }
        }
    }

    uint16_t port() const {return server->port();}
};

QuicClientOptions client_options(uint16_t port, std::shared_ptr<quic::TlsContext> tls, std::string server_name)
{
    QuicClientOptions o;
    o.address = reactor::IPAddress(127, 0, 0, 1);
    o.port = port;
    o.quic.tls = std::move(tls);
    o.quic.server_name = std::move(server_name);
    o.quic.handshake_timeout = 3'000ms;
    return o;
}

struct Client {
    PoolSharedPtr<st::Session> session;
    fibers::fiber loop;
    std::string result;
    std::string error;
    bool ended{false};

    explicit Client(PoolSharedPtr<st::Session> s): session(std::move(s))
    {
        loop = fibers::fiber([this] {
            auto r = session->handle_messages();
            result = code_of(r);
            if (!r) {
                error = to_string(r.error());
            }
            ended = true;
        });
    }

    ~Client()
    {
        if (loop.joinable()) {
            (void)session->close();
            (void)loop.join();
        }
    }
};

std::string peer_of(const PoolSharedPtr<st::Session>& s) {
    return std::string(dynamic_cast<st::HRPCSessionImpl&>(*s).peer());
}

bool contains(std::string_view text, std::string_view part) {
    return text.find(part) != std::string_view::npos;
}

template <typename Pred>
bool eventually(Pred pred, std::chrono::milliseconds timeout = 3s)
{
    auto until = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= until) {
            return false;
        }
        fibers::this_fiber::sleep_for(5ms);
    }
    return true;
}

}


TEST_CASE( "QUIC mTLS: a cluster peer's identity reaches the handler, and each side knows the other", "[mtls]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    Server server(cluster_server_tls());
    auto tls = client_tls(pki().cluster_ca, pki().node3);
    CHECK(tls->has_certificate());
    CHECK(server.server.get());

    Client client(require_value(reactor::hrpc::open_quic_session(
        client_options(server.port(), tls, "node-1.cluster"), st::EndpointRepository::make())));

    auto rs = require_value(require_value(client.session->call(WHOAMI, Request::make()))->wait());
    CHECK(rs.result().value().as_str().value() == "node-3.cluster");

    // The handler's view: the client's certificate.
    CHECK(seen.identity);
    CHECK(seen.name == "node-3.cluster");
    CHECK(seen.subject == "CN=node-3,O=Memoria cluster");
    CHECK(seen.names == std::vector<std::string>{"DNS:node-3.cluster", "URI:spiffe://memoria/node-3"});
    CHECK(seen.fingerprint == pki().node3_fingerprint);
    CHECK(seen.fingerprint.size() == 64);

    // The server's session names the client in its messages.
    REQUIRE(server.sessions.size() == 1);
    auto server_id = server.sessions[0]->peer_identity();
    REQUIRE(server_id.has_value());
    CHECK(server_id->name_of("URI") == "spiffe://memoria/node-3");
    CHECK(contains(peer_of(server.sessions[0]), " node-3.cluster"));
    CHECK(contains(peer_of(server.sessions[0]), "quic 127.0.0.1:"));

    // The client's: the server's certificate.
    auto client_id = client.session->peer_identity();
    REQUIRE(client_id.has_value());
    CHECK(client_id->display_name() == "node-1.cluster");
    CHECK(client_id->fingerprint == pki().node1_fingerprint);
    CHECK(client_id->name_of("IP Address") == "127.0.0.1");
    CHECK(client_id->issuer == "CN=Memoria cluster CA,O=Memoria cluster");
    CHECK(peer_of(client.session) == fmt::format("quic 127.0.0.1:{} node-1.cluster", server.port()));
}


TEST_CASE( "QUIC mTLS: a client without a certificate is refused with certificate_required", "[mtls]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    Server server(cluster_server_tls());
    auto tls = client_tls(pki().cluster_ca);
    CHECK(!tls->has_certificate());

    // Waiting for the server's confirmation: the connect fails.
    auto options = client_options(server.port(), tls, "node-1.cluster");
    options.quic.wait_confirmed = true;
    auto refused = reactor::hrpc::open_quic_session(options, st::EndpointRepository::make());
    REQUIRE(!refused);
    INFO(to_string(refused.error()));
    CHECK(error_code(refused.error()) == ErrorCode::TLS);
    CHECK(contains(to_string(refused.error()), "alert 116"));

    // Without waiting (a client without a certificate does not, by default)
    // the client's side completes first; the session then ends with TLS.
    auto opened = reactor::hrpc::open_quic_session(client_options(server.port(), tls, "node-1.cluster"),
                                                   st::EndpointRepository::make());
    if (opened) {
        Client client(*opened);
        auto call = client.session->call(WHOAMI, Request::make());
        if (call) {
            auto rs = (*call)->wait();
            CHECK(!rs);
        }
        CHECK(eventually([&] { return client.ended; }));
        INFO(client.error);
        CHECK(client.result == "TLS");
        CHECK(contains(client.error, "alert 116"));
    }
    else {
        CHECK(error_code(opened.error()) == ErrorCode::TLS);
    }
    CHECK(server.sessions.empty());
    CHECK(server.server->stats().tls_failures >= 2);
}


TEST_CASE( "QUIC mTLS: certificates of another CA, expired, or not for clients are refused", "[mtls]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    Server server(cluster_server_tls());
    struct Case {
        const char* what;
        quic::TlsCertificate cert;
        const char* alert;
    };
    std::vector<Case> cases{
        {"another CA", pki().stranger, "alert 48"},          // unknown_ca
        {"expired", pki().expired, "alert 45"},              // certificate_expired
        {"serverAuth only", pki().server_only, "alert 43"},  // unsupported_certificate
    };
    for (auto& c: cases)
    {
        auto tls = client_tls(pki().cluster_ca, c.cert);
        auto refused = reactor::hrpc::open_quic_session(client_options(server.port(), tls, "node-1.cluster"),
                                                        st::EndpointRepository::make());
        INFO(c.what);
        REQUIRE(!refused);
        INFO(to_string(refused.error()));
        CHECK(error_code(refused.error()) == ErrorCode::TLS);
        CHECK(contains(to_string(refused.error()), c.alert));
    }
    CHECK(server.sessions.empty());
    CHECK(server.server->stats().tls_failures >= cases.size());
}


TEST_CASE( "QUIC mTLS: a public port without client certificates beside the cluster port", "[mtls]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    Server cluster(cluster_server_tls());
    quic::TlsServerConfig sc;
    sc.certificate = pki().node1;
    sc.alpn = {std::string(reactor::hrpc::HRPC_QUIC_ALPN)};
    sc.min_version = quic::TlsVersion::TLS_1_3;
    auto public_tls = require_value(quic::TlsContext::server(sc));
    CHECK(!public_tls->requires_client_certificate());
    Server open_port(public_tls);
    CHECK(cluster.port() != open_port.port());

    auto anonymous = client_tls(pki().cluster_ca);
    auto member = client_tls(pki().cluster_ca, pki().node3);

    // Anyone on the public port: no identity on the server's side.
    {
        Client client(require_value(reactor::hrpc::open_quic_session(
            client_options(open_port.port(), anonymous, "node-1.cluster"), st::EndpointRepository::make())));
        auto rs = require_value(require_value(client.session->call(WHOAMI, Request::make()))->wait());
        CHECK(rs.result().value().as_str().value() == "");
        CHECK(!seen.identity);
        REQUIRE(open_port.sessions.size() == 1);
        CHECK(!open_port.sessions[0]->peer_identity());
        CHECK(peer_of(open_port.sessions[0]).find(' ', 5) == std::string::npos);
        // The client still knows the server.
        CHECK(client.session->peer_identity().has_value());
    }
    // A cluster member on the public port: its certificate is not asked for.
    {
        Client client(require_value(reactor::hrpc::open_quic_session(
            client_options(open_port.port(), member, "node-1.cluster"), st::EndpointRepository::make())));
        auto rs = require_value(require_value(client.session->call(WHOAMI, Request::make()))->wait());
        CHECK(rs.result().value().as_str().value() == "");
    }
    // The cluster port: the member gets in, the anonymous client does not.
    {
        Client client(require_value(reactor::hrpc::open_quic_session(
            client_options(cluster.port(), member, "node-1.cluster"), st::EndpointRepository::make())));
        auto rs = require_value(require_value(client.session->call(WHOAMI, Request::make()))->wait());
        CHECK(rs.result().value().as_str().value() == "node-3.cluster");
    }
    auto options = client_options(cluster.port(), anonymous, "node-1.cluster");
    options.quic.wait_confirmed = true;
    auto refused = reactor::hrpc::open_quic_session(options, st::EndpointRepository::make());
    REQUIRE(!refused);
    CHECK(error_code(refused.error()) == ErrorCode::TLS);
    CHECK(cluster.sessions.size() == 1);
    CHECK(open_port.sessions.size() == 2);
}


// Step 12: a ticket carries the client's verified certificate, and a context
// binds its sessions to what it checks of clients (the session ID context),
// so a ticket of the public port lets no one past the cluster port's
// certificate check, though both ports share a secret here.
TEST_CASE( "QUIC mTLS: a resumed session keeps the client's identity; a public port's ticket does not open the cluster port", "[mtls]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    const std::string secret = "memoria mtls resumption secret 0123456789";
    Server cluster(cluster_server_tls(), secret);
    quic::TlsServerConfig sc;
    sc.certificate = pki().node1;
    sc.alpn = {std::string(reactor::hrpc::HRPC_QUIC_ALPN)};
    sc.min_version = quic::TlsVersion::TLS_1_3;
    Server open_port(require_value(quic::TlsContext::server(sc)), secret);

    auto store = quic::QuicResumptionStore::make();
    auto member = client_tls(pki().cluster_ca, pki().node3);
    CHECK(member->certificate_id() == pki().node3_fingerprint);
    for (int i = 0; i < 2; i++)
    {
        auto options = client_options(cluster.port(), member, "node-1.cluster");
        options.quic.resumption = store;
        Client client(require_value(reactor::hrpc::open_quic_session(options, st::EndpointRepository::make())));
        auto rs = require_value(require_value(client.session->call(WHOAMI, Request::make()))->wait());
        CHECK(rs.result().value().as_str().value() == "node-3.cluster");
        auto st = reactor::hrpc::quic_session_stats(client.session).value();
        CHECK(st.tls_resumed == (i == 1));
        // Resumed, the handler still knows who calls, and the client whom.
        CHECK(seen.fingerprint == pki().node3_fingerprint);
        REQUIRE(client.session->peer_identity().has_value());
        CHECK(client.session->peer_identity()->fingerprint == pki().node1_fingerprint);
    }
    CHECK(cluster.server->stats().resumed_handshakes == 1);

    // An anonymous client's ticket of the public port, moved by hand to the
    // cluster port's key: offered there, it does not resume (its session ID
    // context is the public port's), so the server asks for a certificate.
    auto anonymous = client_tls(pki().cluster_ca);
    {
        auto options = client_options(open_port.port(), anonymous, "node-1.cluster");
        options.quic.resumption = store;
        Client client(require_value(reactor::hrpc::open_quic_session(options, st::EndpointRepository::make())));
        require_value(require_value(client.session->call(WHOAMI, Request::make()))->wait());
    }
    auto ticket = store->take_ticket(quic::QuicResumptionStore::key("node-1.cluster", open_port.port(), ""));
    REQUIRE(ticket.has_value());
    store->add_ticket(quic::QuicResumptionStore::key("node-1.cluster", cluster.port(), ""), std::move(*ticket));
    auto taken = store->stats().tickets_taken;
    auto options = client_options(cluster.port(), anonymous, "node-1.cluster");
    options.quic.resumption = store;
    options.quic.wait_confirmed = true;
    auto refused = reactor::hrpc::open_quic_session(options, st::EndpointRepository::make());
    REQUIRE(!refused);
    CHECK(store->stats().tickets_taken == taken + 1);
    CHECK(error_code(refused.error()) == ErrorCode::TLS);
    CHECK(contains(to_string(refused.error()), "alert 116"));
    CHECK(cluster.server->stats().resumed_handshakes == 1);
}
