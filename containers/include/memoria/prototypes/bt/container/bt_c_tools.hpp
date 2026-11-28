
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

#include <memoria/core/container/macros.hpp>
#include <memoria/core/strings/string.hpp>
#include <memoria/core/error_adapters.hpp>

#include <memoria/prototypes/bt/nodes/branch_node_so.hpp>
#include <memoria/prototypes/bt/nodes/leaf_node_so.hpp>

#include <memoria/prototypes/bt/bt_macros.hpp>

#include <iostream>

namespace memoria {

MEMORIA_V1_CONTAINER_PART_BEGIN(bt::ToolsName)

    using typename Base::Profile;
    using typename Base::BlockID;
    using typename Base::TreeNodePtr;
    using typename Base::TreeNodeConstPtr;
    using typename Base::Position;
    using typename Base::TreePathT;
    using typename Base::CtrSizeT;
    using typename Base::BranchNodeEntry;


public:
    virtual Expected<void> ctr_update_path(TreePathT& path, size_t level) {
        return make_error(ErrorCode::UNSUPPORTED, "Container {} is read-only", self().name());
    }
    virtual Expected<void> ctr_cow_clone_path(TreePathT& path, size_t level) {
        return make_error(ErrorCode::UNSUPPORTED, "Container {} is read-only", self().name());
    }

    // Reads a node. The store validated the block when it was loaded, so
    // the node's structure can be trusted from here on; the errors are I/O
    // and CORRUPT_DATA from that validation.
    //
    // On the hot path of every navigation: the block is moved once, from the
    // store's result into this one.
    Expected<TreeNodeConstPtr> ctr_get_block(const BlockID& block_id) const
    {
        auto& self = this->self();
        auto block = self.store().getBlock(block_id);
        if (MMA_UNLIKELY(!block)) {
            return with_context(std::move(block.error()),
                "while reading node {} of container {}", block_id, self.name()
            );
        }
        return Expected<TreeNodeConstPtr>(std::in_place, std::move(*block));
    }


    Expected<TreeNodeConstPtr> ctr_get_root_node() const
    {
        auto& self = this->self();
        LOGOS_TRY(auto root, self.ctr_get_block(self.root()));
        if (MMA_UNLIKELY(root.isSet() && (!root->is_root() || root->header().ctr_type_hash() != self.hash()))) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "The root node {} of container {} is not its root: root {}, container type {}",
                root->id(), self.name(), root->is_root(), root->header().ctr_type_hash()
            );
        }
        return root;
    }

    // TEMPORARY: the boundary between the B-tree, which returns Expected,
    // and the container API above it, which still throws
    // (docs/error-model.md). A read returns the value or throws the error.
    // A mutation also fails the snapshot: its trees may be changed halfway,
    // so the store allows only a rollback afterwards.
    template <typename T>
    T mutation_value_or_throw(Expected<T>&& result) const
    {
        if (MMA_UNLIKELY(!result)) {
            self().store().mark_failed(result.error());
            throw_error(std::move(result.error()));
        }

        if constexpr (!std::is_void_v<T>) {
            return std::move(*result);
        }
    }

    // A mutation of this container: reserves the blocks it may create in the
    // worst case (ctr_reserve_for_update()), runs `fn`, which returns
    // Expected, and converts its result at the container API boundary
    // (mutation_value_or_throw()).
    template <typename Fn>
    auto ctr_mutate(Fn&& fn, size_t paths = 1) -> typename std::invoke_result_t<Fn>::value_type
    {
        auto& self = this->self();
        // Nothing has changed yet: out of space here leaves the snapshot
        // usable. A store with nothing to reserve still refuses a snapshot
        // that is not writable or has failed.
        if (self.store().reserves_space()) {
            value_or_throw(self.ctr_reserve_for_update(paths));
        }
        else {
            value_or_throw(self.store().reserve_blocks(self.name(), 0, -1));
        }

        return mutation_value_or_throw(std::forward<Fn>(fn)());
    }

    // Space for an update of `paths` root-to-leaf paths of the tree before
    // anything changes (docs/error-model.md, "Failed mutations and space").
    // An update of one path copies at most its H nodes (copy on write),
    // splits each of them at most once and adds a new root (H + 1 new nodes),
    // and a merge copies a sibling's path (H more): 3H + 2 blocks per path
    // and stream. The nodes are counted at the root's block size, which is
    // the largest a node of the tree has.
    Expected<void> ctr_reserve_for_update(size_t paths = 1) const
    {
        auto& self = this->self();
        if (!self.root().is_set()) {
            return {};
        }

        LOGOS_TRY(auto root, self.ctr_get_root_node());
        uint64_t height = static_cast<uint64_t>(root->level()) + 1;
        uint64_t streams = MyType::Streams > 0 ? MyType::Streams : 1;
        uint64_t blocks = paths * streams * (3 * height + 2);

        return self.store().reserve_blocks(self.name(), blocks, root->header().memory_block_size());
    }


    MEMORIA_V1_DECLARE_NODE_FN(DumpBlockSizesFn, ctr_dump_block_sizes);
    void ctr_dump_block_sizes(const TreeNodeConstPtr& node) const
    {
        return self().leaf_dispatcher().dispatch(node, DumpBlockSizesFn());
    }


    MEMORIA_V1_DECLARE_NODE_FN(MaxFn, max);
    BranchNodeEntry ctr_get_node_max_keys(const TreeNodeConstPtr& node) const
    {
        BranchNodeEntry entry;
        self().node_dispatcher().dispatch(node, MaxFn(), entry);
        return entry;
    }

    MEMORIA_V1_DECLARE_NODE_FN(GetSizesFn, sizes);
    Position ctr_get_node_sizes(const TreeNodeConstPtr& node) const
    {
        return self().node_dispatcher().dispatch(node, GetSizesFn());
    }

    Position ctr_get_leaf_sizes(const TreeNodeConstPtr& node) const
    {
        return self().leaf_dispatcher().dispatch(node, GetSizesFn());
    }

    MEMORIA_V1_DECLARE_NODE_FN(GetSizeFn, size);
    auto ctr_get_node_size(const TreeNodeConstPtr& node, size_t stream) const
    {
        return self().node_dispatcher().dispatch(node, GetSizeFn(), stream);
    }

    MEMORIA_V1_DECLARE_NODE_FN(FindChildIdx, find_child_idx);
    auto ctr_find_child_idx(const TreeNodeConstPtr& node, const BlockID& child_id) const
    {
        return self().branch_dispatcher().dispatch(node, FindChildIdx(), child_id);
    }

    // The index of a child in its parent. The path was built by descending
    // from the parent, so a child that is not there is a broken invariant of
    // the path (or a path used after the tree changed), not bad data.
    size_t ctr_get_child_idx(const TreeNodeConstPtr& node, const BlockID& child_id) const
    {
        auto idx = ctr_find_child_idx(node, child_id);
        if (MMA_UNLIKELY(idx == std::numeric_limits<size_t>::max())) {
            panic("Child {} is not found in its parent node {}", child_id, node->id());
        }
        return idx;
    }

    size_t ctr_get_parent_idx(const TreePathT& path, size_t level) const
    {
        if (MMA_UNLIKELY(level + 1 >= path.size())) {
            // FIXME: What should we return here?
            return 0; // -1?
        }

        return self().ctr_get_child_idx(path[level + 1], path[level]->id());
    }

    void ctr_assign_path_nodes(const TreePathT& src, TreePathT& dst, size_t start_level = 0) const
    {
        if (src.size() != dst.size()) {
            dst.resize(src.size());
        }

        for (size_t ll = start_level; ll < src.size(); ll++) {
            dst[ll] = src[ll];
        }
    }

    MEMORIA_V1_DECLARE_NODE_FN(CheckCapacitiesFn, checkCapacities);
    bool ctr_check_node_capacities(const TreeNodeConstPtr& node, const Position& sizes) const
    {
        return self().node_dispatcher().dispatch(node, CheckCapacitiesFn(), sizes);
    }


    MEMORIA_V1_DECLARE_NODE_FN(GenerateDataEventsFn, generateDataEvents);

    // The node's data as an event stream to any handler; the text dump is one.
    void ctr_generate_data_events(const TreeNodeConstPtr& block, IBlockDataEventHandler& handler) const
    {
        self().node_dispatcher().dispatch(block, GenerateDataEventsFn(), &handler);
    }

    void ctr_dump_node(const TreeNodeConstPtr& block, std::ostream& out = std::cout) const
    {
        const auto& self = this->self();
        if (block)
        {
            TextBlockDumper dumper(out);

            self.ctr_generate_data_events(block, dumper);

            out<<std::endl;
            out<<std::endl;
        }
        else {
            out << "NULL" << std::endl;
        }
    }

    U8String ctr_describe_node(const TreeNodeConstPtr& block) const
    {
        std::stringstream ss;
        self().ctr_dump_node(block, ss);
        return ss.str();
    }

    void ctr_dump_path(TreePathT& path, size_t level, std::ostream& out = std::cout) const
    {
        auto& self = this->self();

        out << "Path:" << std::endl;

        for (size_t ll = level; ll < path.size(); ll++)
        {
            self.ctr_dump_node(path[ll], out);
        }
    }


protected:

    bool ctr_is_the_same_sode(const TreeNodeConstPtr& node1, const TreeNodeConstPtr& node2) const
    {
        return node1->id() == node2->id();
    }




    // A child of a branch node. Load-time validation checks each block on
    // its own (a branch holds no null child ID, and every block is a node of
    // a known type); what joins two blocks is checked here: the child is a
    // node of this container, one level down, and not a root.
    Expected<TreeNodeConstPtr> ctr_get_node_child(const TreeNodeConstPtr& node, size_t idx) const
    {
        TreeNodeConstPtr child;
        LOGOS_TRY_VOID(ctr_get_node_child_into(node, idx, child));
        return child;
    }

    // ctr_get_node_child() into `child`: the navigation loops keep the
    // node in place instead of moving it through an Expected at each level.
    // `child` may be `node`.
    Expected<void> ctr_get_node_child_into(const TreeNodeConstPtr& node, size_t idx, TreeNodeConstPtr& child) const
    {
        auto& self = this->self();
        BlockID child_id = self.ctr_get_child_id(node, idx);
        auto parent_level = node->level();
        auto parent_id = node->id();

        auto block = self.store().getBlock(child_id);
        if (MMA_UNLIKELY(!block)) {
            return with_context(std::move(block.error()),
                "while reading node {} of container {}", child_id, self.name()
            );
        }
        child = TreeNodeConstPtr(std::move(*block));

        if (MMA_UNLIKELY(!child.isSet())) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "Branch node {} of container {} has no child at {}", parent_id, self.name(), idx
            );
        }

        if (MMA_UNLIKELY(
                child->header().ctr_type_hash() != self.hash() ||
                child->level() + 1 != parent_level ||
                child->is_root()
        )) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "Branch node {} of container {}: child {} at {} is not its child: level {}, root {}, container type {}",
                parent_id, self.name(), child->id(), idx, child->level(), child->is_root(), child->header().ctr_type_hash()
            );
        }

        return {};
    }

    Expected<TreeNodeConstPtr> ctr_get_node_last_child(const TreeNodeConstPtr& node) const
    {
        auto& self = this->self();
        return self.ctr_get_node_child(node, self.ctr_get_branch_node_size(node) - 1);
    }

    MEMORIA_V1_DECLARE_NODE_FN(NodeStreamSizesFn, size_sums);
    Position ctr_node_stream_sizes(const TreeNodeConstPtr& node) const
    {
        return self().node_dispatcher().dispatch(node, NodeStreamSizesFn());
    }



    MEMORIA_V1_DECLARE_NODE_FN(SumsFn, sums);
    void ctr_sums(const TreeNodeConstPtr& node, size_t start, size_t end, BranchNodeEntry& sums) const
    {
        return self().branch_dispatcher().dispatch(node, SumsFn(), start, end, sums);
    }


    void ctr_sums(const TreeNodeConstPtr& node, const Position& start, const Position& end, BranchNodeEntry& sums) const
    {
        return self().leaf_dispatcher().dispatch(node, SumsFn(), start, end, sums);
    }

    template <typename Path>
    struct LeafSumsFn {
        template <typename Node, typename... Args>
        auto treeNode(Node&& node, Args&&... args) {
            return node.template leaf_sums<Path>(std::forward<Args>(args)...);
        }
    };

    struct LeafSizesFn {
        template <typename Node, typename... Args>
        auto treeNode(Node&& node, Args&&...) {
            return node.sizes();
        }
    };

    template <typename Path, typename... Args>
    auto ctr_leaf_sums(const TreeNodeConstPtr& node, Args&&... args) const
    {
        return self().leaf_dispatcher().dispatch(node, LeafSumsFn<Path>(), std::forward<Args>(args)...);
    }


    auto ctr_leaf_sizes(const TreeNodeConstPtr& node) const
    {
        return self().leaf_dispatcher().dispatch(node, LeafSizesFn());
    }

public:
    MEMORIA_V1_DECLARE_NODE_FN_RTN(GetINodeDataFn, value, BlockID);
    BlockID ctr_get_child_id(const TreeNodeConstPtr& node, size_t idx) const
    {
        return self().branch_dispatcher().dispatch(node, GetINodeDataFn(), idx);
    }



    MEMORIA_V1_DECLARE_NODE_FN(LayoutNodeFn, layout);
    void ctr_layout_branch_node(const TreeNodePtr& node) const
    {
        return self().branch_dispatcher().dispatch(node, LayoutNodeFn());
    }

    void ctr_layout_leaf_node(const TreeNodePtr& node) const
    {
        return self().leaf_dispatcher().dispatch(node, LayoutNodeFn());
    }


protected:
    MEMORIA_V1_DECLARE_NODE_FN(GetActiveStreamsFn, active_streams);
    uint64_t ctr_get_active_streams(const TreeNodeConstPtr& node) const
    {
        return self().node_dispatcher().dispatch(node, GetActiveStreamsFn());
    }


    MEMORIA_V1_DECLARE_NODE_FN(IsNodeEmpty, is_empty);
    bool ctr_is_node_empty(const TreeNodePtr& node)
    {
        return self().node_dispatcher().dispatch(node, IsNodeEmpty());
    }


    MEMORIA_V1_DECLARE_NODE_FN(ForAllIDsFn, forAllValues);
    void ctr_for_all_ids(const TreeNodeConstPtr& node, size_t start, size_t end, std::function<void (const BlockID&)> fn) const
    {
        return self().branch_dispatcher().dispatch(node, ForAllIDsFn(), start, end, fn);
    }

    void ctr_for_all_ids(const TreeNodeConstPtr& node, size_t start, std::function<void (const BlockID&)> fn) const
    {
        return self().branch_dispatcher().dispatch(node, ForAllIDsFn(), start, fn);
    }

    void ctr_for_all_ids(const TreeNodeConstPtr& node, std::function<void (const BlockID&)> fn) const
    {
        return self().branch_dispatcher().dispatch(node, ForAllIDsFn(), fn);
    }

    // The child IDs of a branch node, for loops whose body can fail.
    std::vector<BlockID> ctr_get_child_ids(const TreeNodeConstPtr& node) const
    {
        std::vector<BlockID> ids;
        std::function<void (const BlockID&)> fn = [&](const BlockID& id) {
            ids.push_back(id);
        };
        self().branch_dispatcher().dispatch(node, ForAllIDsFn(), fn);
        return ids;
    }


    struct GetBranchNodeChildernCount {
        template <typename CtrT, typename T, typename... Args>
        auto treeNode(BranchNodeSO<CtrT, T>& node, Args&&... args) const
        {
            return node->size();
        }
    };

    template <size_t Stream>
    struct GetLeafNodeStreamSize {
        template <typename CtrT, typename T, typename... Args>
        auto treeNode(const LeafNodeSO<CtrT, T>& node, Args&&... args) const
        {
            return node.template streamSize<Stream>();
        }
    };

    struct GetLeafNodeStreamSizes {
        template <typename CtrT, typename T, typename... Args>
        Position treeNode(const LeafNodeSO<CtrT, T>& node, Args&&... args) const
        {
            return node.sizes();
        }
    };

    size_t ctr_get_node_children_count(const TreeNodeConstPtr& node) const
    {
        return self().branch_dispatcher().dispatch(node, GetBranchNodeChildernCount());
    }



    size_t ctr_get_branch_node_size(const TreeNodeConstPtr& node) const
    {
        return self().branch_dispatcher().dispatch(node, GetSizeFn());
    }

public:

    template <size_t StreamIdx>
    size_t ctr_get_leaf_stream_size(const TreeNodeConstPtr& node) const
    {
        return self().leaf_dispatcher().dispatch(node, GetLeafNodeStreamSize<StreamIdx>());
    }

    Position ctr_get_leaf_stream_sizes(const TreeNodeConstPtr& node) const
    {
        return self().leaf_dispatcher().dispatch(node, GetLeafNodeStreamSizes());
    }

protected:

    template <typename SubstreamPath>
    struct GetPackedStructFn {
        template <typename CtrT, typename T>
        auto treeNode(LeafNodeSO<CtrT, T>& node) const
        {
            return node.template substream<SubstreamPath>();
        }

        template <typename CtrT, typename T>
        auto treeNode(const LeafNodeSO<CtrT, T>& node) const
        {
            return node.template substream<SubstreamPath>();
        }
    };


    // TODO: error handling
    template <typename SubstreamPath>
    auto ctr_get_packed_struct(const TreeNodeConstPtr& leaf) const
    {
        return self().leaf_dispatcher().dispatch(leaf, GetPackedStructFn<SubstreamPath>());
    }

    template <typename SubstreamPath>
    auto ctr_get_packed_struct(TreeNodePtr& leaf)
    {
        return self().leaf_dispatcher().dispatch(leaf, GetPackedStructFn<SubstreamPath>());
    }

MEMORIA_V1_CONTAINER_PART_END

#define M_TYPE      MEMORIA_V1_CONTAINER_TYPE(bt::ToolsName)
#define M_PARAMS    MEMORIA_V1_CONTAINER_TEMPLATE_PARAMS

#undef M_TYPE
#undef M_PARAMS

}
