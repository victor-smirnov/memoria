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

// Inspection of the blocks and allocations of a store (docs/datascope-design.md,
// step 5). Plain values; ids are in their canonical text form. Positions and sizes
// of allocations are in basic blocks (ISWMRStore::basic_block_size()), file
// positions in bytes.

#include <memoria/core/strings/string.hpp>
#include <memoria/core/tools/optional.hpp>
#include <memoria/api/common/ctr_api.hpp>

#include <cstdint>
#include <memory>

namespace memoria {

// A lazy, forward-only stream of inspection records: next() fills `out` and
// returns true, or returns false at the end.
template <typename T>
struct IInspectCursor {
    virtual ~IInspectCursor() noexcept = default;
    virtual bool next(T& out) = 0;
};

template <typename T>
using InspectCursorPtr = std::unique_ptr<IInspectCursor<T>>;

// One block of a snapshot, from its header and where the store keeps it.
template <typename Profile>
struct InspectBlockInfo {
    using SnapshotID = ApiProfileSnapshotID<Profile>;

    U8String block_id;
    // The UID in the block's header (CtrBlock::block_uid()).
    U8String block_uid;
    // The container whose tree holds the block; empty for the memory store's
    // root map, which has no id.
    U8String ctr_id;
    // directory, allocator, history, blockmap for the system containers; empty
    // for a data container.
    U8String system_kind;
    Optional<uint64_t> file_pos;      // bytes; SWMR only
    Optional<uint64_t> alloc_level;   // the allocation is 2^alloc_level basic blocks; SWMR only
    uint64_t size{};                  // the block's size as its header says, bytes
    uint64_t ctr_type_hash{};
    uint64_t block_type_hash{};
    SnapshotID header_snapshot_id{};  // the snapshot that wrote the block
    Optional<uint64_t> refcount;      // SWMR: the store's block counter; memory: the block's references
    U8String error;                   // why the block can't be read; empty when it can
};

// A block map entry (Cow profile): a block id and where the block is.
struct SWMRBlockMapEntry {
    U8String block_id;
    uint64_t position{};          // basic blocks
    uint64_t level{};             // allocation level
};

// A run of allocation units: at level L, `size` basic blocks from `position` in
// units of 2^L blocks, all of one status. Allocated at level L > 0 means some
// block of the unit is allocated (the upper levels are ORs of the lower ones).
struct SWMRAllocationRun {
    uint64_t position{};
    uint64_t size{};
    uint64_t level{};
    bool allocated{};
};

struct SWMRBlockCounter {
    U8String block_id;
    uint64_t refcount{};
};

}
