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

#include <memoria/pgwire/scram.hpp>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <charconv>
#include <stdexcept>

namespace memoria::pgwire {

namespace {

constexpr const char* B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string hmac(std::string_view key, std::string_view data)
{
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    HMAC(EVP_sha256(), key.data(), int(key.size()), reinterpret_cast<const unsigned char*>(data.data()), data.size(), out, &len);
    return std::string(reinterpret_cast<const char*>(out), len);
}

std::string sha256(std::string_view data)
{
    unsigned char out[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), out);
    return std::string(reinterpret_cast<const char*>(out), sizeof out);
}

std::string salted_password(std::string_view password, std::string_view salt, int iterations)
{
    std::string out(SHA256_DIGEST_LENGTH, '\0');
    PKCS5_PBKDF2_HMAC(password.data(), int(password.size()), reinterpret_cast<const unsigned char*>(salt.data()), int(salt.size()),
                      iterations, EVP_sha256(), int(out.size()), reinterpret_cast<unsigned char*>(out.data()));
    return out;
}

std::string xor_of(std::string_view a, std::string_view b)
{
    std::string r(a);
    for (size_t i = 0; i < r.size() && i < b.size(); i++) r[i] = char(r[i] ^ b[i]);
    return r;
}

std::string random_bytes(size_t n)
{
    std::string r(n, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char*>(r.data()), int(n)) != 1) {
        throw std::runtime_error("RAND_bytes failed");
    }
    return r;
}

// A nonce of printable characters, not ','.
std::string random_nonce()
{
    auto n = base64_encode(random_bytes(18));
    return n;
}

// "k=value" attributes of a SCRAM message, by their letters.
std::optional<std::string> attr(std::string_view msg, char key)
{
    size_t at = 0;
    while (at < msg.size()) {
        const auto comma = msg.find(',', at);
        const auto part = msg.substr(at, comma == std::string_view::npos ? std::string_view::npos : comma - at);
        if (part.size() >= 2 && part[0] == key && part[1] == '=') return std::string(part.substr(2));
        if (comma == std::string_view::npos) break;
        at = comma + 1;
    }
    return std::nullopt;
}

bool equal_ct(std::string_view a, std::string_view b)
{
    return a.size() == b.size() && CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

}

std::string base64_encode(std::string_view bytes)
{
    std::string out;
    size_t i = 0;
    for (; i + 3 <= bytes.size(); i += 3) {
        const uint32_t v = uint32_t(uint8_t(bytes[i])) << 16 | uint32_t(uint8_t(bytes[i + 1])) << 8 | uint8_t(bytes[i + 2]);
        out += B64[v >> 18];
        out += B64[(v >> 12) & 63];
        out += B64[(v >> 6) & 63];
        out += B64[v & 63];
    }
    if (bytes.size() - i == 1) {
        const uint32_t v = uint32_t(uint8_t(bytes[i])) << 16;
        out += B64[v >> 18];
        out += B64[(v >> 12) & 63];
        out += "==";
    }
    else if (bytes.size() - i == 2) {
        const uint32_t v = uint32_t(uint8_t(bytes[i])) << 16 | uint32_t(uint8_t(bytes[i + 1])) << 8;
        out += B64[v >> 18];
        out += B64[(v >> 12) & 63];
        out += B64[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

std::optional<std::string> base64_decode(std::string_view text)
{
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    if (text.size() % 4) return std::nullopt;
    std::string out;
    for (size_t i = 0; i < text.size(); i += 4) {
        int v[4];
        int pad = 0;
        for (int k = 0; k < 4; k++) {
            const char c = text[i + size_t(k)];
            if (c == '=' && i + 4 == text.size() && k >= 2) {
                v[k] = 0;
                pad++;
            }
            else {
                v[k] = val(c);
                if (v[k] < 0 || pad) return std::nullopt;
            }
        }
        const uint32_t x = uint32_t(v[0]) << 18 | uint32_t(v[1]) << 12 | uint32_t(v[2]) << 6 | uint32_t(v[3]);
        out += char(x >> 16);
        if (pad < 2) out += char((x >> 8) & 0xFF);
        if (pad < 1) out += char(x & 0xFF);
    }
    return out;
}

std::optional<ScramVerifier> ScramVerifier::parse(std::string_view t)
{
    // SCRAM-SHA-256$<iterations>:<salt>$<StoredKey>:<ServerKey>
    constexpr std::string_view prefix = "SCRAM-SHA-256$";
    if (!t.starts_with(prefix)) return std::nullopt;
    t.remove_prefix(prefix.size());
    const auto colon1 = t.find(':');
    const auto dollar = t.find('$');
    if (colon1 == std::string_view::npos || dollar == std::string_view::npos || dollar < colon1) return std::nullopt;
    const auto colon2 = t.find(':', dollar);
    if (colon2 == std::string_view::npos) return std::nullopt;
    ScramVerifier v;
    auto it = t.substr(0, colon1);
    if (std::from_chars(it.data(), it.data() + it.size(), v.iterations).ec != std::errc{} || v.iterations < 1) return std::nullopt;
    auto salt = base64_decode(t.substr(colon1 + 1, dollar - colon1 - 1));
    auto sk = base64_decode(t.substr(dollar + 1, colon2 - dollar - 1));
    auto svk = base64_decode(t.substr(colon2 + 1));
    if (!salt || !sk || !svk || sk->size() != 32 || svk->size() != 32) return std::nullopt;
    v.salt = *salt;
    v.stored_key = *sk;
    v.server_key = *svk;
    return v;
}

std::string ScramVerifier::text() const
{
    return "SCRAM-SHA-256$" + std::to_string(iterations) + ":" + base64_encode(salt) + "$" + base64_encode(stored_key) + ":" +
           base64_encode(server_key);
}

ScramVerifier scram_verifier(std::string_view password, int iterations, std::string_view salt)
{
    ScramVerifier v;
    v.iterations = iterations;
    v.salt = salt.empty() ? random_bytes(16) : std::string(salt);
    const auto sp = salted_password(password, v.salt, iterations);
    v.stored_key = sha256(hmac(sp, "Client Key"));
    v.server_key = hmac(sp, "Server Key");
    return v;
}

// ---- server

ScramServer::ScramServer(ScramVerifier v, std::string nonce): v_(std::move(v)), server_nonce_(std::move(nonce))
{
    if (server_nonce_.empty()) server_nonce_ = random_nonce();
}

std::optional<std::string> ScramServer::first(std::string_view client_first)
{
    // gs2-header "n,," (or "y,,": the client could bind, the server offers none), then the bare message.
    if (!(client_first.starts_with("n,,") || client_first.starts_with("y,,"))) return std::nullopt;
    client_first_bare_ = std::string(client_first.substr(3));
    auto r = attr(client_first_bare_, 'r');
    if (!r || r->empty()) return std::nullopt;
    nonce_ = *r + server_nonce_;
    server_first_ = "r=" + nonce_ + ",s=" + base64_encode(v_.salt) + ",i=" + std::to_string(v_.iterations);
    return server_first_;
}

std::optional<std::string> ScramServer::final(std::string_view client_final)
{
    const auto p_at = client_final.rfind(",p=");
    if (p_at == std::string_view::npos) return std::nullopt;
    const std::string without_proof(client_final.substr(0, p_at));
    auto c = attr(without_proof, 'c');
    auto r = attr(without_proof, 'r');
    auto p = base64_decode(client_final.substr(p_at + 3));
    if (!c || !r || !p || *r != nonce_ || (*c != "biws" && *c != "eSws")) return std::nullopt;
    const std::string auth_message = client_first_bare_ + "," + server_first_ + "," + without_proof;
    const auto client_signature = hmac(v_.stored_key, auth_message);
    const auto client_key = xor_of(*p, client_signature);
    if (!equal_ct(sha256(client_key), v_.stored_key)) return std::nullopt;
    return "v=" + base64_encode(hmac(v_.server_key, auth_message));
}

// ---- client

ScramClient::ScramClient(std::string password, std::string nonce): password_(std::move(password)), nonce_(std::move(nonce))
{
    if (nonce_.empty()) nonce_ = random_nonce();
}

std::string ScramClient::first()
{
    client_first_bare_ = "n=,r=" + nonce_;
    return "n,," + client_first_bare_;
}

std::optional<std::string> ScramClient::final(std::string_view server_first)
{
    auto r = attr(server_first, 'r');
    auto s = attr(server_first, 's');
    auto i = attr(server_first, 'i');
    if (!r || !s || !i || !r->starts_with(nonce_)) return std::nullopt;
    auto salt = base64_decode(*s);
    int iterations = 0;
    if (!salt || std::from_chars(i->data(), i->data() + i->size(), iterations).ec != std::errc{} || iterations < 1 || iterations > MAX_ITERATIONS) return std::nullopt;
    const auto sp = salted_password(password_, *salt, iterations);
    const auto client_key = hmac(sp, "Client Key");
    const auto stored_key = sha256(client_key);
    const std::string without_proof = "c=biws,r=" + *r;
    const std::string auth_message = client_first_bare_ + "," + std::string(server_first) + "," + without_proof;
    const auto proof = xor_of(client_key, hmac(stored_key, auth_message));
    server_signature_ = hmac(hmac(sp, "Server Key"), auth_message);
    return without_proof + ",p=" + base64_encode(proof);
}

bool ScramClient::verify(std::string_view server_final) const
{
    auto v = attr(server_final, 'v');
    if (!v) return false;
    auto sig = base64_decode(*v);
    return sig && equal_ct(*sig, server_signature_);
}

}
