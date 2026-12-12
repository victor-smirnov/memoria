
// Copyright 2020-2025 Victor Smirnov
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

#include <memoria/store/swmr/common/block_swmr_store_base.hpp>

#include <memoria/core/flat_map/flat_hash_map.hpp>
#include <memoria/store/swmr/common/swmr_store_readonly_snapshot_base.hpp>

#include <memoria/profiles/impl/cow_lite_profile.hpp>

#include <functional>

namespace memoria {

template <typename>
class BlockSWMRStoreReadOnlySnapshot;

template <typename ChildProfile>
class BlockSWMRStoreReadOnlySnapshot<CowLiteProfileT<ChildProfile>>:
        public SWMRStoreReadOnlySnapshotBase<CowLiteProfileT<ChildProfile>>,
        public EnableSharedFromThis<BlockSWMRStoreReadOnlySnapshot<CowLiteProfileT<ChildProfile>>>
{
protected:
    using Profile = CowLiteProfileT<ChildProfile>;

    using Base = SWMRStoreReadOnlySnapshotBase<Profile>;

    using ReadOnlySnapshotPtr = SharedPtr<ISWMRStoreReadOnlySnapshot<Profile>>;

    using typename Base::Store;
    using typename Base::CDescrPtr;
    using typename Base::Superblock;
    using typename Base::CtrID;
    using typename Base::StoreT;
    using typename Base::BlockID;
    using typename Base::SharedBlockPtr;
    using typename Base::SharedBlockConstPtr;
    using typename Base::BlockType;

    using typename Base::DirectoryCtrType;
    using typename Base::HistoryCtrType;
    using typename Base::HistoryCtr;

    using typename Base::AllocationMapCtr;
    using typename Base::AllocationMapCtrType;
    using typename Base::AllocationMetadataT;

    using typename Base::SnapshotID;

    using typename Base::Shared;

    using Base::BASIC_BLOCK_SIZE;

    using Base::store_;
    using Base::directory_ctr_;
    using Base::snapshot_descriptor_;
    using Base::internal_find_by_root_typed;
    using Base::traverse_cow_containers;
    using Base::traverse_ctr_cow_tree;
    using Base::get_superblock;

    using PinnedSharedT = PinnedShared<Shared>;

    BlockSWMRStoreBase<Profile>* block_store_;
    mutable boost::object_pool<PinnedSharedT> shared_pool_;

    template <typename>
    friend class FileSWMRStore;

public:
    using Base::find;
    using Base::getBlock;

    BlockSWMRStoreReadOnlySnapshot(
            SharedPtr<Store> store,
            BlockSWMRStoreBase<Profile>* block_store,
            CDescrPtr& snapshot_descriptor,
            ReferenceCounterDelegate<Profile>* refcounter_delegate = nullptr
    ):
        Base(store, snapshot_descriptor, refcounter_delegate),
        block_store_(block_store)
    {
    }

    void post_init() {
        auto sb = this->get_superblock(snapshot_descriptor_->superblock_ptr());

        auto root_block_id = sb->directory_root_id();
        if (root_block_id.is_set())
        {
            auto directory_ctr_ref = this->template internal_find_by_root_typed<DirectoryCtrType>(root_block_id, sb->directory_root_hash());

            directory_ctr_ = directory_ctr_ref;
            directory_ctr_->internal_detouch_from_store();
        }
    }


    uint64_t sequence_id() const {
        auto sb = get_superblock();
        return sb->sequence_id();
    }

    virtual SnpSharedPtr<StoreT> self_ptr()  {
        return this->shared_from_this();
    }

    using typename Base::ResolvedBlock;

    // While the walks of this snapshot's reader read from the device (since
    // the last question, a miss or a prefetched block): a warm walk asks
    // nothing of the cache.
    bool reads_ahead() const noexcept override {
        if (!block_store_->readahead_enabled()) {
            return false;
        }
        const uint64_t cold = block_store_->cache_cold_reads();
        return std::exchange(cold_reads_seen_, cold) != cold;
    }
    mutable uint64_t cold_reads_seen_{};

    void prefetch(std::span<const BlockID> ids) noexcept override
    {
        if (MMA_UNLIKELY(!block_store_->is_attached())) {
            return;
        }
        auto batch = block_store_->prefetch_batch();
        for (const BlockID& id: ids) {
            prefetch(id);
        }
    }

    // The ID says where the block is.
    void prefetch(const BlockID& block_id) noexcept override
    {
        uint64_t at = block_id.value().value();
        int64_t level = block_id.value().metadata();
        if (this->placement_in_store(at, level)) {
            block_store_->prefetch_block(at * BASIC_BLOCK_SIZE, BASIC_BLOCK_SIZE << level);
        }
    }

    virtual ResolvedBlock resolve_block(const BlockID& block_id, const Hash128& expected_seal = {})
    {
        uint64_t at = block_id.value().value();
        int64_t level = block_id.value().metadata();
        this->check_block_placement(at, level, block_id);

        // Validated when the cache loads it.
        // Two words: the validator stays in std::function's own buffer (no
        // allocation per call).
        const typename Base::LoadAsk ask{block_id, expected_seal};
        auto pin = block_store_->load_block_pin(at * BASIC_BLOCK_SIZE, BASIC_BLOCK_SIZE << level,
            [this, &ask](uint64_t pos, std::span<const uint8_t> bytes) -> Expected<void> {
                return this->validate_block_image(pos, bytes, ask.id, ask.seal);
            }, SEAL_NODE);
        this->attest_cached(pin, at * BASIC_BLOCK_SIZE, block_id, expected_seal);

        this->check_inspected_block(at * BASIC_BLOCK_SIZE, block_id);

        BlockType* block = ptr_cast<BlockType>(pin.data());
        Shared* shared = new (shared_pool_.malloc()) PinnedSharedT(std::move(pin), block_id, block);

        shared->set_store(this);

        return {block_id.value().value(), SharedBlockConstPtr{shared}};
    }

    AllocationMetadataT resolve_block_allocation(const BlockID& block_id)
    {
        int32_t level = block_id.value().metadata();
        int64_t id_value = static_cast<int64_t>(block_id.value().value());

        return AllocationMetadataT::from_ln(id_value, 1, level);
    }


    virtual void update_block_legacy(Shared* block) {
    }

    virtual void releaseBlock(Shared* block) noexcept {
        shared_pool_.destroy(static_cast<PinnedSharedT*>(block));
    }

    virtual SharedSBPtr<Superblock> get_superblock(uint64_t pos) {
        return block_store_->get_superblock(pos);
    }

    virtual AllocationMetadataT get_allocation_metadata(const BlockID& block_id) {
        return AllocationMetadataT::from_ln(block_id.value().value(), 1, block_id.value().metadata());
    }

    void check_storage_specific(
            SharedBlockConstPtr block,
            const CheckResultConsumerFn& consumer
    ) {
        int32_t block_size = block->memory_block_size();
        int32_t expected_block_size = (1 << block->id().value().metadata()) * BASIC_BLOCK_SIZE;

        if (block_size != expected_block_size) {
            consumer(CheckSeverity::ERROR, format_u8("Block size mismatch for block {}. Expected {}, actual {}", expected_block_size, block_size));
        }
    }
};

}
