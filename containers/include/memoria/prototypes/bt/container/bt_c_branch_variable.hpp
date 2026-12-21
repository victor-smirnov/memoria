
// Copyright 2013 Victor Smirnov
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
#include <memoria/core/tools/generic_error.hpp>

#include <vector>

namespace memoria {


namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write, bt::When::branch_variable) BranchVariablePart {
    using MyType = bt::WriteCtr<Ctx>;


    using BlockID = ProfileBlockID<typename Ctx::profile>;
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;
    using TreePathT = typename Ctx::nodes::TreePathT;

public:
    Expected<void> ctr_update_path(this MyType& self, TreePathT& path, size_t level)
    {

        if (!path[level]->is_root())
        {
            auto max_entry = self.ctr_get_node_max_keys(path[level]);
            return self.ctr_update_path(path, level, max_entry);
        }

        return {};
    }

    Expected<void> ctr_update_path(this MyType& self, TreePathT& path, size_t level, const BranchNodeEntry& entry);

public:


    struct TryRemoveNonLeafNodeEntryFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.try_remove_entries(std::forward<decltype(args)>(args)...);
        }
    };
    Expected<void> ctr_remove_branch_node_entry(this MyType& self, TreePathT& path, size_t level, size_t idx) ;

    struct UpdateNodeFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.update(std::forward<decltype(args)>(args)...);
        }
    };

    Expected<PkdUpdateStatus> ctr_update_branch_node(this MyType& self, const TreeNodeConstPtr& node, size_t idx, const BranchNodeEntry& entry);

    Expected<bool> ctr_update_branch_nodes(this MyType& self, TreePathT& path, size_t level, size_t& idx, const BranchNodeEntry& entry);
};

} // namespace bt



template <typename Ctx>
Expected<void> bt::BranchVariablePart<Ctx>::ctr_remove_branch_node_entry(this MyType& self, TreePathT& path, size_t level, size_t start)
{

    LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, level));

    TreeNodeConstPtr node = path[level];
    LOGOS_TRY_VOID(self.ctr_update_block_guard(node));

    PkdUpdateStatus status = self.branch_dispatcher().dispatch(node.as_mutable(), TryRemoveNonLeafNodeEntryFn(), start, start + 1);
    assert_success(status);

    LOGOS_TRY_VOID(self.ctr_update_path(path, level));

    return {};
}


template <typename Ctx>
Expected<PkdUpdateStatus> bt::BranchVariablePart<Ctx>::ctr_update_branch_node(this MyType& self, const TreeNodeConstPtr& node, size_t idx, const BranchNodeEntry& entry)
{

    // FIXME Must update node here!!!
    return self.branch_dispatcher().dispatch(node.as_mutable(), UpdateNodeFn(), idx, entry);
}



template <typename Ctx>
Expected<bool> bt::BranchVariablePart<Ctx>::ctr_update_branch_nodes(this MyType& self, TreePathT& path, size_t level, size_t& idx, const BranchNodeEntry& entry)
{

    bool updated_next_node = false;

    LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, level));
    LOGOS_TRY_VOID(self.ctr_update_block_guard(path[level]));

    LOGOS_TRY(auto status1, self.ctr_update_branch_node(path[level], idx, entry));

    if (!is_success(status1))
    {
        auto size = self.ctr_get_node_size(path[level], 0);
        size_t split_idx = size / 2;

        LOGOS_TRY_VOID(self.ctr_split_path_raw(path, level, split_idx));

        TreeNodeConstPtr node;

        if (idx < split_idx)
        {
            LOGOS_TRY_VOID(self.ctr_expect_prev_node(path, level));
        }
        else {
            idx -= split_idx;
            updated_next_node = true;
        }

        node = path[level];

        LOGOS_TRY(auto status2, self.ctr_update_branch_node(node, idx, entry));
        if (MMA_UNLIKELY(!is_success(status2))) {
            // A half of a split node always has room for one entry.
            panic("Branch node {}: the updated entry does not fit after a split", node->id());
        }
    }

    LOGOS_TRY_VOID(self.ctr_update_path(path, level));

    return updated_next_node;
}



template <typename Ctx>
Expected<void> bt::BranchVariablePart<Ctx>::ctr_update_path(this MyType& self, TreePathT& path, size_t level, const BranchNodeEntry& entry)
{

    auto parent_idx = self.ctr_get_parent_idx(path, level);

    LOGOS_TRY(bool in_next_half, self.ctr_update_branch_nodes(path, level + 1, parent_idx, entry));
    (void)in_next_half;

    // A split of the parent leaves path[level + 1] at the half that holds
    // the child (ctr_update_branch_nodes()).
    if (MMA_UNLIKELY(self.ctr_find_child_idx(path[level + 1], path[level]->id()) == std::numeric_limits<size_t>::max())) {
        panic("ctr_update_path(): node {} is not found in its parent", path[level]->id());
    }

    return {};
}



}
