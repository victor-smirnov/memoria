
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

#include <memoria/prototypes/bt/nodes/branch_node.hpp>

#include <iostream>

namespace memoria {


namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) ToolsPLPart {
    using MyType = bt::ReadCtr<Ctx>;


    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using TreePathT = typename Ctx::nodes::TreePathT;

    void ctr_dump_path(this const MyType& self, const TreePathT& path, size_t level, std::ostream& out = std::cout)
    {

        out << "Path:" << std::endl;

        for (size_t ll = path.size(); ll > level; ll--)
        {
            self.ctr_dump_node(path[ll - 1], out);
        }
    }


public:
    // The parent of a node of the path. Asking for the parent of the root is
    // a caller bug.
    TreeNodeConstPtr ctr_get_node_parent(this const MyType& self, const TreePathT& path, size_t level)
    {
        if (MMA_UNLIKELY(level + 1 >= path.size())) {
            panic("Invalid tree path parent access. Requesting level = {}, path size = {}", level, path.size());
        }
        return path[level + 1];
    }


    Expected<TreeNodePtr> ctr_get_node_parent_for_update(this const MyType& self, TreePathT& path, size_t level)
    {
        if (MMA_UNLIKELY(level + 1 >= path.size())) {
            panic("Invalid tree path parent access. Requesting level = {}, path size = {}", level, path.size());
        }

        LOGOS_TRY_VOID(path[level + 1].update());
        return path[level + 1].as_mutable();
    }



public:

    Expected<bool> ctr_get_next_node(this const MyType& self, TreePathT& path, size_t level);
    Expected<bool> ctr_get_prev_node(this const MyType& self, TreePathT& path, size_t level);

    // The tree has a next (previous) node at the level: the caller knows it
    // from the sizes it has just read, so its absence is a broken invariant.
    Expected<void> ctr_expect_next_node(this const MyType& self, TreePathT& path, size_t level)
    {
        LOGOS_TRY(auto has_next, self.ctr_get_next_node(path, level));
        if (MMA_UNLIKELY(!has_next)) {
            panic("Next node not found at level {} of container {}", level, self.name());
        }
        return {};
    }

    Expected<void> ctr_expect_prev_node(this const MyType& self, TreePathT& path, size_t level)
    {
        LOGOS_TRY(auto has_prev, self.ctr_get_prev_node(path, level));
        if (MMA_UNLIKELY(!has_prev)) {
            panic("Previous node not found at level {} of container {}", level, self.name());
        }
        return {};
    }

public:
};

} // namespace bt


template <typename Ctx>
Expected<bool> bt::ToolsPLPart<Ctx>::ctr_get_next_node(this const MyType& self, TreePathT& path, size_t level)
{

    TreeNodeConstPtr node = path[level];

    if (!node->is_root())
    {
        auto parent = self.ctr_get_node_parent(path, level);

        auto size = self.ctr_get_node_size(parent, 0);

        size_t parent_idx = self.ctr_get_child_idx(parent, node->id());
        if (parent_idx < size - 1)
        {
            LOGOS_TRY_VOID(self.ctr_get_node_child_into(parent, parent_idx + 1, path[level]));
            return true;
        }
        else {
            LOGOS_TRY(auto has_next_parent, self.ctr_get_next_node(path, level + 1));

            if (has_next_parent)
            {
                LOGOS_TRY_VOID(self.ctr_get_node_child_into(path[level + 1], 0, path[level]));
                return true;
            }
        }
    }

    return false;
}


template <typename Ctx>
Expected<bool> bt::ToolsPLPart<Ctx>::ctr_get_prev_node(this const MyType& self, TreePathT& path, size_t level)
{

    TreeNodeConstPtr node = path[level];

    if (!node->is_root())
    {
        auto parent = self.ctr_get_node_parent(path, level);
        auto parent_idx = self.ctr_get_child_idx(parent, node->id());

        if (parent_idx > 0)
        {
            LOGOS_TRY_VOID(self.ctr_get_node_child_into(parent, parent_idx - 1, path[level]));
            return true;
        }
        else {
            LOGOS_TRY(auto has_prev_parent, self.ctr_get_prev_node(path, level + 1));

            if (has_prev_parent)
            {
                auto node_size = self.ctr_get_node_size(path[level + 1], 0);
                LOGOS_TRY_VOID(self.ctr_get_node_child_into(path[level + 1], node_size - 1, path[level]));
                return true;
            }
        }
    }

    return false;
}

}
