
// Copyright 2011-2025 Victor Smirnov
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

#include <memoria/api/common/ordered_batch.hpp>
#include <memoria/core/container/container.hpp>
#include <memoria/core/types/algo.hpp>
#include <memoria/core/tools/static_array.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/core/memory/object_pool.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_tree_path.hpp>


#include <memoria/core/meta/list.hpp>
#include <memoria/core/packed/misc/packed_tuple.hpp>
#include <memoria/core/packed/misc/packed_map.hpp>
#include <memoria/core/packed/misc/packed_map_so.hpp>

#include <memoria/prototypes/bt/bt_names.hpp>

#include <iostream>
#include <algorithm>
#include <vector>
#include <type_traits>

namespace memoria {


namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) BaseWPart {
    using MyType = bt::WriteCtr<Ctx>;


    // Types: the context Ctx
    using ROAllocator = ProfileStoreType<typename Ctx::profile>;

    using SharedBlockPtr = ProfileSharedBlockPtr<typename Ctx::profile>;
    using SharedBlockConstPtr = ProfileSharedBlockConstPtr<typename Ctx::profile>;
    using BlockID = ProfileBlockID<typename Ctx::profile>;
    using CtrID = ProfileCtrID<typename Ctx::profile>;
    using ContainerTypeName = typename Ctx::name;

    using Profile = typename Ctx::profile;
    using ApiProfileT = ApiProfile<typename Ctx::profile>;
    using SnapshotID = ProfileSnapshotID<typename Ctx::profile>;


    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;

    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;

    using TreePathT = typename Ctx::nodes::TreePathT;

    using Position = typename Ctx::layout::Position;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using CtrSizesT = typename Ctx::layout::CtrSizesT;

    using NodeDispatcher = typename Ctx::nodes::NodeDispatcher;
    using LeafDispatcher = typename Ctx::nodes::LeafDispatcher;
    using BranchDispatcher = typename Ctx::nodes::BranchDispatcher;
    using DefaultDispatcher = typename Ctx::nodes::DefaultDispatcher;
    using TreeDispatcher = typename Ctx::nodes::TreeDispatcher;

    using Metadata = typename Ctx::nodes::Metadata;


    using LeafNode = typename Ctx::nodes::LeafNode;
    using BranchNode = typename Ctx::nodes::BranchNode;

    using LeafNodeSO = typename Ctx::nodes::LeafNodeSO;
    using BranchNodeSO = typename Ctx::nodes::BranchNodeSO;

    using LeafNodeExtData = typename Ctx::nodes::LeafNodeExtData;
    using BranchNodeExtData = typename Ctx::nodes::BranchNodeExtData;

    using LeafNodeExtDataPkdTuple = typename Ctx::nodes::LeafNodeExtDataPkdTuple;
    using BranchNodeExtDataPkdTuple = typename Ctx::nodes::BranchNodeExtDataPkdTuple;
    using CtrPropertiesMap = typename Ctx::nodes::CtrPropertiesMap;
    using CtrReferencesMap = typename Ctx::nodes::CtrReferencesMap;

    using BranchUpdateState = typename Ctx::nodes::BranchUpdateState;

    template <typename LeafPath>
    using LeafUpdateState = typename LeafNodeSO::template UpdateState<LeafPath>;

    using ShuttleTypes = bt::ShuttleTypes<Ctx>;

    static constexpr uint64_t CONTAINER_HASH = bt::CtrCore<Ctx>::CONTAINER_HASH;

    static constexpr int32_t Streams = static_cast<int32_t>(Ctx::layout::Streams);

    static constexpr int32_t METADATA_IDX = bt::CtrCore<Ctx>::METADATA_IDX;
    static constexpr int32_t BRANCH_EXT_DATA_IDX = bt::CtrCore<Ctx>::BRANCH_EXT_DATA_IDX;
    static constexpr int32_t LEAF_EXT_DATA_IDX = bt::CtrCore<Ctx>::LEAF_EXT_DATA_IDX;
    static constexpr int32_t CTR_PROPERTIES_IDX = bt::CtrCore<Ctx>::CTR_PROPERTIES_IDX;
    static constexpr int32_t CTR_REFERENCES_IDX = bt::CtrCore<Ctx>::CTR_REFERENCES_IDX;

    Expected<TreeNodePtr> createRootLeaf(this const MyType& self) {
        return self.ctr_create_root_node(0, true, -1);
    }

    struct MakeBranchUpdateStateFn {
        BranchUpdateState treeNode(BranchNodeSO so) {
            return so.make_update_state();
        }
    };

    BranchUpdateState ctr_make_branch_update_state(this const MyType& self, const TreeNodeConstPtr& node) {
        return self.branch_dispatcher().dispatch(node, MakeBranchUpdateStateFn());
    }

    template <typename LeafPath>
    struct MakeLeafUpdateStateFn {
        LeafUpdateState<LeafPath> treeNode(LeafNodeSO so) {
            return so.template make_update_state<LeafPath>();
        }
    };


    template <typename LeafPath>
    LeafUpdateState<LeafPath> ctr_make_leaf_update_state(this const MyType& self, const TreeNodeConstPtr& node) {
        return self.leaf_dispatcher().dispatch(node, MakeLeafUpdateStateFn<LeafPath>());
    }

    Expected<void> ctr_upsize_node_2x(this MyType& self, TreePathT& path, size_t level)
    {
        size_t memory_block_size = path[level]->header().memory_block_size();
        // Past the store's largest block nothing can hold it (it asked the
        // allocation map for a level it does not have).
        if (MMA_UNLIKELY(memory_block_size * 2 > static_cast<size_t>(self.store().max_block_size()))) {
            return make_error(ErrorCode::INVALID_ARGUMENT,
                "Container {}: a node of {} bytes does not fit the store's largest block of {} bytes",
                self.name(), memory_block_size * 2, self.store().max_block_size());
        }

        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, level));
        return self.ctr_resize_block(path, level, memory_block_size * 2);
    }

    Expected<void> ctr_downsize_node(this MyType& self, TreePathT& path, size_t level)
    {
        size_t memory_block_size = path[level]->header().memory_block_size();

        size_t used_memory_block_size = path[level]->used_memory_block_size();

        // Not below the size of the container's new nodes: a root is the
        // largest node of its tree (ctr_reserve_for_update() counts the
        // nodes at its size), and a root of 8K over 64K leaves reserved an
        // eighth of a split's blocks. Children made before a smaller size
        // was set may still be larger.
        LOGOS_TRY(auto metadata, self.ctr_get_root_metadata());
        size_t min_block_size = std::max<size_t>(8192, metadata.memory_block_size() > 0 ?
            static_cast<size_t>(metadata.memory_block_size()) : size_t{0});

        if (memory_block_size > min_block_size)
        {
            size_t target_memory_block_size = min_block_size;
            while (target_memory_block_size < used_memory_block_size)
            {
                target_memory_block_size *= 2;
            }

            LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, level));
            return self.ctr_resize_block(path, level, target_memory_block_size);
        }

        return {};
    }


    // A property or reference entry larger than a quarter of the store's
    // largest block: refused before anything changes (the root grew past
    // the largest block, OUT_OF_SPACE, the snapshot failed).
    void ctr_check_root_entry(this const MyType& self, const char* what, size_t bytes)
    {
        const size_t limit = static_cast<size_t>(self.store().max_block_size()) / 4;
        if (MMA_UNLIKELY(bytes > limit)) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "Container {}: a {} of {} bytes; at most {} (a quarter of the store's largest block)",
                self.name(), what, bytes, limit));
        }
    }

    // B5 step 2: an entry that grows the root (ctr_upsize_node_2x() up to a
    // root of S bytes allocates less than 2S) reserves 2 blocks of S before
    // the mutation's own reservation; the two needs together are within the
    // larger of the two reservations (each leaves room three times its
    // allocations). Refused, nothing has changed and the snapshot stays
    // ACTIVE (it failed it in a refill during the upsizes).
    //
    // B5 Pre: entries that overflow the largest root only together are
    // refused here too, with nothing changed (the doubling stopped at the
    // largest block halfway through the mutation and failed the snapshot).
    // The estimate is an entry's bytes and an eighth more for the map's
    // index; an entry within it that still does not fit fails the snapshot.
    void ctr_reserve_root_growth(this const MyType& self, size_t bytes)
    {
        if (!self.root().is_set()) {
            return;
        }
        auto root = value_or_throw(self.ctr_get_root_node());
        const size_t size = root->header().memory_block_size();
        const size_t need = root->used_memory_block_size() + bytes + bytes / 8 + 1024;
        const size_t max_size = static_cast<size_t>(self.store().max_block_size());
        if (MMA_UNLIKELY(need > max_size)) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "Container {}: its properties and references need a root of {} bytes; the store's largest block is {}",
                self.name(), need, max_size));
        }
        if (!self.store().reserves_space()) {
            return;
        }
        size_t target = size;
        while (target < need && target * 2 <= max_size) {
            target *= 2;
        }
        if (target > size) {
            value_or_throw(self.store().reserve_blocks(self.name(), 2, static_cast<int32_t>(target)));
        }
    }

    void set_ctr_property(this MyType& self, U8StringView key, U8StringView value)
    {
        self.ctr_check_root_entry("property", key.size() + value.size());
        self.ctr_reserve_root_growth(key.size() + value.size());
        return self.ctr_mutate([&]{
            return self.ctr_set_ctr_property(key, value);
        });
    }

    Expected<void> ctr_set_ctr_property(this MyType& self, U8StringView key, U8StringView value)
    {

        LOGOS_TRY(auto root, self.ctr_get_root_node());

        TreePathT path = TreePathT::build(root, 1);

        // The root of a committed snapshot is cloned before it is changed.
        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));
        PackedMapSO<CtrPropertiesMap> map_so(get<CtrPropertiesMap>(path.root().as_mutable()->allocator(), CTR_PROPERTIES_IDX));

        while (true)
        {
            auto us = map_so.make_update_state();
            PkdUpdateStatus status = map_so.prepare_set(key, value, us.first);
            if (is_success(status))
            {
                map_so.commit_set(key, value, us.first);
                break;
            }
            else {
                LOGOS_TRY_VOID(self.ctr_upsize_node_2x(path, 0));
                map_so.setup(get<CtrPropertiesMap>(path.root().as_mutable()->allocator(), CTR_PROPERTIES_IDX));
            }
        }

        return {};
    }

    void remove_ctr_property(this MyType& self, U8StringView key)
    {
        return self.ctr_mutate([&]{
            return self.ctr_remove_ctr_property(key);
        });
    }

    Expected<void> ctr_remove_ctr_property(this MyType& self, U8StringView key)
    {
        LOGOS_TRY(auto root, self.ctr_get_root_node());
        TreePathT path = TreePathT::build(root, 1);

        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));

        CtrPropertiesMap* map = get<CtrPropertiesMap>(path.root().as_mutable()->allocator(), CTR_PROPERTIES_IDX);

        PackedMapSO<CtrPropertiesMap> map_so(map);
        map_so.remove(key);

        return self.ctr_downsize_node(path, 0);
    }


    void set_ctr_properties(this MyType& self, const std::vector<std::pair<U8String, U8String>>& entries)
    {
        for (const auto& entry: entries) {
            self.set_ctr_property(entry.first, entry.second);
        }
    }

    void set_ctr_reference(this MyType& self, U8StringView key, const CtrID& value)
    {
        self.ctr_check_root_entry("reference", key.size() + sizeof(CtrID));
        value_or_throw(self.store().check_ctr_reference(value));
        self.ctr_reserve_root_growth(key.size() + sizeof(CtrID));
        return self.ctr_mutate([&]{
            return self.ctr_set_ctr_reference(key, value);
        });
    }

    Expected<void> ctr_set_ctr_reference(this MyType& self, U8StringView key, const CtrID& value)
    {
        LOGOS_TRY(auto root, self.ctr_get_root_node());
        TreePathT path = TreePathT::build(root, 1);

        // The root of a committed snapshot is cloned before it is changed.
        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));
        PackedMapSO<CtrReferencesMap> map_so(get<CtrReferencesMap>(path.root().as_mutable()->allocator(), CTR_REFERENCES_IDX));

        while (true)
        {
            auto us = map_so.make_update_state();
            PkdUpdateStatus status = map_so.prepare_set(key, value, us.first);
            if (is_success(status))
            {
                map_so.commit_set(key, value, us.first);
                break;
            }
            else {
                LOGOS_TRY_VOID(self.ctr_upsize_node_2x(path, 0));
                map_so.setup(get<CtrReferencesMap>(path.root().as_mutable()->allocator(), CTR_REFERENCES_IDX));
            }
        }

        return {};
    }

    void remove_ctr_reference(this MyType& self, U8StringView key)
    {
        return self.ctr_mutate([&]{
            return self.ctr_remove_ctr_reference(key);
        });
    }

    Expected<void> ctr_remove_ctr_reference(this MyType& self, U8StringView key)
    {
        LOGOS_TRY(auto root, self.ctr_get_root_node());
        TreePathT path = TreePathT::build(root, 1);

        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));

        CtrReferencesMap* map = get<CtrReferencesMap>(path.root().as_mutable()->allocator(), CTR_REFERENCES_IDX);

        PackedMapSO<CtrReferencesMap> map_so(map);
        map_so.remove(key);

        return self.ctr_downsize_node(path, 0);
    }


    void set_ctr_references(this MyType& self, const std::vector<std::pair<U8String, CtrID>>& entries)
    {
        for (const auto& entry: entries) {
            self.set_ctr_reference(entry.first, entry.second);
        }
    }


    Expected<void> ctr_root_to_node(this MyType& self, const TreeNodePtr& node)
    {
        LOGOS_TRY_VOID(self.ctr_update_block_guard(node));
        node->set_root(false);
        node->clear_metadata();
        return {};
    }

    Expected<void> ctr_node_to_root(this MyType& self, const TreeNodePtr& node)
    {
        LOGOS_TRY(auto root, self.ctr_get_root_node());

        LOGOS_TRY_VOID(self.ctr_update_block_guard(node));

        node->set_root(true);
        return self.ctr_copy_root_metadata(root, node);
    }

    Expected<void> ctr_copy_root_metadata(this MyType& self, const TreeNodeConstPtr& src, const TreeNodePtr& tgt)
    {
        LOGOS_TRY_VOID(self.ctr_update_block_guard(tgt));
        tgt->copy_metadata_from(src.block());
        return {};
    }

    // The only child of the root takes its place when it has room for the
    // metadata and is as large as the root: a node of the size set for new
    // nodes may hold the metadata with no room for entries next to it, and
    // the next insert into it never ends.
    bool ctr_can_convert_to_root(this const MyType& self, const TreeNodeConstPtr& node, psize_t metadata_size,
                                 int32_t root_block_size) {
        return node->header().memory_block_size() >= root_block_size && node->can_convert_to_root(metadata_size);
    }


    Metadata ctr_create_new_root_metadata(this const MyType& self)
    {
        Metadata metadata;

        memset(&metadata, 0, sizeof(Metadata));

        metadata.model_name()        = self.name();
        metadata.memory_block_size() = -1;

        return metadata;
    }


    void set_new_block_size(this MyType& self, int32_t block_size)
    {
        return self.ctr_mutate([&]() -> Expected<void> {

            LOGOS_TRY(auto root_block, self.ctr_get_root_node());

            TreePathT path = TreePathT::build(root_block, 1);
            LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));

            LOGOS_TRY_VOID(self.ctr_check_node_sizes(block_size));

            Metadata* meta = get<Metadata>(path.root().as_mutable()->allocator(), METADATA_IDX);
            meta->memory_block_size() = block_size;
            return {};
        });
    }


    template <typename Node>
    Expected<TreeNodePtr> ctr_create_node_fn(this const MyType& self, int32_t size)
    {
        LOGOS_TRY(auto block, self.store().createBlock(size, self.name()));
        auto node = static_cast_block<TreeNodePtr>(std::move(block));
        node->header().block_type_hash() = Node::NodeType::hash();
        return node;
    }


    struct CreateNodeFn {
        const MyType& me_;
        template <typename T>
        Expected<TreeNodePtr> treeNode(T&&, auto&&... args) const {
            return me_.template ctr_create_node_fn<std::decay_t<T>>(std::forward<decltype(args)>(args)...);
        }
    };
    // A branch node holds this many children at least: a split must leave
    // both halves something, and a batch insertion builds subtrees of them.
    static constexpr size_t MinBranchChildren = 4;

    // The smallest nodes this type of container works with, from its
    // schema: a branch holds MinBranchChildren children, a leaf an entry of
    // each stream (ctr_leaf_entry_space()), a root either of them and the
    // container's metadata. Powers of two. Nodes of a smaller size
    // (set_new_block_size()) are made this large, and a container is not
    // created in a store whose largest block is smaller
    // (ctr_check_node_sizes()).
    struct NodeSizeLimits {
        int32_t branch;
        int32_t leaf;
        int32_t root;
    };

    static constexpr int32_t SmallestNodeSize = 128;
    static constexpr int32_t LargestNodeSize = 1 << 24;
    // Nodes this large give the overhead of a node (the space it has for
    // streams grows byte for byte).
    static constexpr int32_t ProbeNodeSize = 1 << 16;

    // The space an empty node of `size` bytes has for its streams, laid
    // out in memory of its own: no store is involved.
    template <typename NodeT, typename NodeSO>
    static size_t ctr_node_streams_space(const MyType& self, int32_t size, bool root)
    {
        std::vector<uint64_t> buffer(div_up(static_cast<size_t>(size), sizeof(uint64_t)));
        NodeT* node = reinterpret_cast<NodeT*>(buffer.data());

        node->header().set_memory_block_size(size);
        node->set_root(root);
        node->set_leaf(!std::is_same_v<NodeT, BranchNode>);

        NodeSO so(const_cast<MyType*>(&self), node);
        so.prepare();
        if (root) {
            so.init_root_metadata();
        }

        return node->compute_streams_available_space();
    }

    // The smallest power of two `size` with fits(the streams' space at size).
    template <typename NodeT, typename NodeSO, typename Fits>
    static int32_t ctr_smallest_node_size(const MyType& self, bool root, Fits&& fits)
    {
        // The space for streams grows with the node byte for byte: the
        // header, the allocator's and the metadata take the same.
        size_t probe_space = ctr_node_streams_space<NodeT, NodeSO>(self, ProbeNodeSize, root);
        size_t overhead = static_cast<size_t>(ProbeNodeSize) - probe_space;

        for (int32_t size = SmallestNodeSize; size < LargestNodeSize; size *= 2) {
            if (static_cast<size_t>(size) > overhead && fits(static_cast<size_t>(size) - overhead)) {
                return size;
            }
        }

        return LargestNodeSize;
    }

    // The space a leaf's streams take with an entry in each: by their
    // structures' compute_block_size(). A container whose leaves fill by
    // other units says how much (AllocationMap).
    static size_t ctr_leaf_entry_space(const MyType& self)
    {
        if constexpr (requires { MyType::ctr_leaf_min_streams_space(); }) {
            return MyType::ctr_leaf_min_streams_space();
        }
        else {
            Position sizes;
            for (size_t c = 0; c < Streams; c++) {
                sizes[c] = 1;
            }
            return LeafNodeSO::streams_block_size(sizes);
        }
    }

    static NodeSizeLimits ctr_compute_node_size_limits(const MyType& self)
    {
        size_t leaf_space = ctr_leaf_entry_space(self);

        auto branch_fits = [](size_t space) {
            return BranchNode::max_tree_size1(space, -1ull) >= MinBranchChildren;
        };
        auto leaf_fits = [&](size_t space) {
            return space >= leaf_space;
        };

        NodeSizeLimits limits;
        limits.branch = ctr_smallest_node_size<BranchNode, BranchNodeSO>(self, false, branch_fits);
        limits.leaf = ctr_smallest_node_size<LeafNode, LeafNodeSO>(self, false, leaf_fits);
        limits.root = std::max(
            ctr_smallest_node_size<BranchNode, BranchNodeSO>(self, true, branch_fits),
            ctr_smallest_node_size<LeafNode, LeafNodeSO>(self, true, leaf_fits)
        );
        return limits;
    }

    // The longest key of a keyed container (Q-R4): four of them fit a new
    // branch node's streams, with room for the children's IDs and sizes. A
    // branch that holds fewer could not be split (each split made a root of
    // one child: the tree grew without end, or past the rides' 32 levels).
    // A margin of 256 bytes a key, for the entries' other substreams.
    size_t ctr_max_key_bytes(this const MyType& self)
    {
        const int32_t size = self.ctr_node_size(false, false, -1);
        const size_t space = ctr_node_streams_space<BranchNode, BranchNodeSO>(self, size, false);
        const size_t per_key = space / MinBranchChildren;
        return per_key > 256 ? per_key - 256 : 0;
    }

    // A key for an insert: refused, INVALID_ARGUMENT, when it is longer
    // than the longest (keys up to 256 bytes are not measured against it).
    template <typename KeyDT>
    void ctr_check_key_bytes(this const MyType& self, const typename DataTypeTraits<KeyDT>::ViewType& key)
    {
        if constexpr (!DataTypeTraits<KeyDT>::isFixedSize) {
            if (MMA_UNLIKELY(dt_view_data_size<KeyDT>(key) > 256)) {
                check_key_bytes<KeyDT>(key, self.ctr_max_key_bytes());
            }
        }
    }

    // The bound ordered_batches() checks a batch's keys against: none for
    // fixed-size keys.
    template <typename KeyDT>
    size_t ctr_batch_key_bytes(this const MyType& self)
    {
        if constexpr (DataTypeTraits<KeyDT>::isFixedSize) {
            return std::numeric_limits<size_t>::max();
        }
        else {
            return self.ctr_max_key_bytes();
        }
    }

    // Found once for this type of container.
    static const NodeSizeLimits& ctr_node_size_limits(const MyType& self)
    {
        static const NodeSizeLimits limits = ctr_compute_node_size_limits(self);
        return limits;
    }

    // A size of nodes (set_new_block_size()) fits the store: not above its
    // largest block, and nodes of the store's default size, the smallest
    // of the container (or `size`) fit it.
    Expected<void> ctr_check_node_sizes(this const MyType& self, int32_t size)
    {
        const NodeSizeLimits& limits = ctr_node_size_limits(self);
        int32_t max_block_size = self.store().max_block_size();
        int32_t largest = std::max({limits.branch, limits.leaf, limits.root, size});

        if (MMA_UNLIKELY(largest > max_block_size))
        {
            return make_error(ErrorCode::INVALID_ARGUMENT,
                "Container {} needs nodes of {} bytes (branch {}, leaf {}, root {}), the store's largest block is {} bytes",
                self.name(), largest, limits.branch, limits.leaf, limits.root, max_block_size);
        }

        return {};
    }

    // The size of a node to create, of the kind and where nodes are `size`
    // bytes (-1: the store's default): at least the smallest the container
    // works with.
    int32_t ctr_node_size(this const MyType& self, bool root, bool leaf, int32_t size)
    {
        const NodeSizeLimits& limits = ctr_node_size_limits(self);
        int32_t min = root ? limits.root : (leaf ? limits.leaf : limits.branch);

        if (size <= 0) {
            size = self.store().default_block_size();
        }

        return std::max(size, min);
    }

    Expected<TreeNodePtr> createNonRootNode(this const MyType& self, int16_t level, bool leaf, int32_t size = -1)
    {

        if (size == -1)
        {
            LOGOS_TRY(auto root_block, self.ctr_get_block(self.root()));
            const Metadata* meta = get<const Metadata>(root_block->allocator(), METADATA_IDX);
            size = meta->memory_block_size();
        }

        return self.ctr_make_non_root_node(level, leaf, self.ctr_node_size(false, leaf, size));
    }

    Expected<TreeNodePtr> ctr_make_non_root_node(this const MyType& self, int16_t level, bool leaf, int32_t size)
    {
        LOGOS_TRY(auto node, self.default_dispatcher().dispatch2(
            leaf,
            CreateNodeFn(self),
            size
        ));

        node->header().ctr_type_hash() = self.hash();
        
        node->set_root(false);
        node->set_leaf(leaf);

        node->level() = level;

        self.ctr_prepare_node(node);

        if (leaf) {
            self.ctr_layout_leaf_node(node);
        }
        else {
            self.ctr_layout_branch_node(node);
        }

        return node;
    }

    struct InitRootMetadataFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.init_root_metadata(std::forward<decltype(args)>(args)...);
        }
    };
    Expected<TreeNodePtr> ctr_create_root_node(this const MyType& self, int16_t level, bool leaf, int32_t size = -1)
    {

        if (size == -1 && self.root().is_set())
        {
            LOGOS_TRY(auto root_block, self.ctr_get_block(self.root()));
            const Metadata* meta = get<const Metadata>(root_block->allocator(), METADATA_IDX);
            size = meta->memory_block_size();
        }

        size = self.ctr_node_size(true, leaf, size);

        LOGOS_TRY(auto node, self.node_dispatcher().dispatch2(
            leaf,
            CreateNodeFn(self), size
        ));

        node->header().ctr_type_hash() = self.hash();
        
        node->set_root(true);
        node->set_leaf(leaf);

        node->level() = level;

        self.ctr_prepare_node(node);

        if (self.root().is_set())
        {
            LOGOS_TRY(auto root_block, self.ctr_get_block(self.root()));
            node->copy_metadata_from(root_block.block());
        }
        else {
            self.node_dispatcher().dispatch(node, InitRootMetadataFn());

            Metadata& meta = *get<Metadata>(node->allocator(), METADATA_IDX);
            meta = self.ctr_create_new_root_metadata();

            BranchNodeExtDataPkdTuple* branch_tuple = get<BranchNodeExtDataPkdTuple>(
                        node->allocator(), BRANCH_EXT_DATA_IDX
            );

            branch_tuple->set_value(self.branch_node_ext_data());

            LeafNodeExtDataPkdTuple* leaf_tuple = get<LeafNodeExtDataPkdTuple>(
                        node->allocator(), LEAF_EXT_DATA_IDX
            );

            leaf_tuple->set_value(self.leaf_node_ext_data());
        }

        if (leaf) {
            self.ctr_layout_leaf_node(node);
        }
        else {
            self.ctr_layout_branch_node(node);
        }

        return node;
    }

    Expected<TreeNodePtr> ctr_create_node(this const MyType& self, int16_t level, bool root, bool leaf, int32_t size = -1)
    {
        if (root) {
            return self.ctr_create_root_node(level, leaf, size);
        }
        else {
            return self.createNonRootNode(level, leaf, size);
        }
    }

    template <typename Node>
    void ctr_prepare_node(this const MyType& self, Node&& node)
    {
        return node.prepare();
    }

    struct PrepareNodeFn {
        const MyType& me_;
        auto treeNode(auto&& node, auto&&... args) const {
            return me_.ctr_prepare_node(std::forward<decltype(node)>(node), std::forward<decltype(args)>(args)...);
        }
    };

    void ctr_prepare_node(this const MyType& self, TreeNodePtr& node)
    {
        return self.node_dispatcher().dispatch(node, PrepareNodeFn(self));
    }


 public:




    // Called from the container's constructor, which still throws
    // (TEMPORARY, the container types are the next step).
    void do_create_ctr(this MyType& self, const CtrID& ctr_id, const ContainerTypeName& ctr_type_name)
    {
        value_or_throw(self.ctr_create_ctr(ctr_id, ctr_type_name));
    }

    Expected<void> ctr_create_ctr(this MyType& self, const CtrID& ctr_id, const ContainerTypeName& ctr_type_name)
    {

        self.init_dispatchers();

        LOGOS_TRY(auto has_root, self.store().hasRoot(ctr_id));

        if (has_root)
        {
            return make_error(ErrorCode::CONFLICT, "Container with name {} already exists", ctr_id);
        }

        // A container's types may be refused (a Writ key type that is not
        // Ordered).
        if constexpr (std::is_void_v<decltype(self.configure_types(ctr_type_name, self.branch_node_ext_data(), self.leaf_node_ext_data()))>) {
            self.configure_types(ctr_type_name, self.branch_node_ext_data(), self.leaf_node_ext_data());
        }
        else {
            LOGOS_TRY_VOID(self.configure_types(ctr_type_name, self.branch_node_ext_data(), self.leaf_node_ext_data()));
        }

        // Not in a store with blocks too small for its nodes.
        LOGOS_TRY_VOID(self.ctr_check_node_sizes(-1));

        // The root at its size (a type whose root is larger than 4K: a
        // refill for it failed the snapshot).
        LOGOS_TRY_VOID(self.store().reserve_blocks(ctr_id, 1, self.ctr_node_size(true, true, -1)));
        LOGOS_TRY(auto node, self.createRootLeaf());

        return self.set_root(node->id());
    }

public:
};

// The layout of a new leaf node. A container whose leaves need more than
// the default layout overrides it (AllocationMap).
template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) LeafLayoutPart {
    using MyType = bt::WriteCtr<Ctx>;
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;

    struct LayoutNodeFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.layout(std::forward<decltype(args)>(args)...);
        }
    };

    void ctr_layout_leaf_node(this const MyType& self, const TreeNodePtr& node)
    {
        return self.leaf_dispatcher().dispatch(node, LayoutNodeFn());
    }
};

} // namespace bt


}
