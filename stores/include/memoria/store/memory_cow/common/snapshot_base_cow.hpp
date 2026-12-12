
// Copyright 2016-2025 Victor Smirnov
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

#include <memoria/core/memory/malloc.hpp>

#include <memoria/api/store/memory_store_api.hpp>

#include <memoria/store/memory_cow/common/store_stat_cow.hpp>
#include <memoria/store/memory_cow/common/image_seal.hpp>
#include <memoria/profiles/common/child_ref.hpp>

#include <memoria/core/container/store.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/container/ctr_impl.hpp>

#include <memoria/core/exceptions/exceptions.hpp>


#include <memoria/core/tools/bitmap.hpp>
#include <memoria/core/memory/memory.hpp>
#include <memoria/containers/map/map_factory.hpp>
#include <memoria/core/tools/pair.hpp>
#include <memoria/core/tools/type_name.hpp>
#include <memoria/core/tools/random.hpp>

#include <memoria/core/memory/ptr_cast.hpp>

#include <memoria/core/container/ctr_instance_pool.hpp>

#include <vector>
#include <memory>
#include <mutex>

namespace memoria {
namespace store {
namespace memory_cow {

namespace detail {

template <typename ID> struct IDValueHolderH;

template <typename ID>
using IDValueHolderT = typename IDValueHolderH<ID>::IDValueHolder;

template <typename ValueHolder>
struct IDValueHolderH<CowBlockID<ValueHolder>> {
    using IDType = CowBlockID<ValueHolder>;
    using IDValueHolder = ValueHolder;

    static IDValueHolder from_id(const IDType& id)  {
        return id.value();
    }

    static IDType to_id(const IDValueHolder& id)  {
        return IDType(id);
    }

    template <typename BlockType>
    static BlockType* get_block_ptr(IDType id)  {
        return value_cast<BlockType*>(id.value());
    }

    template <typename BlockType>
    static IDType to_id(BlockType* ptr)  {
        return IDType(value_cast<IDValueHolder>(ptr));
    }

    template <typename T>
    static IDValueHolder new_id(T* ptr)  {
        return ++ptr->id_counter_;
    }
};

template <>
struct IDValueHolderH<CowBlockID<UID256>> {
    using IDType = CowBlockID<UID256>;
    using IDValueHolder = uint64_t;

    static IDValueHolder from_id(const IDType& id)  {
        return id.value().counter();
    }

    static IDType to_id(const IDValueHolder& id)  {
        return IDType(UID256::make_type2(UID256{}, 0, id));
    }

    template <typename BlockType>
    static BlockType* get_block_ptr(IDType id)  {
        return value_cast<BlockType*>(id.value().counter());
    }

    template <typename BlockType>
    static IDType to_id(BlockType* ptr)  {
        return IDType(UID256::make_type2(UID256{}, 0, value_cast<IDValueHolder>(ptr)));
    }

    template <typename T>
    static IDType new_id(T* ptr)  {
        return IDType{UID256::make_random()};
    }
};

}

// A new snapshot object, initialized (post_init() reads or creates its root map).
template <typename T, typename... Args>
SnpSharedPtr<T> make_snapshot(Args&&... args)
{
    auto snp = snp_make_shared<T>(std::forward<Args>(args)...);
    snp->post_init();
    return snp;
}

template <typename Profile, typename PersistentAllocator, typename SnapshotType>
class SnapshotBase:
        public ProfileStoreType<Profile>,
        public IMemoryWritableSnapshot<ApiProfile<Profile>>,
        public SnpSharedFromThis<SnapshotType>
{    
protected:
	using MyType			= SnapshotType;
    using Base              = ProfileStoreType<Profile>;

public:
    using ProfileT = Profile;
    using ApiProfileT = ApiProfile<ProfileT>;

    using typename Base::CtrID;
    using typename Base::BlockID;
    using typename Base::BlockGUID;
    using typename Base::BlockType;
    using typename Base::SnapshotID;
    using typename Base::Shared;

protected:

    using HistoryNode = typename PersistentAllocator::HistoryNode;
    


    using PersistentAllocatorPtr = AllocSharedPtr<PersistentAllocator>;
    using SnapshotPtr            = SnpSharedPtr<MyType>;
    using SnapshotApiPtr         = SnpSharedPtr<IMemorySnapshot<ApiProfileT>>;
    using AllocatorPtr           = AllocSharedPtr<Base>;

    using Status = typename HistoryNode::Status;

    using typename IMemoryWritableSnapshot<ApiProfile<Profile>>::ROStoreSnapshotPtr;
    using WritableSnapshotApiPtr = SnpSharedPtr<IMemoryWritableSnapshot<ApiProfileT>>;

public:

    template <typename CtrName>
    using CtrT = SharedCtr<CtrName, ProfileStoreType<Profile>, Profile>;
    template <typename CtrName>
    using RWCtrT = RWSharedCtr<CtrName, ProfileStoreType<Profile>, Profile>;

    template <typename CtrName>
    using CommonCtrT = ICtrApi<CtrName, ApiProfileT>;

    template <typename CtrName>
    using CtrPtr = CtrSharedPtr<CommonCtrT<CtrName>>;

    using typename Base::SharedBlockPtr;
    using typename Base::SharedBlockConstPtr;

    // The directory: a container's root and its hash (docs/merkle-design.md 2.6).
    using RootMapType = Map<CtrID, ChildRef<BlockID>>;

protected:

    mutable boost::object_pool<Shared> shared_pool_;
    mutable ObjectPools object_pools_;


    HistoryNode*            history_node_;
    PersistentAllocatorPtr  history_tree_;
    PersistentAllocator*    history_tree_raw_ = nullptr;

    template <typename>
    friend class ThreadsMemoryStoreImpl;
    
    template <typename>
    friend class FibersMemoryStoreImpl;
    
    
    template <typename, typename>
    friend class MemoryStoreBase;
    
    std::shared_ptr<CtrInstancePool<Profile>> instance_pool_;

    PairPtr pair_;
    
    CtrPtr<RootMapType> root_map_;

    bool snapshot_removal_{false};
    bool remove_cascade_{false};

    // Set when a mutating container operation failed (mark_failed()): the
    // snapshot can then only be dropped (rolled back).
    bool failed_{false};
    std::string failure_;

    // M1 (docs/merkle-design.md 2.6): the image form's buffer, the blocks
    // sealed at the commit.
    std::vector<uint8_t> image_scratch_;
    uint64_t m1_sealed_{};

    // A reference's image ID: the block's uid (as store() writes it).
    struct ImageIDResolver: IBlockOperations<Profile>::IDValueResolver {
        BlockID resolve_id(const BlockID& mem_block_id) const override {
            const BlockType* block = detail::IDValueHolderH<BlockID>::template get_block_ptr<BlockType>(mem_block_id);
            return BlockID{block->uid()};
        }
    };

    static BlockType* block_of(const BlockID& id) noexcept {
        return detail::IDValueHolderH<BlockID>::template get_block_ptr<BlockType>(id);
    }

    // A reference with the hash zero names a block this snapshot set there
    // (R1): its own block, sealed after its children in its image form, or
    // an older one, whose seal is taken. A reference with a hash names a
    // child that did not change. The directory's values are references too.
    Hash128 seal_tree(const BlockID& block_id)
    {
        BlockType* node = block_of(block_id);
        if (node->snapshot_id() != uuid()) {
            return node->seal();
        }

        auto ops = ProfileMetadata<Profile>::local()
                ->get_block_operations(node->ctr_type_hash(), node->block_type_hash());
        ops->for_each_child_ref(node, [this](ChildRef<BlockID>& ref) {
            if (ref.hash().is_zero()) {
                ref.set_hash(seal_tree(ref.id()));
            }
        });

        node->set_seal(MemoryImageSeal<Profile>::of(node, *ops, ImageIDResolver{}, image_scratch_));
        m1_sealed_++;
        return node->seal();
    }

    // The debug re-walk: every own block's seal is its image's hash, every
    // reference in it its child's seal (R2, R3).
    void check_sealed(const BlockID& block_id, const Hash128& expected)
    {
        BlockType* node = block_of(block_id);
        if (MMA_UNLIKELY(node->seal() != expected)) {
            panic("M1: block {} has the seal {}, its reference the hash {}",
                  block_id, node->seal().to_string(), expected.to_string());
        }
        if (node->snapshot_id() != uuid()) {
            return;
        }
        auto ops = ProfileMetadata<Profile>::local()
                ->get_block_operations(node->ctr_type_hash(), node->block_type_hash());
        if (MMA_UNLIKELY(MemoryImageSeal<Profile>::of(node, *ops, ImageIDResolver{}, image_scratch_) != node->seal())) {
            panic("M1: block {} changed after it was sealed", block_id);
        }
        ops->for_each_child_ref(node, [&](ChildRef<BlockID>& ref) {
            if (MMA_UNLIKELY(ref.hash().is_zero())) {
                panic("M1: block {} refers to {} with the hash zero", block_id, ref.id());
            }
            check_sealed(ref.id(), ref.hash());
        });
    }

    // M1 at the commit, after the open containers are flushed: the root's
    // seal goes into the history node.
    [[gnu::noinline]] void seal_snapshot()
    {
        const BlockID root = history_node_->root_id();
        if (root.isSet() && history_node_->root_hash().is_zero()) {
            history_node_->set_root_hash(seal_tree(root));
        }
#ifndef NDEBUG
        if (root.isSet()) {
            check_sealed(root, history_node_->root_hash());
        }
#endif
    }

public:
    // The blocks M1 sealed at this snapshot's commit.
    uint64_t m1_sealed() const noexcept { return m1_sealed_; }

    SnapshotBase(
            HistoryNode* history_node,
            const PersistentAllocatorPtr& history_tree,
            bool remove_cascade
    ):
        history_node_(history_node),
        history_tree_(history_tree),
        history_tree_raw_(history_tree.get()),
        remove_cascade_(remove_cascade)
    {
        instance_pool_ = std::make_shared<CtrInstancePool<ProfileT>>();

        history_node_->ref();

        if (history_node->is_active())
        {
            history_tree_raw_->ref_active();
        }
    }

    SnapshotBase(
            HistoryNode* history_node,
            PersistentAllocator* history_tree,
            bool remove_cascade
    ):
        history_node_(history_node),
        history_tree_raw_(history_tree),
        remove_cascade_(remove_cascade)
    {
        instance_pool_ = std::make_shared<CtrInstancePool<ProfileT>>();

        history_node_->ref();

        if (history_node->is_active())
        {
            history_tree_raw_->ref_active();
        }
    }

    
    void post_init()
    {
        auto ptr = this->shared_from_this();

        BlockID root_id = history_node_->root_id();

        if (root_id.isSet())
        {
            auto root_block = findBlock(root_id);

            auto ctr_ref = find_ctr_instance(CtrID{}, root_block);
            root_map_ = memoria_static_pointer_cast<CommonCtrT<RootMapType>>(ctr_ref);
        }
        else {
            auto decl = make_datatype_signature(RootMapType{});
            auto ctr_ref = create_ctr_instance(decl, CtrID{});

            root_map_ = memoria_static_pointer_cast<CommonCtrT<RootMapType>>(ctr_ref);
        }

        root_map_->internal_detouch_from_store();
    }
    
    static void init_profile_metadata() {
        CtrT<RootMapType>::init_profile_metadata();
    }

    virtual ~SnapshotBase() noexcept {}

    CtrSharedPtr<CtrReferenceable<ApiProfileT>> create_ctr_instance(
        const TypeSignature& decl, const CtrID& ctr_id
    )
    {
        auto factory = ProfileMetadata<ProfileT>::local()->get_container_factories(decl.name());

        if (!instance_pool_->contains(ctr_id))
        {
            auto instance = factory->create_ctr_instance(
                this->shared_from_this(),
                ctr_id,
                decl,
                is_active()
            );

            return instance_pool_->put_new_instance(ctr_id, std::move(instance));
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Container instance {} is already registered", ctr_id).do_throw();
        }
    }

    CtrSharedPtr<CtrReferenceable<ApiProfileT>> find_ctr_instance(
        const CtrID& ctr_id,
        SharedBlockConstPtr root
    )
    {
        auto ptr = instance_pool_->get(ctr_id, this->self_ptr());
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

            auto instance = ctr_intf->create_ctr_instance(this->self_ptr(), root, is_active() || remove_cascade_);

            return instance_pool_->put_new_instance(ctr_id, std::move(instance));
        }
    }

    void on_ctr_drop(const CtrID& ctr_id) {
        instance_pool_->remove(ctr_id);
    }

    virtual ObjectPools& object_pools() const  {
        return object_pools_;
    }

    virtual SnpSharedPtr<ProfileStoreType<Profile>> self_ptr()  {
        return this->shared_from_this();
    }

    PairPtr& pair()  {
        return pair_;
    }

    const PairPtr& pair() const  {
        return pair_;
    }

    const CtrID& uuid() const  {
        return history_node_->snapshot_id();
    }

    bool is_active() const  {
        return history_node_->is_active();
    }

    bool is_data_locked() const  {
    	return history_node_->is_data_locked();
    }

    virtual bool isActive() const  {
        return is_active();
    }

    bool is_marked_to_clear() const  {
        return history_node_->is_dropped();
    }

    bool is_committed() const  {
        return history_node_->is_committed();
    }

    std::vector<CtrID> container_names() const
    {
        std::vector<CtrID> names;

        root_map_->for_each([&](auto ctr_name, auto root_id){
          names.push_back(ctr_name);
        });

        return std::move(names);
    }

    std::vector<U8String> container_names_str() const
    {
        std::vector<U8String> names;

        root_map_->for_each([&](auto ctr_name, auto root_id){
          std::stringstream ss;
          ss << ctr_name;

          names.push_back(U8String(ss.str()));
        });

        return std::move(names);
    }


    bool drop_ctr(const CtrID& ctr_id)
    {
        check_updates_allowed_legacy();

        auto ctr = find(ctr_id);
        if (ctr) {
            ctr->drop();
            return true;
        }
        else {
            return false;
        }
    }


    Optional<U8String> ctr_type_name_for(const CtrID& name)
    {
        auto root_id = this->get_root_id_legacy(name);

        auto block = this->get_block_legacy(root_id);

        if (block)
        {
            auto ctr_hash = block->ctr_type_hash();

            auto ctr_intf = ProfileMetadata<Profile>::local()
                    ->get_container_operations(ctr_hash);

            return ctr_intf->ctr_type_name();
        }
        else {
            return Optional<U8String>{};
        }
    }

    void set_as_master()
    {
        return history_tree_raw_->set_master(uuid());
    }

    void set_as_branch(U8StringRef name)
    {
        return history_tree_raw_->set_branch(name, uuid());
    }

    U8StringRef metadata() const
    {
        return history_node_->metadata();
    }

    void set_metadata(U8StringRef metadata)
    {
        if (history_node_->is_active())
        {
            history_node_->set_metadata(metadata);
        }
        else
        {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot is already committed.").do_throw();
        }
    }

    void for_each_ctr_node(const CtrID& name, typename ContainerOperations<Profile>::BlockCallbackFn fn)
    {
        auto root_id = this->get_root_id_legacy(name);
        auto block = this->get_block_legacy(root_id);

        if (block)
    	{
            auto ctr_hash = block->ctr_type_hash();
            auto ctr_intf = ProfileMetadata<Profile>::local()->get_container_operations(ctr_hash);

            return ctr_intf->for_each_ctr_node(name, this->shared_from_this(), fn);
    	}
    	else {
            MEMORIA_MAKE_GENERIC_ERROR("Container with name {} does not exist in snapshot {}", name, history_node_->snapshot_id()).do_throw();
    	}
    }



    // Imports and copies of a container from another snapshot of this store
    // share its blocks: the directory names the source's root, with a
    // reference (M-R12: the root was put in without one, and dropping the
    // source freed what the copy named; a replaced root was not released).
    // A snapshot of another store is refused: its blocks are that store's
    // memory (copies of foreign blocks were never made).
    PersistentAllocator* owning_store_raw() const noexcept { return history_tree_raw_; }

    void adopt_ctr_from(ROStoreSnapshotPtr ptr, const CtrID& name, bool must_be_new, bool must_exist)
    {
        check_updates_allowed_legacy();

        SnapshotPtr txn = memoria_dynamic_pointer_cast<MyType>(ptr);
        if (!txn || txn->owning_store_raw() != history_tree_raw_) {
            MEMORIA_MAKE_GENERIC_ERROR("Container {} is in a snapshot of another store; only a snapshot of this store can give it", name).do_throw();
        }
        txn->checkIfExportAllowed();

        auto own_root = this->get_root_id_legacy(name);
        if (must_be_new && own_root.is_set()) {
            MEMORIA_MAKE_GENERIC_ERROR("Container with name {} already exists in snapshot {}", name, snaphsot_Id()).do_throw();
        }
        (void)must_exist;

        auto root_id = txn->get_root_id_legacy(name);
        if (root_id.is_null()) {
            MEMORIA_MAKE_GENERIC_ERROR("Unexpected empty root ID for container {} in snapshot {}", name, txn->snaphsot_Id()).do_throw();
        }
        if (root_id != own_root) {
            set_root_legacy(name, root_id);
        }
    }

    void import_new_ctr_from(ROStoreSnapshotPtr ptr, const CtrID& name) {
        adopt_ctr_from(ptr, name, true, false);
    }

    void import_ctr_from(ROStoreSnapshotPtr ptr, const CtrID& name) {
        adopt_ctr_from(ptr, name, false, false);
    }

    void copy_new_ctr_from(ROStoreSnapshotPtr ptr, const CtrID& name) {
        adopt_ctr_from(ptr, name, true, false);
    }

    void copy_ctr_from(ROStoreSnapshotPtr ptr, const CtrID& name) {
        adopt_ctr_from(ptr, name, false, false);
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

            return ctr_intf->clone_ctr(ctr_name, new_ctr_name, this->shared_from_this());
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Container with name {} does not exist in snapshot {} ", ctr_name, history_node_->snapshot_id()).do_throw();
        }
    }

    // Inspection (IMemorySnapshot::inspect_blocks()). Reads the blocks through
    // their ids, which hold their addresses, so no reference is taken.
    class InspectBlocksCursor final: public IInspectCursor<InspectBlockInfo<ApiProfileT>> {
        struct Item {
            BlockID id;
            size_t root;
        };
    public:
        struct Root {
            BlockID id;
            U8String ctr_id;
            U8String system_kind;
        };

    private:
        SnpSharedPtr<SnapshotType> keep_;
        std::vector<Root> roots_;
        size_t next_root_{};
        std::vector<Item> stack_;
        std::unordered_set<BlockID> visited_;
        // The roots of every container: the root map's leaves reference them,
        // and they belong to their own containers.
        std::unordered_set<BlockID> all_roots_;

    public:
        InspectBlocksCursor(SnpSharedPtr<SnapshotType> keep, std::vector<Root> roots, std::unordered_set<BlockID> all_roots):
            keep_(std::move(keep)), roots_(std::move(roots)), all_roots_(std::move(all_roots))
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

                try {
                    const BlockType* blk = value_cast<const BlockType*>(detail::IDValueHolderH<BlockID>::from_id(item.id));
                    if (!blk) {
                        out.error = "the block id holds no block";
                        return true;
                    }

                    out.size = blk->memory_block_size();
                    out.block_uid = blk->uid().as_any_id().to_u8();
                    out.ctr_type_hash = blk->ctr_type_hash();
                    out.block_type_hash = blk->block_type_hash();
                    out.header_snapshot_id = blk->snapshot_id();
                    out.refcount = static_cast<uint64_t>(blk->references());

                    if (blk->id() != item.id) {
                        out.error = format_u8("the block's header has id {}", blk->id());
                        return true;
                    }

                    auto blk_intf = ProfileMetadata<Profile>::local()
                            ->get_block_operations(blk->ctr_type_hash(), blk->block_type_hash());

                    size_t mark = stack_.size();
                    blk_intf->for_each_child(blk, [&](const BlockID& child_id){
                        if (child_id.is_set() && !all_roots_.count(child_id)) {
                            stack_.push_back(Item{child_id, item.root});
                        }
                    });
                    std::reverse(stack_.begin() + mark, stack_.end());
                }
                catch (const std::exception& ex) {
                    out.error = U8String(std::string(ex.what()));
                }
                catch (...) {
                    out.error = "unknown exception";
                }

                return true;
            }
        }
    };

    InspectCursorPtr<InspectBlockInfo<ApiProfileT>> inspect_blocks(const Optional<CtrID>& ctr_id) override
    {
        std::vector<typename InspectBlocksCursor::Root> roots;
        auto root_map_id = history_node_->root_id();
        if (root_map_id.is_set()) {
            roots.push_back({root_map_id, U8String{}, U8String("directory")});
        }
        root_map_->for_each([&](auto ctr_name, auto root_id){
            CtrID id = ctr_name;
            roots.push_back({root_id, id.to_u8(), U8String{}});
        });

        std::unordered_set<BlockID> all_roots;
        for (auto& r: roots) {
            all_roots.insert(r.id);
        }

        if (ctr_id) {
            U8String text = ctr_id->to_u8();
            std::erase_if(roots, [&](const auto& r) { return r.ctr_id.is_empty() || r.ctr_id != text; });
        }

        auto cursor = std::make_unique<InspectBlocksCursor>(this->shared_from_this(), std::move(roots), std::move(all_roots));
        if (!is_active()) {
            return cursor;
        }

        // An active snapshot's blocks are freed by its changes, and the
        // cursor reads them through their IDs, their addresses (M-R17: a
        // change between two next() read freed memory): read now.
        class Collected final: public IInspectCursor<InspectBlockInfo<ApiProfileT>> {
            std::vector<InspectBlockInfo<ApiProfileT>> items_;
            size_t pos_{};
        public:
            explicit Collected(std::vector<InspectBlockInfo<ApiProfileT>> items): items_(std::move(items)) {}
            bool next(InspectBlockInfo<ApiProfileT>& out) override {
                if (pos_ == items_.size()) {
                    return false;
                }
                out = std::move(items_[pos_++]);
                return true;
            }
        };
        std::vector<InspectBlockInfo<ApiProfileT>> items;
        InspectBlockInfo<ApiProfileT> item;
        while (cursor->next(item)) {
            items.push_back(std::move(item));
        }
        return std::make_unique<Collected>(std::move(items));
    }

    SharedBlockConstPtr findBlock(const BlockID& id)
    {
        BlockType* block = value_cast<BlockType*>(detail::IDValueHolderH<BlockID>::from_id(id));
        if (block) {
            Shared* shared = shared_pool_.construct(id, block);
            shared->set_store(this);
            shared->set_mutable(block->snapshot_id() == uuid());
            block->ref_block();
            return SharedBlockConstPtr{shared};
        }
        else {
            return SharedBlockConstPtr{};
        }
    }

    // The block interface of IStoreBase/ICowStore (docs/error-model.md).
    // TEMPORARY: the snapshot's internals still throw; the *_legacy methods
    // are caught here, at the boundary, until the store layer is converted.
    //
    // Space: the memory store has no fixed capacity, blocks are allocated
    // from the heap and running out of memory terminates. So reserve_blocks()
    // succeeds on a writable snapshot, and createBlock()/cloneBlock() fail
    // only on a snapshot that is not writable.

    Expected<SharedBlockConstPtr> getBlock(const BlockID& id) override {
        return catch_as_error([&]{ return this->SnapshotBase::get_block_legacy(id); });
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

    // Called by every mutation (ctr_mutate()): the check that the snapshot
    // can be updated, without the adapter on the path that passes.
    Expected<void> reserve_blocks(const CtrID&, uint64_t, int32_t) override
    {
        bool allowed = (history_node_->is_active() && !failed_ && history_node_->owner() == store::ExecutionId::current()) || snapshot_removal_;
        if (MMA_UNLIKELY(!allowed)) {
            return catch_as_error([&]{ return this->check_updates_allowed_legacy(); });
        }
        return {};
    }

    bool reserves_space() const noexcept override {
        return false;
    }

    void mark_failed(const Error& cause) noexcept override
    {
        if (history_node_->is_active() && !failed_) {
            failed_ = true;
            failure_ = to_string(cause);
        }
    }

    bool is_failed() const noexcept {
        return failed_;
    }

    virtual SharedBlockConstPtr get_block_legacy(const BlockID& id)
    {
        if (id.isSet())
        {
            auto block = findBlock(id);

            if (block) {
                return block;
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Block is not found for the specified id: {}", id).do_throw();
            }
        }
        else {
            return SharedBlockConstPtr();
        }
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
                const BlockType* blk = value_cast<const BlockType*>(detail::IDValueHolderH<BlockID>::from_id(block_id));

                node_handler.process_node(blk);

                auto blk_intf = ProfileMetadata<Profile>::local()
                        ->get_block_operations(blk->ctr_type_hash(), blk->block_type_hash());

                blk_intf->for_each_child(blk, [&](const BlockID& child_id){
                    this->traverse_ctr(child_id, node_handler);
                });
            }
        }
    }


public:
    bool has_open_containers() {
        return instance_pool_->count_open();
    }

    void dump_open_containers()
    {
        instance_pool_->for_each_open_ctr(this->self_ptr(), [](auto ctr_id, auto ii){
            println("{} -- {}", ctr_id, ii->describe_type());
        });
    }

    void flush_open_containers()
    {
        instance_pool_->for_each_open_ctr(this->self_ptr(), [](auto ctr_id, auto ii){
            ii->flush();
        });
    }

    void dump_dictionary_blocks()
    {
      auto ii = root_map_->first_entry();
      while (is_valid_chunk(ii))
      {
        ii->dump();
        ii = ii->next_chunk();
      }
    }

    virtual void ref_block_legacy(const BlockID& block_id)
    {
        auto block = get_block_legacy(block_id);
        block->ref_block(1);
    }


    virtual void unref_block_legacy(const BlockID& block_id) {
      auto block = get_block_legacy(block_id);
      block->unref_block();
    }


    virtual SharedBlockPtr create_block_legacy(int32_t initial_size, const CtrID&)
    {
        check_updates_allowed_legacy();

        if (initial_size == -1) {
            initial_size = DEFAULT_BLOCK_SIZE;
        }

        auto id = newId();

        auto buf = allocate_system<uint8_t>(initial_size);
        memset(buf.get(), 0, initial_size);

        BlockType* p = new (buf.get()) BlockType(id);
        p->id() = detail::IDValueHolderH<BlockID>::to_id(p);
        p->snapshot_id() = uuid();

        p->set_memory_block_size(initial_size);
        p->set_references(1);

        Shared* shared = shared_pool_.construct(p->id(), p);
        shared->set_store(this);
        shared->set_mutable(true);
        shared->set_orphan(true);

        buf.release();

        return SharedBlockPtr{shared};
    }


    virtual SharedBlockPtr clone_block_legacy(const SharedBlockConstPtr& block, const CtrID&)
    {
        check_updates_allowed_legacy();

        auto new_block = this->clone_block(block.block());

        Shared* shared = shared_pool_.construct(new_block->id(), new_block.get());
        shared->set_store(this);
        shared->set_mutable(true);
        shared->set_orphan(true);

        new_block.release();

        return SharedBlockPtr{shared};
    }



    virtual BlockID newId()  {
        return BlockID{history_tree_raw_->newBlockId()};
    }

    virtual CtrID snaphsot_Id() const {
        return history_node_->snapshot_id();
    }

    // memory pool allocator
    virtual void* allocateMemory(size_t size) {
        return allocate_system<uint8_t>(size).release();
    }

    virtual void freeMemory(void* ptr) noexcept {
        free_system(ptr);
    }

    virtual BlockID get_root_id_legacy(const CtrID& name)
    {
        if (!name.is_null())
        {
            auto iter = root_map_->find(name);

            if (iter->is_found(name)) {
                return iter->current_value();
            }            
        }
        else {
            return history_node_->root_id();
        }

        return BlockID{};
    }

    virtual void set_root_legacy(const CtrID& name, const BlockID& root)
    {
        if (root.is_null())
        {
            if (!name.is_null())
            {
                auto prev_id = root_map_->remove_and_return(name);
                if (prev_id) {
                    unref_block_legacy(*prev_id);
                }
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Allocator directory removal attempted").do_throw();
            }
        }
        else {
            if (!name.is_null())
            {
                // A count, not a change of the block: the root may be another
                // snapshot's (an import, M-R12), which is immutable.
                ref_block_legacy(root);

                auto prev_id = root_map_->replace_and_return(name, root);

                if (prev_id)
                {
                    unref_block_legacy(*prev_id);
                }
            }
            else {
                auto root_id_to_remove = history_node_->update_directory_root(root);
                if (root_id_to_remove.isSet())
                {
                    unref_block_legacy(root_id_to_remove);
                }
            }
        }
    }

    virtual bool has_root_legacy(const CtrID& name)
    {
        if (MMA_UNLIKELY(!root_map_)) {
            return false;
        }

        if (!name.is_null())
        {
            auto iter = root_map_->find(name);
            return iter->is_found(name);
        }
        else {
            return history_node_->root_id().is_null();
        }
    }

    virtual CtrID createCtrName() {
        return profiles::make_random_ctr_id<Profile>();
    }


    virtual void check(const CheckResultConsumerFn& consumer)
    {
      root_map_->for_each([&](auto ctr_name, auto root_id){
        auto block = this->get_block_legacy(root_id);

        auto ctr_intf = ProfileMetadata<Profile>::local()
                ->get_container_operations(block->ctr_type_hash());

        ctr_intf->check(ctr_name, this->shared_from_this(), consumer);
      });
    }

    void check_storage(SharedBlockConstPtr block, const CheckResultConsumerFn& consumer) {}

    virtual void walk_containers(ContainerWalker<ProfileT>* walker, const char* allocator_descr = nullptr) {
        return walkContainers(walker, allocator_descr);
    }

    virtual void walkContainers(ContainerWalker<ProfileT>* walker, const char* allocator_descr = nullptr)
    {
        if (allocator_descr != nullptr)
        {
            walker->beginSnapshot(fmt::format("Snapshot-{} -- {}", history_node_->snapshot_id(), allocator_descr).data());
        }
        else {
            walker->beginSnapshot(fmt::format("Snapshot-{}", history_node_->snapshot_id()).data());
        }

        root_map_->for_each([&](auto ctr_name, auto root_id){
          auto block = this->get_block_legacy(root_id);

          auto ctr_hash   = block->ctr_type_hash();
          auto ctr_intf   = ProfileMetadata<Profile>::local()
                  ->get_container_operations(ctr_hash);

          ctr_intf->walk(ctr_name, this->shared_from_this(), walker);
        });

        walker->endSnapshot();
    }



    virtual void dump_persistent_tree() {
    }


    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> create(const TypeSignature& decl, const CtrID& ctr_id)
    {
        checkIfConainersCreationAllowed();
        return this->create_ctr_instance(decl, ctr_id);
    }

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> create(const TypeSignature& decl)
    {
        checkIfConainersCreationAllowed();
        auto ctr_id = this->createCtrName();
        return this->create_ctr_instance(decl, ctr_id);
    }

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> find(const CtrID& ctr_id)
    {
        checkIfConainersOpeneingAllowed();
        // The null ID is the root map's. Its pooled handle is the snapshot's
        // own, detached from it, and writable on an active snapshot (M-R17:
        // handed to the user, it outlived the snapshot): the user gets a
        // read-only instance of its own that keeps the snapshot.
        if (MMA_UNLIKELY(ctr_id.is_null())) {
            // An active snapshot changes its root map: a second instance
            // would read blocks its changes free.
            if (is_active()) {
                throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                    "find: the null container ID (the root map) in the active snapshot {}", uuid()));
            }
            auto root_id = get_root_id_legacy(ctr_id);
            if (!root_id.is_set()) {
                return CtrSharedPtr<CtrReferenceable<ApiProfileT>>{};
            }
            auto block = this->get_block_legacy(root_id);
            auto ctr_intf = ProfileMetadata<Profile>::local()->get_container_operations(block->ctr_type_hash());
            auto pool = std::make_shared<CtrInstancePool<ProfileT>>();
            return pool->put_new_instance(ctr_id, ctr_intf->create_ctr_instance(this->self_ptr(), block, false));
        }

        auto root_id = get_root_id_legacy(ctr_id);
        if (root_id.is_set())
        {
            auto block = this->get_block_legacy(root_id);
            return find_ctr_instance(ctr_id, block);
        }
        else {
            return CtrSharedPtr<CtrReferenceable<ApiProfileT>>{};
        }
    }

    void pack_store()
    {
        this->history_tree_raw_->pack();
    }

    virtual U8String ctr_type_name(const CtrID& name)
    {
        auto root_id = get_root_id_legacy(name);
        if (root_id.is_set())
        {
            auto block = this->get_block_legacy(root_id);

            auto ctr_intf = ProfileMetadata<Profile>::local()
                    ->get_container_operations(block->ctr_type_hash());

            return ctr_intf->ctr_type_name();
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Can't find container with name {}", name).do_throw();
        }
    }

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> from_root_id(const BlockID& root_block_id)
    {
        if (root_block_id.is_set())
        {
            auto block = this->get_block_legacy(root_block_id);

            auto ctr_intf = ProfileMetadata<Profile>::local()
                    ->get_container_operations(block->ctr_type_hash());

            CtrID ctr_id = ctr_intf->get_ctr_id(block);

            return find_ctr_instance(ctr_id, block);
        }
        else {
            return CtrSharedPtr<CtrReferenceable<ApiProfileT>>{};
        }
    }

    CtrBlockDescription<ApiProfileT> describe_block(const CtrID& block_id)
    {
        auto block = this->get_block_legacy(block_id);
        return describe_block(block);
    }

    CtrBlockDescription<ApiProfileT> describe_block(const SharedBlockPtr& block)
    {
        auto ctr_intf = ProfileMetadata<Profile>::local()
                ->get_container_operations(block->ctr_type_hash());

        return ctr_intf->describe_block1(block->id(), this->shared_from_this());
    }


protected:

    SharedPtr<SnapshotMemoryStat<ApiProfileT>> do_compute_memory_stat()
    {
        detail::BlockSet visited_blocks;

        PersistentTreeStatVisitAccumulatingConsumer vp_accum(visited_blocks);

        HistoryNode* node = this->history_node_->parent();

        while (node)
        {
//            PersistentTreeT persistent_tree(node);
//            persistent_tree.conditional_tree_traverse(vp_accum);

            node = node->parent();
        }

        SnapshotStatsCountingConsumer<SnapshotBase> consumer(visited_blocks, this);

//        persistent_tree_.conditional_tree_traverse(consumer);

        return consumer.finish();
    }

    SharedPtr<SnapshotMemoryStat<ApiProfileT>> do_compute_memory_stat(detail::BlockSet& visited_blocks)
    {
        SnapshotStatsCountingConsumer<SnapshotBase> consumer(visited_blocks, this);

//        persistent_tree_.conditional_tree_traverse(consumer);

        return consumer.finish();
    }


    UniquePtr<BlockType> clone_block(const BlockType* block)
    {
        auto new_block = allocate_block_of_size<BlockType>(block->memory_block_size());

        CopyByteBuffer(block, new_block.get(), block->memory_block_size());

        auto new_block_id = newId();
        new_block->uid() = new_block_id;
        new_block->id() = detail::IDValueHolderH<BlockID>::to_id(new_block.get());
        new_block->snapshot_id() = uuid();
        new_block->set_references(1);

        return new_block;
    }



    void* malloc(size_t size) {
        return allocate_system<uint8_t>(size).release();
    }



    void checkIfConainersOpeneingAllowed(){}

    void checkIfConainersCreationAllowed()
    {
        if (!is_active()) {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot's {} data is not active, snapshot status = {}", uuid(), (int32_t)history_node_->status()).do_throw();
    	}
    }


    void checkIfExportAllowed()
    {
    	if (history_node_->is_dropped())
    	{
            // Double checking. This shouldn't happen
            if (!history_node_->root_id().isSet()) {
                MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} has been cleared", uuid()).do_throw();
            }
    	}
    	else if (history_node_->is_active()) {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} is still active", uuid()).do_throw();
    	}
    }




    void check_updates_allowed_legacy()
    {
        if (!(history_node_->is_active() || snapshot_removal_))
        {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} is not active (the transaction has ended, or it is committed): no updates permitted", uuid()));
        }

        // W3 (docs/write-transactions.md): an active snapshot's mutations are
        // its owner's.
        if (MMA_UNLIKELY(!snapshot_removal_ && !(history_node_->owner() == store::ExecutionId::current()))) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} can't be updated from this thread or fiber: its writer runs on another one", uuid()));
        }

        if (MMA_UNLIKELY(failed_ && !snapshot_removal_)) {
            throw_error(make_error(ErrorCode::CONFLICT, "Snapshot {} has failed, only rollback is allowed: {}", uuid(), failure_));
        }
    }



    void do_drop()
    {
        snapshot_removal_ = true;

        if (history_tree_raw_->is_dump_snapshot_lifecycle()) {
            std::cout << "MEMORIA: DROP snapshot's DATA: " << history_node_->snapshot_id() << std::endl;
        }

        unref_block_legacy(history_node_->root_id());
        history_node_->reset_root_id();
    }

    virtual void releaseBlock(Shared* block) noexcept
    {
      if (block->get()->unref_block())
      {
        auto blk = block->get();

        auto blk_intf = ProfileMetadata<Profile>::local()
                ->get_block_operations(blk->ctr_type_hash(), blk->block_type_hash());

        blk_intf->for_each_child(blk, [&](const BlockID& child_id){
          this->unref_block_legacy(child_id);
        });

        ::free(blk);
      }

      shared_pool_.destroy(block);
    }

    virtual void update_block_legacy(Shared* block) {
        //make_generic_error("updateBlock is not implemented!!!").do_throw();
    }

    void clone_foreign_block(const BlockType* foreign_block)
    {
    }

    void start_no_reentry(const CtrID& ctr_id) {}
    void finish_no_reentry(const CtrID& ctr_id) noexcept {}
};

}}}
