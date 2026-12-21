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

#include <memoria/core/tools/block_hash.hpp>

#define XXH_INLINE_ALL
#define XXH_STATIC_LINKING_ONLY
#include "third_party/xxhash/xxhash.h"

#include <cstdio>
#include <cstdlib>

namespace memoria {

std::string Hash128::to_string() const
{
    char buf[33];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                  static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo));
    return std::string(buf, 32);
}

Hash128 block_hash(std::span<const uint8_t> bytes) noexcept
{
    XXH128_hash_t h = XXH3_128bits(bytes.data(), bytes.size());
    return Hash128{h.low64, h.high64};
}

Hash128 block_hash(std::span<const uint8_t> bytes, std::span<const HashHole> holes) noexcept
{
    static constexpr uint8_t zeros[64] = {};

    XXH3_state_t state;
    XXH3_INITSTATE(&state);
    XXH3_128bits_reset(&state);

    size_t at = 0;
    for (const HashHole& hole: holes) {
        if (hole.offset < at || hole.offset + hole.size > bytes.size() || hole.size > sizeof(zeros)) {
            std::abort();   // a programming error: the holes are the block type's own
        }
        XXH3_128bits_update(&state, bytes.data() + at, hole.offset - at);
        XXH3_128bits_update(&state, zeros, hole.size);
        at = hole.offset + hole.size;
    }
    XXH3_128bits_update(&state, bytes.data() + at, bytes.size() - at);

    XXH128_hash_t h = XXH3_128bits_digest(&state);
    return Hash128{h.low64, h.high64};
}

}
