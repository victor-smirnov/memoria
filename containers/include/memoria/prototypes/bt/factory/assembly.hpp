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

// The third stage of the B-tree container factory: the container types
// (docs/metaprogramming-design.md, "The container factory", "Parts").
//
// A container is assembled for a profile and a name type. Its context
// Ctx<Profile, Name> is what every part sees:
//
//   Ctx::profile   the profile's tag type, read with the profile queries
//   Ctx::name      the container's name type, Map<K, V>
//   Ctx::spec      its ContainerSpec (spec.hpp); ctr_param<Ctx, "key"> reads a parameter
//   Ctx::layout    the layout of its streams (layout.hpp) and the types derived from it
//   Ctx::nodes     its node types, node pointers and dispatchers
//
// The container types are
//
//   CtrCore<Ctx>       the state of a container and the interface (ICtrApi) as a base
//   ReadParts<Ctx>     CtrCore and the read parts, as one flat list of bases
//   ReadCtr<Ctx>       the read-only container: the interface adaptors over ReadParts
//   WriteParts<Ctx>    ReadCtr and the write parts, as one flat list of bases
//   WriteCtr<Ctx>      the writable container: the write adaptors over WriteParts
//
// A part is a class template over Ctx with an annotation (part_info, in
// parts_plain.hpp). Its member functions take the container as an explicit
// object parameter of a fixed type: `this const ReadCtr<Ctx>& self` in a read
// part, `this WriteCtr<Ctx>& self` in a write part. A read part therefore
// sees only what the read-only container has, also when it is called on the
// writable one, of which the read-only container is a base.
//
// The interface's virtual functions cannot be explicit object member
// functions. The adaptors (the B-tree's and one class template per
// container, named in the spec) override them and forward each one to the
// part member that implements it, by its qualified name.
//
// The parts are selected from candidate lists, the B-tree's own and the
// container's, by their annotations, the profile's `cow` slot and the
// layout's size kinds. The
// selection, the check that no two selected parts declare one member, and
// the check that every part member which implements an interface function is
// forwarded by an adaptor run on plain rows (parts_plain.hpp); each problem
// is one line of one static_assert.

#pragma once

#include <memoria/prototypes/bt/factory/layout.hpp>
#include <memoria/prototypes/bt/factory/paths.hpp>
#include <memoria/prototypes/bt/factory/parts_plain.hpp>

#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/nodes/branch_node.hpp>
#include <memoria/prototypes/bt/nodes/leaf_node.hpp>
#include <memoria/prototypes/bt/nodes/node_dispatcher.hpp>
#include <memoria/prototypes/bt/nodes/node_list_builder.hpp>
#include <memoria/prototypes/bt/nodes/tree_metadata.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_tree_path.hpp>
#include <memoria/profiles/common/common.hpp>

#include <type_traits>

#include <meta>

namespace memoria::bt {

template <typename Ctx> class ReadCtr;
template <typename Ctx> class WriteCtr;
template <typename Ctx> class BlockIterState;
template <typename Profile, typename Name> struct Layout;
template <typename Profile, typename Name> struct Ctx;

// A container parameter of the spec by name: ctr_param<Ctx, "key">.
template <typename Ctx, profiles::fixed_string Param>
using ctr_param = factory::ctr_param<typename Ctx::name, Param>;

template <typename Ctx, profiles::fixed_string Param>
constexpr auto ctr_param_value = factory::ctr_param_value<typename Ctx::name, Param>;

// The layout of container Name for Profile and the types derived from it.
template <typename Profile, typename Name>
struct Layout: factory::LayoutOf<ProfileCtrSizeT<Profile>, Name> {
    using Base = factory::LayoutOf<ProfileCtrSizeT<Profile>, Name>;
    using CtrSizeT = ProfileCtrSizeT<Profile>;

    using typename Base::LeafStreamsStructList;
    using typename Base::BranchStreamsStructList;
    using typename Base::IteratorBranchNodeEntry;
    using typename Base::LeafRangeOffsetList;
    using typename Base::LeafRangeList;
    using typename Base::BranchNodeEntry;

    static constexpr size_t Streams = static_cast<size_t>(Base::table.streams);

    using Position  = core::StaticVector<CtrSizeT, Streams>;
    using CtrSizesT = Position;

    static constexpr PackedDataTypeSize BranchSizeType = Base::table.branch_size == factory::SizeKind::fixed
                                                         ? PackedDataTypeSize::FIXED : PackedDataTypeSize::VARIABLE;
    static constexpr PackedDataTypeSize LeafSizeType = Base::table.leaf_size == factory::SizeKind::fixed
                                                       ? PackedDataTypeSize::FIXED : PackedDataTypeSize::VARIABLE;

    static constexpr LeafDataLengthType LeafDataLength = LeafSizeType == PackedDataTypeSize::FIXED
                                                         ? LeafDataLengthType::FIXED : LeafDataLengthType::VARIABLE;

    // Substream paths, looked up in the layout table.
    using Paths = factory::Paths<Layout>;

    // The branch struct that indexes the leaf struct at LeafPath.
    template <typename LeafPath>
    using BranchStructOf = meta::at<Paths::template leaf<LeafPath>.branch, typename Base::BranchStructList>;

    template <typename LeafPath>
    using TargetType = AccumType<BranchStructOf<LeafPath>>;

    template <typename LeafPath>
    static constexpr DTOrdering KeyOrderingType = KeyOrdering<BranchStructOf<LeafPath>>;

    template <int32_t SubstreamIdx>
    using LeafPathT = typename Paths::template LeafPath<SubstreamIdx>;

    template <int32_t SubstreamIdx>
    using BranchPathT = typename Paths::template BranchPath<SubstreamIdx>;

    // The data streams and, with more than one, the structure stream after
    // them (StructureStreamIdx means nothing without one).
    static constexpr int32_t DataStreams        = Base::table.data_streams;
    static constexpr bool HasStructureStream    = factory::has_structure_stream(Base::table);
    static constexpr int32_t StructureStreamIdx = DataStreams;
};

// What BranchNode and LeafNode read from their argument.
template <typename Profile_, typename Name_>
struct NodeTypes {
    using Profile   = Profile_;
    using Name      = Name_;
    using Metadata  = BalancedTreeMetadata<Profile>;
    using NodeBase  = TreeNodeBase<Metadata, ProfileBlockType<Profile>>;
    using BlockID   = ProfileBlockID<Profile>;
    using ID        = BlockID;

    using LayoutT   = Layout<Profile, Name>;

    using BranchNodeEntry           = typename LayoutT::BranchNodeEntry;
    using Position                  = typename LayoutT::Position;
    using CtrSizesT                 = Position;
    using LeafStreamsStructList     = typename LayoutT::LeafStreamsStructList;
    using BranchStreamsStructList   = typename LayoutT::BranchStreamsStructList;
    using IteratorBranchNodeEntry   = typename LayoutT::IteratorBranchNodeEntry;
    using LeafStructList            = typename LayoutT::LeafStructList;
    using BranchStructList          = typename LayoutT::BranchStructList;
};

// The nodes of a container, their pointers and dispatchers.
template <typename Ctx>
struct Nodes {
    using Profile           = typename Ctx::profile;
    using Types             = NodeTypes<Profile, typename Ctx::name>;
    using Metadata          = typename Types::Metadata;
    using BlockType         = ProfileBlockType<Profile>;
    using NodeBase          = typename Types::NodeBase;
    using TreeNodePtr       = ProfileSharedBlockPtrTF<Profile, NodeBase>;
    using TreeNodeConstPtr  = ProfileSharedBlockPtrTF<Profile, const NodeBase>;
    using TreePathT         = TreePath<TreeNodeConstPtr>;

    struct DispatcherTypes {
        using NodeTypesList = TypeList<
            ::memoria::bt::BranchNodeTypes<::memoria::bt::BranchNode>,
            ::memoria::bt::LeafNodeTypes<::memoria::bt::LeafNode>
        >;
        using DefaultBranchNodeTypesList = TypeList<::memoria::bt::TreeNodeType<::memoria::bt::BranchNode>>;
        using DefaultLeafNodeTypesList   = TypeList<::memoria::bt::TreeNodeType<::memoria::bt::LeafNode>>;
        using BranchNodeTypes   = Types;
        using LeafNodeTypes     = Types;
        using TreeNodePtr       = typename Nodes::TreeNodePtr;
        using TreeNodeConstPtr  = typename Nodes::TreeNodeConstPtr;
    };

    using Blocks = BTreeDispatchers<DispatcherTypes>;

    using BranchNode = meta::at<0, typename Blocks::BranchDTypes::List>;
    using LeafNode   = meta::at<0, typename Blocks::LeafDTypes::List>;

    using BranchType = typename BranchNode::Base;
    using LeafType   = typename LeafNode::Base;

    // The dispatchers and the nodes' sparse objects are over the read-only
    // container, which the writable one derives from.
    using CtrT = ReadCtr<Ctx>;

    using NodeDispatcher    = typename Blocks::template NodeDispatcher<CtrT>;
    using LeafDispatcher    = typename Blocks::template LeafDispatcher<CtrT>;
    using BranchDispatcher  = typename Blocks::template BranchDispatcher<CtrT>;
    using DefaultDispatcher = typename Blocks::template DefaultDispatcher<CtrT>;
    using TreeDispatcher    = typename Blocks::template TreeDispatcher<CtrT>;

    using LeafNodeSO    = typename LeafNode::template SparseObject<CtrT>;
    using BranchNodeSO  = typename BranchNode::template SparseObject<CtrT>;

    using LeafNodeExtData   = meta::to_tuple<typename LeafNodeSO::LeafSubstreamExtensionsList>;
    using BranchNodeExtData = meta::to_tuple<typename BranchNodeSO::BranchSubstreamExtensionsList>;

    using LeafNodeExtDataPkdTuple   = PackedTuple<LeafNodeExtData>;
    using BranchNodeExtDataPkdTuple = PackedTuple<BranchNodeExtData>;
    using CtrPropertiesMap          = PackedMap<Varchar, Varchar>;
    using CtrReferencesMap          = PackedMap<Varchar, ProfileCtrID<Profile>>;

    using BranchUpdateState = typename BranchNodeSO::UpdateState;

    template <typename LeafPath>
    using LeafUpdateState = typename LeafNodeSO::template UpdateState<LeafPath>;

    template <typename CtrT_, typename SubstreamPath>
    using LeafPackedStruct = typename Blocks::template LeafDispatcher<CtrT_>::Head::template PackedStruct<SubstreamPath>;
};

// The context of a container: what every part sees.
template <typename Profile, typename Name>
struct Ctx {
    static_assert(profiles::is_profile<Profile>, profiles::detail::profile_entry<Profile>::error);

    using profile = Profile;
    using name    = Name;
    static constexpr const factory::ContainerSpec& spec = factory::ctr_spec<Name>;
    using layout  = Layout<Profile, Name>;
    using nodes   = Nodes<Ctx>;
};

// The types of a container's nodes and sizes, the base of the chunks' ChunkTypes
// (the name is from the shuttles, which rides replaced).
template <typename Ctx>
struct ShuttleTypes {
    using Profile   = typename Ctx::profile;
    using CtrSizeT  = ProfileCtrSizeT<Profile>;
    using Position  = typename Ctx::layout::Position;
    using CtrSizesT = Position;

    using LeafStreamsStructList     = typename Ctx::layout::LeafStreamsStructList;
    using BranchStreamsStructList   = typename Ctx::layout::BranchStreamsStructList;
    using IteratorBranchNodeEntry   = typename Ctx::layout::IteratorBranchNodeEntry;

    template <typename LeafPath>
    using TargetType = typename Ctx::layout::template TargetType<LeafPath>;

    template <typename LeafPath>
    static constexpr DTOrdering KeyOrderingType = Ctx::layout::template KeyOrderingType<LeafPath>;

    using TreeNodePtr       = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr  = typename Ctx::nodes::TreeNodeConstPtr;
    using TreePathT         = typename Ctx::nodes::TreePathT;

    using BranchNodeSOType  = typename Ctx::nodes::BranchNodeSO;
    using LeafNodeSOType    = typename Ctx::nodes::LeafNodeSO;
    using CtrType           = ReadCtr<Ctx>;
    using IteratorState     = BlockIterState<Ctx>;
};

// What the chunk iterators (MapChunkImpl and the others) read from theirs.
template <typename Ctx>
struct ChunkTypes: ShuttleTypes<Ctx> {
    using ShuttleTypes       = bt::ShuttleTypes<Ctx>;
    using BlockIterState     = bt::BlockIterState<Ctx>;
    using ContainerTypeName  = typename Ctx::name;

    // The free layout (Multimap).
    static constexpr int32_t DataStreams        = Ctx::layout::DataStreams;
    static constexpr int32_t StructureStreamIdx = Ctx::layout::StructureStreamIdx;
};

// The state of a container, and its interface as a base.
template <typename Ctx>
class CtrCore:
        public ICtrApi<typename Ctx::name, ApiProfile<typename Ctx::profile>>,
        public CtrSharedFromThis<ReadCtr<Ctx>>
{
public:
    // The context, for code that has the container type only (the batch
    // input providers, the prefix caches).
    using Context           = Ctx;

    using Profile           = typename Ctx::profile;
    using ProfileT          = Profile;
    using ApiProfileT       = ApiProfile<Profile>;
    using ContainerTypeName = typename Ctx::name;
    using Name              = ContainerTypeName;
    using Interface         = ICtrApi<Name, ApiProfileT>;

    using ROAllocator           = ProfileStoreType<Profile>;
    using ROAllocatorPtr        = SnpSharedPtr<ROAllocator>;
    using BlockID               = typename ROAllocator::BlockID;
    using BlockType             = typename ROAllocator::BlockType;
    using CtrID                 = typename ROAllocator::CtrID;
    using SharedBlockPtr        = typename ROAllocator::SharedBlockPtr;
    using SharedBlockConstPtr   = typename ROAllocator::SharedBlockConstPtr;

    using MyType                = ReadCtr<Ctx>;
    using BlockIteratorState    = BlockIterState<Ctx>;
    using BlockIteratorStatePtr = IterSharedPtr<BlockIteratorState>;

    using TreePathT = typename Ctx::nodes::TreePathT;

    static constexpr uint64_t CONTAINER_HASH = TypeHashV<Name>;

    // The packed structs of a root node's metadata block.
    static constexpr int32_t METADATA_IDX        = 0;
    static constexpr int32_t BRANCH_EXT_DATA_IDX = 1;
    static constexpr int32_t LEAF_EXT_DATA_IDX   = 2;
    static constexpr int32_t CTR_PROPERTIES_IDX  = 3;
    static constexpr int32_t CTR_REFERENCES_IDX  = 4;

    // The state. Public: the parts are sibling bases and reach it through
    // their container parameter.
    BlockID root_{};
    PairPtr pair_;
    ROAllocatorPtr store_holder_;
    ROAllocator* allocator_{};
    CtrID name_{};

    // The root node as ctr_get_root_node() last read and checked it: a ride
    // from the root takes it without a store lookup. Kept while the root
    // stays (set_root() and set_root_id() drop it) and only while the
    // container holds its store (a handle is the store's: after the store
    // holder, so released before it).
    mutable typename Ctx::nodes::TreeNodeConstPtr root_node_{};

    mutable typename Ctx::nodes::LeafNodeExtData leaf_node_ext_data_{};
    mutable typename Ctx::nodes::BranchNodeExtData branch_node_ext_data_{};

    typename Ctx::nodes::NodeDispatcher node_dispatcher_;
    typename Ctx::nodes::LeafDispatcher leaf_dispatcher_;
    typename Ctx::nodes::BranchDispatcher branch_dispatcher_;
    typename Ctx::nodes::DefaultDispatcher default_dispatcher_;
    typename Ctx::nodes::TreeDispatcher tree_dispatcher_;

    CtrCore() noexcept = default;
    CtrCore(const CtrCore&) = delete;
    CtrCore(CtrCore&&) = delete;

    virtual ~CtrCore() noexcept = default;

    ROAllocator& store() const noexcept {
        return *allocator_;
    }

    const CtrID& name() const noexcept override {
        return name_;
    }

    const CtrID& master_name() const noexcept {
        return name_;
    }

    const std::type_info& api_type_info() const noexcept override {
        return typeid(Interface);
    }

    CtrSharedPtr<CtrReferenceable<ApiProfileT>> shared_self() noexcept override {
        return this->shared_from_this();
    }

    bool is_castable_to(uint64_t type_code) const noexcept override {
        return CONTAINER_HASH == type_code;
    }

    uint64_t type_hash() noexcept override {
        return CONTAINER_HASH;
    }

    U8String describe_type() const noexcept override {
        return TypeNameFactory<ContainerTypeName>::name().to_u8();
    }

    U8String describe_datatype() const noexcept override {
        return make_datatype_signature<ContainerTypeName>().name();
    }

    // Mutations of this container object: the count, and whether one runs
    // (ctr_mutate_as()). A user function the container calls mid-operation
    // (with_value()'s, a batch's producer) that changes the container is
    // refused (CONFLICT): its iterators and the half-built tree went stale.
    uint64_t mutations_{};
    // Set by a read that calls a user function over the container's leaves
    // too (Multimap<RowId>::scan()): mutable.
    mutable bool mutating_{};

    Expected<void> set_root(const BlockID& root)
    {
        root_ = root;
        root_node_ = {};
        return store().setRoot(master_name(), root);
    }

    void set_root_id(const BlockID& root) noexcept {
        root_ = root;
        root_node_ = {};
    }

    const BlockID& root() const noexcept {
        return root_;
    }

    static uint64_t hash() noexcept {
        return CONTAINER_HASH;
    }

    // The read-only container writes nothing.
    void flush() override {}

    // Write operations that an iterator over the read-only container type
    // may need on a writable container (AllocationMap's chunk updates its
    // leaf in place). The writable container's adaptor (bt::WriteApi)
    // overrides them; the read-only container refuses.
    virtual Expected<void> writable_update_path(TreePathT& path, size_t level) {
        return make_error(ErrorCode::UNSUPPORTED, "Container {} is read-only", name_);
    }

    virtual Expected<void> writable_cow_clone_path(TreePathT& path, size_t level) {
        return make_error(ErrorCode::UNSUPPORTED, "Container {} is read-only", name_);
    }

    template <typename IteratorStateT>
    IterSharedPtr<IteratorStateT> make_block_iterator_state(std::type_identity<IteratorStateT> = std::type_identity<BlockIteratorState>{}) const
    {
        static_assert(
            std::is_base_of_v<BlockIteratorState, IteratorStateT>,
            "State iterators must derive from container's BlockIteratorState"
        );

        auto state = get_reusable_shared_instance<IteratorStateT>(store().object_pools());
        state->iter_initialize(this->shared_from_this());
        return state;
    }

    void internal_detouch_from_store() noexcept override {
        root_node_ = {};
        store_holder_.reset();
    }

    void internal_attach_to_store(SnpSharedPtr<IStoreApiBase<ApiProfileT>> store) noexcept override {
        store_holder_ = memoria_static_pointer_cast<ROAllocator>(store);
        allocator_ = store_holder_.get();
    }

    void internal_configure_shared_from_this(SharedPtrHolder* holder) noexcept override
    {
        // Called on a constructed container, so `this` is a ReadCtr.
        pool::detail::SharedFromThisHelper<MyType>::initialize(static_cast<MyType*>(this), holder);
    }

    void attach_store(const ROAllocatorPtr& store) noexcept {
        store_holder_ = store;
        allocator_ = store.get();
    }

    void attach_store(ROAllocator* store) noexcept {
        allocator_ = store;
    }

    // The registration of the container type in the profile's metadata.

    struct CtrInstanceFactoryImpl: public CtrInstanceFactory<ProfileT> {

        using RWCtrT = RWSharedCtr<ContainerTypeName, ROAllocator, ProfileT>;
        using CtrReferenceableUPtrT = std::unique_ptr<CtrReferenceable<ApiProfile<ProfileT>>>;

        virtual CtrReferenceableUPtrT create_ctr_instance(
                const ROAllocatorPtr& allocator,
                const CtrID& ctr_id,
                const TypeSignature& type_decl,
                bool writable
        ) const {
            std::any obj = value_or_throw(get_type_reflection(type_decl))->create_cxx_instance(type_decl);

            if (writable) {
                return std::make_unique<RWCtrT>(
                    allocator, ctr_id, *std::any_cast<ContainerTypeName>(&obj)
                );
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Can't create containers in read-only snapshots").do_throw();
            }
        }
    };

    struct CtrInterfaceImpl: public ContainerOperations<ProfileT> {

        using CIBase = ContainerOperations<ProfileT>;
        using typename CIBase::BlockCallbackFn;

        using CtrT   = SharedCtr<ContainerTypeName, ROAllocator, ProfileT>;
        using RWCtrT = RWSharedCtr<ContainerTypeName, ROAllocator, ProfileT>;

        using CtrReferenceablePtrT  = CtrSharedPtr<CtrReferenceable<ApiProfile<ProfileT>>>;
        using CtrReferenceableUPtrT = std::unique_ptr<CtrReferenceable<ApiProfile<ProfileT>>>;

        virtual U8String data_type_decl_signature() const {
            return make_datatype_signature<ContainerTypeName>().name();
        }

        virtual U8String ctr_name() const {
            return TypeNameFactory<Name>::name();
        }

        void with_ctr(const CtrID& ctr_id, const ROAllocatorPtr& allocator, std::function<void (MyType&)> fn) const
        {
            auto ctr_ref = allocator->find(ctr_id);
            if (ctr_ref) {
                auto ctr_ptr = memoria_static_pointer_cast<MyType>(ctr_ref);
                return fn(*ctr_ptr.get());
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("No container is found for id {}", ctr_id).do_throw();
            }
        }

        virtual void check(const CtrID& ctr_id, ROAllocatorPtr allocator, const CheckResultConsumerFn& consumer) const
        {
            with_ctr(ctr_id, allocator, [&](MyType& ctr) {
                ctr.check(consumer);
            });
        }

        virtual void walk(const CtrID& ctr_id, ROAllocatorPtr allocator, ContainerWalker<ProfileT>* walker) const
        {
            return with_ctr(ctr_id, allocator, [&](MyType& ctr) {
                value_or_throw(ctr.ctr_walk_tree(walker));
            });
        }

        virtual U8String ctr_type_name() const {
            return TypeNameFactory<ContainerTypeName>::name();
        }

        class CtrNodesWalkerAdapter: public ContainerWalkerBase<ProfileT> {
            BlockCallbackFn consumer_;
        public:
            CtrNodesWalkerAdapter(BlockCallbackFn consumer): consumer_(consumer) {}

            // Every node of the tree, root, branches and leaves (the
            // walker's signatures: `override` keeps them so).
            void beginRoot(const BlockType* block) override {
                ctr_begin_node(block);
            }

            void ctr_begin_node(const BlockType* block) override {
                consumer_(block->uid(), block->id(), block);
            }

            void rootLeaf(const BlockType* block) override {
                ctr_begin_node(block);
            }

            void leaf(const BlockType* block) override {
                ctr_begin_node(block);
            }
        };

        virtual void for_each_ctr_node(const CtrID& ctr_id, ROAllocatorPtr allocator, BlockCallbackFn consumer) const
        {
            CtrNodesWalkerAdapter walker(consumer);
            return with_ctr(ctr_id, allocator, [&](MyType& ctr) {
                value_or_throw(ctr.ctr_walk_tree(&walker));
            });
        }

        virtual CtrID get_ctr_id(const SharedBlockConstPtr& root_block) const {
            return MyType::ctr_get_model_name(root_block);
        }

        virtual CtrReferenceablePtrT create_ctr_instance(
            const SharedBlockConstPtr& root_block,
            ROAllocator* allocator,
            bool writable
        ) const
        {
            if (writable) {
                return allocate_shared<RWCtrT>(allocator->object_pools(), allocator, root_block);
            }
            else {
                return allocate_shared<CtrT>(allocator->object_pools(), allocator, root_block);
            }
        }

        virtual CtrReferenceableUPtrT create_ctr_instance(
                const ROAllocatorPtr& allocator,
                SharedBlockConstPtr root,
                bool writable
        ) const {
            if (writable) {
                return std::make_unique<RWCtrT>(allocator, root);
            }
            else {
                return std::make_unique<CtrT>(allocator, root);
            }
        }

        virtual CtrID clone_ctr(const CtrID& ctr_id, const CtrID& new_ctr_id, ROAllocatorPtr allocator) const
        {
            throw_error(make_error(ErrorCode::UNSUPPORTED, "container {}: clone_ctr() is not supported for its type", ctr_id));
        }

        virtual CtrBlockDescription<ApiProfile<ProfileT>> describe_block1(const BlockID& block_id, ROAllocatorPtr allocator) const {
            return MyType::describe_block(block_id, allocator.get());
        }
    };

    static ContainerOperationsPtr<ProfileT> getContainerOperations()
    {
        static auto container_operations_ptr = metadata_make_shared<CtrInterfaceImpl>();
        return container_operations_ptr;
    }

    static ContainerInstanceFactoryPtr<ProfileT> getContainerFactories()
    {
        static auto container_factories_ptr = metadata_make_shared<CtrInstanceFactoryImpl>();
        return container_factories_ptr;
    }

    struct NodesInit {
        NodesInit(ContainerOperationsPtr<ProfileT> ctr_ops, ContainerInstanceFactoryPtr<ProfileT> ctr_factory)
        {
            ProfileMetadataStore<ProfileT>::global().add_container_factories(
                make_datatype_signature<ContainerTypeName>().name(),
                std::move(ctr_factory)
            );

            ProfileMetadataStore<ProfileT>::global().add_container_operations(
                static_cast<uint64_t>(CONTAINER_HASH),
                std::move(ctr_ops)
            );

            std::vector<BlockOperationsPtr<ProfileT>> list;
            Ctx::nodes::NodeDispatcher::build_metadata_list(list);

            for (auto& ptr: list) {
                ProfileMetadataStore<ProfileT>::global().add_block_operations(
                    static_cast<uint64_t>(CONTAINER_HASH),
                    std::move(ptr)
                );
            }
        }
    };

    static void init_profile_metadata() {
        static NodesInit nodes_init(getContainerOperations(), getContainerFactories());
    }
};

// A flat list of bases.
template <typename... Bases>
struct Flat: Bases... {};

}

namespace memoria::bt::factory {

// A candidate part and the list it is on.
struct PartRef {
    info part;              // a class template over Ctx
    const char* origin;
};

// The B-tree's candidate parts, `parts`. Defined in bt_factory.hpp.
template <typename Ctx>
struct TreeParts;

consteval std::string qualified_name(info r)
{
    return template_name(std::meta::is_class_template(r) ? r :
                         std::meta::has_template_arguments(r) ? std::meta::template_of(r) : r);
}

consteval std::optional<part_info> annotation_of(info part)
{
    for (info a: std::meta::annotations_of(part)) {
        if (std::meta::remove_const(std::meta::type_of(a)) == ^^part_info) {
            return std::meta::extract<part_info>(a);
        }
    }
    return std::nullopt;
}

// The candidates for a container, as reflections and as plain rows.
struct Candidates {
    std::span<const info> types;        // the parts applied to Ctx
    std::span<const PartIn> rows;
    std::span<const char* const> problems;
};

consteval Candidates candidates(info ctx, const ContainerSpec& spec, std::span<const PartRef> base)
{
    std::vector<info> types;
    std::vector<PartIn> rows;
    std::vector<bool> overrides;
    std::vector<const char*> problems;
    const std::string ctr = display(spec.name);

    auto add_part = [&](info tmpl, std::string_view origin) {
        info t = std::meta::substitute(tmpl, {ctx});
        auto ann = annotation_of(t);
        std::string name = qualified_name(tmpl);
        if (!ann) {
            problems.push_back(std::define_static_string(cat(ctr, ": part ", name, " has no bt::part_info annotation")));
            return;
        }
        types.push_back(t);
        overrides.push_back(ann->overrides);
        rows.push_back(PartIn{std::define_static_string(name), std::define_static_string(origin), ann->access, ann->when, -1});
    };

    for (const PartRef& p: base) add_part(p.part, p.origin);
    for (info p: spec.parts) add_part(p, ctr);

    // An overriding part derives from the candidate it overrides.
    for (std::size_t i = 0; i < types.size(); i++)
    {
        if (!overrides[i]) continue;
        for (info b: std::meta::bases_of(types[i], std::meta::access_context::unchecked())) {
            info bt = std::meta::dealias(std::meta::type_of(b));
            for (std::size_t j = 0; j < types.size(); j++) {
                if (j != i && types[j] == bt) rows[i].overrides = static_cast<int>(j);
            }
        }
        if (rows[i].overrides < 0) {
            problems.push_back(std::define_static_string(cat(ctr, ": part ", rows[i].name,
                " is annotated as an override, but derives from no candidate part")));
        }
    }

    return Candidates{std::define_static_array(types), std::define_static_array(rows), std::define_static_array(problems)};
}

// Operators and conversion functions have no identifier.
consteval bool is_special_member(info m)
{
    return std::meta::is_constructor(m) || std::meta::is_destructor(m);
}

// The names of the member functions, function templates and data members a
// class declares itself (not its bases'), each once.
consteval std::vector<const char*> member_names(info cls)
{
    std::vector<const char*> out;
    std::vector<std::string_view> seen;
    for (info m: std::meta::members_of(cls, std::meta::access_context::unchecked()))
    {
        bool fn = std::meta::is_function(m) || std::meta::is_function_template(m);
        if (!fn && !std::meta::is_nonstatic_data_member(m)) continue;
        if (fn && std::meta::is_function(m) && is_special_member(m)) continue;
        if (!std::meta::has_identifier(m)) continue;
        std::string_view id = std::meta::identifier_of(m);
        bool dup = false;
        for (std::string_view s: seen) {
            if (s == id) dup = true;
        }
        if (dup) continue;
        seen.push_back(id);
        out.push_back(std::define_static_string(id));
    }
    return out;
}

consteval std::vector<MemberIn> member_rows(std::span<const info> types)
{
    std::vector<MemberIn> out;
    for (std::size_t i = 0; i < types.size(); i++) {
        for (const char* n: member_names(types[i])) {
            out.push_back(MemberIn{static_cast<int>(i), n});
        }
    }
    return out;
}

// The names of the virtual functions of a class and its bases.
consteval void virtual_names(info cls, std::vector<const char*>& out)
{
    for (info m: std::meta::members_of(cls, std::meta::access_context::unchecked())) {
        if (std::meta::is_function(m) && std::meta::is_virtual(m) && std::meta::has_identifier(m) && !std::meta::is_destructor(m)) {
            std::string_view id = std::meta::identifier_of(m);
            bool dup = false;
            for (const char* o: out) {
                if (std::string_view(o) == id) dup = true;
            }
            if (!dup) out.push_back(std::define_static_string(id));
        }
    }
    for (info b: std::meta::bases_of(cls, std::meta::access_context::unchecked())) {
        virtual_names(std::meta::type_of(b), out);
    }
}

consteval std::vector<const char*> virtual_names(info cls)
{
    std::vector<const char*> out;
    virtual_names(cls, out);
    return out;
}

// The names declared by a chain of adaptors, from `top` down to (without) `bottom`.
consteval std::vector<const char*> adaptor_names(info top, info bottom)
{
    std::vector<const char*> out;
    info cls = top;
    while (cls != bottom)
    {
        for (const char* n: member_names(cls)) out.push_back(n);
        auto bases = std::meta::bases_of(cls, std::meta::access_context::unchecked());
        if (bases.size() != 1) break;
        cls = std::meta::dealias(std::meta::type_of(bases[0]));
    }
    return out;
}

consteval std::vector<int> selected_union(std::span<const int> a, std::span<const int> b)
{
    std::vector<int> out(a.begin(), a.end());
    for (int x: b) out.push_back(x);
    return out;
}

consteval info flat_of(info first, std::span<const info> types, std::span<const int> selected)
{
    std::vector<info> args{first};
    for (int i: selected) args.push_back(types[i]);
    return std::meta::substitute(^^bt::Flat, args);
}

consteval std::string_view joined(const std::vector<std::string>& lines) {
    return static_string(problems_text(lines));
}

consteval std::string_view joined(std::span<const char* const> lines)
{
    std::vector<std::string> v;
    for (const char* l: lines) v.push_back(cat(l));
    return static_string(problems_text(v));
}

}

namespace memoria::bt {

template <typename Ctx, typename Base> struct ReadApi;
template <typename Ctx, typename Base> struct WriteApi;
template <typename Ctx> struct ReadParts;
template <typename Ctx> struct WriteParts;

}

namespace memoria::bt::factory {

// The assembly of the container with context Ctx: the candidates, the
// selection, the checks and the types of the layers. Computed once per Ctx.
template <typename Ctx>
struct Assembly {
    static constexpr const ContainerSpec& spec = Ctx::spec;
    static constexpr std::string_view ctr = static_string(display(spec.name));

    static constexpr Candidates cand = candidates(^^Ctx, spec, TreeParts<Ctx>::parts);

    // The plain rows, readable at run time (cand also holds reflections).
    static constexpr std::span<const PartIn> rows = cand.rows;

    static constexpr Selection selection{
        profiles::profile_value<typename Ctx::profile, "cow">,
        Ctx::layout::table.branch_size,
        Ctx::layout::table.leaf_size
    };

    static constexpr auto read_selected  = std::define_static_array(select_parts(cand.rows, Access::read, selection));
    static constexpr auto write_selected = std::define_static_array(select_parts(cand.rows, Access::write, selection));
    static constexpr auto all_selected   = std::define_static_array(selected_union(read_selected, write_selected));

    static constexpr auto members = std::define_static_array(member_rows(cand.types));

    static constexpr info read_flat = flat_of(^^CtrCore<Ctx>, cand.types, read_selected);
    static constexpr info write_flat = flat_of(^^ReadCtr<Ctx>, cand.types, write_selected);

    static constexpr info read_common  = std::meta::substitute(^^bt::ReadApi, {^^Ctx, ^^ReadParts<Ctx>});
    static constexpr info write_common = std::meta::substitute(^^bt::WriteApi, {^^Ctx, ^^WriteParts<Ctx>});

    static constexpr info read_api = spec.read_api != info{}
        ? std::meta::substitute(spec.read_api, {^^Ctx, read_common}) : read_common;
    static constexpr info write_api = spec.write_api != info{}
        ? std::meta::substitute(spec.write_api, {^^Ctx, write_common}) : write_common;

    static constexpr std::string_view candidate_problems = joined(cand.problems);
    static constexpr std::string_view override_problems_text = static_string(
        problems_text(override_problems(ctr, cand.rows, selection)));
};

// The checks of the layers. They read the members of the parts, and
// members_of deduces the return types of member functions declared auto, which
// instantiates their bodies; so they run where the container is complete:
// in the classes the stores instantiate (SharedCtr and RWSharedCtr,
// core/container/ctr_impl.hpp), through ReadChecks and WriteChecks.
template <typename Ctx>
consteval std::string_view read_problems()
{
    using A = Assembly<Ctx>;
    auto adaptors = adaptor_names(A::read_api, ^^ReadParts<Ctx>);
    auto iface = virtual_names(^^typename CtrCore<Ctx>::Interface);
    std::vector<std::string> out = duplicate_members(A::ctr, A::cand.rows, A::members, A::read_selected, adaptors);
    for (auto& s: unforwarded_members(A::ctr, A::cand.rows, A::members, A::read_selected, iface, adaptors)) out.push_back(s);
    return joined(out);
}

template <typename Ctx>
consteval std::string_view write_problems()
{
    using A = Assembly<Ctx>;
    auto adaptors = adaptor_names(A::write_api, ^^WriteParts<Ctx>);
    auto read_adaptors = adaptor_names(A::read_api, ^^ReadParts<Ctx>);
    for (const char* n: read_adaptors) adaptors.push_back(n);
    auto iface = virtual_names(^^typename CtrCore<Ctx>::Interface);
    std::vector<std::string> out = duplicate_members(A::ctr, A::cand.rows, A::members, A::all_selected, adaptors, true);
    for (auto& s: unforwarded_members(A::ctr, A::cand.rows, A::members, A::write_selected, iface, adaptors)) out.push_back(s);
    return joined(out);
}

}

namespace memoria::bt {

// CtrCore and the read parts.
template <typename Ctx>
struct ReadParts: [: factory::Assembly<Ctx>::read_flat :] {
    static_assert(factory::Assembly<Ctx>::candidate_problems.empty(), factory::Assembly<Ctx>::candidate_problems);
    static_assert(factory::Assembly<Ctx>::override_problems_text.empty(), factory::Assembly<Ctx>::override_problems_text);
};

// The read-only container.
template <typename Ctx>
class ReadCtr: public [: factory::Assembly<Ctx>::read_api :] {
public:
    using ROAllocator           = ProfileStoreType<typename Ctx::profile>;
    using SharedBlockConstPtr   = ProfileSharedBlockConstPtr<typename Ctx::profile>;

    // An existing container.
    ReadCtr(const SnpSharedPtr<ROAllocator>& allocator, const SharedBlockConstPtr& root_block)
    {
        this->attach_store(allocator);
        this->name_ = this->do_init_ctr(root_block);
    }

    // An existing container, for the store's own use: no reference to the store.
    ReadCtr(ROAllocator* allocator, const SharedBlockConstPtr& root_block)
    {
        this->attach_store(allocator);
        this->name_ = this->do_init_ctr(root_block);
    }

    ReadCtr(const ReadCtr&) = delete;
    ReadCtr(ReadCtr&&) = delete;

protected:
    // For the writable container, which initializes itself.
    ReadCtr() noexcept = default;
};

// The read-only container and the write parts.
template <typename Ctx>
struct WriteParts: [: factory::Assembly<Ctx>::write_flat :] {};

// The writable container.
template <typename Ctx>
class WriteCtr: public [: factory::Assembly<Ctx>::write_api :] {
public:
    using ROAllocator           = ProfileStoreType<typename Ctx::profile>;
    using SharedBlockConstPtr   = ProfileSharedBlockConstPtr<typename Ctx::profile>;
    using CtrID                 = ProfileCtrID<typename Ctx::profile>;
    using ContainerTypeName     = typename Ctx::name;

    // A new container.
    WriteCtr(const SnpSharedPtr<ROAllocator>& allocator, const CtrID& ctr_id, const ContainerTypeName& ctr_type_name)
    {
        this->attach_store(allocator);
        this->name_ = ctr_id;
        this->do_create_ctr(ctr_id, ctr_type_name);
    }

    // An existing container.
    WriteCtr(const SnpSharedPtr<ROAllocator>& allocator, const SharedBlockConstPtr& root_block)
    {
        this->attach_store(allocator);
        this->name_ = this->do_init_ctr(root_block);
    }

    // An existing container, for the store's own use.
    WriteCtr(ROAllocator* allocator, const SharedBlockConstPtr& root_block)
    {
        this->attach_store(allocator);
        this->name_ = this->do_init_ctr(root_block);
    }

    WriteCtr(const WriteCtr&) = delete;
    WriteCtr(WriteCtr&&) = delete;
};

}

namespace memoria::bt {

// The checks of a complete read-only, and of a complete writable container.
template <typename Ctx>
struct ReadChecks {
    static constexpr std::string_view problems = factory::read_problems<Ctx>();
    static_assert(problems.empty(), problems);
};

template <typename Ctx>
struct WriteChecks: ReadChecks<Ctx> {
    static constexpr std::string_view problems = factory::write_problems<Ctx>();
    static_assert(problems.empty(), problems);
};

}

namespace memoria::bt::factory {

// The adaptor classes of a layer, from the top down, by name.
consteval std::string adaptor_chain(info top, info bottom)
{
    std::string out;
    info cls = top;
    while (cls != bottom)
    {
        if (!out.empty()) add(out, " over ");
        add(out, qualified_name(cls));
        auto bases = std::meta::bases_of(cls, std::meta::access_context::unchecked());
        if (bases.size() != 1) break;
        cls = std::meta::dealias(std::meta::type_of(bases[0]));
    }
    return out;
}

template <typename Ctx>
consteval std::string_view describe_ctr()
{
    using A = Assembly<Ctx>;
    using L = typename Ctx::layout;
    using N = typename Ctx::nodes;
    const ContainerSpec& spec = Ctx::spec;

    std::string out = cat(display(spec.name), " for ", profiles::profile_name<typename Ctx::profile>, "\n");

    add(out, "  spec: ");
    add(out, cat(num(L::DataStreams), " data stream", L::DataStreams == 1 ? "" : "s", L::HasStructureStream ? " and the structure stream" : ""));
    for (std::size_t i = 0; i < spec.params.size(); i++) {
        add(out, cat(i ? ", " : "; parameters ", spec.params[i].name, " = ", display(spec.params[i].value)));
    }
    add(out, "\n  layout:\n");
    std::string table = layout_text(L::in, plain_of(L::table), L::table.branch_names);
    for (std::size_t i = 0; i < table.size(); i++) {
        if (i == 0 || table[i - 1] == '\n') add(out, "  ");
        out.push_back(table[i]);
    }
    add(out, cat("    branch structs ", to_string(L::table.branch_size), ", leaf structs ", to_string(L::table.leaf_size), "\n"));

    add(out, cat("  nodes:\n    branch ", display(std::meta::dealias(^^typename N::BranchType)), ", sizeof ", num(sizeof(typename N::BranchType)),
                 "\n    leaf   ", display(std::meta::dealias(^^typename N::LeafType)), ", sizeof ", num(sizeof(typename N::LeafType)), "\n"));

    std::string rp = parts_text(A::cand.rows, A::read_selected);
    std::string wp = parts_text(A::cand.rows, A::write_selected);
    add(out, "  read parts:\n");
    for (std::size_t i = 0; i < rp.size(); i++) {
        if (i == 0 || rp[i - 1] == '\n') add(out, "  ");
        out.push_back(rp[i]);
    }
    add(out, "  write parts:\n");
    for (std::size_t i = 0; i < wp.size(); i++) {
        if (i == 0 || wp[i - 1] == '\n') add(out, "  ");
        out.push_back(wp[i]);
    }
    add(out, cat("  read adaptors: ", adaptor_chain(A::read_api, ^^ReadParts<Ctx>), "\n"));
    add(out, cat("  write adaptors: ", adaptor_chain(A::write_api, ^^WriteParts<Ctx>), "\n"));
    return static_string(out);
}

}

namespace memoria::bt {

// What the factory made of a container for a profile: the spec, the layout
// table with the branch structs, the node types, the parts with where each
// came from and why it was selected, and the adaptors. The containers'
// texts are in tests/golden/describe.txt.
template <typename Profile, typename Name>
constexpr std::string_view describe = factory::describe_ctr<Ctx<Profile, Name>>();

}

