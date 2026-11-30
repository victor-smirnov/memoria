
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

        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, level));
        return self.ctr_resize_block(path, level, memory_block_size * 2);
    }

    Expected<void> ctr_downsize_node(this MyType& self, TreePathT& path, size_t level)
    {
        size_t memory_block_size = path[level]->header().memory_block_size();

        size_t used_memory_block_size = path[level]->used_memory_block_size();

        size_t min_block_size = 8192;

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


    void set_ctr_property(this MyType& self, U8StringView key, U8StringView value)
    {
        return self.ctr_mutate([&]{
            return self.ctr_set_ctr_property(key, value);
        });
    }

    Expected<void> ctr_set_ctr_property(this MyType& self, U8StringView key, U8StringView value)
    {

        LOGOS_TRY(auto root, self.ctr_get_root_node());

        TreePathT path = TreePathT::build(root, 1);

        CtrPropertiesMap* map = get<CtrPropertiesMap>(path.root().as_mutable()->allocator(), CTR_PROPERTIES_IDX);

        PackedMapSO<CtrPropertiesMap> map_so(map);

        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));
        map_so.setup(get<CtrPropertiesMap>(path.root().as_mutable()->allocator(), CTR_PROPERTIES_IDX));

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
        return self.ctr_mutate([&]{
            return self.ctr_set_ctr_reference(key, value);
        });
    }

    Expected<void> ctr_set_ctr_reference(this MyType& self, U8StringView key, const CtrID& value)
    {
        LOGOS_TRY(auto root, self.ctr_get_root_node());
        TreePathT path = TreePathT::build(root, 1);

        CtrReferencesMap* map = get<CtrReferencesMap>(path.root().as_mutable()->allocator(), CTR_REFERENCES_IDX);

        PackedMapSO<CtrReferencesMap> map_so(map);

        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));
        map_so.setup(get<CtrReferencesMap>(path.root().as_mutable()->allocator(), CTR_REFERENCES_IDX));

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
    Expected<TreeNodePtr> createNonRootNode(this const MyType& self, int16_t level, bool leaf, int32_t size = -1)
    {

        if (size == -1)
        {
            LOGOS_TRY(auto root_block, self.ctr_get_block(self.root()));
            const Metadata* meta = get<const Metadata>(root_block->allocator(), METADATA_IDX);
            size = meta->memory_block_size();
        }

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

        self.configure_types(ctr_type_name, self.branch_node_ext_data(), self.leaf_node_ext_data());

        LOGOS_TRY_VOID(self.store().reserve_blocks(ctr_id, 1, -1));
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
