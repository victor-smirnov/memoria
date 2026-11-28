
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

#include <memoria/store/swmr/common/swmr_store_readonly_snapshot_base.hpp>
#include <memoria/core/tools/simple_2q_cache.hpp>
#include <memoria/core/tools/uid_64.hpp>

#include <memoria/profiles/impl/cow_profile.hpp>

#include <functional>

namespace memoria {

template <typename>
class MappedSWMRStoreReadOnlySnapshot;

template <typename ChildProfile>
class MappedSWMRStoreReadOnlySnapshot<CowProfileT<ChildProfile>>:
        public SWMRStoreReadOnlySnapshotBase<CowProfileT<ChildProfile>>,
        public EnableSharedFromThis<MappedSWMRStoreReadOnlySnapshot<CowProfileT<ChildProfile>>>
{
protected:
    using Profile = CowProfileT<ChildProfile>;

    using Base = SWMRStoreReadOnlySnapshotBase<Profile>;

    using ReadOnlySnapshotPtr = SharedPtr<ISWMRStoreReadOnlySnapshot<Profile>>;

    using typename Base::ApiProfileT;
    using typename Base::Store;
    using typename Base::CDescrPtr;
    using typename Base::CtrID;
    using typename Base::StoreT;
    using typename Base::BlockID;
    using typename Base::SharedBlockPtr;
    using typename Base::SharedBlockConstPtr;
    using typename Base::BlockType;
    using typename Base::Superblock;

    using typename Base::DirectoryCtrType;
    using typename Base::HistoryCtrType;
    using typename Base::HistoryCtr;

    using typename Base::AllocationMapCtr;
    using typename Base::AllocationMapCtrType;
    using typename Base::AllocationMetadataT;

    using typename Base::SnapshotID;

    using typename Base::Shared;

    using BlockIDValueHolder = typename BlockID::ValueHolder;

    using BlockMapCtrType    = Map<BlockIDValueHolder, UID64>;
    using BlockMapCtr        = ICtrApi<BlockMapCtrType, ApiProfileT>;

    using Base::BASIC_BLOCK_SIZE;

    using Base::directory_ctr_;
    using Base::snapshot_descriptor_;
    using Base::internal_find_by_root_typed;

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

    CtrSharedPtr<BlockMapCtr> blockmap_ctr_;

    Span<uint8_t> buffer_;

    mutable boost::object_pool<BlockCacheEntry> cache_entry_pool_;
    mutable SharedBlockCache block_cache_;

    mutable boost::object_pool<detail::MMapSBPtrPooledSharedImpl> sb_shared_pool_;

    template <typename>
    friend class MappedSWMRStore;

public:
    using Base::find;
    using Base::getBlock;
    using Base::traverse_cow_containers;
    using Base::traverse_ctr_cow_tree;
    using Base::get_superblock;
    using Base::allocation_level;


    MappedSWMRStoreReadOnlySnapshot(
            SharedPtr<Store> store,
            Span<uint8_t> buffer,
            CDescrPtr& snapshot_descriptor,
            ReferenceCounterDelegate<Profile>* refcounter_delegate = nullptr
    ) :
        Base(store, snapshot_descriptor, refcounter_delegate),
        buffer_(buffer),
        block_cache_(1024*128)
    {}

    void check_profile_ctrs(const CheckResultConsumerFn& consumer) override {
        if (blockmap_ctr_) {
            blockmap_ctr_->check(consumer);
        }
    }

    void post_init() {
        auto sb = get_superblock();

        auto blockmap_root_id = sb->blockmap_root_id();
        if (blockmap_root_id.is_set())
        {
            auto ctr_ref = this->template internal_find_by_root_typed<BlockMapCtrType>(blockmap_root_id);

            blockmap_ctr_ = ctr_ref;
            blockmap_ctr_->internal_detouch_from_store();
        }

        auto directory_root_id = sb->directory_root_id();
        if (directory_root_id.is_set())
        {
            auto ctr_ref = this->template internal_find_by_root_typed<DirectoryCtrType>(directory_root_id);

            directory_ctr_ = ctr_ref;
            directory_ctr_->internal_detouch_from_store();
        }
    }

    static void init_profile_metadata()  {
        Base::init_profile_metadata();
        BlockMapCtr::template init_profile_metadata<Profile>();
    }

    uint64_t sequence_id() {
        return get_superblock()->sequence_id();
    }

    virtual SnpSharedPtr<StoreT> self_ptr()  {
        return this->shared_from_this();
    }


    using typename Base::ResolvedBlock;
    virtual ResolvedBlock resolve_block(const BlockID& block_id)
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

            // Load-time validation: once per block that enters this snapshot's cache.
            this->validate_mapped_block(buffer_.size(), block, at, level, block_id);

            BlockCacheEntry* shared = cache_entry_pool_.construct(block_id, block, at);
            shared->set_store(this);

            block_cache_.insert(shared);

            return {at * BASIC_BLOCK_SIZE, SharedBlockConstPtr{shared}};
        }
    }

    AllocationMetadataT resolve_block_allocation(const BlockID& block_id) {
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

    // The block map leaf by leaf (ISWMRStoreReadOnlySnapshot::inspect_block_map()).
    class InspectBlockMapCursor final: public IInspectCursor<SWMRBlockMapEntry> {
        using ChunkPtr = decltype(std::declval<BlockMapCtr&>().first_entry());

        SnpSharedPtr<StoreT> keep_;
        CtrSharedPtr<BlockMapCtr> map_;
        ChunkPtr chunk_;
        bool started_{false};
        size_t idx_{};

    public:
        InspectBlockMapCursor(SnpSharedPtr<StoreT> keep, CtrSharedPtr<BlockMapCtr> map):
            keep_(std::move(keep)), map_(std::move(map))
        {}

        bool next(SWMRBlockMapEntry& out) override
        {
            if (!started_) {
                started_ = true;
                if (map_) {
                    chunk_ = map_->first_entry();
                }
            }

            while (is_valid_chunk(chunk_))
            {
                auto keys = chunk_->keys();
                if (idx_ < keys.size()) {
                    auto values = chunk_->values();
                    BlockID id{keys[idx_].value_t()};
                    auto at = values[idx_].value_t();
                    out.block_id = id.as_any_id().to_u8();
                    out.position = at.value();
                    out.level = at.metadata();
                    idx_++;
                    return true;
                }
                chunk_ = chunk_->next_chunk();
                idx_ = 0;
            }
            return false;
        }
    };

    InspectCursorPtr<SWMRBlockMapEntry> inspect_block_map() override {
        return std::make_unique<InspectBlockMapCursor>(this->self_ptr(), blockmap_ctr_);
    }

    virtual void update_block_legacy(Shared* block) {
    }

    virtual void releaseBlock(Shared* block) noexcept {
        block_cache_.attach(static_cast<BlockCacheEntry*>(block), [&](BlockCacheEntry* entry){
            cache_entry_pool_.destroy(entry);
        });
    }

    virtual SharedSBPtr<Superblock> get_superblock(uint64_t pos) {
        Superblock* sb = ptr_cast<Superblock>(buffer_.data() + pos);
        return SharedSBPtr(sb, sb_shared_pool_.construct(&sb_shared_pool_));
    }

    virtual AllocationMetadataT get_allocation_metadata(const BlockID& block_id) {
        // A Cow block ID is logical; where the block is comes from the block map.
        return resolve_block_allocation(block_id);
    }

    void check_storage_specific(
            SharedBlockConstPtr block,
            const CheckResultConsumerFn& consumer
    ) {

    }
};

}
