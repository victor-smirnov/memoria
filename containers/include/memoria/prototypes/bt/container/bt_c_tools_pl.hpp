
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

#include <memoria/prototypes/bt/nodes/branch_node.hpp>
#include <memoria/prototypes/bt/bt_macros.hpp>

#include <iostream>

namespace memoria {


MEMORIA_V1_CONTAINER_PART_BEGIN(bt::ToolsPLName)

    using typename Base::TreeNodePtr;
    using typename Base::TreeNodeConstPtr;
    using typename Base::TreePathT;

    void ctr_dump_path(const TreePathT& path, size_t level, std::ostream& out = std::cout) const
    {
        auto& self = this->self();

        out << "Path:" << std::endl;

        for (size_t ll = path.size(); ll > level; ll--)
        {
            self.ctr_dump_node(path[ll - 1], out);
        }
    }


public:
    // The parent of a node of the path. Asking for the parent of the root is
    // a caller bug.
    TreeNodeConstPtr ctr_get_node_parent(const TreePathT& path, size_t level) const
    {
        if (MMA_UNLIKELY(level + 1 >= path.size())) {
            panic("Invalid tree path parent access. Requesting level = {}, path size = {}", level, path.size());
        }
        return path[level + 1];
    }


    Expected<TreeNodePtr> ctr_get_node_parent_for_update(TreePathT& path, size_t level) const
    {
        if (MMA_UNLIKELY(level + 1 >= path.size())) {
            panic("Invalid tree path parent access. Requesting level = {}, path size = {}", level, path.size());
        }

        LOGOS_TRY_VOID(path[level + 1].update());
        return path[level + 1].as_mutable();
    }



public:

    Expected<bool> ctr_get_next_node(TreePathT& path, size_t level) const;
    Expected<bool> ctr_get_prev_node(TreePathT& path, size_t level) const;

    // The tree has a next (previous) node at the level: the caller knows it
    // from the sizes it has just read, so its absence is a broken invariant.
    Expected<void> ctr_expect_next_node(TreePathT& path, size_t level) const
    {
        LOGOS_TRY(auto has_next, self().ctr_get_next_node(path, level));
        if (MMA_UNLIKELY(!has_next)) {
            panic("Next node not found at level {} of container {}", level, self().name());
        }
        return {};
    }

    Expected<void> ctr_expect_prev_node(TreePathT& path, size_t level) const
    {
        LOGOS_TRY(auto has_prev, self().ctr_get_prev_node(path, level));
        if (MMA_UNLIKELY(!has_prev)) {
            panic("Previous node not found at level {} of container {}", level, self().name());
        }
        return {};
    }

protected:

MEMORIA_V1_CONTAINER_PART_END

#define M_TYPE      MEMORIA_V1_CONTAINER_TYPE(bt::ToolsPLName)
#define M_PARAMS    MEMORIA_V1_CONTAINER_TEMPLATE_PARAMS



M_PARAMS
Expected<bool> M_TYPE::ctr_get_next_node(TreePathT& path, size_t level) const
{
    auto& self = this->self();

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
            LOGOS_TRY(auto has_next_parent, ctr_get_next_node(path, level + 1));

            if (has_next_parent)
            {
                LOGOS_TRY_VOID(self.ctr_get_node_child_into(path[level + 1], 0, path[level]));
                return true;
            }
        }
    }

    return false;
}


M_PARAMS
Expected<bool> M_TYPE::ctr_get_prev_node(TreePathT& path, size_t level) const
{
    auto& self = this->self();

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
            LOGOS_TRY(auto has_prev_parent, ctr_get_prev_node(path, level + 1));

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

#undef M_TYPE
#undef M_PARAMS

}
