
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

#include <memoria/store/swmr/mapped/swmr_mapped_store_common.hpp>
#include <memoria/store/swmr/common/swmr_store_writable_snapshot_base.hpp>
#include <memoria/store/swmr/common/allocation_pool.hpp>

#include <memoria/core/tools/simple_2q_cache.hpp>
#include <memoria/core/tools/uid_64.hpp>

#include <memoria/profiles/impl/cow_profile.hpp>

#include <boost/pool/object_pool.hpp>

#include <type_traits>



namespace memoria {

template <typename>
class MappedSWMRStoreReadOnlySnapshot;

template <typename>
class MappedSWMRStoreWritableSnapshot;

template <typename ChildProfile>
class MappedSWMRStoreWritableSnapshot<CowProfileT<ChildProfile>>:
        public SWMRStoreWritableSnapshotBase<CowProfileT<ChildProfile>>,
        public EnableSharedFromThis<MappedSWMRStoreWritableSnapshot<CowProfileT<ChildProfile>>>
{
    using Profile = CowProfileT<ChildProfile>;

    using Base = SWMRStoreWritableSnapshotBase<Profile>;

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

    using BlockIDValueHolder = typename BlockID::ValueHolder;

    using BlockMapCtrType    = Map<BlockIDValueHolder, UID64>;
    using BlockMapCtr        = ICtrApi<BlockMapCtrType, ApiProfileT>;

    class CacheEntryBase: public Shared {
        uint64_t file_pos_;
    public:
        CacheEntryBase(const BlockID& id, BlockType* block, uint64_t file_pos)  :
            Shared(id, block, 0), file_pos_(file_pos)
        {}

        uint64_t file_pos() const  {return file_pos_;}
    };

    using SharedBlockCache = SimpleTwoQueueCache<BlockID, CacheEntryBase>;
    using BlockCacheEntry = typename SharedBlockCache::EntryT;

    using Base::BASIC_BLOCK_SIZE;
    using Base::store_;
    using Base::state_;
    using Base::snapshot_descriptor_;

    Span<uint8_t> buffer_;

    CtrSharedPtr<BlockMapCtr> blockmap_ctr_;
    bool updating_blockmap_{false};

    mutable boost::object_pool<BlockCacheEntry> cache_entry_pool_;
    mutable SharedBlockCache block_cache_;
    mutable boost::object_pool<detail::MMapSBPtrPooledSharedImpl> sb_shared_pool_;

public:
    using Base::check;
    using Base::init_snapshot;
    using Base::init_store_snapshot;
    using Base::newId;
    using Base::unref_ctr_root;
    using Base::get_superblock;
    using Base::snapshot_id;
    using Base::CustomLog2;
    using Base::allocation_level;

    MappedSWMRStoreWritableSnapshot(
            SharedPtr<Store> store,
            Span<uint8_t> buffer,
            CDescrPtr& snapshot_descriptor,
            RemovingBlocksConsumerFn removing_blocks_consumer_fn = RemovingBlocksConsumerFn{}
    ) :
        Base(store, snapshot_descriptor, store.get(), removing_blocks_consumer_fn),
        buffer_(buffer),
        block_cache_(1024*128)
    {}

    void init_idmap() override
    {
        auto sb = get_superblock();

        this->template internal_init_system_ctr<BlockMapCtrType>(
            blockmap_ctr_,
            sb->blockmap_root_id(),
            BlockMapCtrID
        );

    }

    void open_idmap() override
    {
        auto blockmap_root_id = get_superblock()->blockmap_root_id();
        if (blockmap_root_id.is_set())
        {
            auto ctr_ref = this->template internal_find_by_root_typed<BlockMapCtrType>(blockmap_root_id);

            blockmap_ctr_ = ctr_ref;
            blockmap_ctr_->internal_detouch_from_store();
        }
    }

    void drop_idmap() override
    {
        auto sb = get_superblock();
        if (sb->blockmap_root_id().is_set()) {
            unref_ctr_root(sb->blockmap_root_id());
        }
    }

    virtual BlockID newId() override {
        return ProfileTraits<Profile>::make_random_block_id();
    }

    virtual SnpSharedPtr<StoreT> my_self_ptr()  override {
        return this->shared_from_this();
    }

    virtual uint64_t get_memory_size()  override {
        return buffer_.size();
    }


    virtual SharedSBPtr<Superblock> new_superblock(uint64_t pos) override {
        Superblock* sb = new (buffer_.data() + pos) Superblock();
        return SharedSBPtr(sb, sb_shared_pool_.construct(&sb_shared_pool_));
    }


    using typename Base::ResolvedBlock;

    virtual ResolvedBlock resolve_block(const BlockID& block_id) override
    {
        auto existing_entry = block_cache_.get(block_id);
        if (existing_entry)
        {
            BlockCacheEntry* shared = *existing_entry;
            return {shared->file_pos() * BASIC_BLOCK_SIZE, SharedBlockConstPtr{shared}};
        }
        else {
            uint64_t at;
            int64_t level;

            if (MMA_UNLIKELY(block_id.value().is_type3()))
            {
                at = block_id.value().counter();
                level = block_id.value().metadata();
            }
            else {
                auto ii = blockmap_ctr_->find(block_id.value());
                if (ii->is_found(block_id.value())) {
                    at = ii->current_value().value_t().value();
                    level = ii->current_value().value_t().metadata();
                }
                else {
                    MEMORIA_MAKE_GENERIC_ERROR("Can't find block ID {} in the BlockMap", block_id).do_throw();
                }
            }

            BlockType* block = ptr_cast<BlockType>(buffer_.data() + at * BASIC_BLOCK_SIZE);

            // Load-time validation of blocks of older snapshots. The blocks
            // of this snapshot were made in memory by this process (and may be
            // halfway through an update when they are evicted).
            if (block->snapshot_id() != snapshot_id()) {
                this->validate_mapped_block(buffer_.size(), block, at, level, block_id);
            }

            BlockCacheEntry* shared = cache_entry_pool_.construct(block_id, block, at);
            shared->set_store(this);

            shared->set_mutable(block->snapshot_id() == snapshot_id());

            block_cache_.insert(shared);

            return {at * BASIC_BLOCK_SIZE, SharedBlockConstPtr{shared}};
        }
    }

    AllocationMetadataT resolve_block_allocation(const BlockID& block_id) override
    {
        auto existing_entry = block_cache_.get(block_id);
        if (existing_entry)
        {
            BlockCacheEntry* shared = *existing_entry;
            return AllocationMetadataT::from_ln(
                shared->file_pos(),
                1,
                allocation_level(shared->ptr()->memory_block_size())
            );
        }
        else {
            uint64_t at;
            int64_t level;

            if (MMA_UNLIKELY(block_id.value().is_type3()))
            {
                at = block_id.value().counter();
                level = block_id.value().metadata();
            }
            else {
                auto ii = blockmap_ctr_->find(block_id.value());
                if (ii->is_found(block_id.value()))
                {
                    at = ii->current_value().value_t().value();
                    level = ii->current_value().value_t().metadata();
                }
                else {
                    MEMORIA_MAKE_GENERIC_ERROR("Can't find block ID {} in the BlockMap", block_id).do_throw();
                }
            }

            return AllocationMetadataT::from_ln(at, 1, level);
        }
    }



    // Maps a new block ID to the block's position. The block map's own
    // blocks come from the reserve: a refill here would copy allocation map
    // blocks, whose IDs are upserted into this same map while it is in the
    // middle of an update. An update of the BlockMap must never start while
    // another one is in progress: the outer update holds a path into the
    // tree, and the inner one would invalidate it without any error until
    // the tree is read again. The allocation policy of
    // SWMRStoreWritableSnapshotBase rules this out, and this check makes a
    // violation fail the snapshot instead of corrupting the tree.
    void register_block_id(const BlockID& id, uint64_t at, int32_t level)
    {
        if (MMA_UNLIKELY(updating_blockmap_)) {
            this->fail_snapshot("Internal error: nested BlockMap update");
        }

        updating_blockmap_ = true;
        try {
            this->do_with_reserved_allocator([&](){
                blockmap_ctr_->upsert_key(id.value(), UID64{at, static_cast<uint64_t>(level)});
            });
        }
        catch (...) {
            updating_blockmap_ = false;
            throw;
        }
        updating_blockmap_ = false;
    }

    virtual Shared* allocate_block(uint64_t at, size_t size, bool for_idmap) override
    {
        uint8_t* block_addr = buffer_.data() + at * BASIC_BLOCK_SIZE;

        std::memset(block_addr, 0, size);

        BlockID id;

        if (!for_idmap) {
            id = newId();
            register_block_id(id, at, allocation_level(size));
        }
        else {
            id = BlockID{UID256::make_type3(UID256{}, static_cast<uint64_t>(allocation_level(size)), at)};
        }

        BlockType* block = new (block_addr) BlockType(id);

        block->set_memory_block_size(size);
        block->snapshot_id() = snapshot_id();

        BlockCacheEntry* shared = cache_entry_pool_.construct(id, block, at);
        shared->set_store(this);
        shared->set_mutable(true);

        block_cache_.insert(shared);

        return shared;
    }

    virtual Shared* allocate_block_from(const BlockType* source, uint64_t at, bool for_idmap) override
    {
        uint8_t* block_addr = buffer_.data() + at * BASIC_BLOCK_SIZE;

        size_t block_size = source->memory_block_size();

        std::memcpy(block_addr, source, block_size);

        BlockID id;

        if (!for_idmap) {
            id = newId();
            register_block_id(id, at, allocation_level(block_size));
        }
        else {
            id = BlockID{UID256::make_type3(UID256{}, static_cast<uint64_t>(allocation_level(block_size)), at)};
        }

        BlockType* new_block = ptr_cast<BlockType>(block_addr);
        new_block->id() = id;
        new_block->snapshot_id() = snapshot_id();

        new_block->set_references(0);

        BlockCacheEntry* shared = cache_entry_pool_.construct(id, new_block, at);
        shared->set_store(this);
        shared->set_mutable(true);

        block_cache_.insert(shared);

        return shared;
    }


    virtual void update_block_legacy(Shared* block) override {
    }

    virtual void releaseBlock(Shared* block) noexcept override {
        block_cache_.attach(static_cast<BlockCacheEntry*>(block), [&](BlockCacheEntry* entry){
            cache_entry_pool_.destroy(entry);
        });
    }

    virtual SharedSBPtr<Superblock> get_superblock(uint64_t pos) override {
        Superblock* sb = ptr_cast<Superblock>(buffer_.data() + pos);
        return SharedSBPtr(sb, sb_shared_pool_.construct(&sb_shared_pool_));
    }

    virtual AllocationMetadataT get_allocation_metadata(const BlockID& block_id) override {
        // A Cow block ID is logical; where the block is comes from the block map.
        return resolve_block_allocation(block_id);
    }

    void check_storage_specific(
            SharedBlockConstPtr block,
            const CheckResultConsumerFn& consumer
    ) override
    {}

    // The BlockMap is not listed in the directory, so the base class check
    // does not visit its blocks.
    void check_profile_ctrs(const CheckResultConsumerFn& consumer) override {
        if (blockmap_ctr_) {
            blockmap_ctr_->check(consumer);
        }
    }

    // U from the comment on block allocation in
    // SWMRStoreWritableSnapshotBase: inserting the ID of a new block into the
    // BlockMap copies at most the H nodes of its path and creates at most
    // H + 1 nodes by splitting. H is the height plus one, so that the bound
    // holds after a root split during the budgeted update.
    virtual uint64_t blockmap_update_cost() const override
    {
        if (!blockmap_ctr_) {
            return 0;
        }

        uint64_t height = blockmap_ctr_->tree_height() + 1;
        return (2 * height + 1) * Base::node_blocks(*blockmap_ctr_);
    }
};

}
