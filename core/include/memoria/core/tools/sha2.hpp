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

// The rest of SHA-2 (FIPS 180-4): SHA-224 over Sha256's computation, SHA-512
// and SHA-384 over a 64-bit one. Usable in constant expressions. Each has
// update(bytes | text), finish() and the static hash(bytes | text) as Sha256.

#include <memoria/core/tools/sha256.hpp>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace memoria {

class Sha224 {
public:
    static constexpr std::size_t DigestSize = 28;
    using Digest = std::array<std::uint8_t, DigestSize>;

private:
    Sha256 inner_{std::array<std::uint32_t, 8>{0xc1059ed8, 0x367cd507, 0x3070dd17, 0xf70e5939,
                                               0xffc00b31, 0x68581511, 0x64f98fa7, 0xbefa4fa4}};

public:
    constexpr Sha224() noexcept = default;

    constexpr Sha224& update(std::span<const std::uint8_t> data) noexcept { inner_.update(data); return *this; }
    constexpr Sha224& update(std::string_view text) noexcept { inner_.update(text); return *this; }

    /// Finishes the computation. The object must not be updated afterwards.
    [[nodiscard]] constexpr Digest finish() noexcept
    {
        const auto full = inner_.finish();
        Digest d{};
        for (std::size_t i = 0; i < DigestSize; i++) d[i] = full[i];
        return d;
    }

    [[nodiscard]] static constexpr Digest hash(std::string_view text) noexcept { return Sha224{}.update(text).finish(); }
    [[nodiscard]] static constexpr Digest hash(std::span<const std::uint8_t> data) noexcept { return Sha224{}.update(data).finish(); }
};

namespace detail {

// SHA-512's computation (FIPS 180-4, 6.4): its digest the first DigestBytes of
// the state (SHA-512: 64, SHA-384: 48, with their initial states).
template <std::size_t DigestBytes>
class Sha512Core {
public:
    static constexpr std::size_t DigestSize = DigestBytes;
    static constexpr std::size_t BlockSize  = 128;
    using Digest = std::array<std::uint8_t, DigestSize>;

private:
    static constexpr std::array<std::uint64_t, 80> K = {
        0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc, 0x3956c25bf348b538,
        0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118, 0xd807aa98a3030242, 0x12835b0145706fbe,
        0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2, 0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235,
        0xc19bf174cf692694, 0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65,
        0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5, 0x983e5152ee66dfab,
        0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4, 0xc6e00bf33da88fc2, 0xd5a79147930aa725,
        0x06ca6351e003826f, 0x142929670a0e6e70, 0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed,
        0x53380d139d95b3df, 0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b,
        0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30, 0xd192e819d6ef5218,
        0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8, 0x19a4c116b8d2d0c8, 0x1e376c085141ab53,
        0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8, 0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373,
        0x682e6ff3d6b2b8a3, 0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
        0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b, 0xca273eceea26619c,
        0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178, 0x06f067aa72176fba, 0x0a637dc5a2c898a6,
        0x113f9804bef90dae, 0x1b710b35131c471b, 0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc,
        0x431d67c49c100d4c, 0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817
    };

    std::array<std::uint64_t, 8> state_;
    std::array<std::uint8_t, BlockSize> buffer_{};
    std::size_t buffered_{};
    std::uint64_t total_bytes_{};   // (the message's length below 2^64 bits' eighth: its high word 0)

    constexpr void process_block(const std::uint8_t* block) noexcept
    {
        std::array<std::uint64_t, 80> w{};
        for (std::size_t i = 0; i < 16; i++) {
            std::uint64_t x = 0;
            for (std::size_t j = 0; j < 8; j++) x = (x << 8) | block[i * 8 + j];
            w[i] = x;
        }
        for (std::size_t i = 16; i < 80; i++) {
            const std::uint64_t s0 = std::rotr(w[i - 15], 1) ^ std::rotr(w[i - 15], 8) ^ (w[i - 15] >> 7);
            const std::uint64_t s1 = std::rotr(w[i - 2], 19) ^ std::rotr(w[i - 2], 61) ^ (w[i - 2] >> 6);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        auto [a, b, c, d, e, f, g, h] = state_;
        for (std::size_t i = 0; i < 80; i++) {
            const std::uint64_t s1 = std::rotr(e, 14) ^ std::rotr(e, 18) ^ std::rotr(e, 41);
            const std::uint64_t ch = (e & f) ^ (~e & g);
            const std::uint64_t t1 = h + s1 + ch + K[i] + w[i];
            const std::uint64_t s0 = std::rotr(a, 28) ^ std::rotr(a, 34) ^ std::rotr(a, 39);
            const std::uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint64_t t2 = s0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        state_[0] += a;
        state_[1] += b;
        state_[2] += c;
        state_[3] += d;
        state_[4] += e;
        state_[5] += f;
        state_[6] += g;
        state_[7] += h;
    }

public:
    explicit constexpr Sha512Core(const std::array<std::uint64_t, 8>& initial) noexcept: state_(initial) {}

    constexpr void update(std::span<const std::uint8_t> data) noexcept
    {
        total_bytes_ += data.size();
        std::size_t pos = 0;
        if (buffered_) {
            while (pos < data.size() && buffered_ < BlockSize) buffer_[buffered_++] = data[pos++];
            if (buffered_ < BlockSize) return;
            process_block(buffer_.data());
            buffered_ = 0;
        }
        for (; pos + BlockSize <= data.size(); pos += BlockSize) process_block(data.data() + pos);
        while (pos < data.size()) buffer_[buffered_++] = data[pos++];
    }

    constexpr void update(std::string_view text) noexcept
    {
        // A loop instead of reinterpret_cast keeps this usable in constant expressions.
        std::array<std::uint8_t, BlockSize> chunk{};
        while (!text.empty()) {
            const std::size_t n = text.size() < chunk.size() ? text.size() : chunk.size();
            for (std::size_t i = 0; i < n; i++) chunk[i] = static_cast<std::uint8_t>(text[i]);
            update(std::span<const std::uint8_t>(chunk.data(), n));
            text.remove_prefix(n);
        }
    }

    [[nodiscard]] constexpr Digest finish() noexcept
    {
        const std::uint64_t bit_length = total_bytes_ * 8;
        buffer_[buffered_++] = 0x80;
        if (buffered_ > BlockSize - 16) {
            while (buffered_ < BlockSize) buffer_[buffered_++] = 0;
            process_block(buffer_.data());
            buffered_ = 0;
        }
        while (buffered_ < BlockSize - 16) buffer_[buffered_++] = 0;
        // The length a 128-bit big-endian number: its high word 0.
        for (std::size_t i = 0; i < 8; i++) buffer_[BlockSize - 16 + i] = 0;
        for (std::size_t i = 0; i < 8; i++) buffer_[BlockSize - 1 - i] = static_cast<std::uint8_t>(bit_length >> (i * 8));
        process_block(buffer_.data());
        Digest digest{};
        for (std::size_t i = 0; i < DigestSize; i++) digest[i] = static_cast<std::uint8_t>(state_[i / 8] >> (56 - 8 * (i % 8)));
        return digest;
    }
};

}

class Sha512 {
public:
    static constexpr std::size_t DigestSize = 64;
    using Digest = std::array<std::uint8_t, DigestSize>;

private:
    detail::Sha512Core<DigestSize> core_{std::array<std::uint64_t, 8>{
        0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
        0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179}};

public:
    constexpr Sha512() noexcept = default;

    constexpr Sha512& update(std::span<const std::uint8_t> data) noexcept { core_.update(data); return *this; }
    constexpr Sha512& update(std::string_view text) noexcept { core_.update(text); return *this; }

    /// Finishes the computation. The object must not be updated afterwards.
    [[nodiscard]] constexpr Digest finish() noexcept { return core_.finish(); }

    [[nodiscard]] static constexpr Digest hash(std::string_view text) noexcept { return Sha512{}.update(text).finish(); }
    [[nodiscard]] static constexpr Digest hash(std::span<const std::uint8_t> data) noexcept { return Sha512{}.update(data).finish(); }
};

class Sha384 {
public:
    static constexpr std::size_t DigestSize = 48;
    using Digest = std::array<std::uint8_t, DigestSize>;

private:
    detail::Sha512Core<DigestSize> core_{std::array<std::uint64_t, 8>{
        0xcbbb9d5dc1059ed8, 0x629a292a367cd507, 0x9159015a3070dd17, 0x152fecd8f70e5939,
        0x67332667ffc00b31, 0x8eb44a8768581511, 0xdb0c2e0d64f98fa7, 0x47b5481dbefa4fa4}};

public:
    constexpr Sha384() noexcept = default;

    constexpr Sha384& update(std::span<const std::uint8_t> data) noexcept { core_.update(data); return *this; }
    constexpr Sha384& update(std::string_view text) noexcept { core_.update(text); return *this; }

    /// Finishes the computation. The object must not be updated afterwards.
    [[nodiscard]] constexpr Digest finish() noexcept { return core_.finish(); }

    [[nodiscard]] static constexpr Digest hash(std::string_view text) noexcept { return Sha384{}.update(text).finish(); }
    [[nodiscard]] static constexpr Digest hash(std::span<const std::uint8_t> data) noexcept { return Sha384{}.update(data).finish(); }
};

}
