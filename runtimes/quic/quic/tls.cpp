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

#include <memoria/quic/tls.hpp>

#include <ngtcp2/ngtcp2_crypto_ossl.h>

#include <memoria/fibers/scheduler.hpp>

#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <utility>

namespace memoria::quic {

// ---------------------------------------------------------------- init, allocation hooks

namespace {

std::atomic<bool> initialized_{false};
bool counting_{false};
int alpn_index_{-1};
// SSL ex data: a server's ticket secret, a client's session hook; SSL_CTX
// ex data: the context's Impl.
int ticket_index_{-1};
int session_index_{-1};
int context_index_{-1};

std::atomic<uint64_t> allocations_{};
std::atomic<uint64_t> frees_{};
std::atomic<int64_t>  live_bytes_{};
std::atomic<uint64_t> foreign_thread_{};

// The stream whose SSL call runs on this thread (SslCall sets it).
thread_local TlsStreamStats* charge_to_ = nullptr;

// A block keeps its size in a header, for free() and realloc().
constexpr std::size_t HEADER = 16;

void count_alloc(std::size_t size) noexcept
{
    allocations_.fetch_add(1, std::memory_order_relaxed);
    live_bytes_.fetch_add(static_cast<int64_t>(size), std::memory_order_relaxed);
    if (!fibers::Scheduler::current_if_any()) {
        foreign_thread_.fetch_add(1, std::memory_order_relaxed);
    }
    if (TlsStreamStats* stats = charge_to_) {
        stats->ssl_allocations++;
        stats->ssl_allocated_bytes += size;
    }
}

void* ossl_malloc(std::size_t size, const char*, int)
{
    auto* p = static_cast<std::byte*>(std::malloc(size + HEADER));
    if (!p) {
        return nullptr;
    }
    std::memcpy(p, &size, sizeof(size));
    count_alloc(size);
    return p + HEADER;
}

void ossl_free(void* ptr, const char*, int)
{
    if (!ptr) {
        return;
    }
    auto* p = static_cast<std::byte*>(ptr) - HEADER;
    std::size_t size;
    std::memcpy(&size, p, sizeof(size));
    frees_.fetch_add(1, std::memory_order_relaxed);
    live_bytes_.fetch_sub(static_cast<int64_t>(size), std::memory_order_relaxed);
    std::free(p);
}

void* ossl_realloc(void* ptr, std::size_t size, const char* file, int line)
{
    if (!ptr) {
        return ossl_malloc(size, file, line);
    }
    if (size == 0) {
        ossl_free(ptr, file, line);
        return nullptr;
    }
    auto* old = static_cast<std::byte*>(ptr) - HEADER;
    std::size_t old_size;
    std::memcpy(&old_size, old, sizeof(old_size));
    auto* p = static_cast<std::byte*>(std::realloc(old, size + HEADER));
    if (!p) {
        return nullptr;
    }
    std::memcpy(p, &size, sizeof(size));
    frees_.fetch_add(1, std::memory_order_relaxed);
    live_bytes_.fetch_sub(static_cast<int64_t>(old_size), std::memory_order_relaxed);
    count_alloc(size);
    return p + HEADER;
}

}

Expected<void> init_tls(const TlsInitOptions& options)
{
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);

    if (initialized_.load()) {
        if (options.count_allocations && !counting_) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "init_tls(): OpenSSL is initialized without the counting allocation hooks");
        }
        return {};
    }

    if (options.count_allocations) {
        if (CRYPTO_set_mem_functions(ossl_malloc, ossl_realloc, ossl_free) != 1) {
            return make_error(ErrorCode::TLS, "OpenSSL refused the allocation hooks: it has allocated already "
                                              "(init_tls() must run before anything else uses OpenSSL)");
        }
        counting_ = true;
    }

    if (OPENSSL_init_ssl(OPENSSL_INIT_LOAD_CONFIG, nullptr) != 1) {
        return make_error(ErrorCode::TLS, "OPENSSL_init_ssl failed: {}", take_openssl_errors());
    }
    // QUIC: libngtcp2_crypto_ossl fetches its ciphers into globals once.
    if (ngtcp2_crypto_ossl_init() != 0) {
        return make_error(ErrorCode::TLS, "ngtcp2_crypto_ossl_init failed: {}", take_openssl_errors());
    }

    // A QUIC connection's ALPN selector (set_alpn_selector()).
    alpn_index_ = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    ticket_index_ = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    session_index_ = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    context_index_ = SSL_CTX_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    if (alpn_index_ < 0 || ticket_index_ < 0 || session_index_ < 0 || context_index_ < 0) {
        return make_error(ErrorCode::TLS, "SSL_get_ex_new_index failed: {}", take_openssl_errors());
    }

    ERR_clear_error();
    initialized_ = true;
    return {};
}

bool tls_initialized() noexcept {
    return initialized_.load();
}

TlsAllocStats tls_alloc_stats() noexcept
{
    return TlsAllocStats{
        allocations_.load(std::memory_order_relaxed),
        frees_.load(std::memory_order_relaxed),
        live_bytes_.load(std::memory_order_relaxed),
        foreign_thread_.load(std::memory_order_relaxed),
    };
}

std::string take_openssl_errors()
{
    std::string text;
    const char* file{};
    int line{};
    const char* func{};
    const char* data{};
    int flags{};
    while (unsigned long code = ERR_get_error_all(&file, &line, &func, &data, &flags))
    {
        char buf[256];
        ERR_error_string_n(code, buf, sizeof(buf));
        if (!text.empty()) {
            text += "; ";
        }
        text += buf;
        if (data && (flags & ERR_TXT_STRING) && *data) {
            text += " (";
            text += data;
            text += ")";
        }
    }
    return text;
}


// ---------------------------------------------------------------- SslCall

namespace {

uint64_t switch_count() noexcept
{
    fibers::Scheduler* s = fibers::Scheduler::current_if_any();
    return s ? s->stats().switches : 0;
}

const char* ssl_error_kind(int kind)
{
    switch (kind) {
        case SSL_ERROR_NONE:             return "none";
        case SSL_ERROR_SSL:              return "protocol error";
        case SSL_ERROR_WANT_READ:        return "want read";
        case SSL_ERROR_WANT_WRITE:       return "want write";
        case SSL_ERROR_SYSCALL:          return "unexpected end of input";
        case SSL_ERROR_ZERO_RETURN:      return "closed";
        default:                         return "other";
    }
}

}

SslCall::SslCall(TlsStreamStats* charge) noexcept:
    switches_(switch_count()),
    previous_(std::exchange(charge_to_, charge))
{
    ERR_clear_error();
}

SslCall::~SslCall() noexcept
{
    assert_no_switch();
    charge_to_ = previous_;
}

void SslCall::assert_no_switch() const noexcept
{
    if (switch_count() != switches_) {
        panic("an SSL call was interrupted by a fiber switch: the thread's OpenSSL error queue is no longer this call's");
    }
}

std::string SslCall::errors()
{
    assert_no_switch();
    return take_openssl_errors();
}

Unexpected SslCall::failure(SSL* ssl, int result, std::string_view what)
{
    assert_no_switch();
    int kind = SSL_get_error(ssl, result);
    std::string errors = take_openssl_errors();
    std::string verify;
    long vr = SSL_get_verify_result(ssl);
    if (vr != X509_V_OK) {
        verify = fmt::format(" [verify: {}]", X509_verify_cert_error_string(vr));
    }
    return make_error(ErrorCode::TLS, "TLS {} failed ({}): {}{}", what, ssl_error_kind(kind),
                      errors.empty() ? "no OpenSSL error" : errors, verify);
}


// ---------------------------------------------------------------- TlsContext

struct TlsContext::Impl {
    SSL_CTX* ctx{};
    bool server{};
    bool client_auth{};         // a server's: client certificates required
    bool has_certificate{};     // a client's: presents one
    std::string certificate_id; // a client's: its certificate, for its tickets
    // A server's tickets: the rotation, and the secret of connections that
    // have none of their own (set_ticket_secret()).
    std::chrono::milliseconds ticket_rotation{};
    TlsTicketSecret own_ticket_secret{};
    std::vector<std::string> alpn;
    std::vector<uint8_t> alpn_wire;
    std::vector<std::pair<std::string, SSL_CTX*>> by_name;

    ~Impl() noexcept
    {
        for (auto& [name, c]: by_name) {
            SSL_CTX_free(c);
        }
        SSL_CTX_free(ctx);
    }
};

namespace {

Expected<std::vector<uint8_t>> alpn_to_wire(const std::vector<std::string>& alpn)
{
    std::vector<uint8_t> wire;
    for (auto& p: alpn) {
        if (p.empty() || p.size() > 255) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "ALPN protocol name '{}' must be 1 to 255 bytes", p);
        }
        wire.push_back(static_cast<uint8_t>(p.size()));
        wire.insert(wire.end(), p.begin(), p.end());
    }
    return wire;
}

int to_openssl(TlsVersion v) {
    return v == TlsVersion::TLS_1_3 ? TLS1_3_VERSION : TLS1_2_VERSION;
}

// The server picks the first protocol of its own list that the client
// offers (and the SSL object's selector accepts, if it has one). A client
// that offers none of them gets no_application_protocol.
int select_alpn(SSL* ssl, const unsigned char** out, unsigned char* outlen,
                const unsigned char* in, unsigned int inlen, void* arg)
{
    auto* impl = static_cast<TlsContext::Impl*>(arg);
    auto* selector = alpn_index_ >= 0 ? static_cast<const TlsAlpnSelector*>(SSL_get_ex_data(ssl, alpn_index_)) : nullptr;
    const std::vector<uint8_t>& wire = impl->alpn_wire;
    for (std::size_t s = 0; s < wire.size(); s += 1 + wire[s])
    {
        for (unsigned c = 0; c < inlen; c += 1u + in[c])
        {
            if (c + 1u + in[c] > inlen) {
                break;
            }
            if (in[c] == wire[s] && std::memcmp(in + c + 1, wire.data() + s + 1, wire[s]) == 0)
            {
                std::string_view protocol(reinterpret_cast<const char*>(in + c + 1), in[c]);
                if (selector && selector->select && !selector->select(selector->arg, protocol)) {
                    break;      // the next of the server's list
                }
                *out = in + c + 1;
                *outlen = in[c];
                return SSL_TLSEXT_ERR_OK;
            }
        }
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

bool name_matches(std::string_view pattern, std::string_view name)
{
    auto iequal = [](std::string_view a, std::string_view b) {
        return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
            return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
        });
    };
    if (pattern.starts_with("*.")) {
        std::size_t dot = name.find('.');
        return dot != std::string_view::npos && dot > 0 && iequal(pattern.substr(1), name.substr(dot));
    }
    return iequal(pattern, name);
}

int select_certificate(SSL* ssl, int*, void* arg)
{
    auto* impl = static_cast<TlsContext::Impl*>(arg);
    const char* name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    if (!name) {
        return SSL_TLSEXT_ERR_OK;
    }
    // An exact name before a wildcard.
    for (int wildcards = 0; wildcards < 2; wildcards++) {
        for (auto& [pattern, ctx]: impl->by_name) {
            if (pattern.starts_with("*.") == (wildcards == 1) && name_matches(pattern, name)) {
                SSL_set_SSL_CTX(ssl, ctx);
                return SSL_TLSEXT_ERR_OK;
            }
        }
    }
    return SSL_TLSEXT_ERR_OK;
}

// ---------------------------------------------------------------- session tickets
//
// A ticket key per rotation period p (tls_ticket_period()), from a 32-byte
// secret:
//
//   name    = p (8 bytes, big-endian) | HMAC-SHA256(secret, "memoria ticket name" | p)[0..8]
//   aes key = HMAC-SHA256(secret, "memoria ticket aes" | p)     AES-256-CBC
//   mac key = HMAC-SHA256(secret, "memoria ticket mac" | p)     HMAC-SHA256
//
// OpenSSL's ticket format carries the name in clear, then the IV, the
// encrypted session and the MAC. A server takes a ticket whose name is the
// current period's or the previous one's; anything else (an older key, a key
// of another secret) is not decrypted, and the handshake is a full one.

struct TicketKey {
    uint8_t name[16];
    uint8_t aes[32];
    uint8_t mac[32];
};

bool ticket_hmac(const TlsTicketSecret& secret, std::string_view label, uint64_t period, uint8_t* out) noexcept
{
    uint8_t input[64];
    std::memcpy(input, label.data(), label.size());
    for (int c = 0; c < 8; c++) {
        input[label.size() + static_cast<std::size_t>(c)] = static_cast<uint8_t>(period >> (56 - 8 * c));
    }
    std::size_t out_size = 0;
    return EVP_Q_mac(nullptr, "HMAC", nullptr, "SHA256", nullptr, secret.data(), secret.size(), input,
                     label.size() + 8, out, 32, &out_size) != nullptr && out_size == 32;
}

bool ticket_key(const TlsTicketSecret& secret, uint64_t period, TicketKey& key) noexcept
{
    uint8_t tag[32];
    if (!ticket_hmac(secret, "memoria ticket name", period, tag) ||
        !ticket_hmac(secret, "memoria ticket aes", period, key.aes) ||
        !ticket_hmac(secret, "memoria ticket mac", period, key.mac))
    {
        return false;
    }
    for (int c = 0; c < 8; c++) {
        key.name[c] = static_cast<uint8_t>(period >> (56 - 8 * c));
    }
    std::memcpy(key.name + 8, tag, 8);
    return true;
}

// OpenSSL's ticket callback: inside the handshake, under the caller's SslCall.
int ticket_callback(SSL* ssl, unsigned char* key_name, unsigned char* iv, EVP_CIPHER_CTX* cipher, EVP_MAC_CTX* mac,
                    int encrypt)
{
    auto* impl = static_cast<TlsContext::Impl*>(SSL_CTX_get_ex_data(SSL_get_SSL_CTX(ssl), context_index_));
    if (!impl || impl->ticket_rotation.count() <= 0) {
        return encrypt ? -1 : 0;
    }
    auto* secret = static_cast<const TlsTicketSecret*>(SSL_get_ex_data(ssl, ticket_index_));
    if (!secret) {
        secret = &impl->own_ticket_secret;
    }
    uint64_t now = tls_ticket_period(impl->ticket_rotation);
    uint64_t period = now;
    if (!encrypt)
    {
        period = 0;
        for (int c = 0; c < 8; c++) {
            period = (period << 8) | key_name[c];
        }
        if (period != now && period + 1 != now) {
            return 0;       // rotated out, or not a period of ours: a full handshake
        }
    }
    TicketKey key;
    if (!ticket_key(*secret, period, key)) {
        return -1;
    }
    if (!encrypt && CRYPTO_memcmp(key.name, key_name, sizeof(key.name)) != 0) {
        OPENSSL_cleanse(&key, sizeof(key));
        return 0;           // another secret's
    }
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_octet_string(OSSL_MAC_PARAM_KEY, key.mac, sizeof(key.mac)),
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, const_cast<char*>("SHA256"), 0),
        OSSL_PARAM_construct_end(),
    };
    int result;
    if (encrypt)
    {
        std::memcpy(key_name, key.name, sizeof(key.name));
        bool ok = RAND_bytes(iv, EVP_CIPHER_get_iv_length(EVP_aes_256_cbc())) == 1 &&
                  EVP_EncryptInit_ex(cipher, EVP_aes_256_cbc(), nullptr, key.aes, iv) == 1 &&
                  EVP_MAC_CTX_set_params(mac, params) == 1;
        result = ok ? 1 : -1;
    }
    else
    {
        bool ok = EVP_DecryptInit_ex(cipher, EVP_aes_256_cbc(), nullptr, key.aes, iv) == 1 &&
                  EVP_MAC_CTX_set_params(mac, params) == 1;
        // 2: taken, and a new ticket is issued. OpenSSL sends tickets after a
        // resumed TLS 1.3 handshake only when asked to renew, and a client
        // uses each ticket once (RFC 8446, C.4); a ticket of the previous
        // period's key is replaced by one of the current key.
        result = ok ? 2 : -1;
    }
    OPENSSL_cleanse(&key, sizeof(key));
    return result;
}

// A context's sessions are bound to what it checks of a client: a ticket
// made by a context without client certificates, or with other trust
// anchors, does not resume on this one (OpenSSL compares the session ID
// context; with client verification on it refuses to resume without one).
Expected<void> set_tickets(SSL_CTX* ctx, const TlsServerConfig& config)
{
    std::string context = "memoria tls session";
    context += config.client_ca_file.empty() ? " public" : " clients";
    for (auto& a: config.alpn) {
        context += " ";
        context += a;
    }
    if (!config.client_ca_file.empty())
    {
        std::ifstream in(config.client_ca_file, std::ios::binary);
        context.append(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    unsigned char sid[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(context.data()), context.size(), sid);
    if (SSL_CTX_set_session_id_context(ctx, sid, sizeof(sid)) != 1) {
        return make_error(ErrorCode::TLS, "SSL_CTX_set_session_id_context: {}", take_openssl_errors());
    }
    if (config.ticket_rotation.count() <= 0) {
        SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET);
        return {};
    }
    if (SSL_CTX_set_tlsext_ticket_key_evp_cb(ctx, ticket_callback) != 1) {
        return make_error(ErrorCode::TLS, "SSL_CTX_set_tlsext_ticket_key_evp_cb: {}", take_openssl_errors());
    }
    // The lifetime: two periods, the most any ticket is taken for (one made
    // at the start of a period is taken until the end of the next one), so a
    // client keeps none past it; one made later is refused earlier, and its
    // client falls back to a full handshake.
    long seconds = static_cast<long>(std::chrono::duration_cast<std::chrono::seconds>(2 * config.ticket_rotation).count());
    SSL_CTX_set_timeout(ctx, std::max(1L, seconds));
    return {};
}

// A client's: each ticket goes to the connection's hook.
int new_session(SSL* ssl, SSL_SESSION* session)
{
    if (auto* hook = static_cast<const TlsSessionHook*>(SSL_get_ex_data(ssl, session_index_)); hook && hook->on_session) {
        hook->on_session(hook->arg, session);
    }
    return 0;       // OpenSSL keeps nothing of it here
}

Expected<SSL_CTX*> make_server_ctx(const TlsCertificate& cert, const TlsServerConfig& config, TlsContext::Impl* impl)
{
    ERR_clear_error();
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) {
        return make_error(ErrorCode::TLS, "SSL_CTX_new: {}", take_openssl_errors());
    }
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> guard(ctx, SSL_CTX_free);

    SSL_CTX_set_min_proto_version(ctx, to_openssl(config.min_version));
    SSL_CTX_set_options(ctx, SSL_OP_NO_RENEGOTIATION | SSL_OP_CIPHER_SERVER_PREFERENCE);
    // The session cache is shared by every thread under a lock; TLS 1.3 and
    // TLS 1.2 resumption work with stateless tickets without it.
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);

    if (SSL_CTX_use_certificate_chain_file(ctx, cert.chain_file.c_str()) != 1) {
        return make_error(ErrorCode::TLS, "can't use the certificate chain {}: {}", cert.chain_file, take_openssl_errors());
    }
    if (SSL_CTX_use_PrivateKey_file(ctx, cert.key_file.c_str(), SSL_FILETYPE_PEM) != 1) {
        // A key of another certificate fails here ("key values mismatch").
        return make_error(ErrorCode::TLS, "can't use the private key {} with the certificate {}: {}",
                          cert.key_file, cert.chain_file, take_openssl_errors());
    }
    if (SSL_CTX_check_private_key(ctx) != 1) {
        return make_error(ErrorCode::TLS, "the private key {} does not match the certificate {}: {}",
                          cert.key_file, cert.chain_file, take_openssl_errors());
    }
    SSL_CTX_set_alpn_select_cb(ctx, select_alpn, impl);
    SSL_CTX_set_ex_data(ctx, context_index_, impl);
    LOGOS_TRY_VOID(set_tickets(ctx, config));

    if (!config.client_ca_file.empty())
    {
        // Loaded now, as a client's anchors are; the names go into the
        // CertificateRequest, so that a client with several certificates
        // can choose.
        if (X509_STORE_load_file(SSL_CTX_get_cert_store(ctx), config.client_ca_file.c_str()) != 1) {
            return make_error(ErrorCode::TLS, "can't load the client trust anchors {}: {}", config.client_ca_file,
                              take_openssl_errors());
        }
        STACK_OF(X509_NAME)* names = SSL_load_client_CA_file(config.client_ca_file.c_str());
        if (!names) {
            return make_error(ErrorCode::TLS, "can't read the client CA names in {}: {}", config.client_ca_file,
                              take_openssl_errors());
        }
        SSL_CTX_set_client_CA_list(ctx, names);
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
        // A client certificate's purpose is checked (extended key usage
        // clientAuth, when the certificate has the extension).
        SSL_CTX_set_purpose(ctx, X509_PURPOSE_SSL_CLIENT);
    }
    return guard.release();
}

std::string hex(const unsigned char* data, unsigned size)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    text.reserve(size * 2);
    for (unsigned c = 0; c < size; c++) {
        text.push_back(digits[data[c] >> 4]);
        text.push_back(digits[data[c] & 0xf]);
    }
    return text;
}

std::string name_text(const X509_NAME* name)
{
    BIO* bio = BIO_new(BIO_s_mem());
    if (!bio) {
        return {};
    }
    X509_NAME_print_ex(bio, name, 0, XN_FLAG_RFC2253 & ~ASN1_STRFLGS_ESC_MSB);
    char* data = nullptr;
    long size = BIO_get_mem_data(bio, &data);
    std::string text(data, static_cast<std::size_t>(size > 0 ? size : 0));
    BIO_free(bio);
    return text;
}

std::string general_name_text(const GENERAL_NAME* name)
{
    auto string_of = [](const ASN1_STRING* s) {
        return std::string(reinterpret_cast<const char*>(ASN1_STRING_get0_data(s)), static_cast<std::size_t>(ASN1_STRING_length(s)));
    };
    switch (name->type)
    {
        case GEN_DNS:   return "DNS:" + string_of(name->d.dNSName);
        case GEN_URI:   return "URI:" + string_of(name->d.uniformResourceIdentifier);
        case GEN_EMAIL: return "email:" + string_of(name->d.rfc822Name);
        case GEN_IPADD:
        {
            const ASN1_OCTET_STRING* ip = name->d.iPAddress;
            const unsigned char* b = ASN1_STRING_get0_data(ip);
            int n = ASN1_STRING_length(ip);
            if (n == 4) {
                return fmt::format("IP Address:{}.{}.{}.{}", b[0], b[1], b[2], b[3]);
            }
            if (n == 16) {
                std::string text = "IP Address:";
                for (int c = 0; c < 16; c += 2) {
                    text += fmt::format("{}{:x}", c ? ":" : "", (b[c] << 8) | b[c + 1]);
                }
                return text;
            }
            return "IP Address:?";
        }
        default:
            return "othername:<unsupported>";
    }
}

}

std::optional<TlsPeerIdentity> tls_peer_identity(SSL* ssl)
{
    X509* cert = SSL_get0_peer_certificate(ssl);
    if (!cert || SSL_get_verify_result(ssl) != X509_V_OK) {
        return std::nullopt;
    }
    TlsPeerIdentity id;
    id.subject = name_text(X509_get_subject_name(cert));
    id.issuer = name_text(X509_get_issuer_name(cert));
    auto* names = static_cast<GENERAL_NAMES*>(X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr));
    if (names) {
        for (int c = 0; c < sk_GENERAL_NAME_num(names); c++) {
            id.names.push_back(general_name_text(sk_GENERAL_NAME_value(names, c)));
        }
        GENERAL_NAMES_free(names);
    }
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned size = 0;
    if (X509_digest(cert, EVP_sha256(), md, &size) == 1) {
        id.fingerprint = hex(md, size);
    }
    ERR_clear_error();
    return id;
}

namespace {

}

TlsContext::TlsContext(std::unique_ptr<Impl> impl) noexcept: impl_(std::move(impl)) {}
TlsContext::~TlsContext() noexcept = default;

bool TlsContext::is_server() const noexcept {return impl_->server;}
bool TlsContext::requires_client_certificate() const noexcept {return impl_->client_auth;}
bool TlsContext::has_certificate() const noexcept {return impl_->has_certificate;}
const std::string& TlsContext::certificate_id() const noexcept {return impl_->certificate_id;}
std::chrono::milliseconds TlsContext::ticket_rotation() const noexcept {return impl_->ticket_rotation;}
SSL_CTX* TlsContext::get() const noexcept {return impl_->ctx;}
const std::vector<std::string>& TlsContext::alpn() const noexcept {return impl_->alpn;}

void set_alpn_selector(SSL* ssl, const TlsAlpnSelector* selector) noexcept
{
    if (alpn_index_ >= 0) {
        SSL_set_ex_data(ssl, alpn_index_, const_cast<TlsAlpnSelector*>(selector));
    }
}

void set_ticket_secret(SSL* ssl, const TlsTicketSecret* secret) noexcept
{
    if (ticket_index_ >= 0) {
        SSL_set_ex_data(ssl, ticket_index_, const_cast<TlsTicketSecret*>(secret));
    }
}

void set_session_hook(SSL* ssl, const TlsSessionHook* hook) noexcept
{
    if (session_index_ >= 0) {
        SSL_set_ex_data(ssl, session_index_, const_cast<TlsSessionHook*>(hook));
    }
}

uint64_t tls_ticket_period(std::chrono::milliseconds rotation) noexcept
{
    auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch());
    return rotation.count() > 0 ? static_cast<uint64_t>(now.count() / rotation.count()) : 0;
}

Expected<std::shared_ptr<TlsContext>> TlsContext::server(const TlsServerConfig& config)
{
    if (!tls_initialized()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "TLS server context: init_tls() was not called");
    }
    auto impl = std::make_unique<Impl>();
    impl->server = true;
    impl->client_auth = !config.client_ca_file.empty();
    impl->ticket_rotation = config.ticket_rotation;
    if (RAND_bytes(impl->own_ticket_secret.data(), static_cast<int>(impl->own_ticket_secret.size())) != 1) {
        return make_error(ErrorCode::TLS, "RAND_bytes: {}", take_openssl_errors());
    }
    impl->alpn = config.alpn;
    LOGOS_TRY(impl->alpn_wire, alpn_to_wire(config.alpn));

    LOGOS_TRY(impl->ctx, make_server_ctx(config.certificate, config, impl.get()));
    for (auto& [name, cert]: config.by_server_name) {
        LOGOS_TRY(SSL_CTX* ctx, make_server_ctx(cert, config, impl.get()));
        impl->by_name.emplace_back(name, ctx);
    }
    if (!impl->by_name.empty()) {
        SSL_CTX_set_tlsext_servername_callback(impl->ctx, select_certificate);
        SSL_CTX_set_tlsext_servername_arg(impl->ctx, impl.get());
    }
    return std::shared_ptr<TlsContext>(new TlsContext(std::move(impl)));
}

Expected<std::shared_ptr<TlsContext>> TlsContext::client(const TlsClientConfig& config)
{
    if (!tls_initialized()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "TLS client context: init_tls() was not called");
    }
    auto impl = std::make_unique<Impl>();
    impl->server = false;
    impl->alpn = config.alpn;
    LOGOS_TRY(impl->alpn_wire, alpn_to_wire(config.alpn));

    ERR_clear_error();
    impl->ctx = SSL_CTX_new(TLS_client_method());
    if (!impl->ctx) {
        return make_error(ErrorCode::TLS, "SSL_CTX_new: {}", take_openssl_errors());
    }
    SSL_CTX* ctx = impl->ctx;
    SSL_CTX_set_min_proto_version(ctx, to_openssl(config.min_version));

    if (config.verify_peer)
    {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
        // Loaded now: a lookup directory would read files during handshakes.
        const char* file = config.ca_file.empty() ? X509_get_default_cert_file() : config.ca_file.c_str();
        if (X509_STORE_load_file(SSL_CTX_get_cert_store(ctx), file) != 1) {
            return make_error(ErrorCode::TLS, "can't load the trust anchors {}: {}", file, take_openssl_errors());
        }
    }
    else {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
    }

    if (!config.certificate.chain_file.empty() || !config.certificate.key_file.empty())
    {
        if (SSL_CTX_use_certificate_chain_file(ctx, config.certificate.chain_file.c_str()) != 1) {
            return make_error(ErrorCode::TLS, "can't use the client certificate chain {}: {}", config.certificate.chain_file,
                              take_openssl_errors());
        }
        if (SSL_CTX_use_PrivateKey_file(ctx, config.certificate.key_file.c_str(), SSL_FILETYPE_PEM) != 1 ||
            SSL_CTX_check_private_key(ctx) != 1)
        {
            return make_error(ErrorCode::TLS, "can't use the private key {} with the client certificate {}: {}",
                              config.certificate.key_file, config.certificate.chain_file, take_openssl_errors());
        }
        impl->has_certificate = true;
        unsigned char md[EVP_MAX_MD_SIZE];
        unsigned size = 0;
        if (X509* leaf = SSL_CTX_get0_certificate(ctx); leaf && X509_digest(leaf, EVP_sha256(), md, &size) == 1) {
            impl->certificate_id = hex(md, size);
        }
    }
    // Tickets go to the connection's hook (set_session_hook()); OpenSSL
    // keeps none in its own cache.
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
    SSL_CTX_sess_set_new_cb(ctx, new_session);

    if (!impl->alpn_wire.empty() &&
        SSL_CTX_set_alpn_protos(ctx, impl->alpn_wire.data(), static_cast<unsigned>(impl->alpn_wire.size())) != 0)
    {
        return make_error(ErrorCode::TLS, "SSL_CTX_set_alpn_protos: {}", take_openssl_errors());
    }
    return std::shared_ptr<TlsContext>(new TlsContext(std::move(impl)));
}

}
