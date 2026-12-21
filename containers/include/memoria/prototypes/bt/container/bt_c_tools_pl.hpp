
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

    // Leaves a walk to the next leaf asks the store to read ahead
    // (docs/io-stack-design.md, I3 R2).
    static constexpr size_t READAHEAD_LEAVES = 16;
    // Windows of READAHEAD_LEAVES the read goes ahead of the walk: as many
    // reads in flight, less one (the window being entered is resident).
    static constexpr size_t READAHEAD_WINDOWS = 4;

    // The walk at `level` enters child `idx` of its parent, path[level + 1].
    // At every READAHEAD_LEAVES-th child: the next READAHEAD_WINDOWS windows
    // of READAHEAD_LEAVES children are prefetched in one batch (a hint to the
    // store; the windows prefetched the last time are resident or in flight,
    // so one new window's read starts, as the kernel's asynchronous readahead,
    // and several are in flight).
    // At the leaf level the window goes on past the parent's last child into
    // the next parent's first children (I3 R3): the next parent is read ahead
    // by the level above, so getting it is a hit.
    void ctr_read_ahead(this const MyType& self, const TreePathT& path, size_t level, size_t idx)
    {
        if (idx % READAHEAD_LEAVES != 0 || !self.store().reads_ahead()) {
            return;
        }
        constexpr size_t WINDOW = READAHEAD_WINDOWS * READAHEAD_LEAVES;
        const TreeNodeConstPtr& parent = path[level + 1];
        const size_t size = self.ctr_get_node_size(parent, 0);
        const size_t end = std::min(size, idx + 1 + WINDOW);
        // One batch: the store reads adjacent leaves together.
        using ChildID = decltype(self.ctr_get_child_id(parent, idx));
        ChildID ids[WINDOW];
        size_t n = 0;
        for (size_t c = idx + 1; c < end; c++) {
            ids[n++] = self.ctr_get_child_id(parent, c);
        }
        if (level == 0 && n < WINDOW && level + 2 < path.size()) {
            const TreeNodeConstPtr& grand = path[level + 2];
            const size_t pidx = self.ctr_get_child_idx_in_path(path, level + 1);
            if (pidx + 1 < self.ctr_get_node_size(grand, 0)) {
                if (auto next = self.ctr_get_node_child(grand, pidx + 1)) {
                    const size_t nsize = std::min(self.ctr_get_node_size(*next, 0), WINDOW - n);
                    for (size_t c = 0; c < nsize; c++) {
                        ids[n++] = self.ctr_get_child_id(*next, c);
                    }
                }
            }
        }
        if (n) {
            self.store().prefetch(std::span<const ChildID>(ids, n));
        }
    }

    Expected<bool> ctr_get_next_node(this const MyType& self, TreePathT& path, size_t level);

    // The next node at the level whose subtree has entries of stream S: the
    // path moves to it in place. Subtrees of none (a multimap's leaves of
    // values only, under S = 0) are passed by the sizes in their parents,
    // not visited; their sizes in every stream are added to `skipped`. The
    // path's levels below `level` are not changed (the caller descends from
    // the new node). False when no node after this one has entries; the
    // path is then unchanged at `level`, and `skipped` is not meaningful.
    template <size_t S, typename PositionT>
    Expected<bool> ctr_get_next_node_in(this const MyType& self, TreePathT& path, size_t level, PositionT& skipped)
    {
        TreeNodeConstPtr node = path[level];
        if (node->is_root()) {
            return false;
        }

        auto parent = self.ctr_get_node_parent(path, level);
        const size_t size = self.ctr_get_node_size(parent, 0);
        const size_t idx = self.ctr_get_child_idx_in_path(path, level);
        const size_t next = self.template ctr_first_child_with_entries<S>(parent, idx + 1);
        if (next < size) {
            self.ctr_add_children_sizes(parent, idx + 1, next, skipped);
            LOGOS_TRY_VOID(self.ctr_get_node_child_into(parent, next, path[level]));
            path.set_child_idx_hint(level, next);
            return true;
        }

        self.ctr_add_children_sizes(parent, idx + 1, size, skipped);
        LOGOS_TRY(auto has_next_parent, self.template ctr_get_next_node_in<S>(path, level + 1, skipped));
        if (has_next_parent) {
            // The parent's subtree has entries of S: one of its children has.
            const size_t first = self.template ctr_first_child_with_entries<S>(path[level + 1], 0);
            self.ctr_add_children_sizes(path[level + 1], 0, first, skipped);
            LOGOS_TRY_VOID(self.ctr_get_node_child_into(path[level + 1], first, path[level]));
            path.set_child_idx_hint(level, first);
            return true;
        }
        return false;
    }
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

        size_t parent_idx = self.ctr_get_child_idx_in_path(path, level);
        if (parent_idx < size - 1)
        {
            if (level <= 1) {
                self.ctr_read_ahead(path, level, parent_idx + 1);
            }
            LOGOS_TRY_VOID(self.ctr_get_node_child_into(parent, parent_idx + 1, path[level]));
            path.set_child_idx_hint(level, parent_idx + 1);
            return true;
        }
        else {
            LOGOS_TRY(auto has_next_parent, self.ctr_get_next_node(path, level + 1));

            if (has_next_parent)
            {
                if (level <= 1) {
                    self.ctr_read_ahead(path, level, 0);
                }
                LOGOS_TRY_VOID(self.ctr_get_node_child_into(path[level + 1], 0, path[level]));
                path.set_child_idx_hint(level, 0);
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
        auto parent_idx = self.ctr_get_child_idx_in_path(path, level);

        if (parent_idx > 0)
        {
            LOGOS_TRY_VOID(self.ctr_get_node_child_into(parent, parent_idx - 1, path[level]));
            path.set_child_idx_hint(level, parent_idx - 1);
            return true;
        }
        else {
            LOGOS_TRY(auto has_prev_parent, self.ctr_get_prev_node(path, level + 1));

            if (has_prev_parent)
            {
                auto node_size = self.ctr_get_node_size(path[level + 1], 0);
                LOGOS_TRY_VOID(self.ctr_get_node_child_into(path[level + 1], node_size - 1, path[level]));
                path.set_child_idx_hint(level, node_size - 1);
                return true;
            }
        }
    }

    return false;
}

}
