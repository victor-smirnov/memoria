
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

#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/core/strings/string.hpp>
#include <memoria/core/error_adapters.hpp>

#include <memoria/prototypes/bt/nodes/branch_node_so.hpp>
#include <memoria/prototypes/bt/nodes/leaf_node_so.hpp>


#include <iostream>

namespace memoria {

namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) ToolsPart {
    using MyType = bt::ReadCtr<Ctx>;


    using Profile = typename Ctx::profile;
    using BlockID = ProfileBlockID<typename Ctx::profile>;
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using Position = typename Ctx::layout::Position;
    using TreePathT = typename Ctx::nodes::TreePathT;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;


public:
    // ctr_update_path and ctr_cow_clone_path are write parts' members; an
    // iterator over the read-only container type calls them through
    // CtrCore's writable_update_path and writable_cow_clone_path.

    // Reads a node. The store validated the block when it was loaded, so
    // the node's structure can be trusted from here on; the errors are I/O
    // and CORRUPT_DATA from that validation.
    //
    // On the hot path of every navigation: the block is moved once, from the
    // store's result into this one.
    Expected<TreeNodeConstPtr> ctr_get_block(this const MyType& self, const BlockID& block_id)
    {
        auto block = self.store().getBlock(block_id);
        if (MMA_UNLIKELY(!block)) {
            return with_context(std::move(block.error()),
                "while reading node {} of container {}", block_id, self.name()
            );
        }
        return Expected<TreeNodeConstPtr>(std::in_place, std::move(*block));
    }


    // The root node: the one the container keeps (CtrCore::root_node_) while
    // it is the root, or the store's. Checked either way (a root, of this
    // container): a block can change in place under a kept handle.
    Expected<TreeNodeConstPtr> ctr_get_root_node(this const MyType& self)
    {
        const bool kept = self.root_node_.isSet() && self.root_node_->id() == self.root();
        TreeNodeConstPtr root;
        if (kept) [[likely]] {
            root = self.root_node_;
        }
        else {
            // A dropped container's handle (Q-R17: a null root dereferenced).
            if (MMA_UNLIKELY(!self.root().isSet())) {
                self.root_node_ = {};
                return make_error(ErrorCode::NOT_FOUND, "Container {} has been dropped", self.name());
            }
            LOGOS_TRY(auto block, self.ctr_get_block(self.root()));
            root = std::move(block);
        }
        if (MMA_UNLIKELY(root.isSet() && (!root->is_root() || root->header().ctr_type_hash() != self.hash()))) {
            self.root_node_ = {};
            return make_error(ErrorCode::CORRUPT_DATA,
                "The root node {} of container {} is not its root: root {}, container type {}",
                root->id(), self.name(), root->is_root(), root->header().ctr_type_hash()
            );
        }
        if (!kept && self.store_holder_) {
            self.root_node_ = root;
        }
        return root;
    }

    // TEMPORARY: the boundary between the B-tree, which returns Expected,
    // and the container API above it, which still throws
    // (docs/error-model.md). A read returns the value or throws the error.
    // A mutation also fails the snapshot: its trees may be changed halfway,
    // so the store allows only a rollback afterwards.
    template <typename T>
    T mutation_value_or_throw(this const MyType& self, Expected<T>&& result)
    {
        if (MMA_UNLIKELY(!result)) {
            self.store().mark_failed(result.error());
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
    auto ctr_mutate(this MyType& self, Fn&& fn, size_t paths = 1) -> typename std::invoke_result_t<Fn>::value_type
    {
        return self.ctr_mutate_as(false, std::forward<Fn>(fn), paths);
    }

    // A removal: it may spend the room a store keeps for removals
    // (IStoreBase::reserve_blocks_to_free()), so that a store refused an
    // insert for space can still remove.
    template <typename Fn>
    auto ctr_mutate_freeing(this MyType& self, Fn&& fn, size_t paths = 1) -> typename std::invoke_result_t<Fn>::value_type
    {
        return self.ctr_mutate_as(true, std::forward<Fn>(fn), paths);
    }

    template <typename Fn>
    auto ctr_mutate_as(this MyType& self, bool frees, Fn&& fn, size_t paths) -> typename std::invoke_result_t<Fn>::value_type
    {
        // Nothing has changed yet: out of space here leaves the snapshot
        // usable. A store with nothing to reserve still refuses a snapshot
        // that is not writable or has failed.
        // B5 Pre: a dropped container (no root) is NOT_FOUND here, before
        // anything changes (its mutation read a null block ID and failed the
        // snapshot).
        if (MMA_UNLIKELY(!self.root().is_set())) {
            throw_error(make_error(ErrorCode::NOT_FOUND,
                "container {}: it has no root (dropped in this snapshot)", self.name()));
        }
        if (MMA_UNLIKELY(self.mutating_)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "container {}: changed by a function it called mid-operation (a batch's producer, "
                "a callback); change it after the operation returns", self.name()));
        }
        if (self.store().reserves_space()) {
            value_or_throw(self.ctr_reserve_for_update(paths, frees));
        }
        else {
            value_or_throw(self.store().reserve_blocks(self.name(), 0, -1));
        }

        self.mutations_++;
        self.mutating_ = true;
        struct Clear {
            bool& flag;
            ~Clear() noexcept { flag = false; }
        } clear{self.mutating_};
        return self.mutation_value_or_throw(std::forward<Fn>(fn)());
    }

    // A point of a mutation where the tree is whole and the operation holds
    // nothing of it (it finds its place anew after): `fn` may change the
    // container. The allocation map's leaf walks (setup_bits(), touch_bits())
    // refill the store's allocation pool there, which updates the map
    // (T-R10: refused as a re-entry, the commit of a store failed).
    template <typename Fn>
    void ctr_reentry_point(this const MyType& self, Fn&& fn)
    {
        struct Restore {
            bool& flag;
            ~Restore() noexcept { flag = true; }
        } restore{self.mutating_};
        self.mutating_ = false;
        std::forward<Fn>(fn)();
    }

    // A user function the container called (`what`'s) changed it: the
    // operation's iterators are stale. CONFLICT, before the operation
    // changes anything itself.
    void ctr_check_unchanged_by(this const MyType& self, uint64_t mutations, const char* what)
    {
        if (MMA_UNLIKELY(self.mutations_ != mutations)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "container {}: {}'s function changed the container; change it after the call returns",
                self.name(), what));
        }
    }

    // Space for an update of `paths` root-to-leaf paths of the tree before
    // anything changes (docs/error-model.md, "Failed mutations and space").
    // An update of one path copies at most its H nodes (copy on write),
    // splits each of them at most once and adds a new root (H + 1 new nodes),
    // and a merge copies a sibling's path (H more): 3H + 2 blocks per path
    // and stream. The nodes are counted at the root's block size, which is
    // the largest a node of the tree has.
    Expected<void> ctr_reserve_for_update(this const MyType& self, size_t paths = 1, bool frees = false)
    {
        if (!self.root().is_set()) {
            return {};
        }

        LOGOS_TRY(auto root, self.ctr_get_root_node());
        uint64_t height = static_cast<uint64_t>(root->level()) + 1;
        uint64_t streams = Ctx::layout::Streams;
        uint64_t blocks = paths * streams * (3 * height + 2);

        // New nodes are the container's new node size when it is larger than
        // the root (set_new_block_size() grew it; a split's new leaf is that
        // size, M-R11).
        LOGOS_TRY(auto metadata, self.ctr_get_root_metadata());
        const int32_t block_size = std::max<int32_t>(root->header().memory_block_size(), metadata.memory_block_size());

        if (frees) {
            return self.store().reserve_blocks_to_free(self.name(), blocks, block_size);
        }
        return self.store().reserve_blocks(self.name(), blocks, block_size);
    }




    struct MaxFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.max(std::forward<decltype(args)>(args)...);
        }
    };
    BranchNodeEntry ctr_get_node_max_keys(this const MyType& self, const TreeNodeConstPtr& node)
    {
        BranchNodeEntry entry;
        self.node_dispatcher().dispatch(node, MaxFn(), entry);
        return entry;
    }

    struct GetSizesFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.sizes(std::forward<decltype(args)>(args)...);
        }
    };
    Position ctr_get_leaf_sizes(this const MyType& self, const TreeNodeConstPtr& node)
    {
        return self.leaf_dispatcher().dispatch(node, GetSizesFn());
    }

    struct GetSizeFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.size(std::forward<decltype(args)>(args)...);
        }
    };
    auto ctr_get_node_size(this const MyType& self, const TreeNodeConstPtr& node, size_t stream)
    {
        return self.node_dispatcher().dispatch(node, GetSizeFn(), stream);
    }

    struct FindChildIdx {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.find_child_idx(std::forward<decltype(args)>(args)...);
        }
    };
    auto ctr_find_child_idx(this const MyType& self, const TreeNodeConstPtr& node, const BlockID& child_id)
    {
        return self.branch_dispatcher().dispatch(node, FindChildIdx(), child_id);
    }

    // A branch's column of the sizes of stream S's subtrees: where the
    // uptree prefixes read them (BlockIterState::BranchPrefixFn).
    template <size_t S>
    struct StreamSizes {
        using Paths = typename Ctx::layout::Paths;
        using LeafPath = IntList<static_cast<int32_t>(S), 0>;
        using BranchPath = typename Paths::template BranchPathOfLeaf<LeafPath>;
        static constexpr size_t column = static_cast<size_t>(Paths::template leaf_offset<LeafPath>);
    };

    template <size_t S>
    struct FirstChildWithEntriesFn {
        size_t treeNode(const auto& node, size_t from) const
        {
            using SS = StreamSizes<S>;
            const size_t size = node.size();
            if (from >= size) {
                return size;
            }
            const auto sizes = node.template substream<typename SS::BranchPath>();
            for (size_t c = from; c < size; c++) {
                if (sizes.access(SS::column, c) != 0) {
                    return c;
                }
            }
            return size;
        }
    };

    // The first child of a branch, from `from`, whose subtree has entries of
    // stream S; the branch's size when none has.
    template <size_t S>
    size_t ctr_first_child_with_entries(this const MyType& self, const TreeNodeConstPtr& node, size_t from)
    {
        return self.branch_dispatcher().dispatch(node, FirstChildWithEntriesFn<S>(), from);
    }

    struct ChildrenSizesFn {
        template <size_t S>
        static CtrSizeT prefix(const auto& node, size_t end)
        {
            using SS = StreamSizes<S>;
            return end ? static_cast<CtrSizeT>(node.template substream<typename SS::BranchPath>().sum(SS::column, end))
                       : CtrSizeT{};
        }

        void treeNode(const auto& node, size_t from, size_t to, Position& out) const
        {
            [&]<size_t... S>(std::index_sequence<S...>) {
                ((out[S] += prefix<S>(node, to) - prefix<S>(node, from)), ...);
            }(std::make_index_sequence<static_cast<size_t>(Ctx::layout::table.streams)>{});
        }
    };

    // Adds the sizes of the children [from, to) of a branch, in every
    // stream, to `out`.
    void ctr_add_children_sizes(this const MyType& self, const TreeNodeConstPtr& node, size_t from, size_t to, Position& out)
    {
        if (from < to) {
            self.branch_dispatcher().dispatch(node, ChildrenSizesFn(), from, to, out);
        }
    }

    // The index of a child in its parent. The path was built by descending
    // from the parent, so a child that is not there is a broken invariant of
    // the path (or a path used after the tree changed), not bad data.
    size_t ctr_get_child_idx(this const MyType& self, const TreeNodeConstPtr& node, const BlockID& child_id)
    {
        auto idx = self.ctr_find_child_idx(node, child_id);
        if (MMA_UNLIKELY(idx == std::numeric_limits<size_t>::max())) {
            panic("Child {} is not found in its parent node {}", child_id, node->id());
        }
        return idx;
    }

    // The index of the path's node at `level` in its parent, from the
    // path's hint where it is right (TreePath::child_idx_hint): a walk to
    // the next leaf searched the parent's children for it at every step,
    // 0.12 M instructions of a clone of 100000 values
    // (docs/packed-performance.md, 5.23).
    size_t ctr_get_child_idx_in_path(this const MyType& self, const TreePathT& path, size_t level)
    {
        const auto& parent = path[level + 1];
        auto idx = self.branch_dispatcher().dispatch(parent, FindChildIdx(), path[level]->id(), size_t{path.child_idx_hint(level)});
        if (MMA_UNLIKELY(idx == std::numeric_limits<size_t>::max())) {
            panic("Child {} is not found in its parent node {}", path[level]->id(), parent->id());
        }
#ifndef NDEBUG
        // The hint is taken only where the parent holds the child, and a
        // child is in its parent once: the index is the search's. Inserts
        // and removals rewrite a path's nodes and leave its hints stale;
        // this checks that a stale hint is never taken.
        const size_t searched = self.ctr_find_child_idx(parent, path[level]->id());
        if (MMA_UNLIKELY(searched != idx)) {
            panic("A path's hint gave child {} of node {} at {}, the search at {}", path[level]->id(), parent->id(), idx, searched);
        }
#endif
        return idx;
    }

    size_t ctr_get_parent_idx(this const MyType& self, const TreePathT& path, size_t level)
    {
        if (MMA_UNLIKELY(level + 1 >= path.size())) {
            // FIXME: What should we return here?
            return 0; // -1?
        }

        return self.ctr_get_child_idx(path[level + 1], path[level]->id());
    }

    void ctr_assign_path_nodes(this const MyType& self, const TreePathT& src, TreePathT& dst, size_t start_level = 0)
    {
        if (src.size() != dst.size()) {
            dst.resize(src.size());
        }

        for (size_t ll = start_level; ll < src.size(); ll++) {
            dst[ll] = src[ll];
        }
    }



    struct GenerateDataEventsFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.generateDataEvents(std::forward<decltype(args)>(args)...);
        }
    };

    // The node's data as an event stream to any handler; the text dump is one.
    void ctr_generate_data_events(this const MyType& self, const TreeNodeConstPtr& block, IBlockDataEventHandler& handler)
    {
        self.node_dispatcher().dispatch(block, GenerateDataEventsFn(), &handler);
    }

    void ctr_dump_node(this const MyType& self, const TreeNodeConstPtr& block, std::ostream& out = std::cout)
    {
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

    U8String ctr_describe_node(this const MyType& self, const TreeNodeConstPtr& block)
    {
        std::stringstream ss;
        self.ctr_dump_node(block, ss);
        return ss.str();
    }



public:

    bool ctr_is_the_same_sode(this const MyType& self, const TreeNodeConstPtr& node1, const TreeNodeConstPtr& node2)
    {
        return node1->id() == node2->id();
    }




    // A child of a branch node. Load-time validation checks each block on
    // its own (a branch holds no null child ID, and every block is a node of
    // a known type); what joins two blocks is checked here: the child is a
    // node of this container, one level down, and not a root.
    Expected<TreeNodeConstPtr> ctr_get_node_child(this const MyType& self, const TreeNodeConstPtr& node, size_t idx)
    {
        TreeNodeConstPtr child;
        LOGOS_TRY_VOID(self.ctr_get_node_child_into(node, idx, child));
        return child;
    }

    // ctr_get_node_child() into `child`: the navigation loops keep the
    // node in place instead of moving it through an Expected at each level.
    // `child` may be `node`.
    Expected<void> ctr_get_node_child_into(this const MyType& self, const TreeNodeConstPtr& node, size_t idx, TreeNodeConstPtr& child)
    {
        const ChildRef<BlockID> ref = self.ctr_get_child_ref(node, idx);
        const BlockID& child_id = ref.id();
        auto parent_level = node->level();
        auto parent_id = node->id();

        // E1 (docs/merkle-design.md 2.4): the store checks the child's seal
        // against the reference's hash when it loads the block.
        auto block = self.store().getChildBlock(child_id, ref.hash());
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

    Expected<TreeNodeConstPtr> ctr_get_node_last_child(this const MyType& self, const TreeNodeConstPtr& node)
    {
        return self.ctr_get_node_child(node, self.ctr_get_branch_node_size(node) - 1);
    }






    struct LeafSizesFn {
        template <typename Node, typename... Args>
        auto treeNode(Node&& node, Args&&...) {
            return node.sizes();
        }
    };


    auto ctr_leaf_sizes(this const MyType& self, const TreeNodeConstPtr& node)
    {
        return self.leaf_dispatcher().dispatch(node, LeafSizesFn());
    }

public:
    struct GetINodeDataFn {
        BlockID treeNode(auto&& node, auto&&... args) const {
            return node.value(std::forward<decltype(args)>(args)...);
        }
    };
    BlockID ctr_get_child_id(this const MyType& self, const TreeNodeConstPtr& node, size_t idx)
    {
        return self.branch_dispatcher().dispatch(node, GetINodeDataFn(), idx);
    }

    struct GetINodeRefFn {
        ChildRef<BlockID> treeNode(auto&& node, auto&&... args) const {
            return node.value(std::forward<decltype(args)>(args)...);
        }
    };
    // The child's ID and hash (docs/merkle-design.md 2.3).
    ChildRef<BlockID> ctr_get_child_ref(this const MyType& self, const TreeNodeConstPtr& node, size_t idx)
    {
        return self.branch_dispatcher().dispatch(node, GetINodeRefFn(), idx);
    }



    struct LayoutNodeFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.layout(std::forward<decltype(args)>(args)...);
        }
    };
    void ctr_layout_branch_node(this const MyType& self, const TreeNodePtr& node)
    {
        return self.branch_dispatcher().dispatch(node, LayoutNodeFn());
    }



public:




    struct ForAllIDsFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.forAllValues(std::forward<decltype(args)>(args)...);
        }
    };
    void ctr_for_all_ids(this const MyType& self, const TreeNodeConstPtr& node, size_t start, size_t end, std::function<void (const BlockID&)> fn)
    {
        return self.branch_dispatcher().dispatch(node, ForAllIDsFn(), start, end, fn);
    }

    // The child IDs of a branch node, for loops whose body can fail.
    std::vector<BlockID> ctr_get_child_ids(this const MyType& self, const TreeNodeConstPtr& node)
    {
        std::vector<BlockID> ids;
        std::function<void (const BlockID&)> fn = [&](const BlockID& id) {
            ids.push_back(id);
        };
        self.branch_dispatcher().dispatch(node, ForAllIDsFn(), fn);
        return ids;
    }


    struct GetLeafNodeStreamSizes {
        template <typename CtrT, typename T, typename... Args>
        Position treeNode(const LeafNodeSO<CtrT, T>& node, Args&&... args) const
        {
            return node.sizes();
        }
    };



    size_t ctr_get_branch_node_size(this const MyType& self, const TreeNodeConstPtr& node)
    {
        return self.branch_dispatcher().dispatch(node, GetSizeFn());
    }

public:

    Position ctr_get_leaf_stream_sizes(this const MyType& self, const TreeNodeConstPtr& node)
    {
        return self.leaf_dispatcher().dispatch(node, GetLeafNodeStreamSizes());
    }

public:


};

} // namespace bt


}
