
// Copyright 2015-2025 Victor Smirnov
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

#include <memoria/prototypes/bt/tools/bt_tools.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/core/packed/tools/packed_allocator_types.hpp>


#include <memoria/prototypes/bt/nodes/branch_node.hpp>

#include <vector>

namespace memoria {

namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) BranchCommonPart {
    using MyType = bt::WriteCtr<Ctx>;

public:
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreePathT = typename Ctx::nodes::TreePathT;
    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;
    using BlockID = ProfileBlockID<typename Ctx::profile>;


public:

    using SplitFn = std::function<void (const TreeNodePtr&, const TreeNodePtr&)>;


    struct SetChildIDFn {
        template <typename CtrT, typename T>
        BlockID treeNode(BranchNodeSO<CtrT, T>& node, size_t child_idx, const BlockID& child_id) const
        {
            auto old_value = node.value(child_idx);
            node.value(child_idx) = child_id;

            return old_value;
        }
    };

    Expected<BlockID> ctr_set_child_id(this MyType& self, const TreeNodePtr& node, size_t child_idx, const BlockID& child_id)
    {
        LOGOS_TRY_VOID(self.ctr_update_block_guard(node));
        return self.branch_dispatcher().dispatch(node, SetChildIDFn(), child_idx, child_id);
    }

    Expected<void> ctr_create_new_root_block(this MyType& self, TreePathT& path);

    struct GetNonLeafCapacityFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.capacity(std::forward<decltype(args)>(args)...);
        }
    };
    size_t ctr_get_branch_node_capacity(this const MyType& self, const TreeNodeConstPtr& node)
    {
        return self.branch_dispatcher().dispatch(node, GetNonLeafCapacityFn());
    }


    struct SplitNodeFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.split_to(std::forward<decltype(args)>(args)...);
        }
    };
    void ctr_split_branch_node(this MyType& self, const TreeNodePtr& src, const TreeNodePtr& tgt, size_t split_at);

    struct TryMergeNodesFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.merge_with(std::forward<decltype(args)>(args)...);
        }
    };
    Expected<bool> ctr_try_merge_branch_nodes(this MyType& self, TreePathT& tgt_path, const TreePathT& src_path, size_t level);
    Expected<bool> ctr_merge_branch_nodes(this MyType& self, TreePathT& tgt_path, TreePathT& src_path, size_t level, bool only_if_same_parent = false);

    struct InsertFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.insert(std::forward<decltype(args)>(args)...);
        }
    };
    Expected<PkdUpdateStatus> ctr_insert_to_branch_node(this MyType& self, TreePathT& path,
            size_t level,
            size_t idx,
            const BranchNodeEntry& keys,
            const BlockID& id);

    Expected<void> ctr_split_path(this MyType& self, TreePathT& path,
            size_t level,
            size_t split_at);

    Expected<void> ctr_split_path_raw(this MyType& self, TreePathT& path,
            size_t level,
            size_t split_at);

    Expected<void> ctr_split_node(this MyType& self, TreePathT& path,
            size_t level,
            const SplitFn& split_fn)
    {
        LOGOS_TRY_VOID(self.ctr_split_node_raw(path, level, split_fn));
        return self.ctr_expect_prev_node(path, level);
    }

    Expected<void> ctr_split_node_raw(this MyType& self, TreePathT& path,
            size_t level,
            const SplitFn& split_fn);

    struct RemoveSpaceFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.try_remove_entries(std::forward<decltype(args)>(args)...);
        }
    };
    Expected<void> ctr_remove_branch_content(this MyType& self, TreePathT& path, size_t level, size_t start, size_t end);
};

} // namespace bt



template <typename Ctx>
Expected<PkdUpdateStatus> bt::BranchCommonPart<Ctx>::ctr_insert_to_branch_node(this MyType& self, TreePathT& path,
        size_t level,
        size_t idx,
        const BranchNodeEntry& sums,
        const BlockID& id)
{

        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, level));

        LOGOS_TRY_VOID(self.ctr_update_block_guard(path[level]));
        TreeNodeConstPtr node = path[level];

        PkdUpdateStatus status = self.branch_dispatcher().dispatch(node.as_mutable(), InsertFn(), idx, sums, id);
        if (is_success(status)) {
            if (!node->is_root())
            {
                LOGOS_TRY_VOID(self.ctr_update_path(path, level));
            }
        }

        return status;
}


template <typename Ctx>
void bt::BranchCommonPart<Ctx>::ctr_split_branch_node(this MyType& self, const TreeNodePtr& src, const TreeNodePtr& tgt, size_t split_at)
{
    return self.branch_dispatcher().dispatch(src, tgt, SplitNodeFn(), split_at);
}


template <typename Ctx>
Expected<void> bt::BranchCommonPart<Ctx>::ctr_create_new_root_block(this MyType& self, TreePathT& path)
{

    LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));

    TreeNodeConstPtr root = path.root();

    LOGOS_TRY(auto new_root, self.ctr_create_node(root->level() + 1, true, false, root->header().memory_block_size()));

    LOGOS_TRY_VOID(self.ctr_copy_root_metadata(root, new_root));
    LOGOS_TRY_VOID(self.ctr_root_to_node(root.as_mutable()));

    auto max = self.ctr_get_node_max_keys(root);

    path.add_root(new_root.as_immutable());

    LOGOS_TRY(auto status_178, self.ctr_insert_to_branch_node(path, new_root->level(), 0, max, root->id()));
    assert_success(status_178);

    LOGOS_TRY_VOID(self.ctr_ref_block(root));

    return self.set_root(new_root->id());
}

template <typename Ctx>
Expected<bool> bt::BranchCommonPart<Ctx>::ctr_try_merge_branch_nodes(this MyType& self, TreePathT& tgt_path, const TreePathT& src_path, size_t level)
{

    self.ctr_check_same_paths(tgt_path, src_path, level + 1);

    auto parent_idx = self.ctr_get_parent_idx(src_path, level);
    LOGOS_TRY_VOID(self.ctr_cow_clone_path(tgt_path, level));

    TreeNodeConstPtr src = src_path[level];
    TreeNodeConstPtr tgt = tgt_path[level];

    LOGOS_TRY_VOID(self.ctr_update_block_guard(tgt));

    auto res = self.branch_dispatcher().dispatch_1st_const(src, tgt.as_mutable(), TryMergeNodesFn());
    if (!is_success(res)) {
        return false;
    }

    // FIXME: in case of 'packed error' (that shouldn't happen),
    // the tree is in inconsistent state. So we need to backup the parent node too.
    LOGOS_TRY_VOID(self.ctr_remove_branch_node_entry(tgt_path, level + 1, parent_idx));

    LOGOS_TRY_VOID(self.ctr_cow_ref_children_after_merge(src));
    self.ctr_content_moved_from(src->id());

    LOGOS_TRY_VOID(self.ctr_update_path(tgt_path, level));
    LOGOS_TRY_VOID(self.ctr_remove_merged_node(src->id()));

    return true;
}


template <typename Ctx>
Expected<bool> bt::BranchCommonPart<Ctx>::ctr_merge_branch_nodes(this MyType& self, TreePathT& tgt_path,
        TreePathT& src_path,
        size_t level,
        bool only_if_same_parent)
{

    auto is_same_parent = self.ctr_is_the_same_parent(tgt_path, src_path, level);
    if (is_same_parent)
    {
        LOGOS_TRY(auto merged, self.ctr_try_merge_branch_nodes(tgt_path, src_path, level));
        if (!merged)
        {
            self.ctr_assign_path_nodes(tgt_path, src_path, level);
            LOGOS_TRY_VOID(self.ctr_expect_next_node(src_path, level));
        }

        return merged;
    }
    else if (!only_if_same_parent)
    {
        LOGOS_TRY(auto merged, self.ctr_merge_branch_nodes(tgt_path, src_path, level + 1));
        if (merged)
        {
            self.ctr_assign_path_nodes(tgt_path, src_path, level);
            LOGOS_TRY_VOID(self.ctr_expect_next_node(src_path, level));

            return self.ctr_try_merge_branch_nodes(tgt_path, src_path, level);
        }
        else
        {
            self.ctr_assign_path_nodes(tgt_path, src_path, level);
            LOGOS_TRY_VOID(self.ctr_expect_next_node(src_path, level));
        }
    }

    return false;
}




template <typename Ctx>
Expected<void> bt::BranchCommonPart<Ctx>::ctr_split_node_raw(this MyType& self, TreePathT& path,
        size_t level,
        const SplitFn& split_fn)
{

    if (level + 1 == path.size())
    {
        LOGOS_TRY_VOID(self.ctr_create_new_root_block(path));
    }

    TreeNodeConstPtr left_node = path[level];
    // FIXME: must update the node here!!!

    // A new leaf is at least the size the container's new leaves are: the
    // entry pre-checks size their trial leaf so (ctr_entry_fits_empty_leaf()),
    // and after set_new_block_size() grew it an entry that fits it came here
    // and found only leaves of the old size (M-R11: it failed in the
    // mutation, and the snapshot with it).
    int32_t right_size = left_node->header().memory_block_size();
    if (left_node->is_leaf()) {
        LOGOS_TRY(int32_t new_leaf_size, self.ctr_new_leaf_size());
        right_size = std::max(right_size, new_leaf_size);
    }
    LOGOS_TRY(auto right_node, self.ctr_create_node(level, false, left_node->is_leaf(), right_size));

    split_fn(left_node.as_mutable(), right_node);

    auto right_max = self.ctr_get_node_max_keys(right_node.as_immutable());

    LOGOS_TRY_VOID(self.ctr_update_path(path, level));

    auto new_parent_idx = self.ctr_get_child_idx(path[level + 1], path[level]->id());

    LOGOS_TRY(PkdUpdateStatus insertion_status, self.ctr_insert_to_branch_node(path, level + 1, new_parent_idx + 1, right_max, right_node->id()));
    if (!is_success(insertion_status))
    {
        auto parent_size = self.ctr_get_node_size(path[level + 1], 0);
        size_t parent_split_idx = parent_size / 2;

        LOGOS_TRY_VOID(self.ctr_split_path_raw(path, level + 1, parent_split_idx));

        if (new_parent_idx < parent_split_idx)
        {
            TreePathT left_path(path, level + 1);
            LOGOS_TRY_VOID(self.ctr_expect_prev_node(left_path, level + 1));

            self.ctr_assign_path_nodes(
                        left_path,
                        path,
                        level + 1
                        );
        }
        else {
            new_parent_idx -= parent_split_idx;
        }

        LOGOS_TRY(PkdUpdateStatus right_path_insertion_status, self.ctr_insert_to_branch_node(
                    path,
                    level + 1,
                    new_parent_idx + 1,
                    right_max,
                    right_node->id()
                ));


        if (MMA_UNLIKELY(!is_success(right_path_insertion_status))) {
            // The parent has just been split: each half has room.
            panic("Can't insert node {} into the right path", right_node->id());
        }
    }

    path[level] = right_node.as_immutable();
    LOGOS_TRY_VOID(self.ctr_ref_block(right_node));

    self.ctr_check_path(path, level);

    return {};
}

template <typename Ctx>
Expected<void> bt::BranchCommonPart<Ctx>::ctr_split_path(this MyType& self, TreePathT& path,
        size_t level,
        size_t split_at)
{
    // it is assumed that level > 0


    return self.ctr_split_node(
                path,
                level,
                [&self, split_at](const TreeNodePtr& left, const TreeNodePtr& right)
    {
        self.ctr_split_branch_node(left, right, split_at);
    });
}

template <typename Ctx>
Expected<void> bt::BranchCommonPart<Ctx>::ctr_split_path_raw(this MyType& self, TreePathT& path,
        size_t level,
        size_t split_at)
{
    return self.ctr_split_node_raw(
                path,
                level,
                [&self, split_at](const TreeNodePtr& left, const TreeNodePtr& right)
    {
        self.ctr_split_branch_node(left, right, split_at);
    });
}

template <typename Ctx>
Expected<void> bt::BranchCommonPart<Ctx>::ctr_remove_branch_content(this MyType& self, TreePathT& path, size_t level, size_t start, size_t end)
{

    LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, level));
    LOGOS_TRY_VOID(self.ctr_update_block_guard(path[level]));

    // Each unref's error fails the removal (M-R11: ctr_for_all_ids() takes
    // a void function, the errors were dropped, and the subtrees leaked or
    // kept their references while the entries went).
    std::vector<BlockID> ids;
    self.ctr_for_all_ids(path[level], start, end, [&](const BlockID& id) {
        ids.push_back(id);
    });
    for (const BlockID& id: ids) {
        LOGOS_TRY_VOID(self.ctr_unref_block(id));
    }

    PkdUpdateStatus status = self.branch_dispatcher().dispatch(path[level].as_mutable(), RemoveSpaceFn(), start, end);
    assert_success(status);
    LOGOS_TRY_VOID(self.ctr_update_path(path, level));

    return {};
}

}
