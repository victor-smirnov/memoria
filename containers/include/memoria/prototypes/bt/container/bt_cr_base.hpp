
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
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/core/types/algo.hpp>
#include <memoria/core/tools/static_array.hpp>
#include <memoria/core/memory/object_pool.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_tree_path.hpp>


#include <memoria/core/meta/list.hpp>
#include <memoria/core/packed/misc/packed_tuple.hpp>
#include <memoria/core/packed/misc/packed_map.hpp>
#include <memoria/core/packed/misc/packed_map_so.hpp>

#include <iostream>
#include <type_traits>

namespace memoria::bt {

// What every B-tree container reads from its root node: the dispatchers,
// the metadata, the properties and references, and the initialization of a
// container from an existing root. The state is in CtrCore
// (factory/assembly.hpp).
template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) BasePart {
    using MyType = bt::ReadCtr<Ctx>;

    using Profile           = typename Ctx::profile;
    using ApiProfileT       = ApiProfile<Profile>;
    using ROAllocator       = ProfileStoreType<Profile>;
    using BlockID           = ProfileBlockID<Profile>;
    using CtrID             = ProfileCtrID<Profile>;
    using SnapshotID        = ProfileSnapshotID<Profile>;
    using SharedBlockConstPtr = ProfileSharedBlockConstPtr<Profile>;

    using TreeNodePtr       = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr  = typename Ctx::nodes::TreeNodeConstPtr;
    using Metadata          = typename Ctx::nodes::Metadata;

    using NodeDispatcher    = typename Ctx::nodes::NodeDispatcher;
    using LeafDispatcher    = typename Ctx::nodes::LeafDispatcher;
    using BranchDispatcher  = typename Ctx::nodes::BranchDispatcher;
    using DefaultDispatcher = typename Ctx::nodes::DefaultDispatcher;
    using TreeDispatcher    = typename Ctx::nodes::TreeDispatcher;

    using LeafNodeExtData           = typename Ctx::nodes::LeafNodeExtData;
    using BranchNodeExtData         = typename Ctx::nodes::BranchNodeExtData;
    using LeafNodeExtDataPkdTuple   = typename Ctx::nodes::LeafNodeExtDataPkdTuple;
    using BranchNodeExtDataPkdTuple = typename Ctx::nodes::BranchNodeExtDataPkdTuple;
    using CtrPropertiesMap          = typename Ctx::nodes::CtrPropertiesMap;
    using CtrReferencesMap          = typename Ctx::nodes::CtrReferencesMap;

    const NodeDispatcher& node_dispatcher(this const MyType& self) noexcept {
        return self.node_dispatcher_;
    }

    const LeafDispatcher& leaf_dispatcher(this const MyType& self) noexcept {
        return self.leaf_dispatcher_;
    }

    const BranchDispatcher& branch_dispatcher(this const MyType& self) noexcept {
        return self.branch_dispatcher_;
    }

    const DefaultDispatcher& default_dispatcher(this const MyType& self) noexcept {
        return self.default_dispatcher_;
    }

    const TreeDispatcher& tree_dispatcher(this const MyType& self) noexcept {
        return self.tree_dispatcher_;
    }

    LeafNodeExtData& leaf_node_ext_data(this const MyType& self) noexcept {
        return self.leaf_node_ext_data_;
    }

    BranchNodeExtData& branch_node_ext_data(this const MyType& self) noexcept {
        return self.branch_node_ext_data_;
    }

    Optional<U8String> get_ctr_property(this const MyType& self, U8StringView key)
    {
        auto root = value_or_throw(self.ctr_get_root_node());

        const CtrPropertiesMap* map = get<const CtrPropertiesMap>(root->allocator(), MyType::CTR_PROPERTIES_IDX);

        PackedMapSO<CtrPropertiesMap> map_so(const_cast<CtrPropertiesMap*>(map));

        auto res = map_so.find(key);

        if (res) {
            return Optional<U8String>(res.value());
        }
        else {
            return Optional<U8String>{};
        }
    }

    size_t ctr_properties(this const MyType& self)
    {
        auto root = value_or_throw(self.ctr_get_root_node());
        const CtrPropertiesMap* map = get<const CtrPropertiesMap>(root->allocator(), MyType::CTR_PROPERTIES_IDX);
        return map->size();
    }

    void for_each_ctr_property(this const MyType& self, std::function<void (U8StringView, U8StringView)> consumer)
    {
        auto root = value_or_throw(self.ctr_get_root_node());
        const CtrPropertiesMap* map = get<CtrPropertiesMap>(root->allocator(), MyType::CTR_PROPERTIES_IDX);
        PackedMapSO<CtrPropertiesMap> map_so(map);
        map_so.for_each(consumer);
    }

    Optional<CtrID> get_ctr_reference(this const MyType& self, U8StringView key)
    {
        auto root = value_or_throw(self.ctr_get_root_node());
        const CtrReferencesMap* map = get<CtrReferencesMap>(root->allocator(), MyType::CTR_REFERENCES_IDX);
        PackedMapSO<CtrReferencesMap> map_so(map);
        return map_so.find(key);
    }

    size_t ctr_references(this const MyType& self)
    {
        auto root = value_or_throw(self.ctr_get_root_node());
        const CtrReferencesMap* map = get<const CtrReferencesMap>(root->allocator(), MyType::CTR_REFERENCES_IDX);
        return map->size();
    }

    void for_each_ctr_reference(this const MyType& self, std::function<void (U8StringView, const CtrID&)> consumer)
    {
        auto root = value_or_throw(self.ctr_get_root_node());
        const CtrReferencesMap* map = get<CtrReferencesMap>(root->allocator(), MyType::CTR_REFERENCES_IDX);
        PackedMapSO<CtrReferencesMap> map_so(map);
        map_so.for_each(consumer);
    }

    SnapshotID snapshot_id(this const MyType& self) noexcept {
        return self.store().snaphsot_Id();
    }


    static CtrID ctr_get_model_name(const TreeNodeConstPtr& root) {
        return ctr_get_root_metadata(root).model_name();
    }

    static const Metadata& ctr_get_root_metadata(const TreeNodeConstPtr& node) {
        return node->root_metadata();
    }

    Expected<Metadata> ctr_get_root_metadata(this const MyType& self)
    {
        LOGOS_TRY(auto root, self.ctr_get_block(self.root()));
        return root->root_metadata();
    }

    // The size new nodes are made (set_new_block_size()); the store's
    // default when none is set. A container's smallest nodes may be larger
    // (ctr_node_size()).
    int32_t get_new_block_size(this const MyType& self)
    {
        auto root_block = value_or_throw(self.ctr_get_root_node());
        const Metadata* meta = get<const Metadata>(root_block->allocator(), MyType::METADATA_IDX);
        int32_t size = meta->memory_block_size();
        return size > 0 ? size : self.store().default_block_size();
    }

    static CtrBlockDescription<ApiProfileT> describe_block(const BlockID& node_id, ROAllocator* alloc)
    {
        auto tmp = value_or_throw(alloc->getBlock(node_id));
        TreeNodeConstPtr node = tmp;

        int32_t size = node->header().memory_block_size();
        bool leaf = node->is_leaf();
        bool root = node->is_root();

        uint64_t offset{};
        return CtrBlockDescription<ApiProfileT>(size, CtrID{}, root, leaf, offset);
    }

    // Reads the container's state from its root node; returns its name.
    CtrID do_init_ctr(this MyType& self, const SharedBlockConstPtr& node)
    {
        self.init_dispatchers();

        if (node->ctr_type_hash() == MyType::CONTAINER_HASH)
        {
            TreeNodeConstPtr root_node = node;

            self.set_root_id(root_node->id());

            const auto* branch_tuple = get<BranchNodeExtDataPkdTuple>(root_node->allocator(), MyType::BRANCH_EXT_DATA_IDX);
            const auto* leaf_tuple   = get<LeafNodeExtDataPkdTuple>(root_node->allocator(), MyType::LEAF_EXT_DATA_IDX);
            const auto* meta         = get<Metadata>(root_node->allocator(), MyType::METADATA_IDX);

            branch_tuple->get_value(self.branch_node_ext_data_);
            leaf_tuple->get_value(self.leaf_node_ext_data_);

            return meta->model_name();
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Invalid container type: {}", node->ctr_type_hash()).do_throw();
        }
    }

    void init_dispatchers(this MyType& self)
    {
        self.node_dispatcher_.set_ctr(&self);
        self.leaf_dispatcher_.set_ctr(&self);
        self.branch_dispatcher_.set_ctr(&self);
        self.default_dispatcher_.set_ctr(&self);
        self.tree_dispatcher_.set_ctr(&self);
    }
};

}
