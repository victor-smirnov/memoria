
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

#include <chrono>
#include <memoria/store/swmr/common/swmr_store_snapshot_base.hpp>
#include <memoria/store/swmr/common/allocation_pool.hpp>
#include <memoria/store/swmr/common/swmr_store_counters.hpp>
#include <memoria/store/swmr/common/per_block.hpp>

#include <memoria/core/flat_map/flat_hash_map.hpp>


namespace memoria {

template <typename Profile> class SWMRStoreBase;
template <typename Profile> class SWMRStoreReadOnlySnapshotBase;

struct InitStoreTag{};

struct RWCounter {
    int64_t value{};
    auto inc()  {
        return ++value;
    }

    bool dec(int64_t other) noexcept
    {
        value--;
        return (other + value) == 0;
    }
};

template <typename Profile>
class SWMRStoreWritableSnapshotBase:
        public SWMRStoreSnapshotBase<Profile>,
        public ISWMRStoreWritableSnapshot<ApiProfile<Profile>>
{
protected:
    using Base = SWMRStoreSnapshotBase<Profile>;

    using typename ISWMRStoreWritableSnapshot<ApiProfile<Profile>>::ROStoreSnapshotPtr;
    using MyType = SWMRStoreWritableSnapshotBase;

    using typename Base::Store;
    using typename Base::CDescrPtr;
    using typename Base::SnapshotDescriptorT;
    using typename Base::SnapshotID;
    using typename Base::BlockID;
    using typename Base::BlockIDValueHolder;
    using typename Base::SharedBlockPtr;
    using typename Base::SharedBlockConstPtr;
    using typename Base::BlockType;

    using typename Base::ApiProfileT;
    using typename Base::StoreT;

    using typename Base::AllocationMapCtr;
    using typename Base::AllocationMapCtrType;

    using typename Base::HistoryCtr;
    using typename Base::HistoryCtrType;
    using typename Base::CounterStorageT;
    using typename Base::Superblock;
    using typename Base::Shared;

    using typename Base::DirectoryCtrType;

    using Base::ref_block;
    using Base::unref_block;
    using Base::unref_ctr_root;

    using Base::directory_ctr_;
    using Base::allocation_map_ctr_;
    using Base::history_ctr_;
    using Base::createCtrName;
    using Base::getRootID;
    using Base::getBlock;
    using Base::instance_pool;

    using Base::store_;
    using Base::snapshot_descriptor_;
    using Base::refcounter_delegate_;
    using Base::get_superblock;
    using Base::is_transient;
    using Base::is_system_snapshot;

    using Base::ALLOCATION_MAP_LEVELS;
    using Base::BASIC_BLOCK_SIZE;
    using Base::SUPERBLOCK_ALLOCATION_LEVEL;
    using Base::SUPERBLOCK_SIZE;
    using Base::SUPERBLOCKS_RESERVED;
    using Base::MAX_BLOCK_SIZE;

    using CtrID = ProfileCtrID<Profile>;

    using AllocationMetadataT = AllocationMetadata<ApiProfileT>;
    using ParentCommit        = SnpSharedPtr<SWMRStoreReadOnlySnapshotBase<Profile>>;

    using BlockCleanupHandler = std::function<void ()>;

    using RemovingBlocksConsumerFn = typename Store::RemovingBlockConsumerFn;

    using CounterBlockT       = SWMRCounterBlock<Profile>;
    using AllocationPoolT = AllocationPool<ApiProfileT, 9>;


    CtrSharedPtr<AllocationMapCtr> consistency_point_allocation_map_ctr_;
    CtrSharedPtr<AllocationMapCtr> head_allocation_map_ctr_;
    AllocationPoolT* allocation_pool_;
    ArenaBuffer<AllocationMetadataT> awaiting_init_allocations_;

    bool populating_allocation_pool_{};
    int32_t allocate_reserved_{};
    int32_t forbid_allocations_{};
    bool init_store_mode_{};
    // grow_store() is running: no growth inside a growth.
    bool growing_{};
    uint64_t freed_blocks_{};      // see freed_blocks()
    uint64_t m1_sealed_{};         // see m1_sealed()

    bool allocator_map_cloned_{};

    class FlagScope {
        bool& flag_;
    public:
        FlagScope(bool& flag)  : flag_(flag) {
            flag_ = true;
        }
        ~FlagScope() noexcept  {
            flag_ = false;
        }
    };

    template <typename TT>
    class CounterScope {
        TT& cntr_;
    public:
        CounterScope(TT& cntr)  : cntr_(cntr) {
            ++cntr_;
        }
        ~CounterScope() noexcept {
            --cntr_;
        }
    };

    SnapshotID parent_snapshot_id_;

    ArenaBuffer<AllocationMetadataT> postponed_deallocations_;

    // The blocks prepare() frees (R6, docs/raw-device-design.md): held out
    // of its flush, forgotten by commit(), released by a rollback, which
    // keeps their snapshots (their bytes may be in the cache only).
    ArenaBuffer<AllocationMetadataT> forget_at_commit_;

    void free_at_commit(Span<const AllocationMetadataT> extents)
    {
        forget_at_commit_.push_back(extents);
        store_->hold_blocks(extents, true);
    }

    // Cow (docs/cow-block-ids.md, B6, B9): the IDs whose blocks this snapshot
    // freed, and how many of the store's dead IDs (the smallest) it removed.
    std::vector<BlockID> dead_ids_freed_;
    size_t dead_ids_swept_{};

    // Incremented when the BlockMap or the allocation map gets a new root
    // (its height may change): the costs U and L are computed again.
    uint64_t blockmap_root_version_{1};
    uint64_t allocator_root_version_{1};
    mutable uint64_t leaf_cost_versions_[2]{};
    mutable uint64_t leaf_cost_{};

    RemovingBlocksConsumerFn removing_blocks_consumer_fn_{};
    CDescrPtr head_snapshot_descriptor_{};

    // The size of the head's list of deallocations deferred to the next
    // consistency point when this snapshot started. This snapshot appends
    // to the list (add_cp_postponed_deallocation()); a rollback drops what
    // it appended, the blocks are still used by the head.
    size_t head_cp_deallocations_at_start_{};
    CDescrPtr consistency_point_snapshot_descriptor_{};
    // CC1: this writer holds flush_head() off (its prepare to its end).
    bool preparing_set_{};


    // FAILED: an update failed and may have left trees updated halfway.
    // Such a snapshot can only be rolled back.
    enum class State {
        ACTIVE, PREPARED, COMMITTED, ROLLED_BACK, FAILED
    };

    State state_{State::ACTIVE};
    // Committed: the descriptor counts this writer as a reader (RC1).
    bool counted_as_reader_{false};

public:
    // ST4: a rolled-back writer's blocks are free (reused, trimmed): its
    // containers' reads are refused (they read another writer's nodes, or
    // reloaded one, marked it dirty and wrote it to free space).
    void check_readable()
    {
        if (MMA_UNLIKELY(state_ == State::ROLLED_BACK)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} is rolled back: its containers can't be read", snapshot_id()));
        }
    }

    // BC15: a block of this writer reloaded is changed in place again only
    // while the writer changes anything (a committed writer kept as a
    // reader rewrote blocks the durable consistency point reaches).
    bool reloads_mutable() const noexcept {
        return state_ == State::ACTIVE || state_ == State::PREPARED;
    }
protected:

    // The allocation pool belongs to the store and is shared by its writable
    // snapshots. Blocks this snapshot takes from the pool, or moves into it
    // from the allocation map, are owned by this snapshot's trees. A rollback
    // discards those trees, so it restores the pool from this copy.
    AllocationPoolT pool_checkpoint_{0};

    bool do_consistency_point_{false};
    UUID two_phase_mark_;   // CL2: a two-phase prepare's transaction (null: none)


    using CountersT = ska::flat_hash_map<BlockID, RWCounter>;

    CountersT counters_;
    CountersT* counters_ptr_ {&counters_};

    // QUEUE reclamation (docs/oltp-store-design.md, P3). No counters: a
    // block the head reaches has one parent, so its references are 1 (a
    // committed block) or 0 (one born in this snapshot) plus what this
    // snapshot added and dropped.
    bool queue_mode_{};

    struct QueueRefs {
        int32_t delta{};
        bool born{};
        // content_moved_from(): its children went to another node.
        bool moved{};
    };
    // By position in CowLite (docs/writer-block-state.md).
    PerBlock<BlockID, QueueRefs> queue_refs_;

    // The committed blocks this snapshot no longer reaches, for the eviction
    // queue under its sequence id, and the number of the queue's first
    // entries its prepare released.
    ArenaBuffer<AllocationMetadataT> evc_queued_;
    size_t evc_released_{};
    // O7 (docs/oltp-store-design.md): the committed blocks this snapshot
    // frees that no durable header reaches, and the young entries released.
    ArenaBuffer<AllocationMetadataT> evc_young_queued_;
    size_t evc_young_released_{};
    // The blocks this snapshot allocated: a rollback drops them from the
    // cache (BC13; their dirty bytes were written back to free positions,
    // over discards). QUEUE: at commit the store remembers them until the
    // next consistency point (O7).
    ArenaBuffer<AllocationMetadataT> born_;

    ska::flat_hash_set<U8String> removing_branches_;
    ska::flat_hash_set<SnapshotID> removing_snapshots_;
    // The containers drop_ctr() is dropping (their references are dropped
    // with them; a cycle ends here).
    ska::flat_hash_set<CtrID> dropping_ctrs_;

public:
    using Base::check;
    using Base::resolve_block;
    using Base::resolve_block_allocation;
    using Base::CustomLog2;

    SWMRStoreWritableSnapshotBase(
            SharedPtr<Store> store,
            CDescrPtr& snapshot_descriptor,
            ReferenceCounterDelegate<Profile>* refcounter_delegate,
            RemovingBlocksConsumerFn removing_blocks_consumer_fn
    ) noexcept :
        Base(store, snapshot_descriptor, refcounter_delegate),
        removing_blocks_consumer_fn_(removing_blocks_consumer_fn)
    {
        state_ = removing_blocks_consumer_fn_ ? State::COMMITTED : State::ACTIVE;
        allocation_pool_ = &store_->allocation_pool();
        this->writable_ = true;
        queue_mode_ = store_->is_queue_mode();

        if (state_ == State::ACTIVE) {
            pool_checkpoint_ = *allocation_pool_;
            born_ = store_->take_born_buffer();
        }
    }

    // A writable snapshot that is dropped without commit() or rollback() is
    // rolled back, so that the writer lock is released and the pool is
    // restored.
    virtual ~SWMRStoreWritableSnapshotBase() noexcept
    {
        if (is_open())
        {
            try {
                rollback();
            }
            catch (...) {
                // Nothing can be reported from a destructor. rollback() only
                // fails if copying the pool fails to allocate memory.
            }
        }
        stop_recording();
        if (counted_as_reader_) {
            Base::snapshot_descriptor_->unref();
        }
    }

    virtual SnpSharedPtr<StoreT> my_self_ptr()  = 0;
    virtual SnpSharedPtr<StoreT> self_ptr() {
        return my_self_ptr();
    }

    virtual uint64_t get_memory_size() = 0;
    virtual SharedSBPtr<Superblock> new_superblock(uint64_t pos) = 0;

    virtual Shared* allocate_block(uint64_t at, size_t size, bool for_idmap) = 0;
    virtual Shared* allocate_block_from(const BlockType* source, uint64_t at, bool for_idmap) = 0;

    virtual void init_idmap() {}
    virtual void open_idmap() {}
    virtual void drop_idmap() {}

    auto& removing_branches()  {return removing_branches_;}
    auto& removing_snapshots()  {return removing_snapshots_;}

    CountersT& counters()  {return counters_;}

    ArenaBuffer<AllocationMetadataT>& evc_queued() {return evc_queued_;}
    size_t evc_released() const {return evc_released_;}
    ArenaBuffer<AllocationMetadataT>& evc_young_queued() {return evc_young_queued_;}
    size_t evc_young_released() const {return evc_young_released_;}
    // The consistency point the young blocks were born after (CC1: the last
    // one at the prepare, follow_consistency_point()).
    uint64_t young_after() const {
        return consistency_point_snapshot_descriptor_ ? consistency_point_snapshot_descriptor_->sequence_id() : 0;
    }

    // QUEUE: a committed block goes to the young entries when the last
    // consistency point's map has it free: no durable header reaches it (O7).
    ArenaBuffer<AllocationMetadataT>& born() { return born_; }

    // A committed block born after the last consistency point: no durable
    // header reaches it (O7). The store knows the blocks committed since; a
    // position the consistency point's map has allocated may hold a new
    // block, so the map can't tell.
    void queue_eviction(const AllocationMetadataT& alc)
    {
        if (store_->born_since_cp(alc)) {
            evc_young_queued_.push_back(alc);
        }
        else {
            evc_queued_.push_back(alc);
        }
    }

    bool cow_has_counters() const override {
        return !queue_mode_;
    }

    void content_moved_from(const BlockID& block_id) noexcept override {
        if (queue_mode_) {
            queue_refs_[block_id].moved = true;
        }
    }

    // What a QUEUE store can't do: it has one linear branch and no history
    // container, and no subtree has two parents.
    void unsupported_in_queue_mode(const char* what) const
    {
        if (MMA_UNLIKELY(queue_mode_)) {
            MEMORIA_MAKE_GENERIC_ERROR(
                "An OLTP store (QUEUE reclamation) does not support {}", what
            ).do_throw();
        }
    }

    // Block allocation and the pool reserve
    //
    // Blocks are taken from the allocation pool, which is refilled from the
    // allocation map when it runs low. A refill, and every other update of
    // the allocation map, allocates blocks itself: copy-on-write copies of
    // the map's nodes, and, in stores with a BlockMap, BlockMap nodes for
    // the IDs of the new blocks. These system allocations must never
    // trigger a refill, because the refill would update the allocation map
    // or the BlockMap while an update of it is in progress. So they are
    // served from a reserve that the pool keeps, and a refill happens only
    // at a safe point, where neither the allocation map nor the BlockMap is
    // updated halfway:
    //
    //  - when an ordinary container allocates a block, before the BlockMap
    //    update for the new block ID starts (allocate_ordinary_block());
    //  - in prepare(), before each allocation map update and between the
    //    leaf updates it consists of (ensure_leaf_update_budget()).
    //
    // The bounds, in L0 blocks:
    //
    //  B(c)  node size of container c.
    //  U     BlockMap update for one new block ID, 0 without a BlockMap.
    //        An insert copies at most the H nodes of its path and creates at
    //        most H + 1 nodes by splitting, the last of them a new root. H is
    //        the BlockMap height plus one, so that the bound still holds after
    //        a root split during the budgeted update:
    //        U = (2 H + 1) B(BlockMap). See blockmap_update_cost().
    //  N     one copied allocation map node: B(AllocationMap) + U.
    //  L     update of one allocation map leaf. Its path of H_a nodes is
    //        copied, and the map never splits nodes, it only changes bits:
    //        L = H_a N. See allocation_map_leaf_cost().
    //  R     the reserve: the BlockMap update of an ordinary block just
    //        taken, plus one leaf update for the next refill: R = U + L.
    //
    // An allocation map update in prepare() is budgeted one leaf at a time,
    // so the pool never needs more than R + L blocks at once.
    // Running out of the reserve means one of these bounds is wrong. It
    // fails the snapshot (see fail_snapshot()) instead of leaving a tree
    // updated halfway.

    static uint64_t node_blocks(const CtrReferenceable<ApiProfileT>& ctr)
    {
        int32_t size = ctr.get_new_block_size();
        return size > 0 ? div_up(static_cast<uint64_t>(size), static_cast<uint64_t>(BASIC_BLOCK_SIZE)) : 1;
    }

    // U, see above. Overridden by stores with a BlockMap.
    virtual uint64_t blockmap_update_cost() const {
        return 0;
    }

    // The BlockMap's share of a reservation of `blocks` new blocks: U each,
    // unless the store updates the BlockMap in batches (Cow, B8).
    virtual uint64_t blockmap_cost_for(uint64_t blocks) const {
        return blocks * blockmap_update_cost();
    }

    // L, see above. Computed again when either map has a new root: the
    // height is read through the root (7% of a commit's instructions when
    // computed for every allocation).
    uint64_t allocation_map_leaf_cost() const
    {
        if (MMA_UNLIKELY(leaf_cost_versions_[0] != allocator_root_version_ ||
                         leaf_cost_versions_[1] != blockmap_root_version_))
        {
            uint64_t node_cost = node_blocks(*allocation_map_ctr_) + blockmap_update_cost();
            leaf_cost_ = allocation_map_ctr_->tree_height() * node_cost;
            leaf_cost_versions_[0] = allocator_root_version_;
            leaf_cost_versions_[1] = blockmap_root_version_;
        }
        return leaf_cost_;
    }

    // R, see above.
    uint64_t allocation_pool_reserve() const {
        return blockmap_update_cost() + allocation_map_leaf_cost();
    }

    // The budget of system allocations (L0 blocks) from the last safe point
    // on, and what they have taken. Each safe point opens a window with the
    // bound above that covers the work up to the next one:
    //
    //  - init_snapshot(): 1, the superblock;
    //  - allocate_ordinary_block(): U, the BlockMap update of the block;
    //  - ensure_leaf_update_budget(): L, one leaf of an allocation map update;
    //  - a refill: unbounded here, populate_allocation_pool() pays each leaf
    //    from the pool and return_small_extents() counts its leaves;
    //  - prepare(), after the leaves of the deallocations are copied: 0.
    //
    // A system allocation beyond the window's budget means that a bound is
    // wrong, and a pool at its minimum would have run out in the middle of
    // an update: an assertion.
    static constexpr uint64_t UNBOUNDED_WINDOW = ~uint64_t{0};
    uint64_t system_window_budget_{UNBOUNDED_WINDOW};
    uint64_t system_window_spent_{};
    const char* system_window_name_{"store initialization"};

    // R + L at the last ensure_leaf_update_budget().
    uint64_t last_leaf_budget_{};

    void open_system_window(uint64_t budget, const char* name)
    {
        system_window_budget_ = budget;
        system_window_spent_ = 0;
        system_window_name_ = name;
    }

    void count_system_allocation(int32_t level)
    {
        system_window_spent_ += uint64_t{1} << level;
#ifndef MEMORIA_V1_NO_ASSERTS
        if (MMA_UNLIKELY(system_window_spent_ > system_window_budget_)) {
            assertion_failed(__FILE__, __LINE__, BOOST_CURRENT_FUNCTION, "system_window_spent_ <= system_window_budget_",
                format_u8("ASSERT FAILURE: system allocations of {} L0 blocks exceed the budget of {} for {}",
                          system_window_spent_, system_window_budget_, system_window_name_));
        }
#endif
    }

    // Restores the window it found, for a refill inside another window.
    class UnboundedWindowScope {
        SWMRStoreWritableSnapshotBase& snp_;
        uint64_t budget_, spent_;
        const char* name_;
    public:
        UnboundedWindowScope(SWMRStoreWritableSnapshotBase& snp):
            snp_(snp), budget_(snp.system_window_budget_), spent_(snp.system_window_spent_), name_(snp.system_window_name_)
        {
            snp_.system_window_budget_ = UNBOUNDED_WINDOW;
        }
        ~UnboundedWindowScope() noexcept {
            snp_.system_window_budget_ = budget_;
            snp_.system_window_spent_ = spent_;
            snp_.system_window_name_ = name_;
        }
    };

    bool is_system_allocation(const CtrID& ctr_id) const
    {
        return ctr_id == AllocationMapCtrID ||
               ctr_id == BlockMapCtrID ||
               allocate_reserved_ > 0 ||
               populating_allocation_pool_;
    }

    AllocationMetadataT allocate_block_or_throw(int32_t level, const CtrID& ctr_id)
    {
        if (MMA_UNLIKELY(forbid_allocations_)) {
            MEMORIA_MAKE_GENERIC_ERROR("Internal error. Block allocations are fordidden at this stage.").do_throw();
        }

        AllocationMetadataT alc = is_system_allocation(ctr_id) ?
                    allocate_system_block(level) :
                    allocate_ordinary_block(level);

        if (MMA_UNLIKELY(init_store_mode_)) {
            awaiting_init_allocations_.push_back(alc);
        }
        born_.push_back(alc);

        // The allocation threshold of ConsistencyPoint::AUTO counts every
        // block a snapshot takes: new ones and the copies of an update
        // (only new ones were counted, so updates never reached it).
        if (consistency_point_snapshot_descriptor_) {
            consistency_point_snapshot_descriptor_->add_allocated(uint64_t{1} << level);
        }

        return alc;
    }

    AllocationMetadataT allocate_system_block(int32_t level)
    {
        auto alc = allocation_pool_->allocate_reserved(level);
        if (MMA_LIKELY(alc.has_value())) {
            count_system_allocation(level);
            return alc.value();
        }

        fail_snapshot(fmt::format(
            "The allocation pool reserve is exhausted, can't allocate a {}K block "
            "for an allocation map or BlockMap update. The pool holds {} blocks.",
            (BASIC_BLOCK_SIZE / 1024) << level,
            allocation_pool_->level0_total()
        ));
    }

    // Cow (docs/cow-block-ids.md, B6): a block whose last reference is gone
    // leaves its ID in the BlockMap, dead; the store removes them in batches.
    virtual void note_dead_block_id(const BlockID&) {}
    virtual void remove_dead_block_ids() {}
    // Cow (B8): the flush point; the new IDs waiting go to the BlockMap.
    virtual void flush_block_ids() {}
    // Cow (B7): the committed snapshot's placements go to the store's cache.
    virtual void publish_placements() {}

    // A safe point before a BlockMap update that is not a new block's: the
    // pool holds the reserve, and the update is paid from it (B6). An update
    // larger than U (B8, B9) gives its budget: the pool then holds it and
    // the next refill's leaf L.
    // With `optional`, an update that may wait (a sweep, B9): no room for it
    // returns false, and the snapshot goes on.
    bool open_blockmap_update_window(uint64_t budget = 0, const char* name = "a BlockMap removal",
                                     bool optional = false)
    {
        uint64_t reserve = allocation_pool_reserve();
        allocation_pool_->set_reserve(reserve);
        const uint64_t window = budget ? budget : blockmap_update_cost();
        const uint64_t hold = std::max<uint64_t>(reserve, window + allocation_map_leaf_cost());
        if (!allocation_pool_->can_allocate(0) || allocation_pool_->level0_total() < hold) {
            uint64_t needed = std::max<uint64_t>(hold, allocation_pool_->level0_total()) + 1;
            refill_allocation_pool(0, needed);
            if ((!allocation_pool_->can_allocate(0) || allocation_pool_->level0_total() < hold) &&
                    grow_store(needed)) {
                allocation_pool_->set_reserve(allocation_pool_reserve());
            }
        }
        if (!allocation_pool_->can_allocate(0) || allocation_pool_->level0_total() < window) {
            if (optional) {
                return false;
            }
            fail_snapshot(fmt::format(
                "No free space for a BlockMap update. The pool holds {} blocks, the reserve is {}.",
                allocation_pool_->level0_total(), allocation_pool_->reserve()
            ));
        }
        open_system_window(window, name);
        return true;
    }

    // A safe point: no allocation map or BlockMap update is in progress.
    AllocationMetadataT allocate_ordinary_block(int32_t level)
    {
        // While the store is being created the allocation map does not exist
        // yet. The pool then holds the whole file and is not refilled.
        if (MMA_LIKELY(!init_store_mode_))
        {
            uint64_t reserve = allocation_pool_reserve();
            allocation_pool_->set_reserve(reserve);
            if (!allocation_pool_->can_allocate(level)) {
                // A refill of the level adds extents of the level and above
                // only, so adding 2^level blocks gives a block of the level.
                uint64_t block = uint64_t{1} << level;
                uint64_t needed = std::max<uint64_t>(reserve, allocation_pool_->level0_total()) + block;
                refill_allocation_pool(level, needed);
                if (!allocation_pool_->can_allocate(level) && grow_store(needed)) {
                    allocation_pool_->set_reserve(allocation_pool_reserve());
                }
            }
        }

        auto alc = allocation_pool_->allocate_one(level);
        if (MMA_LIKELY(alc.has_value())) {
            if (MMA_LIKELY(!init_store_mode_)) {
                open_system_window(blockmap_update_cost(), "the BlockMap update of a new block");
            }
            return alc.value();
        }

        fail_snapshot(fmt::format(
            "No free space for a {}K block. The pool holds {} blocks in {} of {} extents, the reserve is {}.",
            (BASIC_BLOCK_SIZE / 1024) << level,
            allocation_pool_->level0_total(),
            allocation_pool_->entries(),
            allocation_pool_->capacity(),
            allocation_pool_->reserve()
        ));
    }

    // Marks the snapshot as failed and throws OUT_OF_SPACE (every caller runs
    // out of space). A failed snapshot can only be rolled back: its trees may
    // have been updated halfway. TEMPORARY: the store internals still throw;
    // getBlock()/createBlock() and the rest return it as an error.
    // Space, unless the cause says otherwise (a device's error).
    [[noreturn]] void fail_snapshot(U8String message, ErrorCode code = ErrorCode::OUT_OF_SPACE)
    {
        if (state_ == State::ACTIVE) {
            state_ = State::FAILED;
        }

        throw_error(make_error(code, "Snapshot {} failed: {}", snapshot_id(), message));
    }

    void remove_all_blocks(CountersT* counters)
    {
        try {
            counters_ptr_ = counters;

            auto sb = get_superblock();

            if (sb->directory_root_id().is_set()) {
                unref_ctr_root(sb->directory_root_id());
            }

            if (sb->allocator_root_id().is_set()) {
                unref_ctr_root(sb->allocator_root_id());
            }

            if (sb->history_root_id().is_set()) {
                unref_ctr_root(sb->history_root_id());
            }

            drop_idmap();

            removing_blocks_consumer_fn_(
                BlockID{BlockIDValueHolder{}},
                AllocationMetadataT::from_ln(
                    sb->superblock_file_pos()/ BASIC_BLOCK_SIZE,
                    1,
                    CustomLog2(sb->superblock_size() / BASIC_BLOCK_SIZE)
                )
            );

            counters_ptr_ = &counters_;
        }
        catch (...) {
            counters_ptr_ = &counters_;
            throw;
        }
    }

    void cleanup_data() {
        directory_ctr_->cleanup();
    }


    void open_snapshot()
    {
        open_idmap();

        auto sb = get_superblock();

        auto directory_root_id = sb->directory_root_id();
        if (directory_root_id.is_set())
        {
            auto ctr_ref = this->template internal_find_by_root_typed<DirectoryCtrType>(directory_root_id, sb->directory_root_hash());

            directory_ctr_ = ctr_ref;
            directory_ctr_->internal_detouch_from_store();
        }

        auto allocator_root_id = sb->allocator_root_id();
        if (allocator_root_id.is_set())
        {
            auto ctr_ref = this->template internal_find_by_root_typed<AllocationMapCtrType>(allocator_root_id, sb->allocator_root_hash());

            allocation_map_ctr_ = ctr_ref;
            allocation_map_ctr_->internal_detouch_from_store();
        }

        auto history_root_id = sb->history_root_id();
        if (history_root_id.is_set())
        {
            auto ctr_ref = this->template internal_find_by_root_typed<HistoryCtrType>(history_root_id, sb->history_root_hash());

            history_ctr_ = ctr_ref;
            history_ctr_->internal_detouch_from_store();
        }
    }

    void init_snapshot(
            CDescrPtr& consistency_point,
            CDescrPtr& head,
            CDescrPtr& parent_snapshot_descriptor
    )
    {
        snapshot_descriptor_->set_parent(parent_snapshot_descriptor.get());
        parent_snapshot_id_ = parent_snapshot_descriptor->snapshot_id();
        start_recording();

        // HEAD is always defined here
        head_snapshot_descriptor_ = head;
        head_cp_deallocations_at_start_ = head->postponed_deallocations().size();
        consistency_point_snapshot_descriptor_ = consistency_point;

        auto head_snp = store_->do_open_readonly(head);
        auto head_allocation_map_ctr = head_snp->find_pooled(AllocationMapCtrID);
        head_allocation_map_ctr_ = memoria_static_pointer_cast<AllocationMapCtr>(head_allocation_map_ctr);

        // HEAD snapshot is not a consistency point
        if (head != consistency_point)
        {
            auto consistency_point_snp = store_->do_open_readonly(consistency_point);
            auto cp_allocation_map_ctr = consistency_point_snp->find_pooled(AllocationMapCtrID);
            consistency_point_allocation_map_ctr_ = memoria_static_pointer_cast<AllocationMapCtr>(cp_allocation_map_ctr);
        }

        // Store-wide roots come from the head, the directory from the
        // parent, see SWMRSuperblock::init_from().
        auto head_sb   = get_superblock(head_snapshot_descriptor_->superblock_ptr());
        auto parent_sb = get_superblock(parent_snapshot_descriptor->superblock_ptr());

        // The previous prepare() left the pool holding the superblock.
        open_system_window(1, "the superblock of a new snapshot");
        auto superblock = allocate_superblock(
            head_sb.get(),
            parent_sb.get(),
            profiles::make_random_snapshot_id<Profile>()
        );

        uint64_t sb_pos = std::get<0>(superblock);
        auto sb = std::get<1>(superblock);

        snapshot_descriptor_->set_superblock(sb_pos, sb.get());

        // QUEUE: the head's references of the roots pass to this snapshot,
        // which replaces it.
        if (!queue_mode_) {
            do_ref_system_containers();
        }

        init_idmap();


        internal_init_system_ctr<AllocationMapCtrType>(
                    allocation_map_ctr_,
                    sb->allocator_root_id(),
                    AllocationMapCtrID
        );

        if (!queue_mode_) {
            internal_init_system_ctr<HistoryCtrType>(
                history_ctr_,
                sb->history_root_id(),
                HistoryCtrID
            );
        }

        internal_init_system_ctr<DirectoryCtrType>(
            directory_ctr_,
            sb->directory_root_id(),
            DirectoryCtrID
        );

    }

    // The store takes whole allocation-map steps of the device; the rest
    // stays beyond its file_size (G1). A device that holds none is refused
    // (it failed with bad_optional_access, or an assertion in the
    // allocation map).
    uint64_t initial_store_size()
    {
        const uint64_t device_size = get_memory_size();
        const uint64_t step = Store::ALLOCATION_MAP_SIZE_STEP;
        if (device_size < step) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "The store is too small: {} bytes, it needs at least {}", device_size, step));
        }
        return device_size / step * step;
    }

    void init_store_snapshot()
    {
        init_store_mode_ = true;
        start_recording();

        // FIXME: need to configure 'emergency' block allocation pool here.
        uint64_t buffer_size = initial_store_size();

        int64_t avaialble = buffer_size / BASIC_BLOCK_SIZE;

        // One allocation holds fewer than ALC_SIZE_MAX units of its level, so a
        // store larger than that (256 MiB at the top level) enters the pool in
        // several top-level pieces.
        {
            constexpr int64_t top        = ALLOCATION_MAP_LEVELS - 1;
            constexpr int64_t max_units  = AllocationMetadataT::ALC_SIZE_MAX - 1;
            int64_t units = avaialble >> top;
            for (int64_t pos_units = 0; pos_units < units; pos_units += max_units) {
                int64_t n = std::min(max_units, units - pos_units);
                allocation_pool_->add(AllocationMetadataT::from_ln(pos_units << top, n, top));
            }
        }

        awaiting_init_allocations_.push_back(allocation_pool_->allocate_one(0).value());
        awaiting_init_allocations_.push_back(allocation_pool_->allocate_one(0).value());

        SnapshotID snapshot_id = profiles::make_random_snapshot_id<Profile>();

        auto superblock = allocate_superblock(nullptr, nullptr, snapshot_id, buffer_size);
        uint64_t sb_pos = std::get<0>(superblock);
        auto sb = std::get<1>(superblock);
        sb->set_reclamation(store_->reclamation());

        snapshot_descriptor_->set_superblock(sb_pos, sb.get());

        uint64_t total_blocks = buffer_size / BASIC_BLOCK_SIZE;

        uint64_t counters_blocks = counters_run_blocks(total_blocks);

        // Counter blocks are written back to back from counters_file_pos
        // (store_counters), so they take one contiguous run: one unit of the
        // least level that holds them, or top-level units back to back (one
        // level-0 block at a time gave runs with holes). The run is all
        // counters', the areas its halves.
        constexpr int32_t top_level = ALLOCATION_MAP_LEVELS - 1;
        int32_t level = 0;
        while (level < top_level && (uint64_t{1} << level) < counters_blocks) {
            level++;
        }
        const uint64_t unit = uint64_t{1} << level;
        const uint64_t units = div_up(counters_blocks, unit);
        counters_blocks = units * unit;

        uint64_t counters_file_pos {};
        uint64_t counters_next_l0 {};
        for (uint64_t c = 0; c < units; c++)
        {
            auto alc = allocation_pool_->allocate_one(level);
            if (!alc) {
                MEMORIA_MAKE_GENERIC_ERROR(
                    "No room for the block counters: {} blocks of {} in a store of {}",
                    counters_blocks, BASIC_BLOCK_SIZE, total_blocks
                ).do_throw();
            }

            if (c == 0) {
                counters_file_pos = alc.value().position() * BASIC_BLOCK_SIZE;
            }
            else if (alc.value().position() != counters_next_l0) {
                MEMORIA_MAKE_GENERIC_ERROR(
                    "Counters blocks are not contiguous: {} after {}",
                    alc.value().position(), counters_next_l0
                ).do_throw();
            }

            counters_next_l0 = alc.value().position() + alc.value().size1();
            awaiting_init_allocations_.push_back(alc.value());
        }

        sb->set_global_block_counters_file_pos(counters_file_pos);
        sb->set_global_block_counters_blocks(counters_blocks);

        init_idmap();

        allocation_map_ctr_ = this->template internal_create_by_name_typed<AllocationMapCtrType>(AllocationMapCtrID);

        if (!queue_mode_) {
            internal_init_system_ctr<HistoryCtrType>(
                        history_ctr_,
                        sb->history_root_id(),
                        HistoryCtrID
            );
        }

        internal_init_system_ctr<DirectoryCtrType>(
                    directory_ctr_,
                    sb->directory_root_id(),
                    DirectoryCtrID
        );

    }

    void finish_store_initialization()
    {
        allocation_map_ctr_->expand(initial_store_size() / BASIC_BLOCK_SIZE);

        // Every node of the allocation map was created in this snapshot and
        // is mutable, so marking the bits should copy nothing. Blocks that
        // are allocated anyway are recorded in awaiting_init_allocations_
        // and marked in the next round.
        while (awaiting_init_allocations_.size() > 0)
        {
            ArenaBuffer<AllocationMetadataT> allocations = std::move(awaiting_init_allocations_);
            awaiting_init_allocations_.clear();
            allocation_map_ctr_->setup_bits(allocations.span(), true);
        }

        allocation_pool_->clear();

        init_store_mode_ = false;

        {
            // The pool is empty now. For the same reason as above the first
            // refill copies no nodes, so its leaf updates cost nothing.
            FlagScope scope(populating_allocation_pool_);
            allocation_map_ctr_->populate_allocation_pool(*allocation_pool_, 0, 0);
        }

        if (allocation_pool_->level0_total() == 0) {
            MEMORIA_MAKE_GENERIC_ERROR("The store is too small: no free blocks after initialization").do_throw();
        }

        return commit(ConsistencyPoint::YES);
    }

    void do_ref_system_containers()
    {
        auto sb = get_superblock();

        if (sb->history_root_id().is_set())
        {
            ref_block_legacy(sb->history_root_id());
        }

        if (sb->directory_root_id().is_set())
        {
            ref_block_legacy(sb->directory_root_id());
        }

        if (sb->allocator_root_id().is_set())
        {
            ref_block_legacy(sb->allocator_root_id());
        }

        if (sb->blockmap_root_id().is_set())
        {
            ref_block_legacy(sb->blockmap_root_id());
        }
    }

    void finish_snapshot_opening()
    {

    }

    // The blocks of a counters run for a store of `store_blocks` blocks: two
    // areas, one per header slot (docs/swmr-aio-design.md A10). A
    // consistency point stores the counters (QUEUE: the eviction queue) into
    // its slot's area, never into the one the other slot's header vouches
    // for.
    static uint64_t counters_run_blocks(uint64_t store_blocks)
    {
        constexpr uint64_t ctr_blk_scale = uint64_t{1} << Store::COUNTER_BLOCK_LEVEL;
        const uint64_t capacity = CounterBlockT::capacity_for(BASIC_BLOCK_SIZE * ctr_blk_scale);
        return div_up(store_blocks, capacity) * ctr_blk_scale * 2;
    }

    // How many blocks a store may have for the counters run of `run_blocks`.
    static uint64_t counters_run_capacity(uint64_t run_blocks)
    {
        constexpr uint64_t ctr_blk_scale = uint64_t{1} << Store::COUNTER_BLOCK_LEVEL;
        const uint64_t capacity = CounterBlockT::capacity_for(BASIC_BLOCK_SIZE * ctr_blk_scale);
        return run_blocks / 2 / ctr_blk_scale * capacity;
    }

    // The store grows (docs/swmr-file-growth-design.md, G2-G4): called where
    // a refill found nothing, a safe point for allocation map updates. The
    // file grows by a step, a counters run too small for the new size is
    // replaced from the new range's start, the rest enters the pool, and the
    // allocation map is expanded with the new range marked as the pool's.
    // False when the store can't grow (its bound, its device): the caller
    // fails as before. `needed_l0` is what the pool must hold (its callers'
    // refill target): the new range gives the part the pool does not hold.
    bool grow_store(uint64_t needed_l0)
    {
        if (init_store_mode_ || growing_) {
            return false;
        }

        FlagScope growing(growing_);
        UnboundedWindowScope window(*this);

        constexpr int32_t top = ALLOCATION_MAP_LEVELS - 1;
        constexpr uint64_t top_unit = uint64_t{1} << top;
        const uint64_t map_step = Store::ALLOCATION_MAP_SIZE_STEP;
        constexpr uint64_t MIN_STEP = uint64_t{16} << 20;
        constexpr uint64_t MAX_STEP = uint64_t{1} << 30;

        auto sb = get_superblock();
        const uint64_t old_size = sb->file_size();
        // E9: the shortfall, not the target (the pool's holdings were asked
        // again as new space: a growth the bound allows was refused).
        const uint64_t held = allocation_pool_->level0_total();
        const uint64_t shortfall = needed_l0 > held ? needed_l0 - held : 0;
        const uint64_t needed = (shortfall + top_unit) * BASIC_BLOCK_SIZE;

        uint64_t step = std::clamp<uint64_t>(old_size / 4, MIN_STEP, MAX_STEP);
        step = std::max(step, needed * 2);

        // A counters run too small for the new size is replaced by one for
        // twice the size, carved from the new range.
        auto run_for = [&](uint64_t size) {
            uint64_t blocks = counters_run_blocks(size / BASIC_BLOCK_SIZE * 2);
            return div_up(blocks, top_unit) * top_unit;
        };
        // FG3: the run is planned for the step as it will be, rounded (the
        // unrounded one fitted the run, the rounded file outgrew it).
        step = div_up(step, map_step) * map_step;
        uint64_t run_blocks = 0;
        if ((old_size + step) / BASIC_BLOCK_SIZE > counters_run_capacity(sb->global_block_counters_blocks())) {
            run_blocks = run_for(old_size + step);
            step += run_blocks * BASIC_BLOCK_SIZE;
            run_blocks = run_for(old_size + step);
        }
        step = div_up(step, map_step) * map_step;

        // The bound: max_file_size(), and what the device can reach (a
        // partition, a caller's region).
        uint64_t bound = store_->max_file_size();
        const uint64_t device_bound = store_->device_max_size() / map_step * map_step;
        if (device_bound != ~uint64_t{0} / map_step * map_step && (bound == 0 || device_bound < bound)) {
            bound = device_bound;
        }
        if (bound > 0 && old_size + step > bound) {
            step = bound > old_size ? (bound - old_size) / map_step * map_step : 0;
            // FG3: the run was planned for the unclamped step; the clamped
            // one may need none (a planned run refused a growth the store
            // could make), or a smaller one.
            if (run_blocks > 0) {
                if ((old_size + step) / BASIC_BLOCK_SIZE <= counters_run_capacity(sb->global_block_counters_blocks())) {
                    run_blocks = 0;
                }
                else {
                    run_blocks = std::min(run_blocks, run_for(old_size + step));
                }
            }
        }

        // The current run, replaced: freed at once if no header has read it
        // (a replacement since the last consistency point: a retired run
        // with cp = last + 2), else retired into a free slot. Two slots: the
        // other, if set, waits for the next consistency point (cp = last +
        // 1). With both set (not reachable) the step stays within the
        // current run's capacity (G4).
        bool free_current = false;
        size_t retire_slot = Superblock::RETIRED_RUNS;
        if (run_blocks > 0)
        {
            const uint64_t since = sb->consistency_point_sequence_id() + 2;
            for (size_t i = 0; i < Superblock::RETIRED_RUNS; i++) {
                const auto& r = sb->retired_run(i);
                if (r.blocks > 0 && r.cp == since) free_current = true;
                if (r.blocks == 0 && retire_slot == Superblock::RETIRED_RUNS) retire_slot = i;
            }
            if (!free_current && retire_slot == Superblock::RETIRED_RUNS) {
                uint64_t cap = counters_run_capacity(sb->global_block_counters_blocks()) * BASIC_BLOCK_SIZE;
                cap = cap / map_step * map_step;
                step = cap > old_size ? std::min(step, cap - old_size) : 0;
                run_blocks = 0;
            }
        }

        if (step < needed + run_blocks * BASIC_BLOCK_SIZE) {
            return false;
        }

        const uint64_t new_size = old_size + step;
        if (auto res = store_->grow_file(new_size); !res) {
            // Nothing has changed yet: a device out of space is a store that
            // can't grow (the caller reports OUT_OF_SPACE), not a failure.
            if (res.error().code() == static_cast<uint64_t>(ErrorCode::OUT_OF_SPACE)) {
                return false;
            }
            fail_snapshot(fmt::format("The store can't grow from {} to {} bytes: {}",
                                      old_size, new_size, std::string(res.error().message())),
                          static_cast<ErrorCode>(error_code(res.error())));
        }

        const uint64_t from = old_size / BASIC_BLOCK_SIZE;
        const uint64_t to = new_size / BASIC_BLOCK_SIZE;
        constexpr uint64_t max_units = AllocationMetadataT::ALC_SIZE_MAX - 1;

        // What the map marks allocated: the new run, and what the pool takes.
        ArenaBuffer<AllocationMetadataT> taken;
        uint64_t pos = from;
        for (uint64_t end = from + run_blocks; pos < end;) {
            uint64_t units = std::min((end - pos) / top_unit, max_units);
            taken.push_back(AllocationMetadataT::from_ln(pos, units, top));
            pos += units * top_unit;
        }

        if (!allocation_pool_->has_room(top)) {
            return_small_extents(allocation_map_leaf_cost());
        }
        while (pos < to)
        {
            uint64_t units = std::min((to - pos) / top_unit, max_units);
            auto alc = AllocationMetadataT::from_ln(pos, units, top);
            if (!allocation_pool_->add(alc)) {
                break;  // the rest stays free in the map, for refills
            }
            taken.push_back(alc);
            pos += units * top_unit;
        }

        allocation_map_ctr_->expand(to - from);
        allocation_map_ctr_->setup_bits(taken.span(), true);

        sb->set_file_size(new_size);

        if (run_blocks > 0)
        {
            const uint64_t old_pos = sb->global_block_counters_file_pos() / BASIC_BLOCK_SIZE;
            const uint64_t old_blocks = sb->global_block_counters_blocks();
            if (free_current) {
                ArenaBuffer<AllocationMetadataT> run;
                for (uint64_t p = old_pos, left = old_blocks; left > 0;) {
                    uint64_t n = std::min(left, max_units);
                    run.push_back(AllocationMetadataT::from_ln(p, n, 0));
                    p += n;
                    left -= n;
                }
                allocation_map_ctr_->setup_bits(run.span(), false);
            }
            else {
                // Consistency point c + 1 writes one area of the new run; once
                // c + 2 has written the other, no header reads the old one.
                sb->set_retired_run(retire_slot, old_pos * BASIC_BLOCK_SIZE, old_blocks,
                                    sb->consistency_point_sequence_id() + 2);
            }
            sb->set_global_block_counters_file_pos(from * BASIC_BLOCK_SIZE);
            sb->set_global_block_counters_blocks(run_blocks);
        }

        return true;
    }

    // The retired counters runs' extents, each freed by its consistency
    // point (G4).
    void free_retired_counters(Superblock* sb, ArenaBuffer<AllocationMetadataT>& frees)
    {
        if (!do_consistency_point_) return;
        constexpr uint64_t max_units = AllocationMetadataT::ALC_SIZE_MAX - 1;
        for (size_t i = 0; i < Superblock::RETIRED_RUNS; i++) {
            const auto r = sb->retired_run(i);
            if (r.blocks == 0 || sb->consistency_point_sequence_id() + 1 < r.cp) continue;
            uint64_t p = r.pos / BASIC_BLOCK_SIZE;
            for (uint64_t left = r.blocks; left > 0;) {
                uint64_t n = std::min(left, max_units);
                frees.push_back(AllocationMetadataT::from_ln(p, n, 0));
                p += n;
                left -= n;
            }
            sb->set_retired_run(i, 0, 0, 0);
        }
    }

    // Refills the pool from the allocation map with free blocks of the
    // level and above. Must be called at a safe point only, see the comment
    // on block allocation above. Every leaf the refill updates is paid from
    // the reserve, and the refill stops when the pool can't pay for another
    // leaf.
    //
    // `needed` is what the caller wants the pool to hold, in L0 blocks. A
    // refill normally takes more, as much as the pool's slots hold; with the
    // store's refill limit (ISWMRStore::set_pool_refill_limit()) it stops at
    // `needed` plus the limit.
    void refill_allocation_pool(int32_t level, uint64_t needed)
    {
        if (MMA_UNLIKELY(populating_allocation_pool_)) {
            MEMORIA_MAKE_GENERIC_ERROR("Internal error: refill_allocation_pool() re-entry.").do_throw();
        }

        FlagScope scope(populating_allocation_pool_);
        UnboundedWindowScope window(*this);

        uint64_t extra = store_->pool_refill_limit();
        uint64_t target = AllocationPoolT::NO_REFILL_TARGET;
        if (extra != Store::NO_POOL_REFILL_LIMIT) {
            target = needed + std::min<uint64_t>(extra, AllocationPoolT::NO_REFILL_TARGET - 1 - needed);
        }

        struct TargetScope {
            AllocationPoolT* pool;
            ~TargetScope() noexcept {
                pool->set_refill_target(AllocationPoolT::NO_REFILL_TARGET);
            }
        } target_scope{allocation_pool_};
        allocation_pool_->set_refill_target(target);

        uint64_t leaf_cost = allocation_map_leaf_cost();

        if (!allocation_pool_->has_room(level)) {
            return_small_extents(leaf_cost);
        }

        allocation_map_ctr_->populate_allocation_pool(*allocation_pool_, level, leaf_cost);

        allocation_pool_->assert_invariants();
    }

    // Returns a few of the smallest extents from the pool to the allocation
    // map, so that the refill has room for an extent of the requested
    // level. The pool can be full of small extents: blocks freed during a
    // snapshot come back to it one by one. This only happens for blocks
    // larger than 4K: a full pool holds more blocks than a 4K request ever
    // needs, see ensure_leaf_update_budget(). The update is paid from the
    // blocks that stay in the pool, so extents are put back until those
    // blocks cover the update and the reserve.
    void return_small_extents(uint64_t leaf_cost)
    {
        uint64_t keep = allocation_pool_->reserve();
        ArenaBuffer<AllocationMetadataT> extents = allocation_pool_->drain(ALLOCATION_MAP_LEVELS, keep);
        extents.sort();

        auto update_cost = [&] {
            return allocation_map_ctr_->count_leaves(extents.span()) * leaf_cost;
        };

        while (extents.size() > 0 && allocation_pool_->level0_total() < keep + update_cost())
        {
            // The extent has just left the pool, so its slot is free.
            if (!allocation_pool_->add(extents.back())) {
                MEMORIA_MAKE_GENERIC_ERROR("Internal error: can't return extent {} to the allocation pool", extents.back()).do_throw();
            }
            extents.pop_back();
        }

        if (extents.size() > 0) {
            allocation_map_ctr_->setup_bits(extents.span(), false);
        }
    }

    std::pair<uint64_t, SharedSBPtr<Superblock>> allocate_superblock(
            const Superblock* head_sb,
            const Superblock* parent_sb,
            const SnapshotID& snapshot_id,
            uint64_t file_size = 0
    ){
        using ResultT = std::pair<uint64_t, SharedSBPtr<Superblock>>;

        // The previous snapshot left this block in the pool, see prepare().
        AllocationMetadataT allocation = allocate_system_block(SUPERBLOCK_ALLOCATION_LEVEL);
        born_.push_back(allocation);

        if (MMA_UNLIKELY(init_store_mode_)) {
            awaiting_init_allocations_.push_back(allocation);
        }

        uint64_t pos = (allocation.position() << SUPERBLOCK_ALLOCATION_LEVEL) * BASIC_BLOCK_SIZE;

        auto meta = writ_ok(logos::writ::WritCtr::make(), "superblock metadata");
        auto map = writ_ok(meta.make_root_tiny_map(1), "superblock metadata");
        writ_ok(map.put_str(SWMR_METADATA_BRANCH_NAME, snapshot_descriptor_->branch().to_std_string()), "superblock metadata");

        auto superblock = new_superblock(pos);
        if (head_sb) {
            superblock->init_from(*head_sb, *parent_sb, pos, snapshot_id, meta);
        }
        else {
            superblock->init(pos, file_size, snapshot_id, SUPERBLOCK_SIZE, 1, 1, meta);
        }
        superblock->build_superblock_description();

        return ResultT{pos, superblock};
    }

    void add_postponed_deallocation(const AllocationMetadataT& meta)  {
        postponed_deallocations_.push_back(meta);
    }

    void add_cp_postponed_deallocation(const AllocationMetadataT& meta)  {
        head_snapshot_descriptor_->postponed_deallocations().push_back(meta);
    }

    // The block is allocated in the map of the last consistency point: the
    // head's map when the head is the consistency point.
    bool allocated_in_consistency_point(const AllocationMetadataT& meta)
    {
        auto& map = consistency_point_allocation_map_ctr_ ? consistency_point_allocation_map_ctr_ : head_allocation_map_ctr_;
        if (!map || !head_snapshot_descriptor_) {
            return false;
        }
        auto status = map->get_allocation_status(meta.level(), meta.position());
        return status && status.value() != AllocationMapEntryStatus::FREE;
    }


    // Makes the pool hold the reserve plus the cost of one allocation map
    // leaf update (R + L, see the comment on block allocation). Called
    // before an allocation map update in prepare() and between its leaf
    // updates, where the map is consistent (the OnLeafListener of
    // touch_bits()).
    //
    // A refill needs a free slot in the pool. A pool without one holds at
    // least capacity - LEVELS + 1 extents of one block or more, so as long
    // as R + L stays below capacity - LEVELS, the pool holds enough blocks
    // whenever it has no free slot, and a refill that is needed always has
    // room.
    void ensure_leaf_update_budget()
    {
        uint64_t reserve = allocation_pool_reserve();
        allocation_pool_->set_reserve(reserve);

        uint64_t required = reserve + allocation_map_leaf_cost();

        if (MMA_UNLIKELY(required + ALLOCATION_MAP_LEVELS > allocation_pool_->capacity())) {
            fail_snapshot(fmt::format(
                "The allocation pool of {} extents is too small for this store: "
                "an allocation map leaf update may need {} blocks",
                allocation_pool_->capacity(), required
            ));
        }

        while (allocation_pool_->level0_total() < required)
        {
            uint64_t before = allocation_pool_->level0_total();
            refill_allocation_pool(0, required);

            if (allocation_pool_->level0_total() <= before && grow_store(required)) {
                continue;
            }

            if (allocation_pool_->level0_total() <= before) {
                fail_snapshot(fmt::format(
                    "No free space for an allocation map update: it needs {} blocks, "
                    "the pool holds {} in {} of {} extents",
                    required,
                    allocation_pool_->level0_total(),
                    allocation_pool_->entries(),
                    allocation_pool_->capacity()
                ));
            }
        }

        last_leaf_budget_ = required;
        open_system_window(allocation_map_leaf_cost(), "one allocation map leaf update");
    }

    // Copies the allocation map leaves of the allocations (touch_bits), so
    // that their bits can be changed later without allocating.
    // The 4 KiB blocks this snapshot's map freed in prepare(): what a trim
    // pass may find (docs/raw-device-design.md, R3).
    uint64_t freed_blocks() const noexcept { return freed_blocks_; }
    // The blocks M1 sealed at this snapshot's commit.
    uint64_t m1_sealed() const noexcept { return m1_sealed_; }

    static uint64_t blocks_of(Span<const AllocationMetadataT> span) noexcept {
        uint64_t n{};
        for (const auto& alc: span) {
            n += alc.size1();
        }
        return n;
    }

    void touch_allocation_map(ArenaBuffer<AllocationMetadataT>& allocations)
    {
        allocations.sort();

        ensure_leaf_update_budget();
        allocation_map_ctr_->touch_bits(allocations.span(), [&] {
            ensure_leaf_update_budget();
        });
    }

    void do_postponed_deallocations(bool consistency_point)
    {
        // Pre-build the CoW-tree (copy the allocation map leaves) for the
        // postponed deallocations of this snapshot, and, at a consistency
        // point, for the CP-wide ones. The bits are cleared later. Copying
        // allocation map nodes frees the old copies, which adds more
        // postponed deallocations to either list, so repeat until no new
        // ones appear. The lists are copied before touching, because
        // touching may append to them.
        bool cp_wide = consistency_point && head_snapshot_descriptor_;
        size_t cp_touched = 0;

        ArenaBuffer<AllocationMetadataT> all_postponed_deallocations;
        while (true)
        {
            bool touched = false;

            if (cp_wide)
            {
                auto& cp_deallocations = head_snapshot_descriptor_->postponed_deallocations();
                if (cp_touched < cp_deallocations.size())
                {
                    ArenaBuffer<AllocationMetadataT> batch;
                    batch.push_back(Span<const AllocationMetadataT>(cp_deallocations.span(cp_touched)));
                    cp_touched = cp_deallocations.size();

                    touch_allocation_map(batch);
                    touched = true;
                }
            }

            if (postponed_deallocations_.size() > 0)
            {
                ArenaBuffer<AllocationMetadataT> batch = std::move(postponed_deallocations_);
                postponed_deallocations_.clear();

                all_postponed_deallocations.push_back(Span<const AllocationMetadataT>(batch.span()));

                touch_allocation_map(batch);
                touched = true;
            }

            if (!touched) {
                break;
            }
        }

        // The leaves are copied, so the updates below, and the ones of the
        // evicted blocks in prepare(), allocate nothing.
        open_system_window(0, "the deallocations in prepare() after their leaves are copied");

        if (all_postponed_deallocations.size() > 0)
        {            
            // Mark blocks as free            
            allocation_map_ctr_->setup_bits(all_postponed_deallocations.span(), false);
            freed_blocks_ += blocks_of(all_postponed_deallocations.span());
            free_at_commit(Span<const AllocationMetadataT>(all_postponed_deallocations.span()));
        }

        // The list is cleared by commit(): a rollback after prepare() keeps
        // the entries of the snapshots before this one.
        if (consistency_point && head_snapshot_descriptor_) {
            allocation_map_ctr_->setup_bits(head_snapshot_descriptor_->postponed_deallocations().span(), false);
            freed_blocks_ += blocks_of(head_snapshot_descriptor_->postponed_deallocations().span());
            free_at_commit(Span<const AllocationMetadataT>(head_snapshot_descriptor_->postponed_deallocations().span()));
        }
    }

    template <typename Fn>
    auto do_with_reserved_allocator(Fn&& fn) {
        CounterScope<int32_t> scope(allocate_reserved_);
        return fn();
    }

    template <typename Fn>
    auto without_allocations(Fn&& fn) {
        CounterScope<int32_t> scope(forbid_allocations_);
        return fn();
    }

    void register_allocation(const AllocationMetadataT&) {}

    // The commit's own updates in L0 blocks: an insert into the history and
    // into the directory, a copied path and a split of each node on it and
    // a new root (2 H + 1 nodes each). Counted again after a directory
    // update (set_root_legacy()); the history grows in prepare().
    uint64_t commit_reserve_{~uint64_t{0}};
    // The header slot prepare() wrote, or may have (rollback() invalidates it).
    uint64_t prepared_header_slot_{};
    bool header_at_risk_{false};
    bool preparing_{false};
    // prepare(), commit() or rollback() in progress: they suspend (the
    // cache's flush, the header's write), and another fiber's call in
    // between is refused (M-R19: a rollback under a suspended commit gave
    // its blocks back to the pool, and the commit then attached a head over
    // blocks a new writer reused; its unlock let a second writer begin).
    bool in_operation_{false};

    void check_no_operation(const char* what)
    {
        if (MMA_UNLIKELY(in_operation_)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} can't be {}: another of its operations is in progress (on another fiber)",
                snapshot_id(), what));
        }
    }

    uint64_t commit_reserve_blocks()
    {
        if (MMA_UNLIKELY(commit_reserve_ == ~uint64_t{0})) {
            auto path = [](const auto& ctr) -> uint64_t {
                return ctr ? (2 * static_cast<uint64_t>(ctr->tree_height()) + 1) * node_blocks(*ctr) : 0;
            };
            commit_reserve_ = path(history_ctr_) + path(directory_ctr_);
        }
        return commit_reserve_;
    }

    // ST1: on another fiber than the one that began the writer, its lock
    // is taken over (StoreBase::adopt_writer()). Only while this writer is
    // the store's (open: not committed or rolled back).
    void adopt_writer_lock() noexcept
    {
        if (is_open()) {
            store_->adopt_writer();
        }
    }

    // The writer's end, write()'s (docs/write-transactions.md).
    void commit_writer(ConsistencyPoint cp) override { commit(cp); }
    void prepare_writer(ConsistencyPoint cp) override { prepare(cp); }

    // CL2 (docs/msqld-cluster-design.md): a consistency point over the last
    // one (an abort, rollback_last_consistency_point(), loses nothing but
    // this transaction), its header marked.
    void prepare_writer_two_phase(const UUID& mark) override
    {
        if (MMA_UNLIKELY(mark.is_null())) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT, "A two-phase prepare needs a transaction's mark"));
        }
        // CC1: the parent made a consistency point since the begin.
        if (auto cp = store_->last_consistency_point()) {
            consistency_point_snapshot_descriptor_ = cp;
        }
        if (MMA_UNLIKELY(!consistency_point_snapshot_descriptor_ ||
                         consistency_point_snapshot_descriptor_->snapshot_id() != parent_snapshot_id_)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} can't be prepared in two phases: its parent is not the store's last consistency point "
                "(flush the store before the writer begins)", snapshot_id()));
        }
        two_phase_mark_ = mark;
        prepare(ConsistencyPoint::YES);
    }
    void rollback_writer() override { rollback(); }
    void adopt_writer() override { adopt_writer_lock(); }

    void prepare(ConsistencyPoint cp)
    {
        // Refused before the lock is taken over: a refused call is not
        // the writer's owner (W3).
        check_no_operation("prepared");
        adopt_writer_lock();
        FlagScope operation(in_operation_);
        prepare_active(cp);
    }

    void prepare_active(ConsistencyPoint cp)
    {
        if (MMA_UNLIKELY(!is_active())) {
            throw_error(make_error(ErrorCode::CONFLICT, 
                "Snapshot {} can't be prepared: {}", snapshot_id(), state_description()
            ));
        }
        store_->check_if_open();

        // CC1: a flush_head() running ends first; none starts until this
        // writer's commit or rollback.
        if (!preparing_set_) {
            store_->begin_preparing();
            preparing_set_ = true;
        }

        // A failure in the middle of prepare() leaves the snapshot's trees
        // updated halfway, and prepare() can't be repeated.
        try {
            FlagScope preparing(preparing_);
            follow_consistency_point();
            prepare_active_snapshot(cp);
        }
        catch (...) {
            state_ = State::FAILED;
            throw;
        }
    }

public:
    // W1 (docs/merkle-design.md 2.5): the cache's sealer sealed a node for a
    // write. A block of this snapshot is recorded with its seal and whether
    // its references were all set. Inside the cache's write path, which does
    // not fail: out of memory terminates.
    void record_written(std::span<uint8_t> bytes) noexcept
    {
        BlockType* node = ptr_cast<BlockType>(bytes.data());
        if (node->snapshot_id() != snapshot_id()) {
            return;
        }
        bool complete = true;
        auto ops = ProfileMetadata<Profile>::local()
                ->get_block_operations(node->ctr_type_hash(), node->block_type_hash());
        ops->for_each_child_ref(node, [&](ChildRef<BlockID>& ref) {
            complete = complete && !ref.hash().is_zero();
        });
        written_[node->id()] = WrittenSeal{node->seal(), complete};
    }

    // The blocks M1 read again at this snapshot's commit (M2).
    uint64_t m2_rereads() const noexcept { return m2_rereads_; }

protected:
    // Review MR-3: a block of this snapshot the cache wrote back is checked,
    // when loaded again, against the seal it was written with (its parent's
    // reference has no hash yet, R1). At a load only: one lookup a miss.
    Expected<void> check_reload(std::span<const uint8_t> bytes, const BlockID& block_id) const
    {
        const BlockType* block = ptr_cast<const BlockType>(bytes.data());
        if (!written_.empty()) {
            auto ii = written_.find(block_id);
            if (ii && MMA_UNLIKELY(block->seal() != ii->seal)) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "block {} is not the block this snapshot wrote: its seal is {}, the written one's {}",
                    block_id, block->seal().to_string(), ii->seal.to_string());
            }
        }
        // The block asked for, also without a write record (M-R12: another
        // block of this snapshot at the position, read through a reference
        // without a hash, was taken for it).
        if (MMA_UNLIKELY(block->id() != block_id)) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "block {} is not the block asked for: the bytes at its position are block {}",
                block_id, block->id());
        }
        return {};
    }

private:
    struct WrittenSeal {
        Hash128 seal{};
        bool complete{};
    };

    // W1-W3: the seals of this snapshot's blocks the cache wrote, until M1.
    // By position in CowLite (docs/writer-block-state.md).
    PerBlock<BlockID, WrittenSeal> written_;
    uint64_t m2_rereads_{};

    void start_recording() noexcept { store_->set_seal_recorder(this); }

    // W3: after M1, at the rollback, in the destructor.
    void stop_recording() noexcept
    {
        store_->clear_seal_recorder(this);
        written_ = {};
    }

    // Whether the block is in the cache (W2: then its record is not used).
    virtual bool block_resident(const BlockID& block_id) = 0;

    // M1 (docs/merkle-design.md 2.5): the seal for a reference with the hash
    // zero (R1). A non-resident block written with all its references set
    // has its record's seal and is not read; one written with a zero
    // reference is read again (M2); a resident one, or one without a record
    // (an older snapshot's), is got.
    Hash128 child_seal(const BlockID& block_id)
    {
        if (!block_resident(block_id))
        {
            auto ii = written_.find(block_id);
            if (ii)
            {
                if (ii->complete) {
                    return ii->seal;
                }
                m2_rereads_++;
            }
        }
        return seal_tree(block_id);
    }

    // An own block is sealed after its children; an older one gives its seal.
    // A reference with a hash names a child that did not change. The
    // directory's values are references too, so its walk seals the
    // containers it names.
    Hash128 seal_tree(const BlockID& block_id)
    {
        auto block = this->get_block_legacy(block_id);
        if (block->snapshot_id() != snapshot_id()) {
            return block->seal();
        }

        BlockType* node = const_cast<BlockType*>(block.block());
        auto ops = ProfileMetadata<Profile>::local()
                ->get_block_operations(node->ctr_type_hash(), node->block_type_hash());
        ops->for_each_child_ref(node, [this](ChildRef<BlockID>& ref) {
            if (ref.hash().is_zero()) {
                ref.set_hash(child_seal(ref.id()));
            }
        });

        node->seal_block(node->memory_block_size());
        mark_sealed(block);
        m1_sealed_++;
        // Its writes skip the sealer now (W1 makes no record): a record of
        // an earlier write (M2, the controller's) is brought up to date.
        if (!written_.empty()) {
            if (auto ii = written_.find(block_id)) {
                *ii = WrittenSeal{node->seal(), true};
            }
        }
        return node->seal();
    }

    // The cache's entry of an own block M1 sealed: its writes do not seal it
    // again (it changes no more; a change marks it dirty, which forgets it).
    virtual void mark_sealed(const SharedBlockConstPtr&) noexcept {}

    void seal_root(const BlockID& root_id, Hash128& root_hash)
    {
        if (root_id.is_set() && root_hash.is_zero()) {
            root_hash = child_seal(root_id);
        }
    }

    // User containers through the directory, then the system trees. Sealing
    // one tree changes no other (no allocation, no new ID). Not inlined: the
    // probe of its cost (callgrind --toggle-collect) names it.
    [[gnu::noinline]] void seal_snapshot(Superblock* sb)
    {
        seal_root(sb->directory_root_id(), sb->directory_root_hash());
        seal_root(sb->history_root_id(), sb->history_root_hash());
        seal_root(sb->allocator_root_id(), sb->allocator_root_hash());
        seal_root(sb->blockmap_root_id(), sb->blockmap_root_hash());

#ifndef NDEBUG
        check_sealed(sb->directory_root_id(), sb->directory_root_hash());
        check_sealed(sb->history_root_id(), sb->history_root_hash());
        check_sealed(sb->allocator_root_id(), sb->allocator_root_hash());
        check_sealed(sb->blockmap_root_id(), sb->blockmap_root_hash());
#endif
        store_->note_sealing(m1_sealed_, m2_rereads_);
        stop_recording();
    }

    // The debug re-walk of M1, reading nothing: every resident own block is
    // sealed, every reference in it has its child's seal (R2, R3): a
    // resident child's, or a written one's record. A child neither resident
    // nor recorded is an older snapshot's, not changed (R1).
    void check_sealed(const BlockID& block_id, const Hash128& expected)
    {
        if (block_id.is_null()) {
            return;
        }
        if (!block_resident(block_id))
        {
            auto ii = written_.find(block_id);
            if (ii && MMA_UNLIKELY(ii->seal != expected || !ii->complete)) {
                panic("M1: block {} was written with the seal {} (complete: {}), its reference has the hash {}",
                      block_id, ii->seal.to_string(), ii->complete, expected.to_string());
            }
            return;
        }

        auto block = this->get_block_legacy(block_id);
        if (MMA_UNLIKELY(block->seal() != expected)) {
            panic("M1: block {} has the seal {}, its reference the hash {}",
                  block_id, block->seal().to_string(), expected.to_string());
        }
        if (block->snapshot_id() != snapshot_id()) {
            return;
        }
        if (MMA_UNLIKELY(!block->seal_matches(block->memory_block_size()))) {
            panic("M1: block {} changed after it was sealed", block_id);
        }

        BlockType* node = const_cast<BlockType*>(block.block());
        auto ops = ProfileMetadata<Profile>::local()
                ->get_block_operations(node->ctr_type_hash(), node->block_type_hash());
        ops->for_each_child_ref(node, [&](ChildRef<BlockID>& ref) {
            if (MMA_UNLIKELY(ref.hash().is_zero())) {
                panic("M1: block {} refers to {} with the hash zero", block_id, ref.id());
            }
            check_sealed(ref.id(), ref.hash());
        });
    }

    // CC1 (docs/msqld-concurrency-design.md): a consistency point of the
    // head made since the begin (flush_head()) is the last one: the
    // thresholds count from it, and this snapshot's superblock takes the
    // next sequence (its header slot the other one), not the one copied
    // from the head at the begin. The blocks queued as young before it
    // (born after the old point) are reached by the new one: they wait in
    // the eviction queue as the others (O7's young entries are blocks no
    // durable header reaches). In COUNTERS mode no point is made outside a
    // commit: nothing changes.
    void follow_consistency_point()
    {
        if (!queue_mode_) {
            return;
        }
        if (auto cp = store_->last_consistency_point(); cp && cp != consistency_point_snapshot_descriptor_) {
            consistency_point_snapshot_descriptor_ = cp;
            ArenaBuffer<AllocationMetadataT> young;
            for (const auto& alc: evc_young_queued_.span()) {
                if (store_->born_since_cp(alc)) {
                    young.push_back(alc);
                }
                else {
                    evc_queued_.push_back(alc);
                }
            }
            evc_young_queued_ = std::move(young);
        }
        auto sb = get_superblock();
        const auto last = store_->last_cp_sequence();
        if (sb->consistency_point_sequence_id() < last) {
            sb->set_consistency_point_sequence_id(last);
        }
    }

    void end_preparing() noexcept
    {
        if (preparing_set_) {
            preparing_set_ = false;
            store_->end_preparing();
        }
    }

    void prepare_active_snapshot(ConsistencyPoint cp)
    {
        {
            if (consistency_point_snapshot_descriptor_) {
                consistency_point_snapshot_descriptor_->inc_snapshots();
            }

            if (cp == ConsistencyPoint::AUTO) {
                if (consistency_point_snapshot_descriptor_ &&
                    consistency_point_snapshot_descriptor_->start_time() == 0) {
                    consistency_point_snapshot_descriptor_->set_start_time(store_->opened_at_);
                }
                do_consistency_point_ = store_->sync_commits() ||
                        consistency_point_snapshot_descriptor_
                    ->should_make_consistency_point(snapshot_descriptor_);
            }
            else {
                do_consistency_point_ = cp == ConsistencyPoint::YES || cp == ConsistencyPoint::FULL;
            }

            auto sb = get_superblock();

            flush_open_containers();

            auto eviction_ops = store_->prepare_eviction(); // reader synchronous

            // QUEUE: the snapshots evicted have no history entries and no
            // blocks of their own to free (the queue has them).
            if (queue_mode_) {
                eviction_ops.clear();
            }

            for (const auto& update_op: eviction_ops)
            {
                if (update_op.reparent)
                {
                    history_ctr_->with_value(update_op.snapshot_id, [&](auto value) {
                        using ResultT = std::decay_t<decltype(value)>;
                        if (value) {
                            auto vv = value.value();
                            vv.set_parent_snapshot_id(update_op.new_parent_id);
                            return ResultT{vv};
                        }
                        else {
                            return ResultT{};
                        }
                    });
                }
                else {
                    history_ctr_->remove_key(update_op.snapshot_id);
                }
            }

            SWMRSnapshotMetadata<ApiProfileT> meta;

            uint64_t sb_file_pos = (sb->superblock_file_pos() / BASIC_BLOCK_SIZE);
            meta.set_superblock_file_pos(sb_file_pos);
            meta.set_transient(is_transient());
            meta.set_system_snapshot(is_system_snapshot());
            // Its commit's time (BR3: a point's committed_at, retention).
            {
                const auto now = std::chrono::system_clock::now().time_since_epoch();
                const uint64_t ts = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
                meta.set_timestamp(ts);
                snapshot_descriptor_->set_timestamp(ts);
            }

            if (parent_snapshot_id_) {
                meta.set_parent_snapshot_id(parent_snapshot_id_);
            }

            if (!queue_mode_) {
                history_ctr_->upsert_key(sb->snapshot_id(), meta);
            }

            // Cow (B8, B9): the flush point, after the history's updates (their
            // new IDs go in the batch, and the commit's reserve is priced so)
            // and before the allocation map's.
            remove_dead_block_ids();
            flush_block_ids();

            // The history of the last consistency point still has the evicted
            // snapshots, and a crash restores it. Without a new consistency
            // point, a block the last one has allocated waits in the head's
            // deferred list for the next one; the others are free now.
            ArenaBuffer<AllocationMetadataT> evicting_blocks;
            if (queue_mode_)
            {
                // This snapshot replaces the head's superblock. The queue's
                // entries no live snapshot reaches are freed now.
                if (head_snapshot_descriptor_) {
                    auto head_sb = get_superblock(head_snapshot_descriptor_->superblock_ptr());
                    queue_eviction(AllocationMetadataT::from_ln(
                        head_sb->superblock_file_pos() / BASIC_BLOCK_SIZE,
                        1,
                        CustomLog2(head_sb->superblock_size() / BASIC_BLOCK_SIZE)
                    ));
                }
                evc_released_ = store_->collect_releasable_evictions(evicting_blocks);
                evc_young_released_ = store_->collect_releasable_young(evicting_blocks);
            }
            else store_->for_all_evicting_snapshots([&](SnapshotDescriptorT* snapshot_descriptor){
                auto snp = store_->do_open_writable(snapshot_descriptor, [&](const BlockID& id, const AllocationMetadataT& meta){
                    note_dead_block_id(id);
                    if (!do_consistency_point_ && allocated_in_consistency_point(meta)) {
                        add_cp_postponed_deallocation(meta);
                    }
                    else {
                        evicting_blocks.push_back(meta);
                    }
                }, true);
                snp->remove_all_blocks(&counters_);
            });

            free_retired_counters(sb.get(), evicting_blocks);

            // Also with no evicted blocks: its budget leaves the pool holding
            // R + L, see the assertion before the pool is stored.
            touch_allocation_map(evicting_blocks);

            // Note: All deallocation before this line MUST do 'touch bits' to
            // build corresponding CoW-tree, but not marking blocks
            // as available. Otherwise they can be reused immediately.
            // That will make 'fast' rolling back the last snapshot or
            // conistency point impossible. (Regular snapshot removal
            // will still be possible though).

            // TODO: Collect all allocated but unused blocks here
            // and 'touch_bits' them.

            // All 'touch bits' calls must be done before this line.
            do_postponed_deallocations(do_consistency_point_);

            // Note that it's not possible to extend CoW-tree further
            // afther the do_postponed_deallocations() is done IF
            // we want the to be able to do the fast rollback.
            //
            // For exabple, when the store is closeing, we have to
            // make flush, to force the conistency point. The flush()
            // will call do_postponed_deallocations() again, and it _may_
            // allocate memory. If so, fast rollback will not be possible
            // and regular snapshot removal (with extra system snapshot) will
            // be necessary.

            // Now it's safe to actually mark blocks as free
            if (evicting_blocks.size()) {
                allocation_map_ctr_->setup_bits(evicting_blocks.span(), false);
                freed_blocks_ += blocks_of(evicting_blocks.span());
                free_at_commit(Span<const AllocationMetadataT>(evicting_blocks.span()));
            }

            // touch_allocation_map() above runs even without evicted blocks,
            // and its budget is the last update of the pool: the next
            // snapshot finds R + L blocks, its superblock and the first leaf
            // of a refill.
            MEMORIA_ASSERT(allocation_pool_->level0_total(), >=, last_leaf_budget_);
            allocation_pool_->assert_invariants();
            allocation_pool_->store(sb->allocation_pool_data());

            if (MMA_UNLIKELY(allocation_pool_->level0_total() < 1))
            {
                // We must ensure that at the end of a snapshot, at least
                // one preallocated block must be in the superblock's pool.
                MEMORIA_MAKE_GENERIC_ERROR(
                    "Superblock's allocation pool is empty at the end of the snapshot"
                ).do_throw();
            }

            // M1 (docs/merkle-design.md 2.5): the trees are final; their made
            // nodes are sealed bottom up and the roots' seals recorded.
            // CL2: a two-phase prepare's header names its transaction.
            if (two_phase_mark_.is_set()) {
                sb->set_prepared_mark(two_phase_mark_);
            }
            seal_snapshot(sb.get());

            // From here a consistency point's header may reach its slot, even
            // if do_prepare() then fails (a write that lands and is reported
            // failed): a rollback invalidates the slot. Kept here, as
            // rollback() runs in the destructor too, where get_superblock(),
            // a virtual of the derived class, can't be called.
            if (do_consistency_point_) {
                header_at_risk_ = true;
                prepared_header_slot_ = (sb->consistency_point_sequence_id() + 1) % 2;
            }
            store_->do_prepare(Base::snapshot_descriptor_, cp, do_consistency_point_, sb, this);
            state_ = State::PREPARED;
        }
    }

public:

    void commit(ConsistencyPoint cp)
    {
        // Refused before the lock is taken over: a refused call is not
        // the writer's owner (W3).
        check_no_operation("committed");
        adopt_writer_lock();
        FlagScope operation(in_operation_);
        if (is_active()) {
            prepare_active(cp);
        }

        if (MMA_UNLIKELY(state_ != State::PREPARED)) {
            throw_error(make_error(ErrorCode::CONFLICT, 
                "Snapshot {} can't be committed: {}", snapshot_id(), state_description()
            ));
        }
        // E53: the store closed under a prepared writer: nothing it does
        // now is the store's (its commit terminated in the noexcept part).
        store_->check_if_open();

        store_->forget_blocks(forget_at_commit_.span());

        // The deallocations deferred to a consistency point are done if this
        // snapshot made one, else they wait in the new head.
        if (head_snapshot_descriptor_) {
            if (do_consistency_point_) {
                head_snapshot_descriptor_->clear_postponed_deallocations();
            }
            else {
                head_snapshot_descriptor_->transfer_postponed_deallocations_to(snapshot_descriptor_.get());
            }
        }

        store_->do_commit(Base::snapshot_descriptor_, do_consistency_point_, this);
        // Attached: the snapshot is the head, and a rollback now would give
        // its blocks away. What is left does not throw (out of memory
        // terminates).
        state_ = State::COMMITTED;
        // From here the writer is a reader of its snapshot while it lives (a
        // container got in the transaction may outlive write()): QUEUE
        // reclamation keeps what it reaches (RC1; M-R20, M-R17's open item:
        // it was not counted in use).
        Base::snapshot_descriptor_->ref();
        counted_as_reader_ = true;
        store_->return_born_buffer(std::move(born_));
        [&]() noexcept {
            store_->commit_dead_block_ids(dead_ids_swept_, std::move(dead_ids_freed_));
            publish_placements();
            end_preparing();
        }();
    }

    // Discards the snapshot and releases the writer lock. If prepare() has
    // already written a consistency point, that one is on disk, and only
    // this process forgets the snapshot: a reopened store starts from it.
    void rollback()
    {
        // Refused before the lock is taken over: a refused call is not
        // the writer's owner (W3).
        check_no_operation("rolled back");
        adopt_writer_lock();
        FlagScope operation(in_operation_);
        if (MMA_UNLIKELY(!is_open())) {
            throw_error(make_error(ErrorCode::CONFLICT, 
                "Snapshot {} can't be rolled back: {}", snapshot_id(), state_description()
            ));
        }

        // prepare() wrote this snapshot's consistency point, or may have: on
        // disk it is the last one, and the blocks it reaches are free again
        // after this. (If the header did not land, the slot held the
        // consistency point before the store's last one: losing it leaves
        // the last one.)
        const bool header_written = header_at_risk_;
        stop_recording();

        store_->hold_blocks(forget_at_commit_.span(), false);
        forget_at_commit_.clear();
        // Nothing reaches what it created: not written back later.
        store_->forget_blocks(born_.span());
        // Some of them may have been written back before: off the trimmed
        // runs, as at a commit.
        store_->untrim(born_.span());
        store_->return_born_buffer(std::move(born_));

        *allocation_pool_ = pool_checkpoint_;
        allocation_pool_->assert_invariants();
        if (head_snapshot_descriptor_) {
            head_snapshot_descriptor_->truncate_postponed_deallocations(head_cp_deallocations_at_start_);
        }
        state_ = State::ROLLED_BACK;

        // Before the writer lock is released: no commit reuses the blocks
        // while the header can open. If the write fails, the device has
        // failed, and the store is to be opened again (the rolled-back
        // consistency point may be the one it opens; nothing has reused
        // its blocks yet).
        try {
            if (header_written) {
                store_->invalidate_header_slot(prepared_header_slot_);
            }
        }
        catch (const std::exception& ex) {
            store_->refuse_writers(fmt::format(
                "the header of rolled-back snapshot {} could not be invalidated ({}); open the store again",
                Base::snapshot_descriptor_->snapshot_id(), ex.what()));
            store_->do_rollback(Base::snapshot_descriptor_);
            end_preparing();
            throw;
        }
        store_->do_rollback(Base::snapshot_descriptor_);
        end_preparing();
    }

    // True while the snapshot holds the writer lock: until it is
    // committed or rolled back.
    bool is_open() const {
        return state_ == State::ACTIVE || state_ == State::PREPARED || state_ == State::FAILED;
    }

    const char* state_description() const
    {
        switch (state_) {
            case State::ACTIVE:      return "it is active";
            case State::PREPARED:    return "it is prepared";
            case State::COMMITTED:   return "it is already committed";
            case State::ROLLED_BACK: return "it is already rolled back";
            case State::FAILED:      return "an update has failed, it can only be rolled back";
        }
        return "unknown state";
    }

    virtual SnapshotID snapshot_id()  {
        return Base::snapshot_id();
    }

    // The system containers' IDs are the store's (B18): a container made or
    // imported under one put a BlockMap root into a CowLite superblock (an
    // assertion), a history into a QUEUE store, a directory under the
    // writer's own handle. check_user_ctr_id() is the base's.
    using Base::check_user_ctr_id;

    Expected<void> check_ctr_reference(const CtrID& ctr_id) override {
        return catch_as_error([&]{ check_user_ctr_id(ctr_id, "set_ctr_reference"); });
    }

    // B5: a directory update for user container `name` (an import, a
    // create) is the user's mutation: it reserves the directory's path with
    // the commit's room. As the directory's own it reserved none: imports
    // into a full store used up the room the commit and close() need, and a
    // create refused in its directory update had allocated its root (a leak).
    void reserve_directory_update(const CtrID& name)
    {
        if (!directory_ctr_) {
            return;
        }
        const uint64_t height = static_cast<uint64_t>(directory_ctr_->tree_height());
        reserve_blocks_legacy(name, 3 * height + 2,
            static_cast<int32_t>(node_blocks(*directory_ctr_) * BASIC_BLOCK_SIZE));
    }

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> create(const TypeSignature& decl, const CtrID& ctr_id)
    {
        check_user_ctr_id(ctr_id, "create");
        checkIfConainersCreationAllowed();
        reserve_directory_update(ctr_id);
        return this->create_ctr_instance(decl, ctr_id);
    }

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> create(const TypeSignature& decl)
    {
        checkIfConainersCreationAllowed();
        auto ctr_id = createCtrName();
        reserve_directory_update(ctr_id);
        return this->create_ctr_instance(decl, ctr_id);
    }

    static constexpr uint64_t block_size_at(int32_t level)  {
        return (1ull << (level - 1)) * BASIC_BLOCK_SIZE;
    }

    virtual void flush_open_containers() {
        this->instance_pool().for_each_open_ctr(this->self_ptr(), [](auto ctr_id, auto ctr){
            ctr->flush();
        });
    }

    virtual bool drop_ctr(const CtrID& ctr_id)
    {
        check_user_ctr_id(ctr_id, "drop_ctr");
        check_updates_allowed_legacy();
        if (MMA_UNLIKELY(state_ != State::ACTIVE)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} can't drop containers: {}", snapshot_id(), state_description()
            ));
        }

        // A drop drops the containers it references: one that references
        // itself, or two that reference each other, recursed without end.
        if (dropping_ctrs_.find(ctr_id) != dropping_ctrs_.end()) {
            return true;
        }

        auto ctr = this->find(ctr_id);
        if (ctr) {
            dropping_ctrs_.insert(ctr_id);
            try {
                ctr->drop();
            }
            catch (...) {
                dropping_ctrs_.erase(ctr_id);
                throw;
            }
            dropping_ctrs_.erase(ctr_id);
            return true;
        }
        else {
            return false;
        }
    }

    CtrID clone_ctr(const CtrID& ctr_name) {
        return clone_ctr(ctr_name, CtrID{});
    }

    CtrID clone_ctr(const CtrID& ctr_name, const CtrID& new_ctr_name)
    {
        check_user_ctr_id(ctr_name, "clone_ctr");
        unsupported_in_queue_mode("container clones (shared subtrees)");
        check_updates_allowed_legacy();
        if (MMA_UNLIKELY(state_ != State::ACTIVE)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} can't clone containers: {}", snapshot_id(), state_description()
            ));
        }
        auto root_id = this->get_root_id_legacy(ctr_name);
        if (root_id.is_set())
        {
            auto block = this->get_block_legacy(root_id);
            auto ctr_hash = block->ctr_type_hash();
            auto ctr_intf = ProfileMetadata<Profile>::local()->get_container_operations(ctr_hash);

            return ctr_intf->clone_ctr(ctr_name, new_ctr_name, self_ptr());
        }
        else {
            auto sb = get_superblock();
            throw_error(make_error(ErrorCode::NOT_FOUND, "Container with name {} does not exist in snapshot {} ", ctr_name, sb->snapshot_id()));
        }
    }


    virtual void set_transient(bool transient)
    {
        check_history_updates_allowed();
        if (!transient) {
            unsupported_in_queue_mode("persistent snapshots");
        }
        snapshot_descriptor_->set_transient(transient);
    }




    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> find(const CtrID& ctr_id) {
        check_user_ctr_id(ctr_id, "find");
        return Base::find_pooled(ctr_id);
    }

    virtual bool is_committed() const  {
        return state_ == State::COMMITTED;
    }

    virtual bool is_active() const  {
        return state_ == State::ACTIVE;
    }

    // Containers ask the store this before dropping themselves.
    virtual bool isActive() const override {
        return is_active();
    }

    virtual bool is_marked_to_clear() const  {
        return Base::is_marked_to_clear();
    }


    virtual void dump_open_containers() {
        return Base::dump_open_containers();
    }

    virtual bool has_open_containers() {
        return Base::has_open_containers();
    }

    virtual std::vector<CtrID> container_names() const {
        return Base::container_names();
    }

    virtual void drop() {
        return Base::drop();
    }

    virtual void check(const CheckResultConsumerFn& consumer) {
        return Base::check(consumer);
    }

    virtual Optional<U8String> ctr_type_name_for(const CtrID& name) {
        return Base::ctr_type_name_for(name);
    }

    virtual void walk_containers(ContainerWalker<Profile>* walker, const char* allocator_descr = nullptr) {
        return Base::walk_containers(walker, allocator_descr);
    }

    virtual void set_root_legacy(const CtrID& ctr_id, const BlockID& root)
    {
        auto sb = get_superblock();
        if (MMA_UNLIKELY(ctr_id == DirectoryCtrID))
        {
            if (!root.is_null())
            {
                ref_block_legacy(root);

                auto prev_id = sb->directory_root_id();
                sb->directory_root_id() = root;
                sb->directory_root_hash() = Hash128{};   // R1
                if (prev_id.is_set())
                {
                    unref_ctr_root(prev_id);
                }
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Containers directory removal attempted").do_throw();
            }
        }
        else if (MMA_UNLIKELY(ctr_id == AllocationMapCtrID))
        {
            if (!root.is_null())
            {
                ref_block_legacy(root);
                allocator_map_cloned_ = true;

                auto prev_id = sb->allocator_root_id();
                sb->allocator_root_id() = root;
                sb->allocator_root_hash() = Hash128{};   // R1
                allocator_root_version_++;

                if (prev_id.is_set())
                {
                    unref_ctr_root(prev_id);
                }
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("AllocationMap removal attempted").do_throw();
            }
        }
        else if (MMA_UNLIKELY(ctr_id == HistoryCtrID))
        {
            if (!root.is_null())
            {
                ref_block_legacy(root);

                auto prev_id = sb->history_root_id();
                sb->history_root_id() = root;
                sb->history_root_hash() = Hash128{};   // R1
                if (prev_id.is_set())
                {
                    unref_ctr_root(prev_id);
                }
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Snapshot history removal attempted").do_throw();
            }
        }
        else if (MMA_UNLIKELY(ctr_id == BlockMapCtrID))
        {
            if (!root.is_null())
            {
                ref_block_legacy(root);

                auto prev_id = sb->blockmap_root_id();
                sb->blockmap_root_id() = root;
                sb->blockmap_root_hash() = Hash128{};   // R1
                blockmap_root_version_++;
                if (prev_id.is_set())
                {
                    unref_ctr_root(prev_id);
                }
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("BlockMap removal attempted").do_throw();
            }
        }
        else {
            if (root.is_set())
            {
                // The directory first: refused (OUT_OF_SPACE), it has changed
                // nothing, and the root keeps its count (RS1, CN1).
                auto prev_id = directory_ctr_->replace_and_return(ctr_id, root);
                // The directory may have grown a level: the commit's room is
                // counted again (creates raised it within one snapshot).
                commit_reserve_ = ~uint64_t{0};
                ref_block_legacy(root);
                if (prev_id)
                {
                    unref_ctr_root(prev_id.value());
                }
            }
            else {
                auto prev_id = directory_ctr_->remove_and_return(ctr_id);
                if (prev_id)
                {
                    unref_ctr_root(prev_id.value());
                }
            }
        }
    }

    void checkIfConainersCreationAllowed() {
    }

    // ST2: history changes (transient, snapshot and branch removal) only
    // while ACTIVE: prepared, the history entry is written already; past
    // it, the snapshot is the history's.
    void check_history_updates_allowed()
    {
        if (MMA_UNLIKELY(state_ != State::ACTIVE)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} can't be updated: {}", snapshot_id(), state_description()
            ));
        }
    }

    void check_updates_allowed_legacy()
    {
        // Only an active snapshot is changed (M-R19: a mutation suspended
        // on a block load went on after another fiber's commit, in blocks of
        // the sealed head, or after a rollback, from the shared pool).
        if (MMA_UNLIKELY(state_ != State::ACTIVE)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} can't be updated: {}{}", snapshot_id(), state_description(),
                (state_ == State::COMMITTED || state_ == State::ROLLED_BACK) ? " (the transaction has ended)" : ""
            ));
        }
        // W3 (docs/write-transactions.md): the writer's mutations are its
        // owner fiber's; another fiber's could run between the steps of the
        // owner's commit.
        if (MMA_UNLIKELY(!store_->is_writer_owner())) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} can't be updated from this fiber: its writer runs on another one", snapshot_id()));
        }
    }

    // Space for a mutation (IStoreBase::reserve_blocks()).
    //
    // An ordinary allocation takes the node's blocks from the pool and pays
    // the BlockMap update for its ID from the reserve R; the pool then
    // refills at the next ordinary allocation if it fell below R plus the
    // block. So a pool that holds R + n (B + U) L0 blocks, n of them as
    // blocks of the node's level or larger, serves n allocations without a
    // refill, and a refill, the step that can run out of space, happens
    // here, before the mutation changes anything.
    //
    // The pool can be full of extents (it holds at most `capacity` of them)
    // before it holds the whole reservation; then the rest is refilled during
    // the mutation, and running out of space there fails the snapshot (see
    // fail_snapshot()). That needs a reservation larger than a full pool, far
    // more than a B-tree update of one path asks for.
    //
    // Allocations for the system containers (the allocation map, the
    // BlockMap) and those made while the allocation map is updated are paid
    // from the reserve R, budgeted as described above; they reserve nothing
    // here.
    Expected<void> reserve_blocks(const CtrID& ctr_id, uint64_t blocks, int32_t block_size) override
    {
        return catch_as_error([&]{ return this->reserve_blocks_legacy(ctr_id, blocks, block_size); });
    }

    Expected<void> reserve_blocks_to_free(const CtrID& ctr_id, uint64_t blocks, int32_t block_size) override
    {
        return catch_as_error([&]{ return this->reserve_blocks_legacy(ctr_id, blocks, block_size, true); });
    }

    void reserve_blocks_legacy(const CtrID& ctr_id, uint64_t blocks, int32_t block_size, bool frees = false)
    {
        check_updates_allowed_legacy();

        if (MMA_UNLIKELY(state_ != State::ACTIVE)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} can't be updated: {}", snapshot_id(), state_description()
            ));
        }

        if (init_store_mode_ || is_system_allocation(ctr_id) || blocks == 0) {
            return;
        }

        uint64_t size = block_size > 0 ? static_cast<uint64_t>(block_size) : static_cast<uint64_t>(BASIC_BLOCK_SIZE);
        uint64_t node_l0 = div_up(size, static_cast<uint64_t>(BASIC_BLOCK_SIZE));
        int32_t level = this->allocation_level(node_l0 * BASIC_BLOCK_SIZE);

        uint64_t reserve = allocation_pool_reserve();
        allocation_pool_->set_reserve(reserve);

        // A mutation of a data container leaves room for the commit's own
        // updates (the history's and the directory's paths): a snapshot
        // refused for space commits what it did (docs/error-model.md).
        const uint64_t commit_blocks = (preparing_ || ctr_id == HistoryCtrID || ctr_id == DirectoryCtrID) ?
                0 : commit_reserve_blocks();
        // The commit's updates come before the flush point (B8): in the batch.
        // A mutation that is not a removal leaves the room of removals: a
        // store refused an insert for space commits what it did and then
        // removes a range of the container (two of its paths: copy on write,
        // a removal copies too) and commits that. The last insert that passed
        // may have used its own path, the commit its own updates: the room
        // is two paths and a commit more.
        const bool room = !frees && commit_blocks > 0;
        const uint64_t nodes = room ? 3 * blocks : blocks;          // at node_l0 each
        const uint64_t system = room ? 2 * commit_blocks : commit_blocks;  // L0 blocks
        uint64_t required = reserve + nodes * node_l0 + system + blockmap_cost_for(nodes + system);

        while (allocation_pool_->level0_total() < required || allocation_pool_->blocks_at(level) < blocks)
        {
            uint64_t before = allocation_pool_->level0_total();
            bool had_room = allocation_pool_->has_room(level);

            uint64_t at_level = allocation_pool_->blocks_at(level);
            uint64_t needed = std::max<uint64_t>(required, before + (blocks > at_level ? (blocks - at_level) << level : 0));
            refill_allocation_pool(level, needed);

            if (allocation_pool_->level0_total() <= before && had_room && grow_store(needed)) {
                continue;
            }

            if (allocation_pool_->level0_total() <= before)
            {
                if (!had_room) {
                    // The pool is full of extents; the rest comes from refills
                    // during the mutation.
                    return;
                }

                throw_error(make_error(ErrorCode::OUT_OF_SPACE,
                    "No free space for {} blocks of {}K in snapshot {}: they need {} 4K blocks "
                    "with the reserve, the pool holds {} and the allocation map has no more",
                    blocks, size / 1024, snapshot_id(), required, allocation_pool_->level0_total()
                ));
            }
        }
    }

    // A mutating container operation failed: only rollback is left.
    void mark_failed(const Error&) noexcept override
    {
        if (state_ == State::ACTIVE) {
            state_ = State::FAILED;
        }
    }

    bool is_failed() const noexcept override {
        return state_ == State::FAILED;
    }



    template <typename CtrName, typename CtrInstanceVar>
    void internal_init_system_ctr(
            CtrInstanceVar& assign_to,
            const BlockID& root_block_id,
            const CtrID& ctr_id
    )
    {
        if (root_block_id.is_set())
        {
            auto ctr_ref = this->template internal_find_by_root_typed<CtrName>(root_block_id, this->root_ref(ctr_id).hash());
            assign_to = ctr_ref;
        }
        else {
            auto ctr_ref = this->template internal_create_by_name_typed<CtrName>(ctr_id);
            assign_to = ctr_ref;
        }
    }



    virtual void ref_block_legacy(const BlockID& block_id)
    {
        if (queue_mode_) {
            queue_refs_[block_id].delta++;
            return;
        }

        auto ii = counters_ptr_->find(block_id);
        if (ii != counters_ptr_->end()) {
            ii->second.inc();
        }
        else {
            counters_ptr_->insert(std::make_pair(block_id, RWCounter{1}));
        }
    }

    // QUEUE: a block whose references reach zero is freed; one whose
    // content moved to another node alone, any other with its subtree.
    void queue_unref_block(const BlockID& block_id)
    {
        auto& refs = queue_refs_[block_id];
        refs.delta--;
        const int32_t count = (refs.born ? 0 : 1) + refs.delta;
        if (count > 0) {
            return;
        }
        if (MMA_UNLIKELY(count < 0)) {
            panic("Block {} of snapshot {} has {} references", block_id, snapshot_id(), count);
        }

        const bool moved = refs.moved;
        queue_refs_.erase(block_id);

        if (!moved)
        {
            auto block = this->get_block_legacy(block_id);
            auto blk_intf = ProfileMetadata<Profile>::local()
                    ->get_block_operations(block->ctr_type_hash(), block->block_type_hash());

            blk_intf->for_each_child(block.block(), [&](const BlockID& child_id){
                queue_unref_block(child_id);
            });
        }

        remove_block(block_id);
    }

    virtual void unref_block_legacy(const BlockID& block_id) {
        if (queue_mode_) {
            return queue_unref_block(block_id);
        }

        return unref_block_legacy(block_id, [&](){
            auto block = this->get_block_legacy(block_id);

            auto ctr_hash   = block->ctr_type_hash();
            auto block_hash = block->block_type_hash();


            auto blk_intf = ProfileMetadata<Profile>::local()
                    ->get_block_operations(ctr_hash, block_hash);

            blk_intf->for_each_child(block.block(), [&](const BlockID& child_id){
                unref_block_legacy(child_id);
            });

            remove_block(block_id);
        });
    }

    virtual void unref_block_legacy(const BlockID& block_id, BlockCleanupHandler on_zero)
    {
        auto refs = refcounter_delegate_->count_refs(block_id);
        auto cnt  = refs ? refs.value() : 0;

        bool zero = false;

        auto ii = counters_ptr_->find(block_id);
        if (ii != counters_ptr_->end()) {
            zero = ii->second.dec(cnt);
        }
        else {
            RWCounter cntr{0};
            zero = cntr.dec(cnt);
            counters_ptr_->insert(std::make_pair(block_id, cntr));
        }

        if (zero) {
            on_zero();
        }
    }

    virtual void unref_ctr_root(const BlockID& root_block_id)
    {
        return unref_block_legacy(root_block_id);
    }


    virtual SnpSharedPtr<IStoreApiBase<ApiProfileT>> snapshot_ref_creation_allowed() {
        return SnpSharedPtr<IStoreApiBase<ApiProfileT>>{};
    }


    virtual SnpSharedPtr<IStoreApiBase<ApiProfileT>> snapshot_ref_opening_allowed() {
        return Base::snapshot_ref_opening_allowed();
    }


    bool is_transient()  {
        return snapshot_descriptor_->is_transient();
    }

    bool is_system_snapshot()  {
        return snapshot_descriptor_->is_system_snapshot();
    }

    uint64_t sequence_id() {
        return uint64_t(snapshot_descriptor_->sequence_id());
    }


    void remove_block(const BlockID& id)
    {
        auto block_alc = resolve_block_allocation(id);

        // SS6b (docs/session-store-design.md 7.3.1): a removed block is read
        // and sealed no more, so its write record goes (a writer that lives
        // long and frees what it wrote, a session store's spills, kept one
        // for every block it ever wrote).
        if (!written_.empty()) {
            written_.erase(id);
        }

        if (MMA_UNLIKELY((bool)removing_blocks_consumer_fn_)) {
            removing_blocks_consumer_fn_(id, block_alc);
            return;
        }

        note_dead_block_id(id);

        if (queue_mode_)
        {
            // A block the head has allocated waits in the eviction queue
            // until no live snapshot reaches it; one born in this snapshot
            // is free now.
            auto head_status = head_allocation_map_ctr_
                ? head_allocation_map_ctr_->get_allocation_status(block_alc.level(), block_alc.position())
                : decltype(head_allocation_map_ctr_->get_allocation_status(0, 0)){};

            if (head_status && head_status.value() != AllocationMapEntryStatus::FREE) {
                queue_eviction(block_alc);
            }
            else {
                store_->forget_blocks(Span<const AllocationMetadataT>(&block_alc, 1));
                if (!allocation_pool_->add(block_alc)) {
                    add_postponed_deallocation(block_alc);
                }
            }
        }
        else
        {
            // get_allocation_status() takes the position in 4 KiB blocks and
            // reads the bit of the level that covers it.
            int32_t level = block_alc.level();
            int64_t ll_allocator_block_pos = block_alc.position();

            if (head_allocation_map_ctr_)
            {
                // Checking first in the head snapshot
                auto head_blk_status = head_allocation_map_ctr_->get_allocation_status(level, ll_allocator_block_pos);
                if ((!head_blk_status) || head_blk_status.value() == AllocationMapEntryStatus::FREE)
                {
                    // If the block is FREE in the HEAD snapshot, it is also FREE
                    // in the CONSISTENCY POINT snapshot. So we are just marking it FREE
                    // in this snapshot. It's immediately reusable, and its
                    // cached bytes are dead (docs/raw-device-design.md, R6).
                    store_->forget_blocks(Span<const AllocationMetadataT>(&block_alc, 1));

                    // Returning the block to the pool of available blocks
                    if (!allocation_pool_->add(block_alc)) {
                        // FIXME: Add it into an 'extra' local pool instead of postponing
                        add_postponed_deallocation(block_alc);
                    }
                }
                else if (consistency_point_allocation_map_ctr_)
                {
                    auto cp_blk_status = consistency_point_allocation_map_ctr_->get_allocation_status(level, ll_allocator_block_pos);
                    if ((!cp_blk_status) || cp_blk_status.value() == AllocationMapEntryStatus::FREE)
                    {
                        // The block is allocated in the HEAD snapshot, but free in the
                        // CONSISTENCY POINT snapshot.
                        add_postponed_deallocation(block_alc);
                    }
                    else {
                        // The block is allocated in the HEAD snapshot, AND it's allocated in the
                        // CONSISTENCY POINT snapshot.
                        // This block will be freed at the consistency point snapshot.
                        add_cp_postponed_deallocation(block_alc);
                    }
                }
                else {
                    // The block is allocated in the head snapshot AND there is no
                    // consistency point yet. Can't free the block now.
                    // Postoponing it until the snapshot. The block will be reuable
                    // in the next snapshot
                    add_postponed_deallocation(block_alc);
                }
            }
            else {
                // Returning the block to the pool of available blocks
                if (!allocation_pool_->add(block_alc)) {
                    // FIXME: Add it into an 'extra' local pool instead of postponing
                    add_postponed_deallocation(block_alc);
                }
            }
        }
    }



    virtual SharedBlockPtr clone_block_legacy(const SharedBlockConstPtr& block, const CtrID& ctr_id)
    {
        check_updates_allowed_legacy();

        int32_t block_size = block->memory_block_size();
        int32_t scale_factor = block_size / BASIC_BLOCK_SIZE;
        int32_t level = CustomLog2(scale_factor);

        AllocationMetadataT allocation = allocate_block_or_throw(level, ctr_id);
        uint64_t position = allocation.position();

        auto shared = allocate_block_from(block.block(), position, ctr_id == BlockMapCtrID);        
        BlockType* new_block = shared->get();

        new_block->snapshot_id() = snapshot_id();
        new_block->set_references(0);

        if (queue_mode_) {
            queue_refs_[new_block->id()] = QueueRefs{0, true, false};
        }

        return SharedBlockPtr{shared};
    }

    virtual SharedBlockPtr create_block_legacy(int32_t initial_size, const CtrID& ctr_id)
    {
        check_updates_allowed_legacy();

        // Blocks are BASIC_BLOCK_SIZE times a power of two: a smaller or
        // another size is rounded up (-1: the smallest).
        {
            int32_t blocks = 1;
            while (static_cast<int64_t>(blocks) * BASIC_BLOCK_SIZE < initial_size) {
                blocks *= 2;
            }
            initial_size = static_cast<int32_t>(blocks * BASIC_BLOCK_SIZE);
        }

        int32_t scale_factor = initial_size / BASIC_BLOCK_SIZE;
        int32_t level = CustomLog2(scale_factor);

        AllocationMetadataT allocation = allocate_block_or_throw(level, ctr_id);
        uint64_t position = allocation.position();

        auto shared = allocate_block(position, initial_size, ctr_id == BlockMapCtrID);

        BlockType* block = shared->get();
        block->snapshot_id() = snapshot_id();

        if (queue_mode_) {
            queue_refs_[block->id()] = QueueRefs{0, true, false};
        }

        return shared;
    }

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> internal_create_by_name(
            const TypeSignature& decl, const CtrID& ctr_id
    )
    {
        auto ptr = this->create_ctr_instance(decl, ctr_id);
        ptr->internal_detouch_from_store();
        return ptr;
    }

    // OLTP copy_to() with compaction (docs/oltp-store-design.md, P9): the
    // container `ctr_id` of another store's snapshot, its blocks allocated
    // anew in the order of a walk by levels (a leaf scan of the copy reads
    // forward), their children's ids resolved to the copies.
    void import_compacted(SWMRStoreSnapshotBase<Profile>& src, const CtrID& ctr_id)
    {
        check_updates_allowed_legacy();

        const ChildRef<BlockID> root_ref = src.root_ref(ctr_id);
        BlockID root_id = root_ref.id();
        if (root_id.is_null()) {
            MEMORIA_MAKE_GENERIC_ERROR("Container {} has no root to copy", ctr_id).do_throw();
        }

        // The source's blocks are got through their parents' references
        // (E1), each time: the copies are sealed afresh, and a stale source
        // block got by its ID alone came out of the copy vouched for by a
        // new parent hash (M-R12).
        std::vector<ChildRef<BlockID>> order{root_ref};
        for (size_t c = 0; c < order.size(); c++)
        {
            auto block = src.get_block_legacy(order[c].id(), order[c].hash());
            auto ops = ProfileMetadata<Profile>::local()
                    ->get_block_operations(block->ctr_type_hash(), block->block_type_hash());
            ops->for_each_child_ref(const_cast<BlockType*>(block.block()), [&](ChildRef<BlockID>& ref){
                order.push_back(ref);
            });
        }

        // Two passes, no block held across them (BC4: a container larger
        // than the cache is copied within its bound): the copies are made
        // in `order` (their positions by levels) with the source's bytes,
        // then each is got again (a block of this snapshot: mutable, dirty)
        // and its child IDs resolved to the copies'.
        ska::flat_hash_map<BlockID, BlockID> copies;
        std::vector<BlockID> copy_ids;
        copy_ids.reserve(order.size());
        for (const ChildRef<BlockID>& ref: order)
        {
            const BlockID& id = ref.id();
            auto block = src.get_block_legacy(id, ref.hash());
            auto copy = create_block_legacy(block->memory_block_size(), ctr_id);
            BlockType* bytes = copy.block();
            const BlockID new_id = bytes->id();
            std::memcpy(bytes, block.block(), block->memory_block_size());
            bytes->id() = new_id;
            bytes->snapshot_id() = snapshot_id();
            copies[id] = new_id;
            copy_ids.push_back(new_id);
        }

        struct Resolver: IBlockOperations<Profile>::IDValueResolver {
            const ska::flat_hash_map<BlockID, BlockID>& copies;
            Resolver(const ska::flat_hash_map<BlockID, BlockID>& c): copies(c) {}

            BlockID resolve_id(const BlockID& id) const override {
                auto ii = copies.find(id);
                if (MMA_UNLIKELY(ii == copies.end())) {
                    MEMORIA_MAKE_GENERIC_ERROR(
                        "A block of the container being copied refers to {}, not in the container", id
                    ).do_throw();
                }
                return ii->second;
            }
        } resolver(copies);

        for (const BlockID& id: copy_ids)
        {
            auto block = this->get_block_legacy(id);
            if (MMA_UNLIKELY(!block.shared()->is_mutable())) {
                MEMORIA_MAKE_GENERIC_ERROR("The copy {} is not this snapshot's block", id).do_throw();
            }
            BlockType* copy = const_cast<BlockType*>(block.block());
            auto ops = ProfileMetadata<Profile>::local()
                    ->get_block_operations(copy->ctr_type_hash(), copy->block_type_hash());
            ops->cow_resolve_ids(copy, &resolver);
            // The children are the copies, new blocks: R1, sealed by M1.
            ops->for_each_child_ref(copy, [](ChildRef<BlockID>& ref) {
                ref.set_hash(Hash128{});
            });
        }

        set_root_legacy(ctr_id, copies[root_id]);
    }

    // A container of another snapshot of this store, its tree shared
    // (set_root_legacy() counts the root's new reference): a new one here
    // (import_new_ctr_from), or one replacing this snapshot's (import_ctr_from).
    // Snapshots of another store, or a container open in this snapshot (its
    // object holds the root it replaces), are refused.
    void import_new_ctr_from(ROStoreSnapshotPtr ptr, const CtrID& name)
    {
        import_ctr(ptr, name, false);
    }

    void import_ctr_from(ROStoreSnapshotPtr ptr, const CtrID& name)
    {
        import_ctr(ptr, name, true);
    }

private:
    bool is_committed_source() const noexcept override {
        return state_ == State::COMMITTED;
    }

    void import_ctr(const ROStoreSnapshotPtr& ptr, const CtrID& name, bool replace)
    {
        check_user_ctr_id(name, "import");
        unsupported_in_queue_mode("container imports (shared subtrees)");
        check_updates_allowed_legacy();
        if (MMA_UNLIKELY(state_ != State::ACTIVE)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} can't be updated: {}", snapshot_id(), state_description()
            ));
        }

        auto* source = dynamic_cast<SWMRStoreSnapshotBase<Profile>*>(ptr.get());
        if (MMA_UNLIKELY(!source || source->owning_store() != store_.get())) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "import of container {}: the source is not a snapshot of this store", name
            ));
        }

        if (MMA_UNLIKELY(!source->is_committed_source())) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "import of container {}: the source snapshot {} is not committed: its blocks are not the store's",
                name, source->snapshot_id()
            ));
        }

        const auto source_ref = source->root_ref(name);
        const auto source_root = source_ref.id();
        if (MMA_UNLIKELY(!source_root.is_set())) {
            throw_error(make_error(ErrorCode::NOT_FOUND,
                "import of container {}: snapshot {} has no such container", name, source->snapshot_id()
            ));
        }
        // The root is the block the source's directory sealed (E1): the
        // directory here names it with the hash zero, and M1 takes the seal
        // of the block it finds (M-R12: a stale root at its position was
        // adopted and vouched for).
        if (!source_ref.hash().is_zero()) {
            (void)source->get_block_legacy(source_root, source_ref.hash());
        }

        if (this->get_root_id_legacy(name).is_set())
        {
            if (MMA_UNLIKELY(!replace)) {
                throw_error(make_error(ErrorCode::CONFLICT,
                    "import of container {}: snapshot {} already has it (import_ctr_from() replaces it)", name, snapshot_id()
                ));
            }
            bool open = false;
            this->instance_pool().for_each_open_ctr(this->self_ptr(), [&](const CtrID& id, auto) {
                open = open || id == name;
            });
            if (MMA_UNLIKELY(open)) {
                throw_error(make_error(ErrorCode::CONFLICT,
                    "import of container {}: it is open in snapshot {}; release its objects first", name, snapshot_id()
                ));
            }
        }

        reserve_directory_update(name);

        // A closed object of the container caches the replaced root.
        this->instance_pool().remove(name);
        set_root_legacy(name, source_root);
    }

public:
    bool update_snapshot_metadata(const SnapshotID& snapshot_id, std::function<void (SWMRSnapshotMetadata<ApiProfileT>&)> fn)
    {
        unsupported_in_queue_mode("snapshot metadata (no history container)");
        bool exists = true;
        history_ctr_->with_value(snapshot_id, [&](const auto& value) {
            using ResultT = std::decay_t<decltype(value)>;
            if (value) {
                auto vv = value.value();
                fn(vv);
                return ResultT{vv};
            }
            else {
                exists = false;
                return ResultT{};
            }
        });
        return exists;
    }

    bool set_transient(const SnapshotID& snapshot_id, bool value) {
        return update_snapshot_metadata(snapshot_id, [](auto& meta){
            meta.set_transient(true);
        });
    }

    bool set_removed_branch(const SnapshotID& snapshot_id, bool value) {
        return update_snapshot_metadata(snapshot_id, [](auto& meta){
            meta.set_removed_branch(true);
        });
    }


    // The branch of descr removed: by this writer, or before (its name has
    // no head, or the head is of a new branch of that name: descr is not
    // its ancestor). By the name alone, a removed branch's name used again
    // kept the old branch's fork point for good.
    bool branch_gone(const SnapshotDescriptorT* descr)
    {
        if (removing_branches_.find(descr->branch()) != removing_branches_.end()) {
            return true;
        }
        auto head = store_->history_tree().get_branch_head(descr->branch());
        for (const SnapshotDescriptorT* d = head.get(); d && d->sequence_id() >= descr->sequence_id(); d = d->parent()) {
            if (d == descr) {
                return false;
            }
        }
        return true;
    }

    // The children that stay: not removed by this writer, not transient
    // snapshots of a removed branch (they are evicted).
    size_t staying_children(const SnapshotDescriptorT* descr)
    {
        size_t n = 0;
        for (const auto& child: descr->children()) {
            if (removing_snapshots_.find(child->snapshot_id()) != removing_snapshots_.end()) {
                continue;
            }
            if (child->is_transient() && branch_gone(child.get())) {
                continue;
            }
            n++;
        }
        return n;
    }

    // Whether a branch walk goes on past descr: no child of it stays (the
    // child the walk came from is removed already; two branches removed
    // that share a fork point free it, either order, one writer or two).
    // B13: it counted the walked child once more ("at most one staying"):
    // a fork point of one other branch was evicted with the branch.
    bool visit_snapshot(const SnapshotDescriptorT* descr)
    {
        return staying_children(descr) == 0;
    }

    bool remove_branch(U8StringView branch_name)
    {
        unsupported_in_queue_mode("branches");
        check_history_updates_allowed();
        // The store opens and begins on "main": without it nothing opens
        // (and a reopen fails).
        if (MMA_UNLIKELY(branch_name == U8StringView("main"))) {
            throw_error(make_error(ErrorCode::CONFLICT, "remove_branch: branch 'main' can't be removed, the store opens on it"));
        }
        // The writer's snapshot becomes its branch's head when committed: the
        // branch it removed came back with it (a reopen found it again).
        if (MMA_UNLIKELY(branch_name == U8StringView(Base::snapshot_descriptor_->branch()))) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "remove_branch: branch '{}' is the writer's own; remove it from a writer on another branch",
                branch_name));
        }
        if (removing_branches_.find(branch_name) != removing_branches_.end()) {
           return true;
        }

        removing_branches_.insert(branch_name);
        // A walk that fails halfway (a history update refused for space,
        // the snapshot ACTIVE) forgets the branch's name: a retry walks again
        // (it returned at once, and the snapshots the walk had not reached
        // stayed, of no branch, for good). What the walk marked stays marked;
        // the next walk passes it.
        try {
            return remove_branch_walk(branch_name);
        }
        catch (...) {
            removing_branches_.erase(U8String(branch_name));
            throw;
        }
    }

    bool remove_branch_walk(U8StringView branch_name)
    {

        using LockGuard = std::lock_guard<fibers::recursive_mutex>;

        LockGuard rlock(store_->history_mutex());
        auto head = store_->history_tree().get_branch_head(branch_name);
        if (head)
        {
            SnapshotDescriptorT* cd = head.get();
            U8String walked = branch_name;

            while (cd)
            {
                // Up to the snapshot the branch started from: the snapshots
                // above it are another branch's (the walk took them before,
                // when that branch had not moved on since: their persistent
                // snapshots and head became transient, and past the root it
                // dereferenced null).
                //
                // Each snapshot of the branch is marked as of a removed
                // branch: they stay in the history until the next commit
                // evicts them, and a crash before it restores that history,
                // where the branch's head would be a head again
                // (HistoryTree::load()).
                while (cd && cd->branch() == walked && visit_snapshot(cd))
                {
                    if (!cd->is_transient()){
                        remove_snapshot(cd->snapshot_id(), true);
                    }
                    set_removed_branch(cd->snapshot_id(), true);

                    cd = cd->parent();
                }

                // The walk stops at a snapshot other branches started from:
                // it and the branch's snapshots before it stay, for them.
                // They are still of the removed branch: marked, a reopen
                // does not make the last of them the branch's head again.
                const bool at_fork = cd && cd->branch() == walked;
                while (cd && cd->branch() == walked)
                {
                    set_removed_branch(cd->snapshot_id(), true);
                    cd = cd->parent();
                }

                // The branch it started from, removed too (by this writer
                // or before): its walk stopped at this fork point, for this
                // branch, and goes on now.
                if (at_fork || !cd || !branch_gone(cd)) {
                    break;
                }
                walked = cd->branch();
            }

            return true;
        }
        else {
            return false;
        }
    }



    bool remove_snapshot(const SnapshotID& snapshot_id) {
        return remove_snapshot(snapshot_id, false);
    }

    // of_branch: by remove_branch()'s walk, which may take the branch's head.
    bool remove_snapshot(const SnapshotID& snapshot_id, bool of_branch)
    {
        unsupported_in_queue_mode("snapshot removal");
        check_history_updates_allowed();
        // The history's root is never evicted (its children have no parent
        // to go to): marked transient it was refused by open() and kept.
        {
            using LockGuard = std::lock_guard<fibers::recursive_mutex>;
            LockGuard rlock(store_->history_mutex());
            auto descr = store_->history_tree().get(snapshot_id);
            if (MMA_UNLIKELY(descr && !descr->parent())) {
                throw_error(make_error(ErrorCode::CONFLICT,
                    "remove_snapshot: snapshot {} is the history's root; it can't be removed", snapshot_id));
            }
            // B13: another branch's head is held by that branch: marked
            // transient it was never evicted (and stayed the head after a
            // reopen). The head of the writer's own branch is replaced by
            // its commit.
            if (MMA_UNLIKELY(!of_branch && descr &&
                    descr->branch() != Base::snapshot_descriptor_->branch() &&
                    store_->history_tree().get_branch_head(descr->branch()).get() == descr.get())) {
                throw_error(make_error(ErrorCode::CONFLICT,
                    "remove_snapshot: snapshot {} is the head of branch '{}'; remove_branch() removes a branch",
                    snapshot_id, descr->branch()));
            }
        }
        auto ii = removing_snapshots_.find(snapshot_id);
        if (ii == removing_snapshots_.end())
        {
            if (set_transient(snapshot_id, true)) {
                removing_snapshots_.insert(snapshot_id);
            }
            else {
                return false;
            }
        }

        return true;
    }

    void start_no_reentry(const CtrID& ctr_id) {
        if (ctr_id == AllocationMapCtrID) {
            ++allocate_reserved_;
        }
    }
    void finish_no_reentry(const CtrID& ctr_id) noexcept {
        if (ctr_id == AllocationMapCtrID) {
            --allocate_reserved_;
        }
    }
};

}
