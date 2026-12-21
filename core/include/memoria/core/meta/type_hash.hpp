// Copyright 2012-2026 Victor Smirnov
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

// The hash behind TypeHash: a function of a sequence of 64-bit values.
//
// The input is a byte string: the number of values, then each value, all as
// 64-bit little-endian integers. The hash is SHA-256 (FIPS 180-4) of that
// string; its first 8 bytes, read as a little-endian integer, are the
// 64-bit result. compute_full_type_hash and the profile hashes take SHA-256
// bytes the same way.
//
// The values are stored on disk (block headers, superblocks, the container
// registry): tests/golden/typehash.txt holds every value the build
// computes. Until 2026-11-28 the function was a variant of the MD5 block
// function with one word out of order and no padding; stores written
// before that do not open.
//
// Plain constexpr code: the compiler evaluates it for TypeHash, and
// tests/unit/type_hash_test.cpp calls the same functions at run time.

#include <memoria/core/tools/sha256.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>

namespace memoria::meta {

// `value` as 8 little-endian bytes.
constexpr std::array<uint8_t, 8> type_hash_bytes(uint64_t value)
{
    std::array<uint8_t, 8> bytes{};
    for (size_t c = 0; c < 8; c++) {
        bytes[c] = static_cast<uint8_t>(value >> (c * 8));
    }
    return bytes;
}

// SHA-256 of the input laid out as described at the top.
constexpr Sha256::Digest type_hash_digest(std::span<const uint64_t> values)
{
    Sha256 sha;
    auto count = type_hash_bytes(values.size());
    sha.update(std::span<const uint8_t>(count));
    for (uint64_t value: values) {
        auto bytes = type_hash_bytes(value);
        sha.update(std::span<const uint8_t>(bytes));
    }
    return sha.finish();
}

// The first 8 bytes of a digest as a little-endian integer.
constexpr uint64_t type_hash_fold(const Sha256::Digest& digest)
{
    uint64_t value = 0;
    for (size_t c = 0; c < 8; c++) {
        value |= static_cast<uint64_t>(digest[c]) << (c * 8);
    }
    return value;
}

constexpr uint64_t type_hash(std::span<const uint64_t> values) {
    return type_hash_fold(type_hash_digest(values));
}

constexpr uint64_t type_hash(std::initializer_list<uint64_t> values) {
    return type_hash(std::span<const uint64_t>(values.begin(), values.size()));
}

}
