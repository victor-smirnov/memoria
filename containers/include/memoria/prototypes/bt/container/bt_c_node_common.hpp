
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
#include <memoria/prototypes/bt/bt_names.hpp>
#include <memoria/core/packed/tools/packed_allocator_types.hpp>

#include <functional>

namespace memoria {

namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) NodeCommonPart {
    using MyType = bt::WriteCtr<Ctx>;


    using CtrID = ProfileCtrID<typename Ctx::profile>;
    using BlockID = ProfileBlockID<typename Ctx::profile>;
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using Position = typename Ctx::layout::Position;
    using TreePathT = typename Ctx::nodes::TreePathT;
    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;

    struct LeftMergeResult {
        bool merged;
        Position original_left_sizes;
    };

    Expected<LeftMergeResult> ctr_merge_leaf_with_left_sibling(this MyType& self, TreePathT& path);
    Expected<bool> ctr_merge_leaf_with_right_sibling(this MyType& self, TreePathT& path);


    struct ShouldBeMergedNodeFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.shouldBeMergedWithSiblings(std::forward<decltype(args)>(args)...);
        }
    };
    bool ctr_should_merge_node(this const MyType& self, const TreeNodeConstPtr& node)
    {
       return self.node_dispatcher().dispatch(node, ShouldBeMergedNodeFn());
    }

    ////  ------------------------ CONTAINER PART PRIVATE API ------------------------
    bool ctr_is_the_same_parent(this MyType& self, const TreePathT& left, const TreePathT& right, size_t level)
    {
        if (MMA_UNLIKELY(level + 1 >= left.size())) {
            panic("Invalid tree path. Level = {}, height = {}", level, left.size());
        }
        return left[level + 1]->id() == right[level + 1]->id();
    }
};

} // namespace bt



template <typename Ctx>
Expected<typename bt::NodeCommonPart<Ctx>::LeftMergeResult> bt::NodeCommonPart<Ctx>::ctr_merge_leaf_with_left_sibling(this MyType& self, TreePathT& path)
{

    LeftMergeResult status{false};

    auto should_merge = self.ctr_should_merge_node(path.leaf());

    if (should_merge)
    {
        TreePathT prev = path;
        LOGOS_TRY(auto has_prev, self.ctr_get_prev_node(prev, 0));

        if (has_prev)
        {
            auto left_sizes = self.ctr_get_leaf_sizes(prev.leaf());
            LOGOS_TRY(auto merged, self.ctr_merge_leaf_nodes(prev, path, false));
            status.merged = merged;

            if (merged)
            {
                status.original_left_sizes = left_sizes;
                path = prev;
            }
        }
    }

    return status;
}



template <typename Ctx>
Expected<bool> bt::NodeCommonPart<Ctx>::ctr_merge_leaf_with_right_sibling(this MyType& self, TreePathT& path)
{
    bool merged = false;


    auto should_merge = self.ctr_should_merge_node(path.leaf());
    if (should_merge)
    {
        TreePathT next_path = path;
        LOGOS_TRY(auto has_next, self.ctr_get_next_node(next_path, 0));

        if (has_next)
        {
            LOGOS_TRY(auto has_merge, self.ctr_merge_leaf_nodes(path, next_path));
            merged = has_merge;
        }
    }

    return merged;
}


}
