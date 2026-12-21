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

// The memory store's seals (docs/merkle-design.md 2.6): a block is hashed in
// its image form, serialized as the image keeps it, the block pointers
// resolved to the blocks' uids; the serialized header's run-time fields (the
// cache traits, the reference counter, the seal) are hashed as zeros.

#include <memoria/core/tools/block_hash.hpp>
#include <memoria/profiles/common/block_operations.hpp>
#include <memoria/profiles/common/common.hpp>

#include <cstring>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace memoria {

template <typename Profile>
struct MemoryImageSeal {
    using BlockType  = ProfileBlockType<Profile>;
    using BlockID    = ProfileBlockID<Profile>;
    using SnapshotID = ProfileSnapshotID<Profile>;

    // AbstractPage::cow_serialize(): the cache traits (2 bytes), the block
    // size, two type hashes, two positions, the uid, the snapshot ID; then the
    // reference counter (8 bytes) and the seal (16).
    static constexpr size_t TRAITS_SIZE = 2;
    static constexpr size_t REFS_OFFSET = TRAITS_SIZE + sizeof(uint32_t) + 4 * sizeof(uint64_t)
            + sizeof(std::remove_cvref_t<decltype(std::declval<const BlockID&>().value())>)
            + sizeof(SnapshotID);
    static constexpr size_t SEAL_OFFSET = REFS_OFFSET + sizeof(int64_t);
    static constexpr size_t HEADER_END  = SEAL_OFFSET + sizeof(Hash128);

    // The hash of a block's image bytes.
    static Hash128 hash(std::span<const uint8_t> image) noexcept
    {
        const HashHole holes[] = {
            {0, TRAITS_SIZE},
            {REFS_OFFSET, HEADER_END - REFS_OFFSET},
        };
        return block_hash(image, std::span<const HashHole>(holes));
    }

    // The seal the image bytes carry (they are at least HEADER_END long).
    static Hash128 seal_in(std::span<const uint8_t> image) noexcept
    {
        Hash128 seal;
        std::memcpy(&seal, image.data() + SEAL_OFFSET, sizeof(seal));
        return seal;
    }

    // The block's image form, hashed. `resolver` gives a reference's image
    // ID; `scratch` is reused between calls.
    static Hash128 of(
            const BlockType* block,
            const IBlockOperations<Profile>& ops,
            const typename IBlockOperations<Profile>::IDValueResolver& resolver,
            std::vector<uint8_t>& scratch
    )
    {
        scratch.resize(block->memory_block_size());
        const size_t size = ops.serialize(block, scratch.data(), &resolver);
        const std::span<const uint8_t> image(scratch.data(), size);
#ifndef NDEBUG
        // The offsets are the serializer's: the counter and the seal are
        // where they are written.
        int64_t refs;
        std::memcpy(&refs, image.data() + REFS_OFFSET, sizeof(refs));
        if (MMA_UNLIKELY(refs != block->references() || seal_in(image) != block->seal())) {
            panic("MemoryImageSeal: the serialized header's layout is not the one assumed");
        }
#endif
        return hash(image);
    }
};

}
