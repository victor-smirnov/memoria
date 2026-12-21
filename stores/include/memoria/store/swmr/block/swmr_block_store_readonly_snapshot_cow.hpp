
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
#include <memoria/store/swmr/common/block_swmr_store_base.hpp>

#include <unordered_map>
#include <memoria/core/tools/uid_64.hpp>

#include <memoria/profiles/impl/cow_profile.hpp>

#include <functional>

namespace memoria {

template <typename>
class BlockSWMRStoreReadOnlySnapshot;

template <typename ChildProfile>
class BlockSWMRStoreReadOnlySnapshot<CowProfileT<ChildProfile>>:
        public SWMRStoreReadOnlySnapshotBase<CowProfileT<ChildProfile>>,
        public EnableSharedFromThis<BlockSWMRStoreReadOnlySnapshot<CowProfileT<ChildProfile>>>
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

    using PinnedSharedT = PinnedShared<Shared>;

    // Where a block is: its position (in 4K units) and level.
    struct Placement {
        uint64_t at;
        int64_t level;
    };
    CtrSharedPtr<BlockMapCtr> blockmap_ctr_;

    BlockSWMRStoreBase<Profile>* block_store_;

    mutable boost::object_pool<PinnedSharedT> shared_pool_;

    template <typename>
    friend class FileSWMRStore;

public:
    using Base::find;
    using Base::getBlock;
    using Base::traverse_cow_containers;
    using Base::traverse_ctr_cow_tree;
    using Base::get_superblock;
    using Base::allocation_level;


    BlockSWMRStoreReadOnlySnapshot(
            SharedPtr<Store> store,
            BlockSWMRStoreBase<Profile>* block_store,
            CDescrPtr& snapshot_descriptor,
            ReferenceCounterDelegate<Profile>* refcounter_delegate = nullptr
    ) :
        Base(store, snapshot_descriptor, refcounter_delegate),
        block_store_(block_store)
    {}

    void check_profile_ctrs(const CheckResultConsumerFn& consumer) override {
        if (blockmap_ctr_) {
            blockmap_ctr_->check(consumer);
        }
        check_block_ids(consumer);
    }

    void for_each_mapped_block_id(const std::function<void (const BlockID&)>& fn) override
    {
        if (blockmap_ctr_) {
            blockmap_ctr_->for_each([&](const auto& key, const auto&) {
                fn(BlockID{key});
            });
        }
    }

    // B3 (docs/cow-block-ids.md): every block ID with the store's base is
    // below the counter, so the counter never gives an ID a block holds.
    void check_block_ids(const CheckResultConsumerFn& consumer)
    {
        auto sb = get_superblock();
        const UID256& base = sb->block_id_base();
        const uint64_t next = sb->next_block_id();
        SWMRBlockCounters<Profile> counters;
        this->build_block_refcounters(counters);
        counters.for_each([&](const BlockID& block_id, uint64_t) {
            const UID256& id = block_id.value();
            bool same_base = true;
            for (size_t c = 1; c < UID256::NUM_ATOMS - 1; c++) {
                same_base &= id.atom(c) == base.atom(c);
            }
            if (same_base && id.atom(0) >= next) {
                consumer(CheckSeverity::ERROR, format_u8(
                    "Block {} has the store's ID base and a counter of {}, not below the next, {}",
                    block_id, id.atom(0), next
                ));
            }
        });
    }

    void post_init() {
        auto sb = get_superblock();

        auto blockmap_root_id = sb->blockmap_root_id();
        if (blockmap_root_id.is_set())
        {
            if (MMA_UNLIKELY(!blockmap_root_id.value().is_type3())) {
                throw_error(make_error(ErrorCode::CORRUPT_DATA,
                    "The BlockMap root {} is not a BlockMap node's ID", blockmap_root_id));
            }
            auto ctr_ref = this->template internal_find_by_root_typed<BlockMapCtrType>(blockmap_root_id, sb->blockmap_root_hash());

            blockmap_ctr_ = ctr_ref;
            blockmap_ctr_->internal_detouch_from_store();
        }

        auto directory_root_id = sb->directory_root_id();
        if (directory_root_id.is_set())
        {
            auto ctr_ref = this->template internal_find_by_root_typed<DirectoryCtrType>(directory_root_id, sb->directory_root_hash());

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
    // Where a block is: a type3 ID (a BlockMap block) says it, others are
    // looked up in the BlockMap.
    // The store's placements of committed blocks first (docs/cow-block-ids.md,
    // B7): a reader's blocks are committed, so what its BlockMap says goes
    // there too.
    bool in_blockmap_find_{};

    Placement placement_of(const BlockID& block_id)
    {
        Placement p;
        if (MMA_UNLIKELY(block_id.value().is_type3()))
        {
            p.at = block_id.value().counter();
            p.level = block_id.value().metadata();
            return p;
        }

        auto& cache = block_store_->placement_cache();
        if (cache.find(block_id.value(), p.at, p.level)) {
            return p;
        }

        // Loaded data: an ID that is not the BlockMap's own (TYPE3) needs
        // the BlockMap, and a damaged superblock may name one as its root.
        if (MMA_UNLIKELY(!blockmap_ctr_)) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "Block ID {} needs the BlockMap, and the snapshot has none open (a damaged BlockMap root?)", block_id));
        }
        // The BlockMap's own blocks are TYPE3: a lookup in the BlockMap while
        // one runs is a BlockMap node naming another block, damage (Q-R20:
        // an endless recursion, a stack overflow).
        if (MMA_UNLIKELY(in_blockmap_find_)) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "Block ID {} is named by a BlockMap node, and is not the BlockMap's (a damaged BlockMap)", block_id));
        }
        struct InFind {
            bool& f;
            explicit InFind(bool& x): f(x) { f = true; }
            ~InFind() { f = false; }
        } in_find{in_blockmap_find_};
        auto jj = blockmap_ctr_->find(block_id.value());
        if (jj->is_found(block_id.value())) {
            p.at = jj->current_value().value();
            p.level = jj->current_value().metadata();
        }
        else {
            // ER3: an ID read from a node that the BlockMap does not have.
                throw_error(make_error(ErrorCode::CORRUPT_DATA,
                    "Block ID {} is not in the BlockMap (a damaged node references it)", block_id));
        }

        cache.set_base(get_superblock()->block_id_base());
        cache.insert(block_id.value(), p.at, p.level);
        return p;
    }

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
        // The placements first, then the batch: a BlockMap lookup that
        // reads a node waited on a prefetch of it in this fiber's own
        // unsubmitted plug (a node at a position the batch had asked for:
        // a damaged store) and hung.
        std::vector<Placement> placements;
        try {
            placements.reserve(ids.size());
            for (const BlockID& id: ids) {
                try {
                    Placement p = placement_of(id);
                    if (this->placement_in_store(p.at, p.level)) {
                        placements.push_back(p);
                    }
                }
                catch (...) {
                    // A hint: getBlock() reports what is wrong.
                }
            }
        }
        catch (...) {
            return;
        }
        auto batch = block_store_->prefetch_batch();
        for (const Placement& p: placements) {
            block_store_->prefetch_block(p.at * BASIC_BLOCK_SIZE, BASIC_BLOCK_SIZE << p.level);
        }
    }

    // Where the block is, by the BlockMap (the lookup getBlock() would make;
    // its placement is remembered for it).
    void prefetch(const BlockID& block_id) noexcept override
    {
        try {
            Placement p = placement_of(block_id);
            if (this->placement_in_store(p.at, p.level)) {
                block_store_->prefetch_block(p.at * BASIC_BLOCK_SIZE, BASIC_BLOCK_SIZE << p.level);
            }
        }
        catch (...) {
            // A hint: getBlock() reports what is wrong.
        }
    }

    virtual ResolvedBlock resolve_block(const BlockID& block_id, const Hash128& expected_seal = {})
    {
        Placement p = placement_of(block_id);
        this->check_block_placement(p.at, p.level, block_id);

        // Validated when the cache loads it.
        // Two words: the validator stays in std::function's own buffer (no
        // allocation per call).
        const typename Base::LoadAsk ask{block_id, expected_seal};
        auto pin = block_store_->load_block_pin(p.at * BASIC_BLOCK_SIZE, BASIC_BLOCK_SIZE << p.level,
            [this, &ask](uint64_t pos, std::span<const uint8_t> bytes) -> Expected<void> {
                return this->validate_block_image(pos, bytes, ask.id, ask.seal);
            }, SEAL_NODE);
        this->attest_cached(pin, p.at * BASIC_BLOCK_SIZE, block_id, expected_seal);

        this->check_inspected_block(p.at * BASIC_BLOCK_SIZE, block_id);

        BlockType* block = ptr_cast<BlockType>(pin.data());
        Shared* shared = new (shared_pool_.malloc()) PinnedSharedT(std::move(pin), block_id, block);
        shared->set_store(this);

        return {p.at * BASIC_BLOCK_SIZE, SharedBlockConstPtr{shared}};
    }

    AllocationMetadataT resolve_block_allocation(const BlockID& block_id) {
        Placement p = placement_of(block_id);
        return AllocationMetadataT::from_ln(p.at, 1, p.level);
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
                    BlockID id{keys[idx_]};
                    auto at = values[idx_];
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
        shared_pool_.destroy(static_cast<PinnedSharedT*>(block));
    }

    virtual SharedSBPtr<Superblock> get_superblock(uint64_t pos) {
        return block_store_->get_superblock(pos);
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
