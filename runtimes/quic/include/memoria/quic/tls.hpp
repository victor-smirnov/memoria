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

// The TLS core with OpenSSL 3.5 (docs/http-design.md, "TLS"; docs/hrpc-quic.md,
// "Refactor"): OpenSSL's initialization with its counting allocation hooks,
// the call guard, and TLS contexts. QUIC connections use it through
// libngtcp2_crypto_ossl; HttpLib's TLS streams over TCP (memoria/http/tls.hpp)
// use it with a BIO of their own.
//
// The rule that makes OpenSSL safe on fibers: an SSL call never suspends the
// fiber. OpenSSL reads and writes buffers of its caller (a TLS stream's
// through a BIO, a QUIC connection's through ngtcp2); the socket I/O, which
// may block the fiber, happens between SSL calls. Two things follow:
//
//  - OpenSSL's error queue is per thread, and every fiber of the reactor
//    shares it. SslCall clears it before each SSL call and takes what the
//    call left right after it, before anything can switch fibers, so one
//    connection never sees another's errors. SslCall checks that no switch
//    happened (the scheduler's switch count) and terminates if one did.
//  - A thread-local "current stream" set around the call is exact, so the
//    allocations OpenSSL makes through the process-wide hooks are charged to
//    the stream whose call made them.
//
// Initialization: init_tls() first thing in main(), before the reactors start
// (see there). TLS contexts are made at startup: they read certificate files,
// which blocks the thread.

#include <memoria/core/error.hpp>

#include <openssl/ssl.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::quic {

struct TlsInitOptions {
    // Count OpenSSL's allocations: process-wide (tls_alloc_stats()) and per
    // stream (TlsStreamStats). Costs a 16-byte header per block and a few
    // atomic adds per allocation.
    bool count_allocations{false};
};

// Initializes OpenSSL for the process: installs the counting allocation hooks
// if asked, then runs OPENSSL_init_ssl() with the configuration file, and
// libngtcp2_crypto_ossl's initialization (it fetches its ciphers once). Call it
// in main() before Application::run(): OpenSSL reads openssl.cnf and the FIPS
// flag files here, and refuses allocation hooks once it has allocated
// anything. A second call does nothing; a second call that asks for hooks the
// first did not install is ErrorCode::INVALID_ARGUMENT. ErrorCode::TLS if
// OpenSSL fails.
[[nodiscard]] Expected<void> init_tls(const TlsInitOptions& options = {});

bool tls_initialized() noexcept;

// OpenSSL's allocations in the whole process, when init_tls() counts them.
struct TlsAllocStats {
    uint64_t allocations{};
    uint64_t frees{};
    int64_t  live_bytes{};
    uint64_t foreign_thread{};      // made on a thread that is not a reactor thread
};
TlsAllocStats tls_alloc_stats() noexcept;

// The text of every entry in the calling thread's OpenSSL error queue, oldest
// first, joined by "; ". Empties the queue.
std::string take_openssl_errors();


struct TlsStreamStats {
    uint64_t socket_reads{};
    uint64_t socket_writes{};
    uint64_t bytes_in{};            // ciphertext
    uint64_t bytes_out{};
    uint64_t ssl_allocations{};     // made during this stream's SSL calls (counted hooks only)
    uint64_t ssl_allocated_bytes{};
    std::chrono::steady_clock::duration longest_flush{};
};


// Guards one SSL call (see the top of this file).
class SslCall {
    uint64_t switches_;
    TlsStreamStats* previous_;
public:
    // `charge`: where the call's OpenSSL allocations are counted, or nullptr.
    explicit SslCall(TlsStreamStats* charge) noexcept;
    ~SslCall() noexcept;

    SslCall(const SslCall&) = delete;
    SslCall& operator=(const SslCall&) = delete;

    // The error of a failed call: ErrorCode::TLS with SSL_get_error()'s kind,
    // the queue's entries and the verification result. Before the guard ends.
    Unexpected failure(SSL* ssl, int result, std::string_view what);

    // The queue's entries ("" if none), for a library that makes SSL calls
    // inside its own (ngtcp2's crypto callbacks). Empties the queue.
    std::string errors();

    // Terminates if the fiber was switched since the guard was made.
    void assert_no_switch() const noexcept;
};


enum class TlsVersion {TLS_1_2, TLS_1_3};

// A certificate chain and its private key, PEM files.
struct TlsCertificate {
    std::string chain_file;     // the leaf first, then the intermediates
    std::string key_file;
};

struct TlsServerConfig {
    TlsCertificate certificate;
    // More certificates by the server name a client sends (SNI): an exact
    // name or "*.example.com". A client that sends another name, or none,
    // gets `certificate`.
    std::map<std::string, TlsCertificate> by_server_name;
    // In the server's order of preference. A client that offers ALPN but
    // none of these gets the no_application_protocol alert; a client that
    // offers no ALPN gets the connection (as HTTP/1.1). A Server with HTTP/2
    // off (Http2Config::enabled) needs a context without "h2". A QUIC
    // endpoint's context offers the ALPN of its applications ("h3", ...).
    std::vector<std::string> alpn{"h2", "http/1.1"};
    TlsVersion min_version{TlsVersion::TLS_1_2};
    // Client certificates (mTLS; docs/hrpc-quic.md, "Security"): the trust
    // anchors, PEM, of the clients this context accepts. With a file every
    // client must present a certificate for client authentication that
    // chains to one of them; the handshake of one that does not fails with
    // TLS's alert: certificate_required (116) for none, unknown_ca (48) for
    // another issuer, certificate_expired (45), bad_certificate (42) or
    // unsupported_certificate (43) for one that is not for clients. Empty
    // (the default): no client certificate is asked for.
    std::string client_ca_file;
    // TLS 1.3 session tickets (stateless; docs/hrpc-quic.md, "0-RTT and
    // session tickets"). Their keys rotate every `ticket_rotation`: a ticket
    // is made with the current period's key and taken while that key is
    // current or the previous one, so it is good for at least one period and
    // at most two; its lifetime (hint) is two periods. The keys are derived
    // from a secret: a QUIC endpoint's (its router's, set_ticket_secret()),
    // or one the context makes at random for its other connections. 0: no
    // tickets.
    std::chrono::milliseconds ticket_rotation{std::chrono::hours(12)};
};

struct TlsClientConfig {
    // Trust anchors, PEM. Empty: the system's default CA file.
    std::string ca_file;
    bool verify_peer{true};
    std::vector<std::string> alpn{"http/1.1"};
    TlsVersion min_version{TlsVersion::TLS_1_2};
    // This client's certificate and key, for a server that requires one
    // (mTLS). Empty files: none is presented.
    TlsCertificate certificate;
};

// The certificate the peer of `ssl` presented, when this side verified it
// (SSL_get_verify_result() is X509_V_OK): who the peer is, for an
// application's authorization.
struct TlsPeerIdentity {
    std::string subject;                // RFC 2253: "CN=node-3,O=Memoria cluster"
    std::string issuer;
    // The subject alternative names: "DNS:node-3.cluster", "IP Address:10.0.0.5",
    // "URI:spiffe://cluster/node-3", "email:...".
    std::vector<std::string> names;
    std::string fingerprint;            // SHA-256 of the DER form, lowercase hex
};

// None when the peer presented no certificate or it did not verify. Does
// not switch; call it after the handshake.
std::optional<TlsPeerIdentity> tls_peer_identity(SSL* ssl);

// A server's choice among the protocols a client offers by ALPN, for one SSL
// object (a QUIC connection's): of the context's own list, in its order, the
// first protocol that the client offers and `select` accepts is taken.
// `select` runs inside OpenSSL's handshake, so it must not switch fibers, and
// it may run twice for one handshake (after a HelloRetryRequest). A client
// that offers nothing it accepts gets no_application_protocol.
struct TlsAlpnSelector {
    bool (*select)(void* arg, std::string_view protocol) noexcept{};
    void* arg{};
};

// Sets the selector of `ssl` (nullptr: none, the context's list alone). It
// must outlive the handshake; ssl's context is a server TlsContext's.
void set_alpn_selector(SSL* ssl, const TlsAlpnSelector* selector) noexcept;

// The secret a server's session tickets of `ssl` are keyed from, 32 bytes
// that outlive `ssl` (a QUIC router's: every CPU and every process with the
// same configured secret makes and takes the same tickets). nullptr: the
// context's own random secret.
using TlsTicketSecret = std::array<uint8_t, 32>;
void set_ticket_secret(SSL* ssl, const TlsTicketSecret* secret) noexcept;

// The ticket key of a rotation period, as the server's ticket callback uses
// it (tests, diagnostics): the period is the system clock's milliseconds
// since the epoch divided by the rotation's.
uint64_t tls_ticket_period(std::chrono::milliseconds rotation) noexcept;

// A client's: called with each session ticket the server sends on `ssl`
// (OpenSSL's new-session callback). It must not keep `session` (copy it with
// i2d_SSL_SESSION()) and must not switch fibers.
struct TlsSessionHook {
    void (*on_session)(void* arg, SSL_SESSION* session) noexcept{};
    void* arg{};
};

// Sets the hook of `ssl` (nullptr: none, tickets are dropped). It must
// outlive the connection; ssl's context is a client TlsContext's.
void set_session_hook(SSL* ssl, const TlsSessionHook* hook) noexcept;

// An SSL_CTX and what its callbacks need. One per configuration for the whole
// process: OpenSSL lets every thread make SSL objects from it.
class TlsContext {
public:
    struct Impl;        // tls.cpp; its OpenSSL callbacks use it
private:
    std::unique_ptr<Impl> impl_;

    explicit TlsContext(std::unique_ptr<Impl> impl) noexcept;
public:
    ~TlsContext() noexcept;
    TlsContext(const TlsContext&) = delete;
    TlsContext& operator=(const TlsContext&) = delete;

    // Reads the certificate and key files (blocking the thread). ErrorCode::TLS
    // for a file OpenSSL can't use or a key that doesn't match its
    // certificate; the message has OpenSSL's text and the file.
    [[nodiscard]] static Expected<std::shared_ptr<TlsContext>> server(const TlsServerConfig& config);
    [[nodiscard]] static Expected<std::shared_ptr<TlsContext>> client(const TlsClientConfig& config);

    bool is_server() const noexcept;
    SSL_CTX* get() const noexcept;
    // A server context that requires client certificates; a client context
    // that presents one.
    bool requires_client_certificate() const noexcept;
    bool has_certificate() const noexcept;
    // A client context's certificate, as a key for its tickets: the SHA-256
    // of the leaf's DER form in hex, "" without one. A ticket resumes the
    // identity it was made with, so a store keeps tickets apart by it.
    const std::string& certificate_id() const noexcept;
    // A server context's ticket rotation (0: no tickets).
    std::chrono::milliseconds ticket_rotation() const noexcept;
    // The configuration's ALPN protocols, in its order.
    const std::vector<std::string>& alpn() const noexcept;
};

}
