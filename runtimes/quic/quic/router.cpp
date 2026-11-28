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

#include <memoria/quic/router.hpp>

#include <memoria/quic/common.hpp>
#include <memoria/quic/tls.hpp>

#include <openssl/err.h>
#include <openssl/sha.h>

#include <algorithm>
#include <cstring>
#include <string>

namespace memoria::quic {

namespace {

uint64_t mix(uint64_t x) noexcept
{
    // splitmix64's finalizer.
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

std::array<uint8_t, 32> sha256(std::string_view label, std::string_view secret)
{
    std::array<uint8_t, 32> out{};
    std::string input(label);
    input.append(secret);
    SHA256(reinterpret_cast<const unsigned char*>(input.data()), input.size(), out.data());
    return out;
}

}

CidKey::CidKey(const uint8_t* bytes, std::size_t size) noexcept
{
    len = static_cast<uint8_t>(std::min<std::size_t>(size, data.size()));
    std::memcpy(data.data(), bytes, len);
}

CidKeyHash::CidKeyHash() noexcept
{
    static const std::array<uint64_t, 2> keys = [] {
        std::array<uint64_t, 2> k{};
        quic_random(reinterpret_cast<uint8_t*>(k.data()), sizeof(k));
        return k;
    }();
    k0 = keys[0];
    k1 = keys[1];
}

std::size_t CidKeyHash::operator()(const CidKey& key) const noexcept
{
    uint64_t h = mix(k0 ^ key.len);
    for (std::size_t i = 0; i < key.len; i += 8)
    {
        uint64_t word = 0;
        std::memcpy(&word, key.data.data() + i, std::min<std::size_t>(8, key.len - i));
        h = mix(h ^ word ^ k1);
    }
    return static_cast<std::size_t>(h);
}

QuicRouter::QuicRouter(int cpus):
    cpus_(cpus),
    endpoints_(static_cast<std::size_t>(cpus), nullptr),
    in_flight_(std::make_unique<std::atomic<uint32_t>[]>(static_cast<std::size_t>(cpus)))
{}

Expected<std::shared_ptr<QuicRouter>> QuicRouter::make(std::string_view secret, int cpus)
{
    if (cpus <= 0 || cpus > 0xFFFF) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a QUIC router of {} CPUs", cpus);
    }
    std::string key;
    if (secret.empty()) {
        key.resize(32);
        quic_random(reinterpret_cast<uint8_t*>(key.data()), key.size());
    }
    else if (secret.size() < 32) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the QUIC secret has {} bytes; it needs 32 or more", secret.size());
    }
    else {
        key = secret;
    }
    std::shared_ptr<QuicRouter> router(new QuicRouter(cpus));
    auto cid = sha256("memoria quic cid", key);
    std::memcpy(router->cid_key_.data(), cid.data(), router->cid_key_.size());
    router->token_secret_ = sha256("memoria quic tokens", key);
    router->new_token_secret_ = sha256("memoria quic new tokens", key);
    router->ticket_secret_ = sha256("memoria quic tickets", key);
    return router;
}

bool QuicRouter::begin_forward(int cpu) noexcept
{
    auto& n = in_flight_[static_cast<std::size_t>(cpu)];
    if (n.fetch_add(1, std::memory_order_relaxed) >= MAX_IN_FLIGHT) {
        n.fetch_sub(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

void QuicRouter::end_forward(int cpu) noexcept {
    in_flight_[static_cast<std::size_t>(cpu)].fetch_sub(1, std::memory_order_relaxed);
}

CidCipher::~CidCipher() noexcept
{
    EVP_CIPHER_CTX_free(encrypt_);
    EVP_CIPHER_CTX_free(decrypt_);
}

Expected<std::unique_ptr<CidCipher>> CidCipher::make(const QuicRouter& router)
{
    SslCall call(nullptr);
    std::unique_ptr<CidCipher> c(new CidCipher());
    c->cpus_ = router.cpus();
    c->encrypt_ = EVP_CIPHER_CTX_new();
    c->decrypt_ = EVP_CIPHER_CTX_new();
    if (!c->encrypt_ || !c->decrypt_ ||
        EVP_EncryptInit_ex2(c->encrypt_, EVP_aes_128_ecb(), router.cid_key().data(), nullptr, nullptr) != 1 ||
        EVP_DecryptInit_ex2(c->decrypt_, EVP_aes_128_ecb(), router.cid_key().data(), nullptr, nullptr) != 1)
    {
        return make_error(ErrorCode::TLS, "the connection ID cipher: {}", call.errors());
    }
    EVP_CIPHER_CTX_set_padding(c->encrypt_, 0);
    EVP_CIPHER_CTX_set_padding(c->decrypt_, 0);
    return c;
}

bool CidCipher::make_cid(int cpu, ngtcp2_cid& cid) noexcept
{
    uint8_t plain[QUIC_CID_LEN];
    plain[0] = static_cast<uint8_t>(cpu >> 8);
    plain[1] = static_cast<uint8_t>(cpu);
    quic_random(plain + 2, 10);
    std::memset(plain + 12, 0, 4);
    int out = 0;
    // One block in ECB without padding: no state carries over between calls.
    if (EVP_EncryptUpdate(encrypt_, cid.data, &out, plain, QUIC_CID_LEN) != 1 || out != QUIC_CID_LEN) {
        ERR_clear_error();
        return false;
    }
    cid.datalen = QUIC_CID_LEN;
    return true;
}

int CidCipher::owner(const uint8_t* cid, std::size_t size) noexcept
{
    if (size != QUIC_CID_LEN) {
        return -1;
    }
    uint8_t plain[QUIC_CID_LEN];
    int out = 0;
    if (EVP_DecryptUpdate(decrypt_, plain, &out, cid, QUIC_CID_LEN) != 1 || out != QUIC_CID_LEN) {
        ERR_clear_error();
        return -1;
    }
    if (plain[12] | plain[13] | plain[14] | plain[15]) {
        return -1;
    }
    int cpu = (int{plain[0]} << 8) | plain[1];
    return cpu < cpus_ ? cpu : -1;
}

}
