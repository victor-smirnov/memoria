
// Copyright 2013-2025 Victor Smirnov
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

#include <memoria/core/types.hpp>
#include <memoria/profiles/common/common.hpp>

#include <memoria/profiles/common/block.hpp>
#include <memoria/core/container/ctr_referenceable.hpp>

#include <memoria/core/memory/memory.hpp>
#include <memoria/profiles/common/container_operations.hpp>

#include <memoria/core/tools/generic_error.hpp>
#include <memoria/core/error.hpp>
#include <memoria/core/memory/object_pool.hpp>
#include <memoria/core/tools/checks.hpp>

#include <memory>
#include <typeinfo>

namespace memoria {

// Reads of an inspection (docs/store-spec.md ST5). An inspection open
// validates each block it loads; a block that fails is CORRUPT_DATA to the
// containers' code (it trusts what it loads), and is given as it is only to
// reads in an InspectRawReads scope: the introspection's node relations, which
// show a corrupt node and validate what they show. Per thread: a store is used
// by one thread (ST6).
inline thread_local bool inspect_raw_reads_active = false;

class InspectRawReads {
    bool prev_;
public:
    InspectRawReads() noexcept: prev_(inspect_raw_reads_active) { inspect_raw_reads_active = true; }
    ~InspectRawReads() noexcept { inspect_raw_reads_active = prev_; }
    InspectRawReads(const InspectRawReads&) = delete;
    InspectRawReads& operator=(const InspectRawReads&) = delete;
};

template <typename Profile>
struct IStoreBase: IStoreApiBase<ApiProfile<Profile>> {

    using ApiProfileT   = ApiProfile<Profile>;

    using MyType        = IStoreBase<Profile>;

    using BlockType     = ProfileBlockType<Profile>;
    using ID            = ProfileBlockID<Profile>;
    using BlockID       = ProfileBlockID<Profile>;
    using BlockGUID     = ProfileBlockGUID<Profile>;
    using SnapshotID    = ProfileSnapshotID<Profile>;
    using CtrID         = ProfileCtrID<Profile>;

    using SharedBlockPtr        = ProfileSharedBlockPtr<Profile>;
    using SharedBlockConstPtr   = ProfileSharedBlockConstPtr<Profile>;
    
    // The block interface of the B-tree (docs/error-model.md). Reading a
    // block fails with I/O errors and with CORRUPT_DATA: a block is validated
    // when it enters memory (validate_loaded_block()). A mutating container
    // operation reserves its blocks first (reserve_blocks()); after that
    // createBlock() and cloneBlock() do not fail for lack of space.
    virtual Expected<BlockID> getRootID(const CtrID& ctr_id) = 0;
    virtual Expected<void> setRoot(const CtrID& ctr_id, const BlockID& root) = 0;

    virtual Expected<bool> hasRoot(const CtrID& ctr_id) = 0;
    virtual CtrID createCtrName() = 0;

    virtual Expected<SharedBlockConstPtr> getBlock(const BlockID& id) = 0;

    // getBlock() through a reference that carries the block's hash
    // (docs/merkle-design.md E1): a store that loads the block from a device
    // refuses it, CORRUPT_DATA, when its seal is not `expected_seal`. Only at
    // the load; a resident block is not checked again. A zero hash checks
    // nothing (R1). The default ignores the hash.
    virtual Expected<SharedBlockConstPtr> getChildBlock(const BlockID& id, const Hash128& expected_seal) {
        (void)expected_seal;
        return getBlock(id);
    }

    // A hint that getBlock(id) follows soon (readahead, docs/io-stack-design.md
    // I3 R2): a store that reads blocks from a device may start loading it.
    // Never fails; the default does nothing.
    virtual void prefetch(const BlockID& id) noexcept { (void)id; }
    // Several at once: a store may read adjacent ones together.
    virtual void prefetch(std::span<const BlockID> ids) noexcept {
        for (const BlockID& id: ids) {
            prefetch(id);
        }
    }
    // Whether prefetch() does anything: a walk asks before it collects ids.
    virtual bool reads_ahead() const noexcept { return false; }

    virtual Expected<SharedBlockPtr> createBlock(int32_t initial_size, const CtrID& ctr_id) = 0;
    virtual Expected<SharedBlockPtr> cloneBlock(const SharedBlockConstPtr& block, const CtrID& ctr_id) = 0;

    // Space for a mutation of container `ctr_id` that may create up to
    // `blocks` blocks of `block_size` bytes (-1: the store's default size).
    // OUT_OF_SPACE before the mutation changes anything; once it succeeds,
    // createBlock() and cloneBlock() of the mutation do not fail for lack of
    // space. What it means per store is documented with each store.
    virtual Expected<void> reserve_blocks(const CtrID& ctr_id, uint64_t blocks, int32_t block_size) = 0;

    // The same for a removal. A store may keep room that only removals use
    // (an insert refused for space leaves room for removals that make it):
    // SWMR does (docs/error-model.md, "Failed mutations and space").
    virtual Expected<void> reserve_blocks_to_free(const CtrID& ctr_id, uint64_t blocks, int32_t block_size) {
        return reserve_blocks(ctr_id, blocks, block_size);
    }

    // False for a store that has nothing to reserve (no fixed capacity):
    // mutations then call reserve_blocks() with no blocks, which only checks
    // that the snapshot can be updated, and skip the root read the count
    // needs.
    virtual bool reserves_space() const noexcept {
        return true;
    }

    // The size of a block createBlock() makes for -1, and the largest block
    // it makes. A container whose nodes do not fit the largest is not
    // created. The defaults are the memory store's: blocks from the heap.
    virtual int32_t default_block_size() const noexcept {
        return DEFAULT_BLOCK_SIZE;
    }

    virtual int32_t max_block_size() const noexcept {
        return 1 << 24;
    }

    // A mutating container operation returned an error: the trees may be
    // changed halfway. A writable snapshot becomes FAILED, and the only
    // operation left on it is rollback. Read-only snapshots ignore it.
    virtual void mark_failed(const Error& cause) noexcept = 0;

    virtual BlockID newId() = 0;
    virtual SnapshotID snaphsot_Id() const = 0;

    // memory pool allocator
    virtual void* allocateMemory(size_t size) = 0;
    virtual void freeMemory(void* ptr) noexcept = 0;

    virtual bool isActive() const = 0;

    virtual void flush_open_containers() = 0;

    virtual void on_ctr_drop(const CtrID& ctr_id) = 0;

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> find(const CtrID& ctr_id) = 0;
    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> from_root_id(const BlockID& root_block_id) = 0;

    virtual void check(const CheckResultConsumerFn& consumer) = 0;
    virtual void check_storage(SharedBlockConstPtr block, const CheckResultConsumerFn& consumer) = 0;

    virtual void walkContainers(ContainerWalker<Profile>* walker, const char* allocator_descr = nullptr) = 0;

    virtual bool drop_ctr(const CtrID& ctr_id) = 0;

    // Whether a container may reference `ctr_id` (set_ctr_reference()):
    // a store refuses the IDs of its own system containers, which a drop of
    // the referencing container would drop. INVALID_ARGUMENT if not.
    virtual Expected<void> check_ctr_reference(const CtrID& ctr_id) {
        (void)ctr_id;
        return {};
    }

    virtual U8String ctr_type_name(const CtrID& ctr_id) = 0;

    virtual ObjectPools& object_pools() const = 0;

    virtual void start_no_reentry(const CtrID& ctr_id) = 0;
    virtual void finish_no_reentry(const CtrID& ctr_id) noexcept = 0;

    void with_no_reentry(const CtrID& ctr_id, const std::function<void ()>& fn) {
        start_no_reentry(ctr_id);
        try {
            fn();
            finish_no_reentry(ctr_id);
        }
        catch (...) {
            finish_no_reentry(ctr_id);
            throw;
        }
    }

    template <typename T>
    T with_no_reentry(const CtrID& ctr_id, const std::function<T ()>& fn) {
        start_no_reentry(ctr_id);
        try {
            auto rtn = fn();
            finish_no_reentry(ctr_id);
            return std::move(rtn);
        }
        catch (...) {
            finish_no_reentry(ctr_id);
            throw;
        }
    }

    // with_no_reentry() for a function that returns Expected.
    template <typename Fn>
    auto with_no_reentry_expected(const CtrID& ctr_id, Fn&& fn) -> std::invoke_result_t<Fn>
    {
        start_no_reentry(ctr_id);
        auto result = std::forward<Fn>(fn)();
        finish_no_reentry(ctr_id);
        return result;
    }

    virtual bool is_allocated(const BlockID& block_id) {
        return true;
    }
};





template <typename Profile>
struct IStore: IStoreBase<Profile> {
    using Base = IStoreBase<Profile>;

    using typename Base::SharedBlockPtr;
    using typename Base::SharedBlockConstPtr;
    using typename Base::BlockType;
    using typename Base::CtrID;
    using typename Base::BlockID;

    using Shared = typename SharedBlockPtr::Shared;

    virtual SnpSharedPtr<IStore> self_ptr() = 0;

    virtual Expected<void> updateBlock(Shared* block) = 0;
    virtual Expected<void> resizeBlock(Shared* block, int32_t new_size) = 0;
    virtual void releaseBlock(Shared* block) noexcept = 0;
    virtual Expected<void> removeBlock(const BlockID& id) = 0;
};



template <typename Profile>
struct ICowStore: IStoreBase<Profile> {
    using Base = IStoreBase<Profile>;

    using typename Base::SharedBlockPtr;
    using typename Base::SharedBlockConstPtr;
    using typename Base::BlockID;
    using typename Base::CtrID;

    using Shared = typename SharedBlockPtr::Shared;

    virtual SnpSharedPtr<ICowStore> self_ptr() = 0;

    virtual Expected<void> ref_block(const BlockID& block_id) = 0;
    virtual Expected<void> unref_block(const BlockID& block_id) = 0;

    virtual void releaseBlock(Shared* block) noexcept = 0;
    virtual Expected<void> updateBlock(Shared* block) = 0;

    virtual void traverse_ctr(
            const BlockID& root_block,
            BTreeTraverseNodeHandler<Profile>& node_handler
    ) = 0;

    virtual Expected<void> check_updates_allowed() = 0;

    // False: the store counts no references of a node's children when the
    // node is copied (docs/oltp-store-design.md, P3).
    virtual bool cow_has_counters() const {return true;}

    // The children of the node `block_id` went to another node (a copy, a
    // resize, a merge); the B-tree drops its reference to `block_id` next. A
    // store that counts no children's references then frees the node alone,
    // not its subtree. Counting stores ignore it.
    virtual void content_moved_from(const BlockID& block_id) noexcept {
        (void)block_id;
    }
};


}
