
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

#include <memoria/store/swmr/common/swmr_store_writable_snapshot_base.hpp>
#include <memoria/store/swmr/common/block_swmr_store_base.hpp>
#include <memoria/store/swmr/common/allocation_pool.hpp>

#include <unordered_map>
#include <memoria/core/tools/uid_64.hpp>

#include <memoria/profiles/impl/cow_profile.hpp>

#include <boost/pool/object_pool.hpp>

#include <type_traits>



namespace memoria {

template <typename>
class BlockSWMRStoreReadOnlySnapshot;

template <typename>
class BlockSWMRStoreWritableSnapshot;

template <typename ChildProfile>
class BlockSWMRStoreWritableSnapshot<CowProfileT<ChildProfile>>:
        public SWMRStoreWritableSnapshotBase<CowProfileT<ChildProfile>>,
        public EnableSharedFromThis<BlockSWMRStoreWritableSnapshot<CowProfileT<ChildProfile>>>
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

    using PinnedSharedT = PinnedShared<Shared>;

    // Where a block is: its position (in 4K units) and level.
    struct Placement {
        uint64_t at;
        int64_t level;
    };
    // The positions this snapshot has looked up or allocated, in front of
    // the BlockMap; cleared when it grows past PLACEMENTS_MAX.
    static constexpr size_t PLACEMENTS_MAX = 1 << 18;

    using Base::BASIC_BLOCK_SIZE;
    using Base::store_;
    using Base::state_;
    using Base::snapshot_descriptor_;

    BlockSWMRStoreBase<Profile>* block_store_;

    CtrSharedPtr<BlockMapCtr> blockmap_ctr_;
    bool updating_blockmap_{false};

    mutable boost::object_pool<PinnedSharedT> shared_pool_;
    std::unordered_map<BlockID, Placement> placements_;

    // B8 (docs/cow-block-ids.md): the new IDs waiting for the flush point,
    // in counter order. A level below zero: the block is removed already.
    struct PendingId {
        UID256 id;
        uint64_t at;
        int64_t level;
    };
    std::vector<PendingId> pending_ids_;
    bool defer_block_ids_{true};

    PendingId* find_pending(const UID256& id) noexcept
    {
        if (pending_ids_.empty()) {
            return nullptr;
        }
        const UID256& first = pending_ids_.front().id;
        if (id.counter() < first.counter() || id.atom(1) != first.atom(1) ||
                id.atom(2) != first.atom(2) || id.atom(3) != first.atom(3)) {
            return nullptr;
        }
        auto ii = std::lower_bound(pending_ids_.begin(), pending_ids_.end(), id.counter(),
            [](const PendingId& p, uint64_t counter) { return p.id.counter() < counter; });
        if (ii != pending_ids_.end() && ii->id == id) {
            return &*ii;
        }
        return nullptr;
    }

    // Marks the BlockMap update in progress (register_block_id()).
    class BlockMapUpdateScope {
        bool& flag_;
    public:
        BlockMapUpdateScope(BlockSWMRStoreWritableSnapshot& snp): flag_(snp.updating_blockmap_)
        {
            if (MMA_UNLIKELY(flag_)) {
                snp.fail_snapshot("Internal error: nested BlockMap update");
            }
            flag_ = true;
        }
        ~BlockMapUpdateScope() noexcept { flag_ = false; }
    };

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

    BlockSWMRStoreWritableSnapshot(
            SharedPtr<Store> store,
            BlockSWMRStoreBase<Profile>* block_store,
            CDescrPtr& snapshot_descriptor,
            RemovingBlocksConsumerFn removing_blocks_consumer_fn = RemovingBlocksConsumerFn{}
    ) :
        Base(store, snapshot_descriptor, store.get(), removing_blocks_consumer_fn),
        block_store_(block_store)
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
            auto ctr_ref = this->template internal_find_by_root_typed<BlockMapCtrType>(blockmap_root_id, get_superblock()->blockmap_root_hash());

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

    // From the store's counter (docs/cow-block-ids.md, B1): a commit's
    // new blocks take consecutive IDs and few BlockMap leaves.
    virtual BlockID newId() override {
        return BlockID{get_superblock()->make_block_id()};
    }

    virtual SnpSharedPtr<StoreT> my_self_ptr()  override {
        return this->shared_from_this();
    }

    virtual uint64_t get_memory_size()  override {
        return block_store_->buffer_size();
    }


    virtual SharedSBPtr<Superblock> new_superblock(uint64_t pos) override {
        return block_store_->create_superblock(pos);
    }

    void remember_placement(const BlockID& id, uint64_t at, int64_t level)
    {
        if (placements_.size() >= PLACEMENTS_MAX) {
            placements_.clear();
        }
        placements_[id] = Placement{at, level};
    }

    // Where a block is: a type3 ID (a BlockMap block) says it, others are
    // looked up in the BlockMap.
    // This snapshot's new IDs (B8) and placements, then the store's (B7),
    // then the BlockMap.
    Placement placement_of(const BlockID& block_id)
    {
        Placement p;
        if (MMA_UNLIKELY(block_id.value().is_type3()))
        {
            p.at = block_id.value().counter();
            p.level = block_id.value().metadata();
            return p;
        }

        if (const PendingId* pp = find_pending(block_id.value())) {
            if (MMA_UNLIKELY(pp->level < 0)) {
                MEMORIA_MAKE_GENERIC_ERROR("Block {} of this snapshot is removed", block_id).do_throw();
            }
            return Placement{pp->at, pp->level};
        }

        auto ii = placements_.find(block_id);
        if (ii != placements_.end()) {
            return ii->second;
        }

        if (block_store_->placement_cache().find(block_id.value(), p.at, p.level)) {
            return p;
        }

        if (MMA_UNLIKELY(!blockmap_ctr_)) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "Block ID {} needs the BlockMap, and the snapshot has none open (a damaged BlockMap root?)", block_id));
        }
        {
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
        }

        remember_placement(block_id, p.at, p.level);
        return p;
    }


    using typename Base::ResolvedBlock;

    virtual ResolvedBlock resolve_block(const BlockID& block_id, const Hash128& expected_seal = {}) override
    {
        this->check_readable();
        Placement p = placement_of(block_id);
        this->check_block_placement(p.at, p.level, block_id);

        // Validated when the cache loads it: blocks of older snapshots. The
        // blocks of this snapshot were made in memory by this process.
        // Two words: the validator stays in std::function's own buffer (no
        // allocation per call).
        const typename Base::LoadAsk ask{block_id, expected_seal};
        auto pin = block_store_->load_block_pin(p.at * BASIC_BLOCK_SIZE, BASIC_BLOCK_SIZE << p.level,
            [this, &ask](uint64_t pos, std::span<const uint8_t> bytes) -> Expected<void> {
                if (ptr_cast<const BlockType>(bytes.data())->snapshot_id() == snapshot_id()) {
                    // Its own block, written back before the commit: sealed
                    // when written (S2), verified as any (S3).
                    LOGOS_TRY_VOID(this->verify_block_seal(bytes, ask.id, ask.seal));
                    return this->check_reload(bytes, ask.id);
                }
                // An older block where this snapshot wrote one (a lost
                // write) is not the one it wrote (MR-3).
                LOGOS_TRY_VOID(this->validate_block_image(pos, bytes, ask.id, ask.seal));
                return this->check_reload(bytes, ask.id);
            }, SEAL_NODE);
        this->attest_cached(pin, p.at * BASIC_BLOCK_SIZE, block_id, expected_seal);

        BlockType* block = ptr_cast<BlockType>(pin.data());
        Shared* shared = new (shared_pool_.malloc()) PinnedSharedT(std::move(pin), block_id, block);
        shared->set_store(this);
        shared->set_mutable(block->snapshot_id() == snapshot_id() && this->reloads_mutable());
        // A block of this snapshot reloaded after an eviction is changed in
        // place again: dirty, so that its next eviction writes it.
        if (shared->is_mutable()) {
            block_store_->block_cache().mark_dirty(static_cast<PinnedSharedT*>(shared)->pin());
        }

        return {p.at * BASIC_BLOCK_SIZE, SharedBlockConstPtr{shared}};
    }

    bool block_resident(const BlockID& block_id) override {
        return block_store_->block_cache().resident(placement_of(block_id).at * BASIC_BLOCK_SIZE);
    }

    void mark_sealed(const SharedBlockConstPtr& block) noexcept override {
        static_cast<PinnedSharedT*>(block.shared())->pin().mark_sealed();
    }

    AllocationMetadataT resolve_block_allocation(const BlockID& block_id) override
    {
        Placement p = placement_of(block_id);
        return AllocationMetadataT::from_ln(p.at, 1, p.level);
    }



    // A block made and removed in this snapshot before the flush point
    // leaves the pending list: its ID never enters the BlockMap (B8).
    void note_dead_block_id(const BlockID& id) override
    {
        if (id.is_set() && !id.value().is_type3())
        {
            if (PendingId* pp = find_pending(id.value()); pp && defer_block_ids_) {
                pp->level = -1;
                return;
            }
            this->dead_ids_freed_.push_back(id);
        }
    }

    // B6, B9 (docs/cow-block-ids.md): once the dead IDs are a quarter of
    // the BlockMap, a commit removes the smallest, at least DEAD_IDS_STEP and
    // twice as many as the last commit added, until they are less than a
    // quarter. In windows of SWEEP_WINDOW entries: the window is read, removed
    // by position, and its live entries are inserted back as one batch, so a
    // leaf is copied once a window.
    static constexpr size_t DEAD_IDS_MIN_DEFAULT = 1024;
    // MEMORIA_COW_DEAD_IDS_MIN: a smaller trigger for the tests (the crash
    // gate's stores are too small to reach the default).
    // Read at each prepare(), so that a test sets it for its own stores.
    static size_t dead_ids_min()
    {
        if (const char* env = std::getenv("MEMORIA_COW_DEAD_IDS_MIN")) {
            return static_cast<size_t>(std::strtoull(env, nullptr, 10));
        }
        return DEAD_IDS_MIN_DEFAULT;
    }
    // MEMORIA_COW_DEAD_IDS_SHARE: the trigger's share of the BlockMap, 1/N
    // (4 by default), smaller for the crash gate.
    static size_t dead_ids_share()
    {
        if (const char* env = std::getenv("MEMORIA_COW_DEAD_IDS_SHARE")) {
            return std::max<size_t>(1, static_cast<size_t>(std::strtoull(env, nullptr, 10)));
        }
        return 4;
    }
    static constexpr size_t DEAD_IDS_STEP = 512;
    static constexpr size_t SWEEP_WINDOW = 256;
    // The fewest entries a BlockMap leaf a batch fills holds, for the
    // budgets (a 4K leaf holds about 80).
    static constexpr size_t LEAF_ENTRIES_MIN = 8;
    static constexpr size_t APPEND_CHUNK = 32;

    uint64_t batch_budget(size_t entries) const {
        return blockmap_update_cost() +
            (entries / LEAF_ENTRIES_MIN + 2) * Base::node_blocks(*blockmap_ctr_);
    }

    // B8: before the flush point a new block costs the BlockMap its share of
    // the batch the pending IDs make, not an update of its own.
    uint64_t blockmap_cost_for(uint64_t blocks) const override
    {
        if (!blockmap_ctr_ || !defer_block_ids_ || this->init_store_mode_) {
            return Base::blockmap_cost_for(blocks);
        }
        return batch_budget(pending_ids_.size() + blocks);
    }

    void remove_dead_block_ids() override
    {
        const auto& dead = block_store_->dead_block_ids();
        if (!blockmap_ctr_ || dead.size() < dead_ids_min() ||
                dead.size() * dead_ids_share() < static_cast<size_t>(blockmap_ctr_->size())) {
            return;
        }

        const size_t target = std::max(DEAD_IDS_STEP, 2 * block_store_->dead_block_ids_added_last());
        auto& cache = block_store_->placement_cache();
        std::vector<std::pair<UID256, UID64>> live;
        live.reserve(SWEEP_WINDOW);

        size_t d = 0;
        while (d < dead.size() && d < target && dead.size() - d >= dead_ids_min() &&
               (dead.size() - d) * dead_ids_share() >= static_cast<size_t>(blockmap_ctr_->size()))
        {
            // Removal and insertion: twice the paths, the leaves of the window.
            // A sweep may wait: a store short of space skips it.
            if (!this->open_blockmap_update_window(
                    blockmap_update_cost() + batch_budget(SWEEP_WINDOW), "a BlockMap sweep window", true)) {
                break;
            }

            const UID256 first = dead[d].value();
            const size_t d0 = d;
            size_t scanned = 0;
            int64_t p0{};
            UID256 last = first;
            live.clear();
            {
                auto ii = blockmap_ctr_->find(first);
                if (MMA_UNLIKELY(!ii->is_found(first))) {
                    this->fail_snapshot(format_u8("Internal error: dead block ID {} is not in the BlockMap", dead[d]));
                }
                p0 = ii->entry_offset();

                bool first_chunk = true;
                for (auto chunk = ii; is_valid_chunk(chunk) && scanned < SWEEP_WINDOW; chunk = chunk->next_chunk())
                {
                    auto keys = chunk->keys();
                    auto values = chunk->values();
                    size_t c = first_chunk ? chunk->entry_offset_in_chunk() : 0;
                    first_chunk = false;
                    for (; c < chunk->chunk_size() && scanned < SWEEP_WINDOW; c++, scanned++)
                    {
                        const UID256 key = keys[c];
                        if (d < dead.size() && key == dead[d].value()) {
                            d++;
                        }
                        else {
                            live.emplace_back(key, values[c]);
                        }
                        last = key;
                    }
                }
            }

            // Every dead ID below the window's end is in it: the list and the
            // BlockMap are both sorted.
            if (MMA_UNLIKELY(d < dead.size() && dead[d] < BlockID{last})) {
                this->fail_snapshot(format_u8("Internal error: dead block ID {} is not in the BlockMap", dead[d]));
            }

            {
                BlockMapUpdateScope scope(*this);
                this->do_with_reserved_allocator([&](){
                    blockmap_ctr_->remove(p0, p0 + static_cast<int64_t>(scanned));
                    if (!live.empty())
                    {
                        size_t i = 0;
                        auto producer = [&](auto& buf) {
                            for (; i < live.size(); i++) {
                                buf.keys().append(live[i].first);
                                buf.values().append(live[i].second);
                            }
                            return true;
                        };
                        if (p0 == blockmap_ctr_->size()) {
                            blockmap_ctr_->append(producer);
                        }
                        else {
                            blockmap_ctr_->insert(first, producer);
                        }
                    }
                });
            }

            for (size_t k = d0; k < d; k++) {
                placements_.erase(dead[k]);
                cache.erase(dead[k].value());
            }
        }

        this->dead_ids_swept_ = d;
    }

    // B8: the flush point. The new IDs are above every key of the BlockMap
    // (B3), appended in chunks, each a BlockMap update from the reserve with
    // a safe point before it; a refill there adds its IDs to the end of the
    // list. After it, new IDs are upserted one by one.
    void flush_block_ids() override
    {
        size_t next = 0;
        while (next < pending_ids_.size())
        {
            this->open_blockmap_update_window(batch_budget(APPEND_CHUNK), "the BlockMap append of new IDs");

            const size_t end = std::min(next + APPEND_CHUNK, pending_ids_.size());
            bool any = false;
            for (size_t c = next; c < end; c++) {
                any |= pending_ids_[c].level >= 0;
            }
            if (!any) {
                next = end;
                continue;
            }

            BlockMapUpdateScope scope(*this);
            this->do_with_reserved_allocator([&](){
                blockmap_ctr_->append([&](auto& buf) {
                    for (; next < end; next++) {
                        const PendingId& p = pending_ids_[next];
                        if (p.level >= 0) {
                            buf.keys().append(p.id);
                            buf.values().append(UID64{p.at, static_cast<uint64_t>(p.level)});
                        }
                    }
                    return true;
                });
            });
        }
        defer_block_ids_ = false;
    }

    // B7: what this snapshot looked up or made is committed now. The cache
    // takes the IDs with the store's base (not the BlockMap's own, TYPE3).
    void publish_placements() override
    {
        auto& cache = block_store_->placement_cache();
        cache.set_base(get_superblock()->block_id_base());
        for (const PendingId& p: pending_ids_) {
            if (p.level >= 0) {
                cache.insert(p.id, p.at, p.level);
            }
        }
        for (const auto& [id, p]: placements_) {
            cache.insert(id.value(), p.at, p.level);
        }
        placements_.clear();
        pending_ids_.clear();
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
    // Before the flush point (B8) the ID waits in the pending list. Returns
    // whether the BlockMap has it now.
    bool register_block_id(const BlockID& id, uint64_t at, int32_t level)
    {
        if (defer_block_ids_ && !this->init_store_mode_) {
            pending_ids_.push_back(PendingId{id.value(), at, level});
            return false;
        }

        BlockMapUpdateScope scope(*this);
        this->do_with_reserved_allocator([&](){
            blockmap_ctr_->upsert_key(id.value(), UID64{at, static_cast<uint64_t>(level)});
        });
        return true;
    }

    virtual Shared* allocate_block(uint64_t at, size_t size, bool for_idmap) override
    {
        // Zeroed by the cache.
        auto pin = block_store_->create_block_pin(at * BASIC_BLOCK_SIZE, size, true, SEAL_NODE);
        uint8_t* block_addr = pin.data();

        BlockID id;

        if (!for_idmap) {
            id = newId();
            if (register_block_id(id, at, allocation_level(size))) {
                remember_placement(id, at, allocation_level(size));
            }
        }
        else {
            id = BlockID{UID256::make_type3(UID256{}, static_cast<uint64_t>(allocation_level(size)), at)};
        }

        BlockType* block = new (block_addr) BlockType(id);

        block->set_memory_block_size(size);
        block->snapshot_id() = snapshot_id();

        Shared* shared = new (shared_pool_.malloc()) PinnedSharedT(std::move(pin), id, block);
        shared->set_store(this);
        shared->set_mutable(true);

        return shared;
    }

    virtual Shared* allocate_block_from(const BlockType* source, uint64_t at, bool for_idmap) override
    {
        size_t block_size = source->memory_block_size();

        auto pin = block_store_->create_block_pin(at * BASIC_BLOCK_SIZE, block_size, false, SEAL_NODE);
        uint8_t* block_addr = pin.data();
        std::memcpy(block_addr, source, block_size);

        BlockID id;

        if (!for_idmap) {
            id = newId();
            if (register_block_id(id, at, allocation_level(block_size))) {
                remember_placement(id, at, allocation_level(block_size));
            }
        }
        else {
            id = BlockID{UID256::make_type3(UID256{}, static_cast<uint64_t>(allocation_level(block_size)), at)};
        }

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
    // The height changes with the root only: the cost is computed again
    // when the BlockMap has a new root (B6, costs).
    mutable uint64_t blockmap_cost_version_{};
    mutable uint64_t blockmap_cost_{};

    virtual uint64_t blockmap_update_cost() const override
    {
        if (!blockmap_ctr_) {
            return 0;
        }

        if (MMA_UNLIKELY(blockmap_cost_version_ != this->blockmap_root_version_))
        {
            uint64_t height = blockmap_ctr_->tree_height() + 1;
            blockmap_cost_ = (2 * height + 1) * Base::node_blocks(*blockmap_ctr_);
            blockmap_cost_version_ = this->blockmap_root_version_;
        }
        return blockmap_cost_;
    }
};

}
