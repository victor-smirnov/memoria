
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

#include <memoria/profiles/common/child_ref.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/core/memory/memory.hpp>
#include <memoria/core/container/ctr_impl.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/container/ctr_instance_pool.hpp>



#include <memoria/api/map/map_api.hpp>
#include <memoria/api/allocation_map/allocation_map_api.hpp>
#include <memoria/core/packed/sseq/packed_allocation_map.hpp>

#include <memoria/store/swmr/common/swmr_store_snapshot_descriptor.hpp>
#include <memoria/store/swmr/common/swmr_store_counters.hpp>

#include <memoria/store/swmr/common/swmr_store_datatypes.hpp>
#include <memoria/store/swmr/common/swmr_store_smart_ptr.hpp>
#include <memoria/store/swmr/common/lite_allocation_map.hpp>
#include <memoria/store/swmr/common/allocation_pool.hpp>

#include <memoria/core/tools/uid_256.hpp>


namespace memoria {

// The system container ids are in swmr_store_api.hpp, so inspectors can name
// them.
using swmr::DirectoryCtrID;
using swmr::AllocationMapCtrID;
using swmr::HistoryCtrID;
using swmr::BlockMapCtrID;


template <typename Profile>
struct SnapshotCheckState {
    SWMRBlockCounters<Profile> counters;
};


template <typename Profile>
struct ReferenceCounterDelegate {
    using BlockID = ProfileBlockID<Profile>;

    virtual ~ReferenceCounterDelegate() noexcept = default;

    virtual void ref_block_legacy(const BlockID& block_id) = 0;
    virtual void unref_block_legacy(const BlockID& block_id, const std::function<void ()>& on_zero) = 0;
    virtual Optional<int64_t> count_refs(const BlockID& block_id) = 0;
};

template <typename Profile> class SWMRStoreBase;

template <typename Profile>
class SWMRStoreSnapshotBase:
        public ProfileStoreType<Profile>,
        public ISWMRStoreReadOnlySnapshot<ApiProfile<Profile>>
{
    using Base = ProfileStoreType<Profile>;
protected:

    using typename Base::BlockType;
    using typename Base::SharedBlockPtr;
    using typename Base::SharedBlockConstPtr;
    using typename Base::BlockID;
    using typename Base::SnapshotID;
    using typename Base::CtrID;
    using typename Base::Shared;

    using BlockIDValueHolder = typename BlockID::ValueHolder;

    using Store = SWMRStoreBase<Profile>;

    using ApiProfileT = ApiProfile<Profile>;

    using BlockCounterCallbackFn = std::function<bool (const BlockID&, const BlockID&)>;
    using GraphVisitor = SWMRStoreGraphVisitor<ApiProfileT>;
    using VisitedBlocks = std::unordered_set<BlockID>;
    using AllocationMetadataT = AllocationMetadata<ApiProfileT>;

    using SnapshotMetadataT = SWMRSnapshotMetadata<ApiProfileT>;
    using SequenceID = uint64_t;

    using CounterStorageT = CounterStorage<Profile>;

    using SnapshotDescriptorT       = SnapshotDescriptor<Profile>;
    using CDescrPtr                 = typename SnapshotDescriptorT::SharedPtrT;

    using StoreT                    = Base;
    using Superblock                = SWMRSuperblock<Profile>;
    using CtrSizeT                  = ProfileCtrSizeT<Profile>;

    // A container's root and its hash (docs/merkle-design.md 2.3).
    using DirectoryCtrType  = Map<CtrID, ChildRef<BlockID>>;
    using DirectoryCtr      = ICtrApi<DirectoryCtrType, ApiProfileT>;

    using AllocationMapCtrType = AllocationMap;
    using AllocationMapCtr  = ICtrApi<AllocationMapCtrType, ApiProfileT>;

    using HistoryCtrType    = Map<SnapshotID, SnapshotMetadataDT<DataTypeFromProfile<ApiProfileT>>>;
    using HistoryCtr        = ICtrApi<HistoryCtrType, ApiProfileT>;

    static constexpr int32_t BASIC_BLOCK_SIZE            = Store::BASIC_BLOCK_SIZE;
    static constexpr int32_t SUPERBLOCK_SIZE             = BASIC_BLOCK_SIZE;
    static constexpr size_t  HEADER_SIZE                 = Store::HEADER_SIZE;
    static constexpr int32_t ALLOCATION_MAP_LEVELS       = Store::ALLOCATION_MAP_LEVELS;
    static constexpr int32_t ALLOCATION_MAP_SIZE_STEP    = Store::ALLOCATION_MAP_SIZE_STEP;
    static constexpr int32_t SUPERBLOCK_ALLOCATION_LEVEL = Log2(SUPERBLOCK_SIZE / BASIC_BLOCK_SIZE) - 1;
    static constexpr int32_t SUPERBLOCKS_RESERVED        = HEADER_SIZE / BASIC_BLOCK_SIZE;

    static constexpr size_t MAX_BLOCK_SIZE               = (1ull << (ALLOCATION_MAP_LEVELS - 1)) * BASIC_BLOCK_SIZE;

    int32_t default_block_size() const noexcept override {
        return BASIC_BLOCK_SIZE;
    }

    int32_t max_block_size() const noexcept override {
        return static_cast<int32_t>(MAX_BLOCK_SIZE);
    }

    SharedPtr<Store> store_;

    mutable ObjectPools object_pools_;
    mutable std::shared_ptr<CtrInstancePool<Profile>> instance_pool_;

    CDescrPtr snapshot_descriptor_;

    CtrSharedPtr<DirectoryCtr>      directory_ctr_;
    CtrSharedPtr<AllocationMapCtr>  allocation_map_ctr_;
    CtrSharedPtr<HistoryCtr>        history_ctr_;

    ReferenceCounterDelegate<Profile>* refcounter_delegate_;


    bool writable_{false};

public:
    // The store this snapshot belongs to (imports check it).
    const Store* owning_store() const noexcept { return store_.get(); }

    // Whether its blocks are the store's for good, so another snapshot may
    // share its trees (an import): a read-only snapshot's are; a writer's
    // only once committed (rolled back or failed, its blocks were given
    // back).
    virtual bool is_committed_source() const noexcept { return true; }

    using Base::getBlock;

    SWMRStoreSnapshotBase(
            SharedPtr<Store> store,
            CDescrPtr& snapshot_descriptor,
            ReferenceCounterDelegate<Profile>* refcounter_delegate
    ) :
        store_(store),
        snapshot_descriptor_(snapshot_descriptor),
        refcounter_delegate_(refcounter_delegate)
    {
        instance_pool_ = std::make_shared<CtrInstancePool<Profile>>();

        if (MMA_UNLIKELY(!snapshot_descriptor_)) {
            MEMORIA_MAKE_GENERIC_ERROR("snapshot_descriptor is null").do_throw();
        }
    }

    static void init_profile_metadata()  {
        DirectoryCtr::template init_profile_metadata<Profile>();
        AllocationMapCtr::template init_profile_metadata<Profile>();
    }

    CtrInstancePool<Profile>& instance_pool() const {
        return *instance_pool_;
    }


    CtrSharedPtr<CtrReferenceable<ApiProfileT>> create_ctr_instance(
        const TypeSignature& decl, const CtrID& ctr_id
    )
    {
        auto& instance_pool = this->instance_pool();

        auto factory = ProfileMetadata<Profile>::local()->get_container_factories(decl.name());

        if (!instance_pool.contains(ctr_id))
        {
            auto instance = factory->create_ctr_instance(
                this->self_ptr(),
                ctr_id,
                decl,
                writable_
            );

            return instance_pool.put_new_instance(ctr_id, std::move(instance));
        }
        else {
            throw_error(make_error(ErrorCode::CONFLICT, "Container {} is already open in this snapshot", ctr_id));
        }
    }

    CtrSharedPtr<CtrReferenceable<ApiProfileT>> find_ctr_instance(
        const CtrID& ctr_id,
        SharedBlockConstPtr root
    )
    {
        auto& instance_pool = this->instance_pool();

        auto ptr = instance_pool.get(ctr_id, this->self_ptr());
        if (ptr) {
            auto ctr_hash = root->ctr_type_hash();
            auto instance_hash = ptr->type_hash();

            if (instance_hash == ctr_hash) {
                return ptr;
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR(
                            "Exisitng ctr instance type hash mismatch: expected {}, actual {}",
                            ctr_hash,
                            instance_hash
                            ).do_throw();
            }
        }
        else {
            auto ctr_hash = root->ctr_type_hash();
            auto ctr_intf = ProfileMetadata<Profile>::local()
                    ->get_container_operations(ctr_hash);

            auto instance = ctr_intf->create_ctr_instance(this->self_ptr(), root, writable_);

            return instance_pool.put_new_instance(ctr_id, std::move(instance));
        }
    }

    void on_ctr_drop(const CtrID& ctr_id) {
        instance_pool_->remove(ctr_id);
    }


    virtual bool is_allocated(const BlockID& block_id)
    {
        init_allocator_ctr();

        auto alc = get_allocation_metadata(block_id);

        return allocation_map_ctr_->check_allocated(alc);
    }

    virtual SharedSBPtr<Superblock> get_superblock(uint64_t pos) = 0;

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> internal_create_by_name(
            const TypeSignature& decl, const CtrID& ctr_id
    ) = 0;

    virtual AllocationMetadataT get_allocation_metadata(const BlockID& block_id) = 0;

    virtual void check_storage_specific(
            SharedBlockConstPtr block,
            const CheckResultConsumerFn& consumer
    ) = 0;

    virtual void register_allocation(
            const AllocationMetadataT& alc
    ) = 0;


    SharedSBPtr<Superblock> get_superblock() {
        return get_superblock(snapshot_descriptor_->superblock_ptr());
    }

    SharedSBPtr<Superblock> get_superblock() const {
        return const_cast<SWMRStoreSnapshotBase*>(this)->get_superblock(snapshot_descriptor_->superblock_ptr());
    }

    SequenceID sequence_id()  {
        return get_superblock()->sequence_id();
    }

    CtrSizeT allocation_map_size() {
        init_allocator_ctr();
        return allocation_map_ctr_->size();
    }

    // Cow (docs/cow-block-ids.md, B6): fn(id) for every ID of this
    // snapshot's BlockMap. Stores without a BlockMap have none.
    virtual void for_each_mapped_block_id(const std::function<void (const BlockID&)>&) {}

    // The runs free in this snapshot's allocation map of at least
    // `min_blocks` 4 KiB blocks, [begin, end), sorted and merged
    // (docs/raw-device-design.md, R3).
    std::vector<std::pair<uint64_t, uint64_t>> free_runs(uint64_t min_blocks)
    {
        init_allocator_ctr();
        std::vector<std::pair<uint64_t, uint64_t>> extents;
        allocation_map_ctr_->scan([&](Span<AllocationMetadataT> span) {
            for (const auto& alc: span) {
                extents.emplace_back(alc.position(), alc.limit());
            }
            return true;
        });
        std::sort(extents.begin(), extents.end());
        std::vector<std::pair<uint64_t, uint64_t>> runs;
        for (const auto& e: extents) {
            if (!runs.empty() && runs.back().second == e.first) {
                runs.back().second = e.second;
            }
            else {
                runs.push_back(e);
            }
        }
        std::erase_if(runs, [&](const auto& r) { return r.second - r.first < min_blocks; });
        return runs;
    }

    virtual ObjectPools& object_pools() const  {
        return object_pools_;
    }

    // A container's root and its hash (docs/merkle-design.md 2.3): the
    // superblock's for the system containers, the directory's for the rest.
    ChildRef<BlockID> root_ref(const CtrID& ctr_id)
    {
        auto sb = get_superblock();

        if (MMA_UNLIKELY(ctr_id == DirectoryCtrID))
        {
            return ChildRef<BlockID>(sb->directory_root_id(), sb->directory_root_hash());
        }
        else if (MMA_UNLIKELY(ctr_id == AllocationMapCtrID))
        {
            return ChildRef<BlockID>(sb->allocator_root_id(), sb->allocator_root_hash());
        }
        else if (MMA_UNLIKELY(ctr_id == HistoryCtrID))
        {
            return ChildRef<BlockID>(sb->history_root_id(), sb->history_root_hash());
        }
        else if (MMA_UNLIKELY(ctr_id == BlockMapCtrID))
        {
            return ChildRef<BlockID>(sb->blockmap_root_id(), sb->blockmap_root_hash());
        }
        else if (directory_ctr_)
        {
            auto iter = directory_ctr_->find(ctr_id);

            if (iter->is_found(ctr_id))
            {
                return iter->current_value();
            }
        }

        return ChildRef<BlockID>{};
    }

    virtual BlockID get_root_id_legacy(const CtrID& ctr_id)
    {
        return root_ref(ctr_id).id();
    }




    virtual void set_root_legacy(const CtrID& ctr_id, const BlockID& root)
    {
        MEMORIA_MAKE_GENERIC_ERROR("set_root_legacy() is not implemented for ReadOnly commits").do_throw();
    }

    virtual bool has_root_legacy(const CtrID& ctr_id)
    {
        auto sb = get_superblock();

        if (MMA_UNLIKELY(ctr_id == DirectoryCtrID))
        {
            return sb->directory_root_id().is_set();
        }
        else if (MMA_UNLIKELY(ctr_id == AllocationMapCtrID))
        {
            return sb->allocator_root_id().is_set();
        }
        else if (MMA_UNLIKELY(ctr_id == HistoryCtrID))
        {
            return sb->history_root_id().is_set();
        }
        else if (MMA_UNLIKELY(ctr_id == BlockMapCtrID))
        {
            return sb->blockmap_root_id().is_set();
        }
        else if (directory_ctr_)
        {
            auto iter = directory_ctr_->find(ctr_id);

            if (iter->is_found(ctr_id))
            {
                return true;
            }
        }

        return false;
    }

    virtual CtrID createCtrName() {
        return profiles::make_random_ctr_id<Profile>();
    }

    virtual SharedBlockPtr create_block_legacy(int32_t initial_size, const CtrID&) {
        MEMORIA_MAKE_GENERIC_ERROR("create_block_legacy() is not implemented for ReadOnly snapshots").do_throw();
    }

    virtual SharedBlockPtr clone_block_legacy(const SharedBlockConstPtr& block, const CtrID&) {
        MEMORIA_MAKE_GENERIC_ERROR("clone_block_legacy() is not implemented for ReadOnly snapshots").do_throw();
    }

    virtual BlockID newId() {
        MEMORIA_MAKE_GENERIC_ERROR("newId() is not implemented for ReadOnly snapshots").do_throw();
    }

    // The descriptor's copy: reading the superblock is a cache lookup and a
    // pin (S6: 280 instructions, called thousands of times per commit).
    virtual SnapshotID snaphsot_Id() const  {
        return snapshot_descriptor_->snapshot_id();
    }

    // memory pool allocator
    virtual void* allocateMemory(size_t size) {
        return allocate_system<uint8_t>(size).release();
    }

    virtual void freeMemory(void* ptr) noexcept {
        free_system(ptr);
    }

    virtual bool isActive() const  {
        return false;
    }

    // A read-only snapshot's containers have nothing to flush.
    virtual void flush_open_containers() {}


    // The system containers' IDs are the store's (B18): the writer refuses
    // them.
    static bool is_system_ctr_id(const CtrID& ctr_id) noexcept {
        return ctr_id == DirectoryCtrID || ctr_id == AllocationMapCtrID ||
               ctr_id == HistoryCtrID || ctr_id == BlockMapCtrID;
    }

    static void check_user_ctr_id(const CtrID& ctr_id, const char* what)
    {
        if (MMA_UNLIKELY(is_system_ctr_id(ctr_id))) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "{}: {} is a system container's ID", what, ctr_id));
        }
    }

    // A reader's find() of a system container returned the snapshot's own
    // handle, which the snapshot detaches from itself (a cycle otherwise):
    // it did not keep the snapshot, and used after it read freed memory; a
    // user's handle on one was detached by a later check() (M-R17). It gets
    // an instance of its own, outside the snapshot's pool, that keeps the
    // snapshot. The store's own code opens them with find_pooled().
    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> find(const CtrID& ctr_id)
    {
        if (MMA_UNLIKELY(is_system_ctr_id(ctr_id))) {
            const ChildRef<BlockID> root = root_ref(ctr_id);
            if (!root.id().is_set()) {
                return CtrSharedPtr<CtrReferenceable<ApiProfileT>>{};
            }
            auto block = this->get_block_legacy(root.id(), root.hash());
            auto ctr_intf = ProfileMetadata<Profile>::local()->get_container_operations(block->ctr_type_hash());
            auto pool = std::make_shared<CtrInstancePool<Profile>>();
            return pool->put_new_instance(ctr_id, ctr_intf->create_ctr_instance(this->self_ptr(), block, false));
        }
        return find_pooled(ctr_id);
    }

    CtrSharedPtr<CtrReferenceable<ApiProfileT>> find_pooled(const CtrID& ctr_id)
    {
        const ChildRef<BlockID> root = root_ref(ctr_id);
        const BlockID& root_id = root.id();

        if (root_id.is_set())
        {
            auto block = this->get_block_legacy(root_id, root.hash());
            return this->find_ctr_instance(ctr_id, block);
        }

        return CtrSharedPtr<CtrReferenceable<ApiProfileT>>{};
    }

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> from_root_id(
            const BlockID& root_block_id
    )
    {
        if (root_block_id.is_set())
        {
            auto block = this->get_block_legacy(root_block_id);

            auto ctr_intf = ProfileMetadata<Profile>::local()
                    ->get_container_operations(block->ctr_type_hash());

            CtrID ctr_id = ctr_intf->get_ctr_id(block);
            return this->find_ctr_instance(ctr_id, block);
        }

        return CtrSharedPtr<CtrReferenceable<ApiProfileT>>{};
    }

    virtual void check(const CheckResultConsumerFn& consumer)
    {
        check_scoped(consumer, SnapshotCheckScopeFn<ApiProfileT>{});
    }

    virtual void check_scoped(const CheckResultConsumerFn& consumer, const SnapshotCheckScopeFn<ApiProfileT>& scope)
    {
        auto enter = [&](const Optional<CtrID>& ctr_id) {
            if (scope) {
                scope(ctr_id);
            }
        };

        enter(DirectoryCtrID);
        directory_ctr_->check(consumer);

        // A QUEUE store has no history container.
        init_history_ctr();
        if (history_ctr_) {
            enter(HistoryCtrID);
            history_ctr_->check(consumer);
        }

        enter(AllocationMapCtrID);
        init_allocator_ctr();
        allocation_map_ctr_->check(consumer);

        enter(Optional<CtrID>{});
        check_allocation_pool(consumer);

        enter(BlockMapCtrID);
        check_profile_ctrs(consumer);

        directory_ctr_->for_each([&](auto ctr_name, auto block_id){
          auto block = this->get_block_legacy(block_id);

          auto ctr_intf = ProfileMetadata<Profile>::local()
                  ->get_container_operations(block->ctr_type_hash());

          enter(CtrID(ctr_name));
          ctr_intf->check(ctr_name, this->self_ptr(), consumer);
        });
    }



    // System containers a profile adds (the Cow profile's block map); their
    // blocks are allocations too.
    virtual void check_profile_ctrs(const CheckResultConsumerFn& consumer) {}

    void check_storage(SharedBlockConstPtr block, const CheckResultConsumerFn& consumer)
    {
        init_allocator_ctr();
        check_storage_specific(block, consumer);

        AllocationMetadataT alc = get_allocation_metadata(block->id());
        Optional<AllocationMapEntryStatus> status = allocation_map_ctr_->get_allocation_status(alc.level(), alc.position());

        if (status)
        {
            if (status.value() == AllocationMapEntryStatus::FREE) {
                consumer(
                    CheckSeverity::ERROR,
                    format_u8("Missing allocation info for {}", alc));
            }
        }
        else {
            consumer(
                CheckSeverity::ERROR,
                format_u8("Missing allocation info for {}", alc));
        }

        register_allocation(alc);
    }

    virtual void walkContainers(
            ContainerWalker<Profile>* walker, const
            char* allocator_descr = nullptr
    ) {
        return walk_containers(walker, allocator_descr);
    }

    virtual void walk_containers(
            ContainerWalker<Profile>* walker, const
            char* allocator_descr = nullptr
    )
    {
        auto sb = get_superblock();

        if (allocator_descr != nullptr)
        {
            walker->beginSnapshot(
                        fmt::format("Snapshot-{} -- {}", sb->snapshot_id(), allocator_descr).data()
            );
        }
        else {
            walker->beginSnapshot(
                        fmt::format("Snapshot-{}", sb->snapshot_id()).data()
            );
        }

        directory_ctr_->for_each([&](auto ctr_name, auto root_id){
          auto block = get_block_legacy(root_id);

          auto ctr_hash   = block->ctr_type_hash();
          auto ctr_intf   = ProfileMetadata<Profile>::local()
                  ->get_container_operations(ctr_hash);

          ctr_intf->walk(ctr_name, this->self_ptr(), walker);
        });

        walker->endSnapshot();
    }

    virtual bool drop_ctr(const CtrID& ctr_id) {
        MEMORIA_MAKE_GENERIC_ERROR("drop_ctr() is not implemented for ReadOnly commits").do_throw();
    }

    virtual U8String ctr_type_name(const CtrID& ctr_id)
    {
        auto root_id = this->get_root_id_legacy(ctr_id);
        if (root_id.is_set())
        {
            auto block = get_block_legacy(root_id);

            auto ctr_intf = ProfileMetadata<Profile>::local()
                    ->get_container_operations(block->ctr_type_hash());

            return ctr_intf->ctr_type_name();
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Can't find container with id {}", ctr_id).do_throw();
        }
    }


    //=================================== R/O Commit Stuff ===========================

    virtual SnapshotID snapshot_id()  {
        return snapshot_descriptor_->snapshot_id();
    }

    virtual bool is_committed() const  {
        return true;
    }

    virtual bool is_active() const  {
        return false;
    }

    virtual bool is_marked_to_clear() const  {
        return false;
    }


    virtual void dump_open_containers()
    {
        instance_pool().for_each_open_ctr(this->self_ptr(), [](auto ctr_id, auto ctr){
            println("{} -- {}", ctr_id, ctr->describe_type());
        });
    }

    virtual bool has_open_containers() {
        return instance_pool().count_open() > 0;
    }

    virtual std::vector<CtrID> container_names() const
    {
        std::vector<CtrID> names;

        directory_ctr_->for_each([&](auto ctr_name, auto block_id){
          names.push_back(ctr_name);
        });
        return std::move(names);
    }

    virtual void drop() {
        MEMORIA_MAKE_GENERIC_ERROR("drop() is not supported for SWMRStore snapshots").do_throw();
    }


    virtual Optional<U8String> ctr_type_name_for(const CtrID& name)
    {
        auto root_id = get_root_id_legacy(name);
        // Not in the directory: no type (an unset ID was loaded: "BlockId is
        // null", a Cow BlockMap miss, CowLite's header read as a node).
        if (!root_id.is_set()) {
            return Optional<U8String>{};
        }
        auto block = get_block_legacy(root_id);

        if (block)
        {
            auto ctr_hash = block->ctr_type_hash();

            auto ctr_intf = ProfileMetadata<Profile>::local()
                    ->get_container_operations(ctr_hash);

            return ctr_intf->ctr_type_name();
        }

        return Optional<U8String>{};
    }

    virtual SnpSharedPtr<IStoreApiBase<ApiProfileT>> snapshot_ref_opening_allowed() {
        return SnpSharedPtr<IStoreApiBase<ApiProfileT>>{};
    }

    virtual void ref_block_legacy(const BlockID& block_id)
    {
        if (refcounter_delegate_) {
            refcounter_delegate_->ref_block_legacy(block_id);
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("ref_block_legacy() is not implemented for ReadOnly commits").do_throw();
        }
    }

    virtual void unref_block_legacy(const BlockID& block_id)
    {
        MEMORIA_MAKE_GENERIC_ERROR("unref_block_legacy() is not implemented for ReadOnly commits").do_throw();
    }

    virtual void unref_ctr_root(const BlockID& root_block_id)
    {
        MEMORIA_MAKE_GENERIC_ERROR("unref_ctr_root() is not implemented for ReadOnly commits").do_throw();
    }

    virtual void traverse_ctr(
            const BlockID& block_id,
            BTreeTraverseNodeHandler<Profile>& node_handler
    )
    {
        if (!block_id.is_null())
        {
            if (node_handler.proceed_with(block_id))
            {
                auto block = get_block_legacy(block_id);

                node_handler.process_node(block.block());

                auto blk_intf = ProfileMetadata<Profile>::local()
                        ->get_block_operations(block->ctr_type_hash(), block->block_type_hash());

                blk_intf->for_each_child(block.block(), [&](const BlockID& child_id){
                    this->traverse_ctr(child_id, node_handler);
                });
            }
        }
    }

    virtual void check_updates_allowed_legacy() {
        MEMORIA_MAKE_GENERIC_ERROR("updated are not allowed for ReadOnly commits").do_throw();
    }

    class RebuildRefcountersHandler: public BTreeTraverseNodeHandler<Profile> {
        using Base = BTreeTraverseNodeHandler<Profile>;
        using typename Base::BlockType;
        //using BlockID   = ProfileBlockID<Profile>;

        SWMRBlockCounters<Profile>& counters_;
    public:
        RebuildRefcountersHandler(SWMRBlockCounters<Profile>& counters):
            counters_(counters)
        {}

        virtual void process_node(const BlockType* block) {}

        virtual bool proceed_with(const BlockID& block_id) const {
            return counters_.inc(block_id);
        }
    };


    virtual void build_block_refcounters(SWMRBlockCounters<Profile>& counters)
    {
        RebuildRefcountersHandler handler(counters);

        auto sb = get_superblock();

        traverse_ctr(sb->directory_root_id(), handler);

        traverse_ctr(sb->history_root_id(), handler);
        traverse_ctr(sb->allocator_root_id(), handler);

        if (get_superblock()->blockmap_root_id().is_set()) {
            traverse_ctr(sb->blockmap_root_id(), handler);
        }
    }




    bool contains_or_add(VisitedBlocks& vb, const BlockID& id)
    {
        if (!contains(vb, id)) {
            vb.insert(id);
            return false;
        }
        return true;
    }

    bool contains(VisitedBlocks& vb, const BlockID& id)
    {
        auto ii = vb.find(id);
        return ii != vb.end();
    }


    virtual void traverse_cow_containers(VisitedBlocks& vb, GraphVisitor& visitor)
    {
        auto sb = get_superblock();
        if (sb->directory_root_id().is_set())
        {
            traverse_ctr_cow_tree(sb->directory_root_id(), vb, visitor, GraphVisitor::CtrType::DIRECTORY);

            directory_ctr_->for_each([&](auto ctr_name, auto root_id){
                traverse_ctr_cow_tree(root_id, vb, visitor, GraphVisitor::CtrType::DATA);
            });
        }
    }


    void traverse_ctr_cow_tree(const BlockID& root_block_id, VisitedBlocks& vb, GraphVisitor& visitor, typename GraphVisitor::CtrType ctr_type)
    {
        bool updated = contains(vb, root_block_id);
        if (ctr_type != GraphVisitor::CtrType::DATA || !updated)
        {
            auto ref = from_root_id(root_block_id);

            visitor.start_ctr(ref, updated, ctr_type);

            auto root_block = ref->root_block();
            traverse_block_tree(root_block, vb, visitor);

            visitor.end_ctr();
        }
    }

    void traverse_block_tree(
            CtrBlockPtr<ApiProfileT> block,
            VisitedBlocks& vb,
            GraphVisitor& visitor)
    {
        BlockID block_id = cast_to<BlockID>(block->block_id());

        bool updated = contains_or_add(vb, block_id);
        visitor.start_block(block, updated, store_->count_blocks(block_id));

        if (!updated)
        {
            auto children = block->children();
            for (size_t c = 0; c < children.size(); c++) {
                traverse_block_tree(children[c], vb, visitor);
            }
        }

        visitor.end_block();
    }

    template<typename CtrName>
    CtrSharedPtr<ICtrApi<CtrName, ApiProfileT>> internal_find_by_root_typed(const BlockID& root_block_id, const Hash128& root_hash = {})
    {
        if (!root_hash.is_zero()) {
            // E1 at the load; from_root_id() then finds the block resident.
            this->get_block_legacy(root_block_id, root_hash);
        }
        auto ref = from_root_id(root_block_id);
        // Loaded data: a superblock's root may be a real block of another
        // container (a damaged ID); called through CtrName's interface it
        // crashed.
        using CtrApiT = ICtrApi<CtrName, ApiProfileT>;
        if (MMA_UNLIKELY(!ref || !dynamic_cast<CtrApiT*>(ref.get()))) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "The root {} is not of a container of the expected type", root_block_id));
        }
        ref->internal_detouch_from_store();
        return memoria_static_pointer_cast<ICtrApi<CtrName, ApiProfileT>>(std::move(ref));
    }


    template<typename CtrName>
    CtrSharedPtr<ICtrApi<CtrName, ApiProfileT>> internal_create_by_name_typed(const CtrID& ctr_id)
    {
        auto decl = make_datatype_signature(CtrName{});

        auto ctr_ref = internal_create_by_name(decl, ctr_id);

        return memoria_static_pointer_cast<ICtrApi<CtrName, ApiProfileT>>(std::move(ctr_ref));
    }

    void set_superblock(Superblock* superblock)  {
        this->superblock_ = superblock;
    }

    void for_each_history_entry(const std::function<void (const SnapshotID&, const SWMRSnapshotMetadata<ApiProfileT>&)>& fn)
    {
        init_history_ctr();
        if (!history_ctr_) {
            return;
        }
        history_ctr_->for_each([&](auto snp_id, auto snp_metadata){
          fn(snp_id, snp_metadata);
        });
    }

    void init_allocator_ctr()
    {
        if (!allocation_map_ctr_)
        {
            auto root_block_id = get_superblock()->allocator_root_id();
            if (root_block_id.is_set())
            {
                auto ctr_ref = this->template internal_find_by_root_typed<AllocationMapCtrType>(root_block_id, get_superblock()->allocator_root_hash());

                allocation_map_ctr_ = ctr_ref;
                allocation_map_ctr_->internal_detouch_from_store();
            }
        }
    }


    void init_history_ctr()
    {
        if (!history_ctr_)
        {
            auto root_block_id = get_superblock()->history_root_id();
            if (root_block_id.is_set())
            {
                auto ctr_ref = this->template internal_find_by_root_typed<HistoryCtrType>(root_block_id, get_superblock()->history_root_hash());
                history_ctr_ = ctr_ref;
                history_ctr_->internal_detouch_from_store();
            }
        }
    }

    Optional<int64_t> find_root(const SnapshotID& snapshot_id) {
        init_history_ctr();
        if (!history_ctr_) {
            return Optional<int64_t>{};
        }
        auto iter = history_ctr_->find(snapshot_id);

        if (iter->is_found(snapshot_id)) {
            return iter->value().view();
        }

        return Optional<int64_t>{};
    }

    virtual void describe_to_cout()  {
        if (allocation_map_ctr_) {
            auto ii = allocation_map_ctr_->iterator();
            return ii->dump();
        }
    }

    void for_each_root_block(const std::function<void (int64_t)>& fn) const
    {
        init_history_ctr();

        auto scanner = history_ctr_->scanner_from(history_ctr_->iterator());

        bool has_next;
        do {

            for (auto superblock_ptr: scanner.values())
            {
                fn(superblock_ptr);
            }

            auto has_next_res = scanner.next_leaf();
            has_next = has_next_res;
        }
        while (has_next);
    }

    int32_t allocation_level(size_t size) const  {
        return CustomLog2(size / BASIC_BLOCK_SIZE);
    }

    static constexpr int32_t CustomLog2(int32_t value)  {
        return 31 - CtLZ((uint32_t)value);
    }

    struct ResolvedBlock {
        uint64_t file_pos;
        SharedBlockConstPtr block;
    };

    // What a load validator checks: the block's ID and the seal its reference
    // carries (E1). Captured by reference with `this`, two words.
    struct LoadAsk {
        const BlockID& id;
        const Hash128& seal;
    };

    // `expected_seal`: E1 at the load (verify_block_seal()).
    virtual ResolvedBlock resolve_block(const BlockID& block_id, const Hash128& expected_seal = {}) = 0;

    // Load-time validation of a block of the store (docs/error-model.md):
    // the allocation at `at` (in 4K units) of `level` holds BASIC_BLOCK_SIZE <<
    // level bytes inside the file, and the block, validated by
    // validate_loaded_block(), must say the same. Throws the CORRUPT_DATA error
    // (TEMPORARY: getBlock() catches it at the store boundary).
    //
    // An inspection open (SWMRParams::inspect()) validates the blocks it
    // loads (validate_block_image()) but not their extent: a corrupt node is
    // shown by its load error; its reads run in introspection's AssertionScope.
    // Where a block is, checked before it is read (docs/error-model.md): its
    // allocation level, and its extent inside the store (not in an
    // inspection, which reads what the file has).
    void check_block_placement(uint64_t at, int64_t level, const BlockID& block_id)
    {
        if (MMA_UNLIKELY(level < 0 || level >= ALLOCATION_MAP_LEVELS)) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "block {}: allocation level {} is out of range", block_id, level
            ));
        }

        if (store_->read_only_ && !store_->validating_open_) {
            return;
        }

        uint64_t file_size = store_->buffer_size();
        uint64_t size = static_cast<uint64_t>(BASIC_BLOCK_SIZE) << level;
        // A block of level L is at a multiple of 2^L (the cache's create()
        // panics on another; an unaligned resident block escaped its
        // overlap scan). One AND and a compare.
        if (MMA_UNLIKELY(at & ((uint64_t{1} << level) - 1))) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "block {}: position {} (4K blocks) is not aligned to its level {}", block_id, at, level
            ));
        }
        if (MMA_UNLIKELY(at > file_size / BASIC_BLOCK_SIZE || at * BASIC_BLOCK_SIZE + size > file_size)) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "block {}: {} bytes at {} are outside of the file of {} bytes", block_id, size, at * BASIC_BLOCK_SIZE, file_size
            ));
        }
    }

    // A readahead's check of a placement (WB2): a level and an extent inside
    // the store, else no prefetch (an ID's position past the store, or one
    // whose byte offset wraps).
    bool placement_in_store(uint64_t at, int64_t level) const noexcept
    {
        if (level < 0 || level >= ALLOCATION_MAP_LEVELS) {
            return false;
        }
        try {
            const uint64_t file_size = store_->buffer_size();   // closed: throws
            const uint64_t size = static_cast<uint64_t>(BASIC_BLOCK_SIZE) << level;
            return at <= file_size / BASIC_BLOCK_SIZE && at * BASIC_BLOCK_SIZE + size <= file_size;
        }
        catch (...) {
            return false;
        }
    }

    // Validation where a block enters memory: when the store's cache loads it.
    // An inspection (ST5) loads a block that fails too, to show it, and
    // records the failure: check_inspected_block() gives it only to
    // InspectRawReads; the containers' code that lists, sizes and reads the
    // blocks trusts what it loads (Q-R20: a damaged directory or allocation
    // map crashed datascope).
    Expected<void> validate_block_image(uint64_t pos, std::span<const uint8_t> bytes, const BlockID& block_id, const Hash128& expected_seal = {})
    {
        auto valid = verify_block_seal(bytes, block_id, expected_seal);
        if (valid) {
            valid = validate_loaded_block<Profile>(ptr_cast<const BlockType>(bytes.data()), bytes.size(), block_id);
        }
        if (MMA_UNLIKELY(!valid) && store_->read_only_ && !store_->validating_open_) {
            store_->inspected_corrupt_[pos] = memoria::to_string(valid.error());
            return {};
        }
        return valid;
    }

    // S3 (docs/merkle-design.md): a node's bytes hash to its seal. Before any
    // other check: a damaged block is refused before its fields are read.
    //
    // E1: and its seal is the hash of the reference it is loaded through
    // (zero: none, R1). At the load only.
    Expected<void> verify_block_seal(std::span<const uint8_t> bytes, const BlockID& block_id, const Hash128& expected_seal = {})
    {
        if (MMA_UNLIKELY(bytes.size() < sizeof(BlockType))) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "block {}: {} bytes, less than its header of {}", block_id, bytes.size(), sizeof(BlockType));
        }
        const BlockType* block = ptr_cast<const BlockType>(bytes.data());
        const Hash128 actual = block->seal_hash(bytes.size());
        if (MMA_UNLIKELY(actual != block->seal())) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "block {}: its bytes hash to {}, its seal is {}", block_id, actual.to_string(), block->seal().to_string());
        }
        if (MMA_UNLIKELY(!expected_seal.is_zero() && block->seal() != expected_seal)) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "block {} is not the block its parent sealed: its seal is {}, the parent's hash {}",
                block_id, block->seal().to_string(), expected_seal.to_string());
        }
        return {};
    }

    // E1 for a block the cache gave (review MR-1): one loaded with no
    // reference to check it against (by its ID: a container's type, a walk)
    // is checked the first time it is got through one, by its seal; a block
    // loaded through a reference was checked by the load. One test of a
    // flag on a hit.
    template <typename Pin>
    [[gnu::always_inline]] void attest_cached(const Pin& pin, uint64_t pos, const BlockID& block_id, const Hash128& expected_seal)
    {
        if (MMA_UNLIKELY(!pin.attested()) && !expected_seal.is_zero()) {
            attest_first(pin, pos, block_id, expected_seal);
        }
    }

    template <typename Pin>
    [[gnu::noinline]] void attest_first(const Pin& pin, uint64_t pos, const BlockID& block_id, const Hash128& expected_seal)
    {
        const BlockType* block = ptr_cast<const BlockType>(pin.data());
        if (MMA_UNLIKELY(block->seal() != expected_seal)) {
            auto error = [&] {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "block {} is not the block its parent sealed: its seal is {}, the parent's hash {}",
                    block_id, block->seal().to_string(), expected_seal.to_string());
            };
            if (store_->read_only_ && !store_->validating_open_) {
                // An inspection: recorded, refused by check_inspected_block().
                Expected<void> e = error();
                store_->inspected_corrupt_[pos] = memoria::to_string(e.error());
                return;
            }
            throw_error(error());
        }
        pin.mark_attested();
    }

    // An inspection's block that failed its load validation is CORRUPT_DATA
    // outside InspectRawReads. One test of a flag on other stores.
    void check_inspected_block(uint64_t pos, const BlockID& block_id)
    {
        if (MMA_UNLIKELY(store_->read_only_) && !store_->inspected_corrupt_.empty() && !inspect_raw_reads_active) {
            if (auto it = store_->inspected_corrupt_.find(pos); it != store_->inspected_corrupt_.end()) {
                throw_error(make_error(ErrorCode::CORRUPT_DATA, "{}", it->second));
            }
        }
        (void)block_id;
    }

    virtual AllocationMetadataT resolve_block_allocation(const BlockID& block_id) = 0;

    // The block interface of IStoreBase/ICowStore (docs/error-model.md).
    // TEMPORARY: the snapshot's internals still throw; the *_legacy methods
    // are caught here, at the boundary, until the store layer is converted.

    Expected<SharedBlockConstPtr> getBlock(const BlockID& id) override {
        return catch_as_error([&]{ return this->get_block_legacy(id); });
    }

    Expected<SharedBlockConstPtr> getChildBlock(const BlockID& id, const Hash128& expected_seal) override {
        return catch_as_error([&]{ return this->get_block_legacy(id, expected_seal); });
    }

    Expected<SharedBlockPtr> createBlock(int32_t initial_size, const CtrID& ctr_id) override {
        return catch_as_error([&]{ return this->create_block_legacy(initial_size, ctr_id); });
    }

    Expected<SharedBlockPtr> cloneBlock(const SharedBlockConstPtr& block, const CtrID& ctr_id) override {
        return catch_as_error([&]{ return this->clone_block_legacy(block, ctr_id); });
    }

    Expected<BlockID> getRootID(const CtrID& ctr_id) override {
        return catch_as_error([&]{ return this->get_root_id_legacy(ctr_id); });
    }

    Expected<void> setRoot(const CtrID& ctr_id, const BlockID& root) override {
        return catch_as_error([&]{ return this->set_root_legacy(ctr_id, root); });
    }

    Expected<bool> hasRoot(const CtrID& ctr_id) override {
        return catch_as_error([&]{ return this->has_root_legacy(ctr_id); });
    }

    Expected<void> ref_block(const BlockID& block_id) override {
        return catch_as_error([&]{ return this->ref_block_legacy(block_id); });
    }

    Expected<void> unref_block(const BlockID& block_id) override {
        return catch_as_error([&]{ return this->unref_block_legacy(block_id); });
    }

    Expected<void> updateBlock(Shared* block) override {
        return catch_as_error([&]{ return this->update_block_legacy(block); });
    }

    Expected<void> check_updates_allowed() override {
        return catch_as_error([&]{ return this->check_updates_allowed_legacy(); });
    }

    // A read-only snapshot has no space to reserve; the writable snapshot
    // overrides both.
    Expected<void> reserve_blocks(const CtrID&, uint64_t, int32_t) override {
        return make_error(ErrorCode::UNSUPPORTED, "Snapshot {} is read-only", snaphsot_Id());
    }

    void mark_failed(const Error&) noexcept override {}

    virtual void update_block_legacy(Shared* block) = 0;

    SharedBlockConstPtr get_block_legacy(const BlockID& block_id, const Hash128& expected_seal = {}) {
        return resolve_block(block_id, expected_seal).block;
    }

    void for_each_history_entry_batch(const std::function<void (Span<const SnapshotID>, Span<const SnapshotMetadataT>)>& fn)
    {
        init_history_ctr();
        if (!history_ctr_) {
            return;
        }
        history_ctr_->for_each_chunk([&](auto snp_id_span, auto snp_metadata_span){
            fn(snp_id_span.storage(), snp_metadata_span.storage());
        });
    }

    bool find_unallocated(int32_t level, ProfileCtrSizeT<Profile> size, ArenaBuffer<AllocationMetadata<ApiProfileT>>& arena)
    {
        init_allocator_ctr();
        return allocation_map_ctr_->find_unallocated(0, level, size, arena);
    }

    void scan_unallocated(const std::function<bool (Span<AllocationMetadataT>)>& fn) {
        init_allocator_ctr();
        return allocation_map_ctr_->scan(fn);
    }

    void check_allocation_pool(const CheckResultConsumerFn& consumer)
    {
        auto sb = get_superblock();
        AllocationPool<ApiProfileT, ALLOCATION_MAP_LEVELS> pool(Superblock::alc_pool_data_capacity());
        try {
            pool.load(sb->allocation_pool_data(), HEADER_SIZE / BASIC_BLOCK_SIZE, store_->buffer_size() / BASIC_BLOCK_SIZE);
        }
        catch (const std::exception& ex) {
            consumer(CheckSeverity::ERROR, format_u8("Allocation pool check failure: {}", ex.what()));
            return;
        }

        init_allocator_ctr();
        pool.for_each([&](const AllocationMetadataT& meta) {
            if (!allocation_map_ctr_->check_allocated(meta))
            {
                consumer(
                    CheckSeverity::ERROR,
                    format_u8("AllocationMap entry check failure: {}", meta)
                );
            }
        });
    }

    void add_superblock(LiteAllocationMap<ApiProfileT>& allocations)
    {
        uint64_t sb_ptr = snapshot_descriptor_->superblock_ptr() / BASIC_BLOCK_SIZE;
        allocations.append(AllocationMetadataT::from_ln(sb_ptr, 1, SUPERBLOCK_ALLOCATION_LEVEL));
    }

    void add_system_blocks(LiteAllocationMap<ApiProfileT>& allocations)
    {
        auto sb = get_superblock();
        allocations.append(AllocationMetadataT::from_ln(0, 2, SUPERBLOCK_ALLOCATION_LEVEL));

        // The counters run, and the one a growth retired until it is freed
        // (docs/swmr-file-growth-design.md, G4).
        auto add_run = [&](uint64_t pos, uint64_t len) {
            constexpr uint64_t max_units = AllocationMetadataT::ALC_SIZE_MAX - 1;
            while (len > 0) {
                uint64_t n = std::min(len, max_units);
                allocations.append(AllocationMetadataT::from_ln(pos, n, 0));
                pos += n;
                len -= n;
            }
        };
        add_run(sb->global_block_counters_file_pos() / BASIC_BLOCK_SIZE, sb->global_block_counters_blocks());
        for (size_t i = 0; i < Superblock::RETIRED_RUNS; i++) {
            if (const auto& r = sb->retired_run(i); r.blocks > 0) {
                add_run(r.pos / BASIC_BLOCK_SIZE, r.blocks);
            }
        }

        AllocationPool<ApiProfileT, ALLOCATION_MAP_LEVELS> pool(Superblock::alc_pool_data_capacity());
        pool.load(sb->allocation_pool_data());

        pool.for_each([&](const AllocationMetadataT& alc){
            allocations.append(alc);
        });
    }

    // ------------------------------------------------------------ inspection

    // ISWMRStoreReadOnlySnapshot::inspect_blocks(). An explicit stack, so the
    // walk is lazy and its depth is not the C++ stack's.
    class InspectBlocksCursor final: public IInspectCursor<InspectBlockInfo<ApiProfileT>> {
    public:
        struct Root {
            BlockID id;
            U8String ctr_id;
            U8String system_kind;
        };

    private:
        struct Item {
            BlockID id;
            size_t root;
        };

        SWMRStoreSnapshotBase* snp_;
        SnpSharedPtr<StoreT> keep_;
        std::vector<Root> roots_;
        size_t next_root_{};
        std::vector<Item> stack_;
        VisitedBlocks visited_;
        // The roots of every container of the snapshot. The directory's leaves
        // reference the data containers' roots, which belong to their own
        // containers, so the walk does not follow them.
        VisitedBlocks all_roots_;

    public:
        InspectBlocksCursor(SWMRStoreSnapshotBase* snp, std::vector<Root> roots, VisitedBlocks all_roots):
            snp_(snp), keep_(snp->self_ptr()), roots_(std::move(roots)), all_roots_(std::move(all_roots))
        {}

        bool next(InspectBlockInfo<ApiProfileT>& out) override
        {
            while (true)
            {
                while (stack_.empty()) {
                    if (next_root_ == roots_.size()) {
                        return false;
                    }
                    stack_.push_back(Item{roots_[next_root_].id, next_root_});
                    next_root_++;
                }

                Item item = stack_.back();
                stack_.pop_back();
                if (!visited_.insert(item.id).second) {
                    continue;
                }

                auto& root = roots_[item.root];
                out = InspectBlockInfo<ApiProfileT>{};
                out.block_id = item.id.as_any_id().to_u8();
                out.ctr_id = root.ctr_id;
                out.system_kind = root.system_kind;
                read(item, out);
                return true;
            }
        }

    private:
        void read(const Item& item, InspectBlockInfo<ApiProfileT>& out)
        {
            try {
                AllocationMetadataT alc = snp_->resolve_block_allocation(item.id);
                uint64_t file_pos = alc.position() * BASIC_BLOCK_SIZE;
                uint64_t alc_bytes = (uint64_t{1} << alc.level()) * BASIC_BLOCK_SIZE;
                out.file_pos = file_pos;
                out.alloc_level = alc.level();

                uint64_t buffer_size = snp_->store_->buffer_size();
                if (file_pos < HEADER_SIZE || file_pos > buffer_size || alc_bytes > buffer_size - file_pos) {
                    out.error = format_u8("the block's allocation [{}, {}) is not inside the file of {} bytes",
                                          file_pos, file_pos + alc_bytes, buffer_size);
                    return;
                }

                auto block = snp_->get_block_legacy(item.id);
                const BlockType* blk = block.block();

                out.size = blk->memory_block_size();
                out.block_uid = blk->uid().as_any_id().to_u8();
                out.ctr_type_hash = blk->ctr_type_hash();
                out.block_type_hash = blk->block_type_hash();
                out.header_snapshot_id = blk->snapshot_id();
                if (snp_->store_->has_block_counters()) {
                    out.refcount = snp_->store_->count_blocks(item.id);
                }

                if (blk->id() != item.id) {
                    out.error = format_u8("the block's header has id {}", blk->id());
                    return;
                }
                if (out.size > alc_bytes) {
                    out.error = format_u8("the block's size {} exceeds its allocation of {} bytes", out.size, alc_bytes);
                    return;
                }

                auto blk_intf = ProfileMetadata<Profile>::local()
                        ->get_block_operations(blk->ctr_type_hash(), blk->block_type_hash());

                size_t mark = stack_.size();
                blk_intf->for_each_child(blk, [&](const BlockID& child_id){
                    if (child_id.is_set() && !all_roots_.count(child_id)) {
                        stack_.push_back(Item{child_id, item.root});
                    }
                });
                std::reverse(stack_.begin() + static_cast<ptrdiff_t>(mark), stack_.end());
            }
            catch (const std::exception& ex) {
                out.error = U8String(std::string(ex.what()));
            }
            catch (...) {
                out.error = "unknown exception";
            }
        }
    };

    InspectCursorPtr<InspectBlockInfo<ApiProfileT>> inspect_blocks(const Optional<CtrID>& ctr_id) override
    {
        using Root = typename InspectBlocksCursor::Root;
        std::vector<Root> roots;

        const std::pair<CtrID, const char*> system[] = {
            {DirectoryCtrID, "directory"},
            {AllocationMapCtrID, "allocator"},
            {HistoryCtrID, "history"},
            {BlockMapCtrID, "blockmap"},
        };

        for (auto& [id, kind]: system) {
            auto root_id = get_root_id_legacy(id);
            if (root_id.is_set()) {
                roots.push_back(Root{root_id, id.to_u8(), U8String(kind)});
            }
        }

        if (directory_ctr_) {
            directory_ctr_->for_each([&](auto ctr_name, auto root_id){
                CtrID id = ctr_name;
                roots.push_back(Root{root_id, id.to_u8(), U8String{}});
            });
        }

        VisitedBlocks all_roots;
        for (auto& r: roots) {
            all_roots.insert(r.id);
        }

        if (ctr_id) {
            U8String text = ctr_id->to_u8();
            std::erase_if(roots, [&](const Root& r) { return r.ctr_id != text; });
        }

        return std::make_unique<InspectBlocksCursor>(this, std::move(roots), std::move(all_roots));
    }

    InspectCursorPtr<SWMRBlockMapEntry> inspect_block_map() override
    {
        if (get_superblock()->blockmap_root_id().is_set()) {
            MEMORIA_MAKE_GENERIC_ERROR("Block map inspection is not supported by this snapshot").do_throw();
        }

        struct Empty final: IInspectCursor<SWMRBlockMapEntry> {
            bool next(SWMRBlockMapEntry&) override { return false; }
        };
        return std::make_unique<Empty>();
    }

    // Reads the bitmaps of the allocation map's leaves directly, one leaf at a
    // time; a run continues across leaves.
    class InspectAllocationMapCursor final: public IInspectCursor<SWMRAllocationRun> {
        using ChunkPtr = typename AllocationMapCtr::ChunkPtr;

        SnpSharedPtr<StoreT> keep_;
        CtrSharedPtr<AllocationMapCtr> map_;
        uint64_t level_;
        uint64_t level_end_;
        bool level_started_{false};

        ChunkPtr chunk_;
        uint64_t leaf_base_{};
        uint64_t leaf_end_{};
        uint64_t idx_{};
        uint64_t bits_{};

        bool has_run_{false};
        SWMRAllocationRun run_{};

        void open_chunk()
        {
            leaf_base_ = chunk_->level0_pos() - chunk_->entry_offset_in_chunk();
            leaf_end_ = leaf_base_ + chunk_->chunk_size();
            idx_ = 0;
            bits_ = chunk_->bitmap()->size(level_);
        }

    public:
        InspectAllocationMapCursor(SnpSharedPtr<StoreT> keep, CtrSharedPtr<AllocationMapCtr> map, uint64_t level, uint64_t level_end):
            keep_(std::move(keep)), map_(std::move(map)), level_(level), level_end_(level_end)
        {}

        bool next(SWMRAllocationRun& out) override
        {
            while (level_ < level_end_)
            {
                if (!level_started_) {
                    level_started_ = true;
                    chunk_ = map_ ? map_->seek(0) : ChunkPtr{};
                    if (is_valid_chunk(chunk_)) {
                        open_chunk();
                    }
                }

                while (is_valid_chunk(chunk_))
                {
                    while (idx_ < bits_)
                    {
                        uint64_t pos = leaf_base_ + (idx_ << level_);
                        uint64_t size = std::min<uint64_t>(uint64_t{1} << level_, leaf_end_ - pos);
                        bool allocated = chunk_->bitmap()->get_bit(level_, idx_);
                        idx_++;

                        if (has_run_ && run_.allocated == allocated && run_.position + run_.size == pos) {
                            run_.size += size;
                            continue;
                        }

                        SWMRAllocationRun prev = run_;
                        bool had = has_run_;
                        run_ = SWMRAllocationRun{pos, size, level_, allocated};
                        has_run_ = true;
                        if (had) {
                            out = prev;
                            return true;
                        }
                    }

                    chunk_ = chunk_->next_chunk();
                    if (is_valid_chunk(chunk_)) {
                        open_chunk();
                    }
                }

                level_++;
                level_started_ = false;
                if (has_run_) {
                    has_run_ = false;
                    out = run_;
                    return true;
                }
            }
            return false;
        }
    };

    InspectCursorPtr<SWMRAllocationRun> inspect_allocation_map(uint64_t level, uint64_t level_end) override
    {
        init_allocator_ctr();
        level_end = std::min<uint64_t>(level_end, ALLOCATION_MAP_LEVELS);
        return std::make_unique<InspectAllocationMapCursor>(this->self_ptr(), allocation_map_ctr_, level, level_end);
    }

    std::vector<SWMRAllocationRun> inspect_allocation_pool() override
    {
        auto sb = get_superblock();
        AllocationPool<ApiProfileT, ALLOCATION_MAP_LEVELS> pool(Superblock::alc_pool_data_capacity());
        pool.load(sb->allocation_pool_data());

        std::vector<SWMRAllocationRun> out;
        pool.for_each([&](const AllocationMetadataT& alc) {
            out.push_back(SWMRAllocationRun{alc.position(), alc.size1(), alc.level(), true});
        });
        std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.position < b.position; });
        return out;
    }

    void dump_allocation_map(int64_t num = -1) {
        init_allocator_ctr();
        allocation_map_ctr_->dump_leafs(num);
    }

    void check_allocation_map(
        const LiteAllocationMap<ApiProfileT>& allocations,
        const CheckResultConsumerFn& consumer
    )
    {
        init_allocator_ctr();
        allocation_map_ctr_->compare_with(allocations.ctr(), [&](auto& helper){
            consumer(CheckSeverity::ERROR, format_u8(
                         "Allocation map mismatch at {} :: {}/{} :: {}, level {}. Expected: {}, actual: {}",
                         helper.my_base(),
                         helper.my_idx(),
                         helper.other_base(),
                         helper.other_idx(),
                         helper.level(),
                         helper.other_bit(), helper.my_bit()
            ));

            return true; // continue
        });
    }
};

}
