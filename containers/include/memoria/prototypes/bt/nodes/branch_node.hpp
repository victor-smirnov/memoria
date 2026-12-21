
// Copyright 2011 Victor Smirnov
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
#include <memoria/core/reflection/typehash.hpp>
#include <memoria/core/meta/list.hpp>
#include <memoria/core/tools/reflection.hpp>
#include <memoria/core/tools/bitmap.hpp>

#include <memoria/core/types.hpp>
#include <memoria/core/packed/tools/packed_allocator.hpp>
#include <memoria/core/packed/tools/packed_dispatcher.hpp>
#include <memoria/core/packed/tools/packed_tools.hpp>

#include <memoria/prototypes/bt/tools/bt_tools.hpp>
#include <memoria/prototypes/bt/bt_names.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_core.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_index_range.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_streamdescr_factory.hpp>

#include <memoria/prototypes/bt/factory/paths.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_substreamgroup_dispatcher.hpp>
#include <memoria/core/tools/uuid.hpp>

#include <memoria/prototypes/bt/nodes/branch_node_so.hpp>

#include <memoria/core/packed/tools/packed_allocator_types.hpp>

#include <memoria/core/packed/misc/packed_tuple.hpp>
#include <memoria/core/packed/misc/packed_map.hpp>

#include <memoria/core/memory/ptr_cast.hpp>
#include <memoria/core/tools/generic_error.hpp>

#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>


#include <type_traits>

namespace memoria {
namespace bt {

template <
        template <typename> class,
        typename
>
class NodePageAdaptor;



template <typename Metadata, typename Header_>
class TreeNodeBase {
public:
    static const uint32_t VERSION = 1;
    using Header = Header_;

    using BlockID = typename Header::BlockID;
    using BlockGUID = typename Header::BlockID;


    static_assert(IsPackedStructV<Metadata>, "TreeNodeBase: Metadata must satisfy IsPackedStructV<>");
    static_assert(IsPackedStructV<Header>,   "TreeNodeBase: Header must satisfy IsPackedStructV<>");
    static_assert(IsPackedStructV<BlockID>,  "TreeNodeBase: ID must satisfy IsPackedStructV<>");
    static_assert(IsPackedStructV<BlockGUID>,  "TreeNodeBase: GUID must satisfy IsPackedStructV<>");

    enum {
            METADATA = 0,
            BRANCH_TYPES = 1,
            LEAF_TYPES = 2,
            CTR_PROPERTIES = 3,
            CTR_REFERENCES = 4,
            MAX_METADATA_NUM
    };

    static const size_t StreamsStart = MAX_METADATA_NUM;

private:
    Header header_;

    int32_t root_;
    int32_t leaf_;
    int32_t level_;

    BlockID next_leaf_id_;

    PackedAllocator allocator_;

    static_assert(
        std::is_standard_layout_v<PackedAllocator> &&
        std::is_trivially_default_constructible_v<PackedAllocator> && std::is_trivially_copyable_v<PackedAllocator>,
        "PackedAllocator must be a POD tpye");

public:



    using MyType = TreeNodeBase<Metadata, Header>;

    TreeNodeBase()  = default;

    Header& header()  {return header_;}
    const Header& header() const  {return header_;}

    const Header* as_header() const  {return &header_;}

    BlockID& id()  {return header_.id();}
    const BlockID& id() const  {return header_.id();}

    BlockGUID& uid()  {return header_.uid();}
    const BlockGUID& uid() const  {return header_.uid();}


    uint64_t block_type_hash() const  {
        return header_.block_type_hash();
    }

    int32_t used_memory_block_size() const  {
        return header_.memory_block_size() - allocator()->free_space();
    }

    inline bool is_root() const  {
        return root_;
    }

    void set_root(bool root)  {
        root_ = root;
    }

    inline bool is_leaf() const  {
        return leaf_;
    }

    void set_leaf(bool leaf)  {
        leaf_ = leaf;
    }

    const int32_t& level() const
    {
        return level_;
    }

    int32_t& level()
    {
        return level_;
    }

    const BlockID& next_leaf_id() const  {
        return next_leaf_id_;
    }

    BlockID& next_leaf_id()  {
        return next_leaf_id_;
    }

    PackedAllocator* allocator()  {
        return &allocator_;
    }

    const PackedAllocator* allocator() const  {
        return &allocator_;
    }

    psize_t root_metadata_size() const
    {
        const PackedAllocator* alloc = allocator();

        psize_t size{};

        for (size_t c = 0; c < StreamsStart; c++) {
            size += alloc->element_size(c);
        }

        return size;
    }

    bool has_root_metadata() const
    {
        return root_metadata_size() > 0;
    }

    const Metadata& root_metadata() const
    {
        return *allocator()->template get<Metadata>(METADATA);
    }

    void clear_metadata()
    {
        for (size_t c = 0; c < StreamsStart; c++)
        {
            allocator_.free(c);
        }
    }

    bool can_convert_to_root(psize_t metadata_size) const
    {
        if (!has_root_metadata())
        {
            return allocator_.free_space() >= (size_t)metadata_size;
        }
        else {
            return true;
        }
    }

    void copy_metadata_from(const TreeNodeBase* other)
    {
        for (size_t c = 0; c < StreamsStart; c++)
        {
            allocator_.import_block(c, other->allocator(), c);
        }
    }



    bool shouldBeMergedWithSiblings() const
    {
        size_t client_area = allocator_.client_area();
        size_t used        = allocator_.allocated();

        return used < (client_area / 2);
    }

    // Load-time validation of the node's packed allocator: a top-level
    // allocator that fits between its place in the node and the end of the
    // block (header().memory_block_size()), see PackedAllocator::validate().
    Expected<void> validate_allocator() const
    {
        int64_t block_size = header_.memory_block_size();
        size_t offset = static_cast<size_t>(ptr_cast<const uint8_t>(&allocator_) - ptr_cast<const uint8_t>(this));

        if (block_size < 0 || static_cast<size_t>(block_size) < offset + PackedAllocator::my_size()) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "node: block size {} cannot hold the node header ({} bytes) and the allocator", block_size, offset
            );
        }

        if (allocator_.allocatable().allocator_offset() != 0) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "node: the top-level allocator has a parent {} bytes back", allocator_.allocatable().allocator_offset()
            );
        }

        return allocator_.validate(static_cast<size_t>(block_size) - offset);
    }

    // No tree is this tall: 2^64 entries need far fewer levels.
    static constexpr int32_t MAX_LEVEL = 64;

    // Load-time validation of the node's header fields that the tree code
    // relies on: a leaf is at level 0 and a branch above it, and only the root
    // carries root metadata (the metadata slots of other nodes are empty).
    Expected<void> validate_header(bool leaf_type) const
    {
        if (is_leaf() != leaf_type) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "node: the header says {}, the block type is a {}", is_leaf() ? "leaf" : "branch", leaf_type ? "leaf" : "branch"
            );
        }

        // A tree's path is sized by its root's level: a damaged level (a
        // negative one) failed an assertion in the descent.
        if (level() < 0 || level() > MAX_LEVEL) {
            return make_error(ErrorCode::CORRUPT_DATA, "node: level {} is out of [0, {}]", level(), MAX_LEVEL);
        }

        if (is_leaf() != (level() == 0)) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "node: a {} at level {}", is_leaf() ? "leaf" : "branch", level()
            );
        }

        if (is_root()) {
            if (allocator_.element_size(METADATA) == 0) {
                return make_error(ErrorCode::CORRUPT_DATA, "node: a root node without root metadata");
            }
        }
        else if (has_root_metadata()) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "node: a non-root node with {} bytes of root metadata", root_metadata_size()
            );
        }

        return {};
    }

    // Load-time validation of the root metadata slots (0 to StreamsStart - 1),
    // after validate_allocator().
    template <typename MetadataTypesList>
    Expected<void> validate_metadata_slots() const
    {
        static_assert(meta::size<MetadataTypesList> == StreamsStart, "");
        // A root's metadata slots are all read without a check (properties,
        // references, the root metadata): all required (M-R3: an empty one
        // aliased the next slot).
        const bool root = is_root();
        return ForEach<0, StreamsStart>::process_expected_fn([&](auto idx) {
            using T = meta::at<idx, MetadataTypesList>;
            return validate_packed_slot<T>(&allocator_, idx, root);
        });
    }

public:

    void initAllocator(size_t entries)
    {
        size_t block_size = this->header().memory_block_size();
        MEMORIA_ASSERT(block_size, >, static_cast<int>(sizeof(MyType)) + PackedAllocator::my_size());

        allocator_.allocatable().setTopLevelAllocator();
        auto m_s = sizeof(MyType);
        return allocator_.init(block_size - m_s + PackedAllocator::my_size(), entries);
    }

    void resizeBlock(int32_t new_size)
    {
        int32_t space_delta = new_size - header_.memory_block_size();
        int32_t free_space  = allocator_.free_space();

        // The caller computes the new size from what the node uses.
        if (MMA_UNLIKELY(space_delta < 0 && free_space < -space_delta)) {
            panic(
                "Resizing block {} has insufficient space for downsizing: available {}, required {}",
                uid(),
                free_space,
                -space_delta
            );
        }

        header_.set_memory_block_size(new_size);
        return allocator_.resize_block(new_size - sizeof(MyType) + PackedAllocator::my_size());
    }

public:

    template <typename List>
    struct GenerateDataEventsFn {
        template <size_t Idx>
        static bool process(IBlockDataEventHandler* handler, const PackedAllocator* allocator)
        {
            using T = meta::at<Idx, List>;
            if (!allocator->is_empty(Idx))
            {
                const T* value = get<T>(allocator, Idx);

                using SparseObject = typename T::SparseObject;

                SparseObject so(const_cast<T*>(value));

                handler->startSlot(Idx);
                so.generateDataEvents(handler);
                handler->endSlot();
            }

            return true;
        }
    };

    template <typename List>
    struct DescribeMetadataFn {
        template <size_t Idx>
        static bool process(const void* block, const PackedAllocator* allocator, std::vector<PackedStructInfo>* out)
        {
            using T = meta::at<Idx, List>;
            if (!allocator->is_empty(Idx))
            {
                const T* value = get<T>(allocator, Idx);
                using SparseObject = typename T::SparseObject;
                SparseObject so(const_cast<T*>(value));
                std::string validation = packed_slot_validation<T>(allocator, Idx);
                out->push_back(packed_struct_info(block, allocator, Idx, packed_struct_type_name<T>(),
                                                  validation.empty() ? packed_struct_elements(so) : Optional<size_t>{}));
                out->back().validation = std::move(validation);
            }

            return true;
        }
    };

    // The root metadata slots (0 to StreamsStart - 1) that are not empty.
    template <typename MetadataTypesList>
    void describe_metadata_slots(std::vector<PackedStructInfo>& out) const
    {
        static_assert(meta::size<MetadataTypesList> == StreamsStart, "");
        ForEach<0, StreamsStart>::process(DescribeMetadataFn<MetadataTypesList>(), this, allocator(), &out);
    }


    template <typename MetadataTypesList>
    void generateDataEvents(IBlockDataEventHandler* handler) const
    {
        static_assert(meta::size<MetadataTypesList> == StreamsStart, "");

        header_.generateDataEvents(handler);

        handler->value("ROOT",  &root_);
        handler->value("LEAF",  &leaf_);
        handler->value("LEVEL", &level_);

        handler->value("NEXT_LEAF_ID_", &next_leaf_id_);

        allocator()->generateDataEvents(handler);

        return ForEach<0, StreamsStart>::process(GenerateDataEventsFn<MetadataTypesList>(), handler, allocator());
    }


    template <typename List>
    struct SerializeFn {
        template <size_t Idx, typename SerializationData>
        static bool process(SerializationData& buf, const PackedAllocator* allocator)
        {
            using T = meta::at<Idx, List>;
            if (!allocator->is_empty(Idx))
            {
                const T* value = get<T>(allocator, Idx);
                value->serialize(buf);
            }

            return true;
        }
    };


    template <typename MetadataTypesList, typename SerializationData>
    void serialize(SerializationData& buf) const
    {
        static_assert(meta::size<MetadataTypesList> == StreamsStart, "");

        header_.template serialize<FieldFactory>(buf);

        FieldFactory<int32_t>::serialize(buf, root_);
        FieldFactory<int32_t>::serialize(buf, leaf_);
        FieldFactory<int32_t>::serialize(buf, level_);

        allocator()->serialize(buf);

        return ForEach<0, StreamsStart>::process(SerializeFn<MetadataTypesList>(), buf, allocator());
    }


    template <typename MetadataTypesList, typename SerializationData, typename IDResolver>
    void cow_serialize(SerializationData& buf, const IDResolver* id_resolver) const
    {
        static_assert(meta::size<MetadataTypesList> == StreamsStart, "");

        header_.template cow_serialize<FieldFactory>(buf, id_resolver);

        FieldFactory<int32_t>::serialize(buf, root_);
        FieldFactory<int32_t>::serialize(buf, leaf_);
        FieldFactory<int32_t>::serialize(buf, level_);

        allocator()->serialize(buf);

        return ForEach<0, StreamsStart>::process(SerializeFn<MetadataTypesList>(), buf, allocator());
    }

    template <typename IDResolver>
    void cow_resolve_ids(const IDResolver* id_resolver)
    {
        return header_.cow_resolve_ids(id_resolver);
    }

    template <typename List>
    struct DeserializeFn {
        template <size_t Idx, typename DeserializationData>
        static bool process(DeserializationData& buf, PackedAllocator* allocator)
        {
            using T = meta::at<Idx, List>;
            // Bounded (M-R20): nothing after an overrun; a segment the
            // layout does not have is one.
            if (buf.overrun) {
                return true;
            }
            if (Idx >= allocator->elements()) {
                buf.refuse("a node's metadata segment the layout does not have");
                return true;
            }
            if (!allocator->is_empty(Idx))
            {
                T* value = get<T>(allocator, Idx);
                value->deserialize(buf);
            }

            return true;
        }
    };

    template <typename MetadataTypesList, typename DeserializationData>
    void deserialize(DeserializationData& buf)
    {
        static_assert(meta::size<MetadataTypesList> == StreamsStart, "");
        header_.template deserialize<FieldFactory>(buf);

        FieldFactory<int32_t>::deserialize(buf, root_);
        FieldFactory<int32_t>::deserialize(buf, leaf_);
        FieldFactory<int32_t>::deserialize(buf, level_);

        next_leaf_id_ = BlockID{};

        allocator()->deserialize(buf);
        if (buf.overrun) {
            return;
        }

        return ForEach<0, StreamsStart>::process(DeserializeFn<MetadataTypesList>(), buf, allocator());
    }



    template <typename List>
    struct InitMetadataFn {
        template <size_t Idx>
        static bool process(PackedAllocator* allocator)
        {
            using T = meta::at<Idx, List>;
            if (allocator->is_empty(Idx))
            {
                allocator->allocate_empty<T>(Idx);
            }

            return true;
        }
    };

    template <typename MetadataTypesList>
    void init_root_metadata()
    {
        static_assert(meta::size<MetadataTypesList> == StreamsStart, "");
        return ForEach<0, StreamsStart>::process(InitMetadataFn<MetadataTypesList>(), allocator());
    }


    size_t compute_metadata_size() const
    {
        size_t mem_size = 0;

        for (size_t c = 0; c < StreamsStart; c++) {
            auto size = allocator_.element_size(c);
            mem_size += size;
        }

        return mem_size;
    }

    size_t compute_parent_size() const
    {
        size_t client_area = allocator_.client_area();
        size_t metadata_segments_size = compute_metadata_size();
        return client_area - metadata_segments_size;
    }

    size_t compute_streams_available_space() const
    {
        size_t occupied = compute_parent_size();
        return occupied;
    }
};







template <
    typename Types
>
class BranchNode: public Types::NodeBase
{
    using MyType = BranchNode;

public:
    static constexpr uint32_t VERSION = 1;
    static constexpr bool Leaf = false;

    using Base = typename Types::NodeBase;

public:

    using TypesT = Types;

    template <typename CtrT, typename NodeT>
    using NodeSparseObject = BranchNodeSO<CtrT, NodeT>;

    using BranchNodeEntry = typename Types::BranchNodeEntry;
    using Position = typename Types::Position;

    // A child's ID and hash (docs/merkle-design.md 2.3).
    using ChildID = typename Types::ID;
    using Value = ChildRef<ChildID>;

    template <template <typename> class, typename>
    friend class NodePageAdaptor;

    using BranchSubstreamsStructList    = typename Types::BranchStreamsStructList;
    using LeafSubstreamsStructList      = typename Types::LeafStreamsStructList;

    using StreamDispatcherStructList = typename PackedDispatchersListBuilder<
            typename Types::BranchStructList, Base::StreamsStart
    >::Type;

    using Dispatcher = PackedDispatcher<StreamDispatcherStructList>;

    template <typename PkdT>
    using PkdExtDataT = typename PkdT::ExtData;

    using BranchSubstreamExtensionsList = meta::transform<PkdExtDataT, typename Types::BranchStructList>;
    using BranchExtData = meta::to_tuple<BranchSubstreamExtensionsList>;

    using LeafSubstreamExtensionsList = meta::transform<PkdExtDataT, typename Types::LeafStructList>;
    using LeafExtData = meta::to_tuple<LeafSubstreamExtensionsList>;

    using CtrPropertiesMap = PackedMap<Varchar, Varchar>;
    using CtrReferencesMap = PackedMap<Varchar, ProfileCtrID<typename Types::Profile>>;

    using RootMetadataList = meta::concat<
        typename Types::Metadata,
        PackedTuple<BranchExtData>,
        PackedTuple<LeafExtData>,
        CtrPropertiesMap,
        CtrReferencesMap
    >;

    static constexpr size_t Streams            = meta::size<BranchSubstreamsStructList>;

    static constexpr size_t Substreams         = Dispatcher::Size;

    static constexpr size_t SubstreamsStart    = Dispatcher::AllocatorIdxStart;
    static constexpr size_t SubstreamsEnd      = Dispatcher::AllocatorIdxEnd;

    static constexpr size_t ValuesBlockIdx     = SubstreamsEnd;

    constexpr BranchNode()  = default;

private:
    struct InitFn {
        uint64_t active_streams_;

        InitFn(uint64_t active_streams) : active_streams_(active_streams) {}

        size_t block_size(size_t items_number) const
        {
            auto vv = MyType::block_size(items_number, active_streams_);
            return vv;
        }

        size_t max_elements(size_t block_size) const
        {
            return block_size;
        }
    };

public:
    PackedAllocator* allocator()
    {
        return Base::allocator();
    }

    const PackedAllocator* allocator() const
    {
        return Base::allocator();
    }

    Value* values() {
        return allocator()->template get<Value>(ValuesBlockIdx);
    }

    const Value* values() const {
        return allocator()->template get<Value>(ValuesBlockIdx);
    }




private:
    struct TreeSizeFn {
        size_t size_ = 0;

        template <size_t StreamIndex, size_t AllocatorIdx, size_t Idx, typename Node>
        void stream(Node*, size_t tree_size, uint64_t active_streams)
        {
            if (active_streams & (1ull << StreamIndex))
            {
                auto vvv = Node::compute_block_size(tree_size);
                size_ += vvv;
            }
        }
    };



public:
    static size_t block_size(size_t tree_size, uint64_t active_streams = -1)
    {
        TreeSizeFn fn;

        processSubstreamGroupsStatic(fn, tree_size, active_streams);

        size_t tree_block_size     = fn.size_;
        size_t array_block_size    = PackedAllocatable::round_up_bytes(tree_size * sizeof(Value));
        size_t client_area         = tree_block_size + array_block_size;

        return PackedAllocator::block_size(client_area, Streams + 1);
    }


public:
    static size_t max_tree_size1(size_t block_size, uint64_t active_streams = -1)
    {
        return FindTotalElementsNumber2(block_size, InitFn(active_streams));
    }

public:
    void prepare()
    {
        return Base::initAllocator(SubstreamsStart + Substreams + 1);
    }

private:


public:




    struct SizeFn {
        size_t size_ = 0;

        template <typename Tree>
        void stream(const Tree* tree)
        {
            size_ = tree != nullptr ? tree->size() : 0;
        }
    };

    size_t size() const
    {
        SizeFn fn;
        //FIXME: use correct procedure to get number of children
        Dispatcher::dispatch(0, allocator(), fn);
        return fn.size_;
    }


    struct SerializeFn {
        template <typename StreamObj, typename SerializationData>
        void stream(const StreamObj* stream, SerializationData* buf)
        {
            return stream->serialize(*buf);
        }
    };

    template <typename SerializationData>
    void serialize(SerializationData& buf) const
    {
        Base::template serialize<RootMetadataList>(buf);

        Dispatcher::dispatchNotEmpty(allocator(), SerializeFn(), &buf);

        auto size = this->size();

        // Each child's ID, then its hash (docs/merkle-design.md 2.3).
        FieldFactory<Value>::serialize(buf, values(), size);
    }


    template <typename SerializationData, typename IDResolver>
    void cow_serialize(SerializationData& buf, const IDResolver* id_resolver) const
    {
        Base::template cow_serialize<RootMetadataList>(buf, id_resolver);

        Dispatcher::dispatchNotEmpty(allocator(), SerializeFn(), &buf);

        auto size = this->size();

        const Value* child_ids = values();

        for (size_t c = 0; c < size; c++)
        {
            ChildID actual_id = id_resolver->resolve_id(child_ids[c].id());
            FieldFactory<ChildID>::serialize(buf, actual_id);
            FieldFactory<uint64_t>::serialize(buf, child_ids[c].hash().lo);
            FieldFactory<uint64_t>::serialize(buf, child_ids[c].hash().hi);
        }
    }

    template <typename IDResolver>
    void cow_resolve_ids(const IDResolver* id_resolver)
    {
        Base::cow_resolve_ids(id_resolver);

        auto size = this->size();

        Value* child_ids = values();

        for (size_t c = 0; c < size; c++)
        {
            auto memref_id = id_resolver->resolve_id(child_ids[c].id());
            child_ids[c].set_id_keep_hash(memref_id);
        }
    }

    template <typename Fn>
    void for_each_child_node(Fn&& fn) const
    {
        auto size = this->size();

        const Value* child_ids = values();

        for (size_t c = 0; c < size; c++) {
            fn(child_ids[c]);
        }
    }

    template <typename Fn>
    void for_each_child_ref(Fn&& fn)
    {
        auto size = this->size();
        Value* refs = values();
        for (size_t c = 0; c < size; c++) {
            fn(refs[c]);
        }
    }

    struct DeserializeFn {
        template <typename StreamObj, typename DeserializationData>
        void stream(StreamObj* obj, DeserializationData* buf)
        {
            return obj->deserialize(*buf);
        }
    };

    template <typename DeserializationData>
    void deserialize(DeserializationData& buf)
    {
        Base::template deserialize<RootMetadataList>(buf);
        if (buf.overrun || allocator()->elements() < ValuesBlockIdx + 1) {
            buf.refuse("a branch's streams the layout does not have");
            return;
        }

        Dispatcher::dispatchNotEmpty(allocator(), DeserializeFn(), &buf);
        if (buf.overrun) {
            return;
        }

        auto size = this->size();

        FieldFactory<Value>::deserialize(buf, values(), size);
    }





    /************************************************/

    template <typename Fn, typename... Args>
    static auto processSubstreamGroupsStatic(Fn&& fn, Args&&... args)
    {
        using GroupsList = typename factory::Paths<typename Types::LayoutT>::BranchStreamRanges;

        return GroupDispatcher<Dispatcher, GroupsList>::dispatchGroupsStatic(
                std::forward<Fn>(fn),
                std::forward<Args>(args)...
        );
    }
};


template <
    template <typename> class TreeNode,
    typename Types
>
class NodePageAdaptor: public TreeNode<Types>
{
public:

    using MyType  = NodePageAdaptor<TreeNode, Types>;
    using Base    = TreeNode<Types>;
    using Profile = typename Types::Profile;

    template <typename CtrT>
    using SparseObject = typename Base::template NodeSparseObject<CtrT, MyType>;

    static const uint64_t BLOCK_HASH = TypeHashV<Base>;

    static_assert(IsPackedStructV<TreeNode<Types>>, "TreeNode must satisfy IsPackedStructV");

    template <
        template <typename> class,
        typename
    >
    friend class NodePageAdaptor;

private:

public:
    NodePageAdaptor() = default;

    static uint64_t hash() {
        return BLOCK_HASH;
    }


    struct BlockOperations: public IBlockOperations<Profile>
    {
        using typename IBlockOperations<Profile>::BlockType;
        using typename IBlockOperations<Profile>::IDValueResolver;
        using typename IBlockOperations<Profile>::BlockID;

        virtual ~BlockOperations()  {}

        virtual size_t serialize(const BlockType* block, void* buf, const IDValueResolver* resolver) const
        {
            const MyType* node = ptr_cast<const MyType>(block);

            SerializationData data;
            data.buf = ptr_cast<char>(buf);

            // A CoW profile (the `cow` slot of its description) serializes
            // with the stored IDs resolved.
            if constexpr (ProfileIsCoW<Profile>) {
                node->cow_serialize(data, resolver);
            }
            else {
                node->serialize(data);
            }
            return data.total;
        }

        virtual Expected<void> deserialize(const void* buf, size_t buf_size, BlockType* block, size_t block_size) const
        {
            MyType* node = ptr_cast<MyType>(block);

            DeserializationData data;
            data.buf = ptr_cast<const char>(buf);
            data.end = data.buf + buf_size;
            data.dst_begin = ptr_cast<const char>(block);
            data.dst_end = data.dst_begin + block_size;

            node->deserialize(data);
            if (MMA_UNLIKELY(data.overrun)) {
                return make_error(ErrorCode::CORRUPT_DATA,
                    "a serialized block of {} bytes, its block of {} bytes: {}",
                    buf_size, block_size, data.why ? data.why : "overrun");
            }
            return {};
        }

        virtual void cow_resolve_ids(BlockType* block, const IDValueResolver* id_resolver) const
        {
            if constexpr (ProfileIsCoW<Profile>) {
                MyType* node = ptr_cast<MyType>(block);
                node->cow_resolve_ids(id_resolver);
            }
        }


        virtual void resize(const BlockType* block, void* buffer, size_t new_size) const
        {
            MyType* tgt = ptr_cast<MyType>(buffer);
            tgt->resizeBlock(new_size);
        }

        virtual uint64_t block_type_hash() const {
            return MyType::BLOCK_HASH;
        }

        virtual Expected<void> validate(const BlockType* block) const
        {
            using Probe = SparseObject<bt::DetachedNodeCtrProbe>;
            using CtrT  = bt::DetachedNodeCtr<typename Probe::BranchExtData, typename Probe::LeafExtData>;

            CtrT ctr;
            SparseObject<CtrT> so(&ctr, const_cast<MyType*>(ptr_cast<const MyType>(block)));
            return so.validate();
        }

        virtual void for_each_child(
                const BlockType* block,
                std::function<void (const BlockID&)> callback
        ) const {
            MyType* node = ptr_cast<MyType>(block);
            node->for_each_child_node(callback);
        }

        virtual void for_each_child_ref(
                BlockType* block,
                std::function<void (ChildRef<BlockID>&)> fn
        ) const {
            MyType* node = ptr_cast<MyType>(block);
            node->for_each_child_ref(fn);
        }
    };

    static BlockOperationsPtr<Profile> block_operations()  {
        return std::make_shared<BlockOperations>();
    }
};

}

template <typename Metadata, typename Base>
struct TypeHash<bt::TreeNodeBase<Metadata, Base>> {
    using TargetType = bt::TreeNodeBase<Metadata, Base>;

    static constexpr uint64_t Value = HashHelper<
           // TypeHashV<Base>,
            TargetType::VERSION,
            TargetType::StreamsStart,
            TypeHashV<int32_t>,
            TypeHashV<int32_t>,
            TypeHashV<int32_t>,
            TypeHashV<typename TargetType::BlockID>,
            TypeHashV<int32_t>,
            TypeHashV<Metadata>
    >;
};


template <typename Types>
struct TypeHash<bt::BranchNode<Types> > {

    using Node = bt::BranchNode<Types>;

    static constexpr uint64_t Value = HashHelper<
            TypeHashV<typename Node::Base>,
            Node::VERSION,
            false,
            TypeHashV<typename Types::Name>
    >;
};


namespace io {

template <typename Metadata, typename Header, typename X>
struct BlockPtrConvertible<bt::TreeNodeBase<Metadata, Header>, BasicBlockHeader, X>: BoolValue<true> {};

template <
        typename Metadata,
        typename Header,
        typename BlockIdT,
        typename SnapshotID,
        typename X
>
struct BlockPtrConvertible<
        bt::TreeNodeBase<Metadata, Header>,
        AbstractPage<BlockIdT, SnapshotID>,
        X
>: BoolValue<true> {};




template <typename Metadata, typename Header, typename X>
struct BlockPtrCastable<BasicBlockHeader, bt::TreeNodeBase<Metadata, Header>, X>: BoolValue<true> {};

template <
        typename Metadata,
        typename Header,
        typename BlockIdT,
        typename SnapshotID,
        typename X
>
struct BlockPtrCastable<
        AbstractPage<BlockIdT, SnapshotID>,
        bt::TreeNodeBase<Metadata, Header>,
        X
>: BoolValue<true> {};


}


}
