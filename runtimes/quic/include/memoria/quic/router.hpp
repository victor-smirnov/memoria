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

// The server's connection IDs and the router of a group of per-CPU endpoints
// (docs/http-design.md, "Connection IDs and forwarding").

#include <memoria/core/error.hpp>

#include <ngtcp2/ngtcp2.h>

#include <openssl/evp.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace memoria::quic {

class QuicEndpoint;

// The server's connection IDs are 16 bytes: one AES-128 block,
//
//   CID = AES-128-ECB(cid_key, cpu (2 bytes, big-endian) | random (10 bytes) | zero (4 bytes))
//
// with cid_key the first 16 bytes of SHA-256("memoria quic cid" | secret).
// The other keys of a port come from the same secret: SHA-256 of "memoria
// quic tokens" (Retry and stateless reset tokens), "memoria quic new tokens"
// (NEW_TOKEN) and "memoria quic tickets" (TLS session tickets) with it.
// Any CPU decrypts a CID it does not know: four zero bytes at the end mean
// the CID is the server's (a random or forged one passes with probability
// 2^-32) and the first two say which CPU owns the connection. The CPU is not
// visible on the wire, and CIDs of one connection are not linkable.
inline constexpr std::size_t QUIC_CID_LEN = 16;

// A connection ID as a hash key.
struct CidKey {
    uint8_t len{0};
    std::array<uint8_t, NGTCP2_MAX_CIDLEN> data{};

    CidKey() noexcept = default;
    CidKey(const uint8_t* bytes, std::size_t size) noexcept;
    explicit CidKey(const ngtcp2_cid& cid) noexcept: CidKey(cid.data, cid.datalen) {}

    bool operator==(const CidKey& other) const noexcept = default;
};

// Keyed: a client chooses the IDs of its first packets, and could otherwise
// pick ones that collide in the connection table.
struct CidKeyHash {
    uint64_t k0{};
    uint64_t k1{};
    CidKeyHash() noexcept;
    std::size_t operator()(const CidKey& key) const noexcept;
};

// What the endpoints of one port share across CPUs: the keys, and the
// endpoint of each CPU for packets that arrive at the wrong one. Made before
// the endpoints; lives while any of them or a forwarded packet holds it. One
// router per port: a process with two ports (HTTP/3 and public HRPC on one,
// cluster peers on another) has two routers, each with its own endpoints.
class QuicRouter {
    int cpus_;
    std::array<uint8_t, 16> cid_key_{};
    std::array<uint8_t, 32> token_secret_{};
    // NEW_TOKEN tokens and TLS session tickets: keys of their own, so that
    // a token of one kind is never taken for the other.
    std::array<uint8_t, 32> new_token_secret_{};
    std::array<uint8_t, 32> ticket_secret_{};
    // endpoints_[cpu] is written and read on that CPU only.
    std::vector<QuicEndpoint*> endpoints_;
    // Packets forwarded to a CPU and not yet taken there: a bound, so that
    // forwarding never fills a CPU's message queue (a full queue makes the
    // sender wait, and two CPUs that forward to each other would wait for
    // each other).
    std::unique_ptr<std::atomic<uint32_t>[]> in_flight_;

    QuicRouter(int cpus);
public:
    static constexpr uint32_t MAX_IN_FLIGHT = 256;

    // `secret` empty: random; otherwise 32 bytes or more.
    [[nodiscard]] static Expected<std::shared_ptr<QuicRouter>> make(std::string_view secret, int cpus);

    int cpus() const noexcept {return cpus_;}
    const std::array<uint8_t, 16>& cid_key() const noexcept {return cid_key_;}
    // Retry tokens and stateless reset tokens.
    const std::array<uint8_t, 32>& token_secret() const noexcept {return token_secret_;}
    // Address validation tokens of NEW_TOKEN frames (RFC 9000, 8.1.3).
    const std::array<uint8_t, 32>& new_token_secret() const noexcept {return new_token_secret_;}
    // The key of the TLS session tickets' keys (tls.hpp, set_ticket_secret()).
    const std::array<uint8_t, 32>& ticket_secret() const noexcept {return ticket_secret_;}

    QuicEndpoint* endpoint(int cpu) const noexcept {return endpoints_[static_cast<std::size_t>(cpu)];}
    void set_endpoint(int cpu, QuicEndpoint* endpoint) noexcept {endpoints_[static_cast<std::size_t>(cpu)] = endpoint;}

    // false: too many in flight to `cpu`, drop the packet.
    bool begin_forward(int cpu) noexcept;
    void end_forward(int cpu) noexcept;
};

// The cipher of the connection IDs, one per CPU: an OpenSSL cipher context
// is not shared between threads.
class CidCipher {
    EVP_CIPHER_CTX* encrypt_{};
    EVP_CIPHER_CTX* decrypt_{};
    int cpus_{};
    CidCipher() noexcept = default;
public:
    ~CidCipher() noexcept;
    CidCipher(const CidCipher&) = delete;
    CidCipher& operator=(const CidCipher&) = delete;

    [[nodiscard]] static Expected<std::unique_ptr<CidCipher>> make(const QuicRouter& router);

    // A new connection ID owned by `cpu`; false if OpenSSL failed.
    bool make_cid(int cpu, ngtcp2_cid& cid) noexcept;

    // The CPU that owns this connection ID, -1 if it is not one of ours.
    int owner(const uint8_t* cid, std::size_t size) noexcept;
};

}
