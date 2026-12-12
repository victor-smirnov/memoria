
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

#include <memoria/core/flat_map/flat_hash_map.hpp>
#include <memoria/store/swmr/common/swmr_store_writable_snapshot_base.hpp>
#include <memoria/store/swmr/common/block_swmr_store_base.hpp>
#include <memoria/store/swmr/common/allocation_pool.hpp>

#include <memoria/profiles/impl/cow_lite_profile.hpp>

#include <boost/pool/object_pool.hpp>

#include <type_traits>


namespace memoria {

template <typename>
class BlockSWMRStoreReadOnlySnapshot;


template <typename>
class BlockSWMRStoreWritableSnapshot;

template <typename ChildProfile>
class BlockSWMRStoreWritableSnapshot<CowLiteProfileT<ChildProfile>>:
        public SWMRStoreWritableSnapshotBase<CowLiteProfileT<ChildProfile>>,
        public EnableSharedFromThis<BlockSWMRStoreWritableSnapshot<CowLiteProfileT<ChildProfile>>>
{
    using Profile = CowLiteProfileT<ChildProfile>;

    using Base = SWMRStoreWritableSnapshotBase<CowLiteProfileT<ChildProfile>>;

    using typename Base::Store;
    using typename Base::CDescrPtr;

    using typename Base::StoreT;
    using typename Base::SnapshotID;
    using typename Base::BlockID;
    using typename Base::SharedBlockPtr;
    using typename Base::SharedBlockConstPtr;
    using typename Base::BlockType;
    using typename Base::ApiProfileT;
    using typename Base::Superblock;

    using typename Base::AllocationMapCtr;
    using typename Base::AllocationMapCtrType;

    using typename Base::HistoryCtr;
    using typename Base::HistoryCtrType;
    using typename Base::CounterStorageT;
    using typename Base::CounterBlockT;

    using typename Base::DirectoryCtrType;
    using typename Base::Shared;
    using typename Base::RemovingBlocksConsumerFn;
    using typename Base::AllocationMetadataT;

    using CtrID = ProfileCtrID<Profile>;

    using typename Base::State;
    using Base::BASIC_BLOCK_SIZE;
    using Base::store_;
    using Base::state_;
    using Base::newId;

    using PinnedSharedT = PinnedShared<Shared>;

    BlockSWMRStoreBase<Profile>* block_store_;
    mutable boost::object_pool<PinnedSharedT> shared_pool_;

public:
    using Base::check;
    using Base::snapshot_id;
    using Base::CustomLog2;

    BlockSWMRStoreWritableSnapshot(
            SharedPtr<Store> store,
            BlockSWMRStoreBase<Profile>* block_store,
            CDescrPtr& snapshot_descriptor,
            RemovingBlocksConsumerFn removing_blocks_consumer_fn = RemovingBlocksConsumerFn{}
    ) :
        Base(store, snapshot_descriptor, store.get(), removing_blocks_consumer_fn),
        block_store_(block_store)
    {}

    SnpSharedPtr<StoreT> my_self_ptr()  override {
        return this->shared_from_this();
    }

    virtual uint64_t get_memory_size()  override {
        return block_store_->buffer_size();
    }


    virtual SharedSBPtr<Superblock> new_superblock(uint64_t pos) override {
        return block_store_->create_superblock(pos);
    }


    using typename Base::ResolvedBlock;

    virtual ResolvedBlock resolve_block(const BlockID& block_id, const Hash128& expected_seal = {}) override
    {
        this->check_readable();
        if (block_id)
        {
            uint64_t at = block_id.value().value();
            int64_t level = block_id.value().metadata();
            this->check_block_placement(at, level, block_id);

            // Validated when the cache loads it: blocks of older snapshots
            // (this snapshot's own, evicted and reloaded, were made here).
            // Two words: the validator stays in std::function's own buffer (no
            // allocation per call).
            const typename Base::LoadAsk ask{block_id, expected_seal};
            auto pin = block_store_->load_block_pin(at * BASIC_BLOCK_SIZE, BASIC_BLOCK_SIZE << level,
                [this, &ask](uint64_t pos, std::span<const uint8_t> bytes) -> Expected<void> {
                    if (ptr_cast<const BlockType>(bytes.data())->snapshot_id() == snapshot_id()) {
                        // Its own block, written back before the commit:
                        // sealed when written (S2), verified as any (S3).
                        LOGOS_TRY_VOID(this->verify_block_seal(bytes, ask.id, ask.seal));
                    return this->check_reload(bytes, ask.id);
                    }
                    // An older block where this snapshot wrote one (a lost
                // write) is not the one it wrote (MR-3).
                LOGOS_TRY_VOID(this->validate_block_image(pos, bytes, ask.id, ask.seal));
                return this->check_reload(bytes, ask.id);
                }, SEAL_NODE);
            this->attest_cached(pin, at * BASIC_BLOCK_SIZE, block_id, expected_seal);

            BlockType* block = ptr_cast<BlockType>(pin.data());
            Shared* shared = new (shared_pool_.malloc()) PinnedSharedT(std::move(pin), block_id, block);
            shared->set_store(this);
            shared->set_mutable(block->snapshot_id() == snapshot_id() && this->reloads_mutable());
            // A block of this snapshot reloaded after an eviction is changed in
            // place again: dirty, so that its next eviction writes it.
            if (shared->is_mutable()) {
                block_store_->block_cache().mark_dirty(static_cast<PinnedSharedT*>(shared)->pin());
            }

            return {block_id.value().value() * BASIC_BLOCK_SIZE, SharedBlockConstPtr{shared}};
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("BlockId is null").do_throw();
        }
    }

    bool block_resident(const BlockID& block_id) override {
        return block_store_->block_cache().resident(block_id.value().value() * BASIC_BLOCK_SIZE);
    }

    void mark_sealed(const SharedBlockConstPtr& block) noexcept override {
        static_cast<PinnedSharedT*>(block.shared())->pin().mark_sealed();
    }

    AllocationMetadataT resolve_block_allocation(const BlockID& block_id) override
    {
        int32_t level = block_id.value().metadata();
        int64_t id_value = static_cast<int64_t>(block_id.value().value());

        return AllocationMetadataT::from_ln(id_value, 1, level);
    }


    virtual Shared* allocate_block(uint64_t at, size_t size, bool for_idmap) override
    {
        int32_t scale_factor = size / BASIC_BLOCK_SIZE;
        uint64_t level = CustomLog2(scale_factor);

        UID64 bid{at, level};
        BlockID id{bid};

        // Zeroed by the cache.
        auto pin = block_store_->create_block_pin(at * BASIC_BLOCK_SIZE, size, true, SEAL_NODE);

        BlockType* block = new (pin.data()) BlockType(id);

        block->set_memory_block_size(size);
        block->snapshot_id() = snapshot_id();

        Shared* shared = new (shared_pool_.malloc()) PinnedSharedT(std::move(pin), id, block);
        shared->set_store(this);
        shared->set_mutable(true);

        return shared;
    }

    virtual Shared* allocate_block_from(const BlockType* source, uint64_t at, bool for_idmap) override
    {
        int32_t size = source->memory_block_size();

        auto pin = block_store_->create_block_pin(at * BASIC_BLOCK_SIZE, size, false, SEAL_NODE);
        uint8_t* block_addr = pin.data();
        std::memcpy(block_addr, source, size);
        int32_t scale_factor = size / BASIC_BLOCK_SIZE;
        uint64_t level = CustomLog2(scale_factor);

        UID64 bid{at, level};
        auto id = BlockID{bid};
        BlockType* new_block = ptr_cast<BlockType>(block_addr);
        new_block->id() = id;
        new_block->snapshot_id() = snapshot_id();

        new_block->set_references(0);

        Shared* shared = new (shared_pool_.malloc()) PinnedSharedT(std::move(pin), id, new_block);
        shared->set_store(this);
        shared->set_mutable(true);

        return shared;
    }


    virtual void update_block_legacy(Shared* block) override {
    }

    virtual void releaseBlock(Shared* block) noexcept override {
        shared_pool_.destroy(static_cast<PinnedSharedT*>(block));
    }

    // This snapshot's own superblock is changed in place: dirty, as a
    // block of this snapshot (resolve_block()).
    virtual SharedSBPtr<Superblock> get_superblock(uint64_t pos) override {
        auto sb = block_store_->get_superblock(pos);
        if (pos == this->snapshot_descriptor_->superblock_ptr()) {
            sb.flush();
        }
        return sb;
    }

    virtual AllocationMetadataT get_allocation_metadata(const BlockID& block_id) override
    {
        return AllocationMetadataT::from_ln(
            (int64_t)block_id.value().value(),
            1,
            (int32_t)block_id.value().metadata()
        );
    }

    void check_storage_specific(
            SharedBlockConstPtr block,
            const CheckResultConsumerFn& consumer
    ) override
    {
        int32_t block_size = block->memory_block_size();
        int32_t expected_block_size = (1 << block->id().value().metadata()) * BASIC_BLOCK_SIZE;

        if (block_size != expected_block_size) {
            consumer(CheckSeverity::ERROR, format_u8("Block size mismatch for block {}. Expected {}, actual {}", expected_block_size, block_size));
        }
    }

};

}
