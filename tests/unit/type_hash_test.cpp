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

// meta::type_hash (core/meta/type_hash.hpp) at compile time and at run
// time, on the inputs the compiler sees for TypeHash. The expected values
// come from Python's hashlib, not from this code:
//
//   def th(vals):
//       b = struct.pack('<Q', len(vals)) + b''.join(struct.pack('<Q', v) for v in vals)
//       return int.from_bytes(hashlib.sha256(b).digest()[:8], 'little')
//
// tests/golden/typehash.txt holds all the values the build computes.

#include <memoria/core/meta/type_hash.hpp>
#include <memoria/core/reflection/typehash.hpp>

#include <memoria/api/map/map_api_factory.hpp>
#include <memoria/api/sequence/sequence_api_factory.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <span>
#include <vector>

using namespace memoria;

namespace {

// Opaque to the optimizer, so the hash is computed at run time.
std::vector<uint64_t> runtime_values(std::initializer_list<uint64_t> values)
{
    std::vector<uint64_t> v(values);
    volatile size_t size = v.size();
    v.resize(size);
    return v;
}

uint64_t runtime_hash(std::initializer_list<uint64_t> values)
{
    auto v = runtime_values(values);
    return meta::type_hash(std::span<const uint64_t>(v));
}

}

TEST_CASE("TypeHash of templates is type_hash of their arguments", "[meta][typehash]")
{
    // Map<BigInt, Varchar>: HashHelper<1100, TypeHashV<BigInt>, TypeHashV<Varchar>>
    static_assert(TypeHashV<BigInt> == 26 && TypeHashV<Varchar> == 28);
    constexpr uint64_t map_hash = TypeHashV<Map<BigInt, Varchar>>;
    static_assert(map_hash == 0x4ad275d7caee776bull);
    CHECK(runtime_hash({1100, 26, 28}) == map_hash);

    constexpr uint64_t seq_hash = TypeHashV<Sequence<2>>;
    static_assert(seq_hash == 0x42571a172368aed5ull);
    CHECK(runtime_hash({3948258819287234ull, 2}) == seq_hash);
}

TEST_CASE("type_hash at run time equals the compile-time value and hashlib", "[meta][typehash]")
{
    // No values, one, a few, a 64-byte input that needs a second SHA-256
    // block for its padding, values with high bits set, and several blocks.
    constexpr std::span<const uint64_t> none{};
    static_assert(meta::type_hash(none) == 0x7a0b81a1f57055afull);
    CHECK(meta::type_hash(std::span<const uint64_t>(runtime_values({}))) == 0x7a0b81a1f57055afull);

    static_assert(HashHelper<1> == 0xc1574d78b9d74d81ull);
    CHECK(runtime_hash({1}) == 0xc1574d78b9d74d81ull);

    static_assert(HashHelper<1, 2, 3, 4, 5, 6, 7> == 0xe1d1eda838c884c7ull);
    CHECK(runtime_hash({1, 2, 3, 4, 5, 6, 7}) == 0xe1d1eda838c884c7ull);

    static_assert(HashHelper<1, 2, 3, 4, 5, 6, 7, 8> == 0x9a13a40744a29001ull);
    CHECK(runtime_hash({1, 2, 3, 4, 5, 6, 7, 8}) == 0x9a13a40744a29001ull);

    static_assert(HashHelper<0xFFFFFFFFFFFFFFFFull, 0x8000000000000001ull, 3> == 0x4beb7dfd6df68120ull);
    CHECK(runtime_hash({0xFFFFFFFFFFFFFFFFull, 0x8000000000000001ull, 3}) == 0x4beb7dfd6df68120ull);

    constexpr uint64_t long_hash = HashHelper<
        0xdeadbeefcafebabeull,
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20,
        21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40
    >;
    static_assert(long_hash == 0x244da46871ed3271ull);
    CHECK(runtime_hash({
        0xdeadbeefcafebabeull,
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20,
        21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40
    }) == long_hash);
}

TEST_CASE("type_hash is SHA-256 of the length-prefixed little-endian values", "[meta][typehash]")
{
    auto v = runtime_values({0x1111111122222222ull, 0x3333333344444444ull});
    std::span<const uint64_t> s(v);

    CHECK(meta::type_hash_bytes(0x0102030405060708ull) ==
          std::array<uint8_t, 8>{0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01});

    // sha256(pack('<QQQ', 2, 0x1111111122222222, 0x3333333344444444))
    constexpr std::array<uint8_t, 32> expected {
        0x67, 0xa3, 0x7a, 0x28, 0x25, 0x43, 0xa1, 0xd7, 0x3f, 0xb4, 0x10, 0x67, 0xe2, 0x6b, 0xd9, 0xc3,
        0x89, 0xce, 0x3b, 0xfb, 0xd6, 0x69, 0x32, 0xc5, 0x13, 0xea, 0xf6, 0xc9, 0x06, 0x77, 0xe1, 0x46
    };
    auto digest = meta::type_hash_digest(s);
    CHECK(digest == expected);

    // The first 8 digest bytes, little-endian.
    CHECK(meta::type_hash_fold(digest) == 0xd7a14325287aa367ull);
    CHECK(meta::type_hash(s) == 0xd7a14325287aa367ull);
}
