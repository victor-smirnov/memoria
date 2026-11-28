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

#include "http_test_support.hpp"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <filesystem>
#include <memory>
#include <vector>

#include <unistd.h>

namespace memoria::http::tests {

std::vector<TestCase>& registry()
{
    static std::vector<TestCase> tests;
    return tests;
}

bool register_test(const char* name, void (*fn)(), int threads)
{
    registry().push_back(TestCase{name, fn, threads});
    return true;
}

int& failures()
{
    static int count = 0;
    return count;
}

void fail_now()
{
    std::fflush(stdout);
    std::fflush(stderr);
    remove_pki();
    std::_Exit(1);
}

void check(bool condition, std::string_view what, const char* file, int line)
{
    if (condition) {
        std::printf("ok   %.*s\n", static_cast<int>(what.size()), what.data());
    }
    else {
        std::printf("FAIL %s:%d %.*s\n", file, line, static_cast<int>(what.size()), what.data());
        failures()++;
    }
    std::fflush(stdout);
}

void timing_check(bool condition, std::string_view what, const char* file, int line)
{
    const char* strict = std::getenv("MEMORIA_SPIKE_STRICT_TIMING");
    if (strict && std::string_view(strict) == "1") {
        check(condition, what, file, line);
        return;
    }
    std::printf("%s %.*s\n", condition ? "ok  " : "warn", static_cast<int>(what.size()), what.data());
    std::fflush(stdout);
}

void note(std::string_view text)
{
    std::printf("     %.*s\n", static_cast<int>(text.size()), text.data());
    std::fflush(stdout);
}

bool contains(std::string_view text, std::string_view part) {
    return text.find(part) != std::string_view::npos;
}


// ---------------------------------------------------------------- certificates

namespace {

TestPki pki_;

using KeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using CertPtr = std::unique_ptr<X509, decltype(&X509_free)>;

Expected<void> add_ext(X509* cert, X509* issuer, int nid, const char* value)
{
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, issuer, cert, nullptr, nullptr, 0);
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);
    if (!ext) {
        return make_error(ErrorCode::INTERNAL, "can't make extension {}: {}", value, take_openssl_errors());
    }
    X509_add_ext(cert, ext, -1);
    X509_EXTENSION_free(ext);
    return {};
}

// A certificate for `cn` with `key`, signed by `issuer_key` (self-signed
// when `issuer` is null).
Expected<CertPtr> make_cert(const std::string& cn, EVP_PKEY* key, X509* issuer, EVP_PKEY* issuer_key, bool ca,
                            const char* san, long serial)
{
    CertPtr cert(X509_new(), X509_free);
    X509* x = cert.get();
    X509_set_version(x, X509_VERSION_3);
    ASN1_INTEGER_set(X509_get_serialNumber(x), serial);
    X509_gmtime_adj(X509_getm_notBefore(x), -3600);
    X509_gmtime_adj(X509_getm_notAfter(x), 3600L * 24 * 7);
    X509_set_pubkey(x, key);
    X509_NAME* name = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(cn.c_str()), -1, -1, 0);
    X509_set_issuer_name(x, issuer ? X509_get_subject_name(issuer) : name);

    X509* iss = issuer ? issuer : x;
    if (ca) {
        LOGOS_TRY_VOID(add_ext(x, iss, NID_basic_constraints, "critical,CA:TRUE"));
        LOGOS_TRY_VOID(add_ext(x, iss, NID_key_usage, "critical,keyCertSign,cRLSign"));
    }
    else {
        LOGOS_TRY_VOID(add_ext(x, iss, NID_basic_constraints, "critical,CA:FALSE"));
        LOGOS_TRY_VOID(add_ext(x, iss, NID_ext_key_usage, "serverAuth"));
        LOGOS_TRY_VOID(add_ext(x, iss, NID_subject_alt_name, san));
    }
    if (X509_sign(x, issuer_key, EVP_sha256()) == 0) {
        return make_error(ErrorCode::INTERNAL, "X509_sign: {}", take_openssl_errors());
    }
    return cert;
}

Expected<void> write_cert(const std::string& path, X509* cert)
{
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) {
        return make_error(ErrorCode::IO, "can't write {}", path);
    }
    int ok = PEM_write_X509(f, cert);
    std::fclose(f);
    if (!ok) {
        return make_error(ErrorCode::INTERNAL, "PEM_write_X509 {}: {}", path, take_openssl_errors());
    }
    return {};
}

Expected<void> write_key(const std::string& path, EVP_PKEY* key)
{
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) {
        return make_error(ErrorCode::IO, "can't write {}", path);
    }
    int ok = PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr);
    std::fclose(f);
    if (!ok) {
        return make_error(ErrorCode::INTERNAL, "PEM_write_PrivateKey {}: {}", path, take_openssl_errors());
    }
    return {};
}

Expected<KeyPtr> make_key()
{
    KeyPtr key(EVP_EC_gen("P-256"), EVP_PKEY_free);
    if (!key) {
        return make_error(ErrorCode::INTERNAL, "EVP_EC_gen: {}", take_openssl_errors());
    }
    return key;
}

std::shared_ptr<TlsContext> server_tls_;
std::shared_ptr<TlsContext> server_tls_h1_;
std::shared_ptr<TlsContext> client_tls_;
std::shared_ptr<TlsContext> client_tls_h2_;

}

const TestPki& pki() {
    return pki_;
}

Expected<void> make_pki(const std::string& dir)
{
    if (!dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            return make_error(ErrorCode::IO, "can't make the directory {}: {}", dir, ec.message());
        }
        pki_.dir = dir;
    }
    else {
        const char* tmp = std::getenv("TMPDIR");
        std::string pattern = std::string(tmp && *tmp ? tmp : "/tmp") + "/memoria-http-tests-XXXXXX";
        std::vector<char> buf(pattern.begin(), pattern.end());
        buf.push_back('\0');
        if (!::mkdtemp(buf.data())) {
            return make_error(ErrorCode::IO, "mkdtemp {} failed", pattern);
        }
        pki_.dir = buf.data();
    }
    std::string d = pki_.dir + "/";

    LOGOS_TRY(KeyPtr ca_key, make_key());
    LOGOS_TRY(CertPtr ca, make_cert("Memoria test CA", ca_key.get(), nullptr, ca_key.get(), true, nullptr, 1));
    LOGOS_TRY(KeyPtr other_key, make_key());
    LOGOS_TRY(CertPtr other, make_cert("Another CA", other_key.get(), nullptr, other_key.get(), true, nullptr, 2));

    LOGOS_TRY(KeyPtr localhost_key, make_key());
    LOGOS_TRY(CertPtr localhost, make_cert("localhost", localhost_key.get(), ca.get(), ca_key.get(), false,
                                           "DNS:localhost,IP:127.0.0.1", 10));
    LOGOS_TRY(KeyPtr a_key, make_key());
    LOGOS_TRY(CertPtr a, make_cert("a.test", a_key.get(), ca.get(), ca_key.get(), false, "DNS:a.test", 11));
    LOGOS_TRY(KeyPtr b_key, make_key());
    LOGOS_TRY(CertPtr b, make_cert("b.test", b_key.get(), ca.get(), ca_key.get(), false, "DNS:b.test", 12));

    pki_.ca_file = d + "ca.pem";
    pki_.other_ca_file = d + "other-ca.pem";
    pki_.localhost = {d + "localhost.pem", d + "localhost.key"};
    pki_.a_test = {d + "a.pem", d + "a.key"};
    pki_.b_test = {d + "b.pem", d + "b.key"};
    pki_.mismatched = {d + "localhost.pem", d + "a.key"};

    LOGOS_TRY_VOID(write_cert(pki_.ca_file, ca.get()));
    LOGOS_TRY_VOID(write_cert(pki_.other_ca_file, other.get()));
    LOGOS_TRY_VOID(write_cert(pki_.localhost.chain_file, localhost.get()));
    LOGOS_TRY_VOID(write_key(pki_.localhost.key_file, localhost_key.get()));
    LOGOS_TRY_VOID(write_cert(pki_.a_test.chain_file, a.get()));
    LOGOS_TRY_VOID(write_key(pki_.a_test.key_file, a_key.get()));
    LOGOS_TRY_VOID(write_cert(pki_.b_test.chain_file, b.get()));
    LOGOS_TRY_VOID(write_key(pki_.b_test.key_file, b_key.get()));

    TlsServerConfig sc;
    sc.certificate = pki_.localhost;
    LOGOS_TRY(server_tls_, TlsContext::server(sc));
    sc.alpn = {"http/1.1"};
    LOGOS_TRY(server_tls_h1_, TlsContext::server(sc));
    TlsClientConfig cc;
    cc.ca_file = pki_.ca_file;
    LOGOS_TRY(client_tls_, TlsContext::client(cc));
    cc.alpn = {"h2"};
    LOGOS_TRY(client_tls_h2_, TlsContext::client(cc));
    ERR_clear_error();
    return {};
}

void remove_pki() noexcept
{
    if (!pki_.dir.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(pki_.dir, ec);
        pki_.dir.clear();
    }
}

std::shared_ptr<TlsContext> server_tls() {return server_tls_;}
std::shared_ptr<TlsContext> server_tls_h1() {return server_tls_h1_;}
std::shared_ptr<TlsContext> client_tls() {return client_tls_;}
std::shared_ptr<TlsContext> client_tls_h2() {return client_tls_h2_;}


// ---------------------------------------------------------------- watchdog

Watchdog::Watchdog():
    fiber_([this] {
        using namespace std::chrono;
        while (!stop_) {
            auto t0 = steady_clock::now();
            fibers::this_fiber::sleep_for(milliseconds(1));
            auto late = steady_clock::now() - t0 - milliseconds(1);
            if (late > max_late_) {
                max_late_ = late;
            }
            ticks_++;
        }
    })
{}

Watchdog::~Watchdog() {
    stop();
}

void Watchdog::stop()
{
    if (!stop_) {
        stop_ = true;
        (void)fiber_.join();
    }
}

}
