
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

#include <memoria/store/swmr/common/swmr_store_snapshot_base.hpp>
#include <memoria/store/swmr/common/allocation_pool.hpp>
#include <memoria/store/swmr/common/swmr_store_counters.hpp>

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

    RemovingBlocksConsumerFn removing_blocks_consumer_fn_{};
    CDescrPtr head_snapshot_descriptor_{};

    // The size of the head's list of deallocations deferred to the next
    // consistency point when this snapshot started. This snapshot appends
    // to the list (add_cp_postponed_deallocation()); a rollback drops what
    // it appended, the blocks are still used by the head.
    size_t head_cp_deallocations_at_start_{};
    CDescrPtr consistency_point_snapshot_descriptor_{};


    // FAILED: an update failed and may have left trees updated halfway.
    // Such a snapshot can only be rolled back.
    enum class State {
        ACTIVE, PREPARED, COMMITTED, ROLLED_BACK, FAILED
    };

    State state_{State::ACTIVE};

    // The allocation pool belongs to the store and is shared by its writable
    // snapshots. Blocks this snapshot takes from the pool, or moves into it
    // from the allocation map, are owned by this snapshot's trees. A rollback
    // discards those trees, so it restores the pool from this copy.
    AllocationPoolT pool_checkpoint_{0};

    bool do_consistency_point_{false};


    using CountersT = ska::flat_hash_map<BlockID, RWCounter>;

    CountersT counters_;
    CountersT* counters_ptr_ {&counters_};

    ska::flat_hash_set<U8String> removing_branches_;
    ska::flat_hash_set<SnapshotID> removing_snapshots_;

    // It's used to accomodate branch removal to keep the number of
    // times the branch node is traversed. If all children are
    // removed, we can proceed proceed removing node's ancestors.
    ska::flat_hash_map<SnapshotID, RWCounter> branch_removal_counters_;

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

        if (state_ == State::ACTIVE) {
            pool_checkpoint_ = *allocation_pool_;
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

    // L, see above.
    uint64_t allocation_map_leaf_cost() const
    {
        uint64_t node_cost = node_blocks(*allocation_map_ctr_) + blockmap_update_cost();
        return allocation_map_ctr_->tree_height() * node_cost;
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
    [[noreturn]] void fail_snapshot(U8String message)
    {
        if (state_ == State::ACTIVE) {
            state_ = State::FAILED;
        }

        throw_error(make_error(ErrorCode::OUT_OF_SPACE, "Snapshot {} failed: {}", snapshot_id(), message));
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
            auto ctr_ref = this->template internal_find_by_root_typed<DirectoryCtrType>(directory_root_id);

            directory_ctr_ = ctr_ref;
            directory_ctr_->internal_detouch_from_store();
        }

        auto allocator_root_id = sb->allocator_root_id();
        if (allocator_root_id.is_set())
        {
            auto ctr_ref = this->template internal_find_by_root_typed<AllocationMapCtrType>(allocator_root_id);

            allocation_map_ctr_ = ctr_ref;
            allocation_map_ctr_->internal_detouch_from_store();
        }

        auto history_root_id = sb->history_root_id();
        if (history_root_id.is_set())
        {
            auto ctr_ref = this->template internal_find_by_root_typed<HistoryCtrType>(history_root_id);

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

        // HEAD is always defined here
        head_snapshot_descriptor_ = head;
        head_cp_deallocations_at_start_ = head->postponed_deallocations().size();
        consistency_point_snapshot_descriptor_ = consistency_point;

        auto head_snp = store_->do_open_readonly(head);
        auto head_allocation_map_ctr = head_snp->find(AllocationMapCtrID);
        head_allocation_map_ctr_ = memoria_static_pointer_cast<AllocationMapCtr>(head_allocation_map_ctr);

        // HEAD snapshot is not a consistency point
        if (head != consistency_point)
        {
            auto consistency_point_snp = store_->do_open_readonly(consistency_point);
            auto cp_allocation_map_ctr = consistency_point_snp->find(AllocationMapCtrID);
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

        do_ref_system_containers();

        init_idmap();


        internal_init_system_ctr<AllocationMapCtrType>(
                    allocation_map_ctr_,
                    sb->allocator_root_id(),
                    AllocationMapCtrID
        );

        internal_init_system_ctr<HistoryCtrType>(
            history_ctr_,
            sb->history_root_id(),
            HistoryCtrID
        );

        internal_init_system_ctr<DirectoryCtrType>(
            directory_ctr_,
            sb->directory_root_id(),
            DirectoryCtrID
        );

    }

    void init_store_snapshot()
    {
        init_store_mode_ = true;

        // FIXME: need to configure 'emergency' block allocation pool here.
        uint64_t buffer_size = get_memory_size();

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

        snapshot_descriptor_->set_superblock(sb_pos, sb.get());

        uint64_t total_blocks = buffer_size / BASIC_BLOCK_SIZE;

        constexpr uint64_t ctr_blk_scale = (1 << (ALLOCATION_MAP_LEVELS - 1));
        uint64_t counters_block_capacity = CounterBlockT::capacity_for(BASIC_BLOCK_SIZE * ctr_blk_scale);

        uint64_t counters_blocks = div_up(total_blocks, counters_block_capacity) * ctr_blk_scale;

        // Counter blocks are written back to back from counters_file_pos
        // (store_counters), so they take one contiguous run of top-level
        // units. One level-0 block at a time gave runs with holes.
        uint64_t counters_file_pos {};
        uint64_t counters_next_l0 {};
        for (uint64_t c = 0; c < counters_blocks / ctr_blk_scale; c++)
        {
            auto alc = allocation_pool_->allocate_one(ALLOCATION_MAP_LEVELS - 1);
            if (!alc) {
                MEMORIA_MAKE_GENERIC_ERROR("Failure allocating counters block").do_throw();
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


        internal_init_system_ctr<HistoryCtrType>(
                    history_ctr_,
                    sb->history_root_id(),
                    HistoryCtrID
        );

        internal_init_system_ctr<DirectoryCtrType>(
                    directory_ctr_,
                    sb->directory_root_id(),
                    DirectoryCtrID
        );

    }

    void finish_store_initialization()
    {
        allocation_map_ctr_->expand(get_memory_size() / BASIC_BLOCK_SIZE);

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
        }

        // The list is cleared by commit(): a rollback after prepare() keeps
        // the entries of the snapshots before this one.
        if (consistency_point && head_snapshot_descriptor_) {
            allocation_map_ctr_->setup_bits(head_snapshot_descriptor_->postponed_deallocations().span(), false);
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

    void prepare(ConsistencyPoint cp)
    {
        if (MMA_UNLIKELY(!is_active())) {
            MEMORIA_MAKE_GENERIC_ERROR(
                "Snapshot {} can't be prepared: {}", snapshot_id(), state_description()
            ).do_throw();
        }

        // A failure in the middle of prepare() leaves the snapshot's trees
        // updated halfway, and prepare() can't be repeated.
        try {
            prepare_active_snapshot(cp);
        }
        catch (...) {
            state_ = State::FAILED;
            throw;
        }
    }

private:
    void prepare_active_snapshot(ConsistencyPoint cp)
    {
        {
            if (consistency_point_snapshot_descriptor_) {
                consistency_point_snapshot_descriptor_->inc_snapshots();
            }

            if (cp == ConsistencyPoint::AUTO) {
                do_consistency_point_ =
                        consistency_point_snapshot_descriptor_
                    ->should_make_consistency_point(snapshot_descriptor_);
            }
            else {
                do_consistency_point_ = cp == ConsistencyPoint::YES || cp == ConsistencyPoint::FULL;
            }

            auto sb = get_superblock();

            flush_open_containers();

            auto eviction_ops = store_->prepare_eviction(); // reader synchronous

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

            if (parent_snapshot_id_) {
                meta.set_parent_snapshot_id(parent_snapshot_id_);
            }

            history_ctr_->upsert_key(sb->snapshot_id(), meta);

            // The history of the last consistency point still has the evicted
            // snapshots, and a crash restores it. Without a new consistency
            // point, a block the last one has allocated waits in the head's
            // deferred list for the next one; the others are free now.
            ArenaBuffer<AllocationMetadataT> evicting_blocks;
            store_->for_all_evicting_snapshots([&](SnapshotDescriptorT* snapshot_descriptor){
                auto snp = store_->do_open_writable(snapshot_descriptor, [&](const BlockID& id, const AllocationMetadataT& meta){
                    if (!do_consistency_point_ && allocated_in_consistency_point(meta)) {
                        add_cp_postponed_deallocation(meta);
                    }
                    else {
                        evicting_blocks.push_back(meta);
                    }
                }, true);
                snp->remove_all_blocks(&counters_);
            });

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

            store_->do_prepare(Base::snapshot_descriptor_, cp, do_consistency_point_, sb, this);

            state_ = State::PREPARED;
        }
    }

public:

    void commit(ConsistencyPoint cp)
    {
        if (is_active()) {
            prepare(cp);
        }

        if (MMA_UNLIKELY(state_ != State::PREPARED)) {
            MEMORIA_MAKE_GENERIC_ERROR(
                "Snapshot {} can't be committed: {}", snapshot_id(), state_description()
            ).do_throw();
        }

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
        state_ = State::COMMITTED;
    }

    // Discards the snapshot and releases the writer lock. If prepare() has
    // already written a consistency point, that one is on disk, and only
    // this process forgets the snapshot: a reopened store starts from it.
    void rollback()
    {
        if (MMA_UNLIKELY(!is_open())) {
            MEMORIA_MAKE_GENERIC_ERROR(
                "Snapshot {} can't be rolled back: {}", snapshot_id(), state_description()
            ).do_throw();
        }

        *allocation_pool_ = pool_checkpoint_;
        allocation_pool_->assert_invariants();
        if (head_snapshot_descriptor_) {
            head_snapshot_descriptor_->truncate_postponed_deallocations(head_cp_deallocations_at_start_);
        }
        state_ = State::ROLLED_BACK;
        store_->do_rollback(Base::snapshot_descriptor_);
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

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> create(const TypeSignature& decl, const CtrID& ctr_id)
    {
        checkIfConainersCreationAllowed();
        return this->create_ctr_instance(decl, ctr_id);
    }

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> create(const TypeSignature& decl)
    {
        checkIfConainersCreationAllowed();
        auto ctr_id = createCtrName();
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
        check_updates_allowed_legacy();

        auto ctr = this->find(ctr_id);
        if (ctr) {
            ctr->drop();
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
        auto root_id = this->get_root_id_legacy(ctr_name);
        auto block = this->get_block_legacy(root_id);

        if (block)
        {
            auto ctr_hash = block->ctr_type_hash();
            auto ctr_intf = ProfileMetadata<Profile>::local()->get_container_operations(ctr_hash);

            return ctr_intf->clone_ctr(ctr_name, new_ctr_name, self_ptr());
        }
        else {
            auto sb = get_superblock();
            MEMORIA_MAKE_GENERIC_ERROR("Container with name {} does not exist in snapshot {} ", ctr_name, sb->snapshot_id()).do_throw();
        }
    }


    virtual void set_transient(bool transient)
    {
        check_updates_allowed_legacy();
        snapshot_descriptor_->set_transient(transient);
    }




    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> find(const CtrID& ctr_id) {
        return Base::find(ctr_id);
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
                ref_block_legacy(root);

                auto prev_id = directory_ctr_->replace_and_return(ctr_id, root);         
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

    void check_updates_allowed_legacy()
    {
        if (MMA_UNLIKELY(state_ == State::FAILED)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} can't be updated: {}", snapshot_id(), state_description()
            ));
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

    void reserve_blocks_legacy(const CtrID& ctr_id, uint64_t blocks, int32_t block_size)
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

        uint64_t required = reserve + blocks * (node_l0 + blockmap_update_cost());

        while (allocation_pool_->level0_total() < required || allocation_pool_->blocks_at(level) < blocks)
        {
            uint64_t before = allocation_pool_->level0_total();
            bool had_room = allocation_pool_->has_room(level);

            uint64_t at_level = allocation_pool_->blocks_at(level);
            uint64_t needed = std::max<uint64_t>(required, before + (blocks > at_level ? (blocks - at_level) << level : 0));
            refill_allocation_pool(level, needed);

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
            auto ctr_ref = this->template internal_find_by_root_typed<CtrName>(root_block_id);
            assign_to = ctr_ref;
        }
        else {
            auto ctr_ref = this->template internal_create_by_name_typed<CtrName>(ctr_id);
            assign_to = ctr_ref;
        }
    }



    virtual void ref_block_legacy(const BlockID& block_id)
    {
        auto ii = counters_ptr_->find(block_id);
        if (ii != counters_ptr_->end()) {
            ii->second.inc();
        }
        else {
            counters_ptr_->insert(std::make_pair(block_id, RWCounter{1}));
        }
    }

    virtual void unref_block_legacy(const BlockID& block_id) {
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


    void remove_block(const BlockID& id)
    {
        auto block_alc = resolve_block_allocation(id);

        if (MMA_UNLIKELY((bool)removing_blocks_consumer_fn_)) {
            removing_blocks_consumer_fn_(id, block_alc);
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
                    // in this snapshot. It's immediately reusable.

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

        if (consistency_point_snapshot_descriptor_) {
            consistency_point_snapshot_descriptor_->add_allocated(scale_factor);
        }

        BlockType* block = shared->get();
        block->snapshot_id() = snapshot_id();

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

    void import_new_ctr_from(ROStoreSnapshotPtr ptr, const CtrID& name)
    {
        check_updates_allowed_legacy();

        MyType* txn = memoria_dynamic_pointer_cast<MyType>(ptr).get();

        auto root_id = this->get_root_id_legacy(name);
        if (root_id)
        {
            auto root_id = txn->get_root_id_legacy(name);

            if (root_id)
            {
                set_root_legacy(name, root_id);
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Unexpected empty root ID for container {} in snapshot {}", name, txn->snapshot_id()).do_throw();
            }
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Container with name {} already exists in snapshot {}", name, snapshot_id()).do_throw();
        }
    }

    void import_ctr_from(ROStoreSnapshotPtr ptr, const CtrID& name)
    {
        check_updates_allowed_legacy();

        MyType* txn = memoria_dynamic_pointer_cast<MyType>(ptr).get();

        auto root_id = this->get_root_id_legacy(name);
        if (root_id)
        {
            auto root_id = txn->get_root_id_legacy(name);
            if (root_id)
            {
                set_root_legacy(name, root_id);
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Unexpected empty root ID for container {} in snapshot {}", name, txn->snapshot_id()).do_throw();
            }
        }
        else {
            return import_new_ctr_from(ptr, name);
        }
    }

    bool update_snapshot_metadata(const SnapshotID& snapshot_id, std::function<void (SWMRSnapshotMetadata<ApiProfileT>&)> fn)
    {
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


    bool visit_snapshot(const SnapshotDescriptorT* descr)
    {
        auto ii = branch_removal_counters_.find(descr->snapshot_id());
        if (ii != branch_removal_counters_.end())
        {
            if (ii->second.inc() < descr->children().size()) {
                return false;
            }
            else {
                return true;
            }
        }
        else {
            branch_removal_counters_.insert(std::make_pair(descr->snapshot_id(), RWCounter{1}));
            return descr->children().size() <= 1;
        }
    }

    bool remove_branch(U8StringView branch_name)
    {
        if (removing_branches_.find(branch_name) != removing_branches_.end()) {
           return true;
        }

        removing_branches_.insert(branch_name);

        using LockGuard = std::lock_guard<std::recursive_mutex>;

        LockGuard rlock(store_->history_mutex());
        auto head = store_->history_tree().get_branch_head(branch_name);
        if (head)
        {
            SnapshotDescriptorT* cd = head.get();

            // Up to the snapshot the branch started from: the snapshots
            // above it are another branch's (the walk took them before,
            // when that branch had not moved on since: their persistent
            // snapshots and head became transient, and past the root it
            // dereferenced null).
            //
            // Each snapshot of the branch is marked as of a removed branch:
            // they stay in the history until the next commit evicts them,
            // and a crash before it restores that history, where the
            // branch's head would be a head again (HistoryTree::load()).
            while (cd && cd->branch() == branch_name && visit_snapshot(cd))
            {
                if (!cd->is_transient()){
                    remove_snapshot(cd->snapshot_id());
                }
                set_removed_branch(cd->snapshot_id(), true);

                cd = cd->parent();
            }

            // The walk stops at a snapshot other branches started from: it
            // and the branch's snapshots before it stay, for them. They are
            // still of the removed branch: marked, a reopen does not make
            // the last of them the branch's head again.
            while (cd && cd->branch() == branch_name)
            {
                set_removed_branch(cd->snapshot_id(), true);
                cd = cd->parent();
            }

            return true;
        }
        else {
            return false;
        }
    }



    bool remove_snapshot(const SnapshotID& snapshot_id)
    {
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
