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

// Block hashes (docs/merkle-design.md): XXH3-128 of a block's canonical bytes,
// the seal a block carries in its header and its parent in the reference.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace memoria {

// 16 bytes; zero is "not yet known" (a reference to a child made by the
// running snapshot, before its commit).
struct Hash128 {
    uint64_t lo{};
    uint64_t hi{};

    constexpr bool is_zero() const noexcept { return lo == 0 && hi == 0; }
    friend constexpr bool operator==(const Hash128&, const Hash128&) noexcept = default;

    // 32 hex digits, high half first (as XXH3's canonical form).
    std::string to_string() const;
};

static_assert(sizeof(Hash128) == 16);

// A range of a block left out of its hash: hashed as zeros.
struct HashHole {
    size_t offset;
    size_t size;
};

// XXH3-128 (seed 0) of `bytes`.
Hash128 block_hash(std::span<const uint8_t> bytes) noexcept;

// XXH3-128 of `bytes` with the `holes` hashed as zeros (the holes in increasing
// order, not overlapping, inside the bytes; each at most 64 bytes): the same
// value as block_hash() of a copy with the holes zeroed.
Hash128 block_hash(std::span<const uint8_t> bytes, std::span<const HashHole> holes) noexcept;

}
