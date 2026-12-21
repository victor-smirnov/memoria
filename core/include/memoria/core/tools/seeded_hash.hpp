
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

#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <random>

namespace memoria {

// A seed drawn once per process from std::random_device.
inline uint64_t process_hash_seed() noexcept
{
    static const uint64_t seed = [] {
        std::random_device rd;
        return (uint64_t(rd()) << 32) ^ uint64_t(rd());
    }();
    return seed;
}

// A hash for integer keys chosen by someone else (a peer's call IDs): the
// key mixed with a per-process seed (splitmix64's finalizer). std::hash of
// an integer is the integer, and keys picked against the table's slot
// function all land in one slot: ska::flat_hash_map then doubles its table
// on every probe past log2(slots), until memory runs out (M-R15). About 4
// instructions more than the identity.
template <std::integral T>
struct SeededHash {
    std::size_t operator()(T key) const noexcept
    {
        uint64_t z = static_cast<uint64_t>(key) + process_hash_seed() + 0x9e3779b97f4a7c15ull;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return static_cast<std::size_t>(z ^ (z >> 31));
    }
};

}
