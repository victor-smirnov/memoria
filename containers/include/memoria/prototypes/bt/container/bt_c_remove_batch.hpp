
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

namespace memoria {

namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) RemoveBatchPart {
    using MyType = bt::WriteCtr<Ctx>;


    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using Position = typename Ctx::layout::Position;
    using TreePathT = typename Ctx::nodes::TreePathT;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;


    Expected<void> ctr_remove_entries(this MyType& self, TreePathT& from_path,
            Position&  from_idx,
            TreePathT& to_path,
            Position&  to_idx,
            bool merge = true);

    using BlockIteratorStatePtr = IterSharedPtr<bt::BlockIterState<Ctx>>;

    // Removes the entries between two iterators, in every stream. Returns
    // `to`, with the path to the leaf of the first entry after the removed
    // ones and its positions there: an insert can go there directly.
    // ctr_remove_entries() checks both paths against the tree with asserts
    // on (ctr_check_path_in_tree()).
    Expected<BlockIteratorStatePtr> ctr_remove_range(this MyType& self, BlockIteratorStatePtr&& from, BlockIteratorStatePtr&& to)
    {
        Position start = from->iter_leaf_positions();
        Position end   = to->iter_leaf_positions();

        LOGOS_TRY_VOID(self.ctr_remove_entries(from->path(), start, to->path(), end, true));

        to->iter_set_leaf_positions(end);
        // Entries before `to`'s leaf may be gone: its prefixes are computed
        // again when read.
        to->iter_invalidate_prefix();
        to->iter_reset_caches();
        return std::move(to);
    }

    // Removes the entries [from, to) of the container, by the positions
    // of the container's ctr_seek_entry(). A range with `from` after `to`
    // is an error (not a removal that fails inside the leaves).
    // The range of a removal, [from, to), within [0, size()]. Checked before
    // the mutation (ctr_mutate()): a wrong range changes nothing and leaves
    // the snapshot usable.
    Expected<void> ctr_check_remove_range(this const MyType& self, CtrSizeT from, CtrSizeT to)
    {
        if (MMA_UNLIKELY(from < 0 || from > to)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "remove: the range [{}, {}) is not a range of positions", from, to);
        }
        LOGOS_TRY(auto size, self.ctr_size());
        if (MMA_UNLIKELY(to > size)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "remove: the range [{}, {}) ends past the container's end, {}", from, to, size);
        }
        return {};
    }

    void check_remove_range(this const MyType& self, CtrSizeT from, CtrSizeT to) {
        value_or_throw(self.ctr_check_remove_range(from, to));
    }

    Expected<void> ctr_remove(this MyType& self, CtrSizeT from, CtrSizeT to)
    {
        if (from > to) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "ctr_remove: the range [{}, {}) ends before it starts", from, to);
        }
        LOGOS_TRY(auto ii_from, self.ctr_seek_entry(from));
        LOGOS_TRY(auto ii_to, self.ctr_seek_entry(to));

        Position p_from = ii_from->iter_leaf_positions();
        Position p_to   = ii_to->iter_leaf_positions();

        return self.ctr_remove_entries(ii_from->path(), p_from, ii_to->path(), p_to);
    }

    // Removes the entries from `from` to the end.
    Expected<void> ctr_remove_from(this MyType& self, CtrSizeT from)
    {
        LOGOS_TRY(auto ii_from, self.ctr_seek_entry(from));
        Position p_from = ii_from->iter_leaf_positions();

        return self.ctr_remove_nodes_at_end(ii_from->path(), p_from);
    }

    // Removes the entries before `pos`.
    Expected<void> ctr_remove_up_to(this MyType& self, CtrSizeT pos)
    {
        LOGOS_TRY(auto ii_to, self.ctr_seek_entry(pos));
        Position p_to = ii_to->iter_leaf_positions();

        return self.ctr_remove_nodes_from_start(ii_to->path(), p_to);
    }

    // Removes [start, end) of the leaf of `path`. Removing from inside a run
    // of a run-length coded sequence (Sequence's symbols) can need room the
    // leaf does not have: a run split inside its pattern is two runs on each
    // side. Then the runs the range touches go to a leaf of their own: the
    // leaf is split at the end of the run that holds `end - 1` and at the
    // start of the run that holds `start` (ctr_leaf_run_end(),
    // ctr_leaf_run_start()). Splits at runs' boundaries do not grow the
    // parts, and in the small leaf the removal fits. `path` then points to
    // that leaf and `start` is the range's start in it.
    Expected<void> ctr_remove_leaf_range(this MyType& self, TreePathT& path, Position& start, const Position& end)
    {
        LOGOS_TRY(auto status, self.ctr_remove_leaf_content(path, start, end));
        if (is_success(status)) {
            return {};
        }

        const Position sizes = self.ctr_get_leaf_sizes(path.leaf());
        Position hi = self.ctr_leaf_run_end(path.leaf(), end);
        Position lo = self.ctr_leaf_run_start(path.leaf(), start);

        // Whole runs (or the elements of a leaf of no runs) come out in
        // place: their removal does not grow the leaf. The part between the
        // splits is never the range alone, so it is not empty after it.
        if (MMA_UNLIKELY(lo == start && hi == end)) {
            panic("Removal of whole runs [{}, {}) does not fit in leaf {}", start, end, path.leaf()->id());
        }

        if (hi.sum() < sizes.sum()) {
            LOGOS_TRY_VOID(self.ctr_split_leaf(path, hi));
        }
        if (lo.sum() > 0) {
            LOGOS_TRY_VOID(self.ctr_split_leaf(path, lo));
            LOGOS_TRY_VOID(self.ctr_expect_next_node(path, 0));
        }

        start = start - lo;
        LOGOS_TRY(auto status2, self.ctr_remove_leaf_content(path, start, end - lo));
        if (MMA_UNLIKELY(!is_success(status2))) {
            panic("Removal of [{}, {}) failed in a leaf of the runs it touches", start, end - lo);
        }
        return {};
    }

    struct RemoveEntryResult {
        bool leaf_changed;
        CtrSizeT new_idx;
    };

    // Removes entry `idx` of the leaf of `path` (one data stream), then
    // merges the leaf with a sibling if it can. `path` then points to the
    // leaf that holds the entry after the removed one, at `new_idx`.
    Expected<RemoveEntryResult> ctr_remove_entry(this MyType& self, TreePathT& path, CtrSizeT idx)
        requires (!Ctx::layout::HasStructureStream)
    {
        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));

        RemoveEntryResult result{false, idx};

        LOGOS_TRY(PkdUpdateStatus status, self.template ctr_try_remove_stream_entry<0>(path, idx));
        if (!is_success(status))
        {
            LOGOS_TRY(auto split_result, self.split_leaf_in_a_half(path, idx));

            if (split_result.type() == bt::SplitStatus::RIGHT)
            {
                result.leaf_changed = true;
                result.new_idx = idx = split_result.stream_idx();
            }

            LOGOS_TRY(auto removed_try2, self.template ctr_try_remove_stream_entry<0>(path, idx));

            if (MMA_UNLIKELY(!is_success(removed_try2))) {
                // The leaf has just been split in a half: removal needs no room there.
                panic("The second attempt to remove entry {} failed", idx);
            }
        }

        LOGOS_TRY_VOID(self.ctr_update_path(path, 0));

        TreePathT next_path = path;
        LOGOS_TRY(auto has_next, self.ctr_get_next_node(next_path, 0));
        bool merged = false;
        if (has_next)
        {
            LOGOS_TRY(merged, self.ctr_merge_leaf_nodes(path, next_path));
        }

        // A leaf the removal emptied may not stay: its parent's entry for it
        // would hold the aggregates of nothing (a Map's max key 0, out of
        // order). When the next leaf did not take it in (it is under another
        // parent, and the parents did not merge), the previous one does.
        const bool empty = !merged && self.ctr_get_leaf_sizes(path.leaf()).sum() == 0;

        if (!has_next || empty) {
            TreePathT prev_path = path;

            LOGOS_TRY(auto has_prev, self.ctr_get_prev_node(prev_path, 0));

            if (has_prev)
            {
                auto left_sizes = self.ctr_get_leaf_sizes(prev_path.leaf());
                LOGOS_TRY(auto left_merge_result, self.ctr_merge_leaf_nodes(prev_path, path, false));
                if (left_merge_result)
                {
                    path = prev_path;

                    result.leaf_changed = true;
                    result.new_idx += left_sizes[0];
                }
            }
        }

        // Neither neighbour took the emptied leaf in: their branches are
        // full, and the branches above the leaf hold nothing else (a root
        // that has just grown: its last child a chain of single children
        // down to one leaf). The chain goes, from the lowest node that has
        // other children.
        if (self.ctr_get_leaf_sizes(path.leaf()).sum() == 0)
        {
            LOGOS_TRY_VOID(self.ctr_remove_empty_chain(path, result));
        }

        return result;
    }

    // Removes the empty leaf of `path` and its ancestors that have no other
    // children, then points `path` at the end of the previous leaf (the
    // start of the next one when there is none before it). The only leaf of
    // a tree stays.
    Expected<void> ctr_remove_empty_chain(this MyType& self, TreePathT& path, RemoveEntryResult& result)
    {
        size_t level = 1;
        while (level < path.size() && self.ctr_get_node_size(path[level], 0) == 1) {
            level++;
        }
        if (level >= path.size()) {
            return {};
        }

        const size_t idx = self.ctr_get_child_idx(path[level], path[level - 1]->id());
        LOGOS_TRY_VOID(self.ctr_remove_branch_content(path, level, idx, idx + 1));

        const bool before = idx > 0;
        TreeNodeConstPtr node = path[level];
        for (size_t ll = level; ll > 0; ll--) {
            size_t child = ll == level ? (before ? idx - 1 : 0) : (before ? self.ctr_get_node_size(node, 0) - 1 : 0);
            LOGOS_TRY(node, self.ctr_get_node_child(node, child));
            path.set(ll - 1, node);
        }

        result.leaf_changed = true;
        result.new_idx = before ? self.ctr_get_leaf_sizes(path.leaf())[0] : 0;

        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));
        return self.ctr_remove_redundant_root(path, 0);
    }

    // Copies the nodes of both paths that an older snapshot shares, so that
    // a removal can update them. The paths share their upper nodes: stop_path
    // takes the copies that copying start_path made, then copies its own.
    Expected<void> ctr_cow_clone_paths(this MyType& self, TreePathT& start_path, TreePathT& stop_path)
    {
        size_t height = start_path.size();

        // Where each node of stop_path is in its parent, before the copies.
        std::vector<size_t> stop_parent_idx(height, 0);
        for (size_t ll = 0; ll + 1 < height; ll++) {
            stop_parent_idx[ll] = self.ctr_get_parent_idx(stop_path, ll);
        }

        LOGOS_TRY_VOID(self.ctr_cow_clone_path(start_path, 0));

        stop_path.set(height - 1, start_path[height - 1]);
        for (size_t ll = height - 1; ll > 0; ll--) {
            LOGOS_TRY(auto child, self.ctr_get_node_child(stop_path[ll], stop_parent_idx[ll - 1]));
            stop_path.set(ll - 1, child);
        }

        return self.ctr_cow_clone_path(stop_path, 0);
    }

    Expected<void> ctr_remove_nodes_from_start(this MyType& self, TreePathT& stop,
            const Position& stop_idx);

    Expected<void> ctr_remove_branch_nodes_from_start(this MyType& self, TreePathT& stop_path,
            size_t level,
            size_t stop_idx);


    Expected<void> ctr_remove_nodes_at_end(this MyType& self, TreePathT& start_path,
            Position& start_idx);

    Expected<void> ctr_remove_branch_nodes_at_end(this MyType& self, TreePathT& start_path,
            size_t level,
            size_t start_idx);

    Expected<void> ctr_remove_nodes(this MyType& self, TreePathT& start_path,
            const Position& start_idx,

            TreePathT& stop_path,
            Position& stop_idx);



    Expected<void> ctr_remove_branch_nodes(this MyType& self, TreePathT& start_path,
            size_t start_idx,
            TreePathT& stop_path,
            size_t stop_idx,
            size_t level);
};

} // namespace bt



/**
 * \brief Removes all entries from the tree starting with *from* iterator and ending with *to* one, but not include it.
 *
 * \param from
 * \param to
 * \param keys
 * \param merge if *true* then try to merge btree leafs if necessary.
 *
 * \return number of removed entries
 *
 * \see removeAllPages, removeBlocksFromStart, removeBlocksAtEnd, removeBlocks
 * \see commit_merge_withRightSibling, addTotalKeyCount
 */

template <typename Ctx>
Expected<void> bt::RemoveBatchPart<Ctx>::ctr_remove_entries(this MyType& self, TreePathT& start_path,
        Position&  start_idx,
        TreePathT& stop_path,
        Position&  stop_idx,
        bool merge)
{

    auto stop_sizes = self.ctr_get_leaf_sizes(stop_path.leaf());

    bool at_end;

    if (stop_idx.ltAny(stop_sizes))
    {
        at_end = false;
    }
    else
    {
        LOGOS_TRY(auto has_next_node, self.ctr_get_next_node(stop_path, 0));

        if (has_next_node)
        {
            stop_idx = Position(0);

            at_end = false;
        }
        else {
            at_end = true;
        }
    }


    bool from_start;

    if (start_idx.eqAll(0))
    {
        LOGOS_TRY(auto has_prev_node, self.ctr_get_prev_node(start_path, 0));

        if (has_prev_node)
        {
            auto sizes = self.ctr_get_leaf_sizes(start_path.leaf());
            start_idx   = sizes;
            from_start  = false;
        }
        else {
            from_start = true;
        }
    }
    else {
        from_start = false;
    }


    // The removal below updates nodes of both paths in place.
    LOGOS_TRY_VOID(self.ctr_cow_clone_paths(start_path, stop_path));

    if (from_start && at_end)
    {
        LOGOS_TRY_VOID(self.ctr_remove_all_nodes(start_path, stop_path));
        start_idx = stop_idx.setAll(0);
    }
    else if (from_start && !at_end)
    {
        LOGOS_TRY_VOID(self.ctr_remove_nodes_from_start(stop_path, stop_idx));

        if (merge)
        {
            LOGOS_TRY_VOID(self.ctr_merge_leaf_with_right_sibling(stop_path));
        }

        start_path  = stop_path;
        start_idx   = stop_idx = Position(0);
    }
    else if ((!from_start) && at_end)
    {
        LOGOS_TRY_VOID(self.ctr_remove_nodes_at_end(start_path, start_idx));

        if (merge)
        {
            LOGOS_TRY(auto merge_status, self.ctr_merge_leaf_with_left_sibling(start_path));
            if(merge_status.merged) {
                start_idx += merge_status.original_left_sizes;
            }
        }

        stop_path   = start_path;
        stop_idx    = start_idx;
    }
    else {
        LOGOS_TRY_VOID(self.ctr_remove_nodes(start_path, start_idx, stop_path, stop_idx));
        start_path  = stop_path;
        start_idx   = stop_idx;
    }

    LOGOS_TRY_VOID(self.ctr_check_path_in_tree(stop_path, "ctr_remove_entries(): stop_path"));
    LOGOS_TRY_VOID(self.ctr_check_path_in_tree(start_path, "ctr_remove_entries(): start_path"));
    return {};
}







template <typename Ctx>
Expected<void> bt::RemoveBatchPart<Ctx>::ctr_remove_branch_nodes_from_start(this MyType& self, TreePathT& stop_path, size_t level, size_t stop_idx)
{

    LOGOS_TRY_VOID(self.ctr_remove_branch_content(stop_path, level, 0, stop_idx));

    while (!stop_path[level]->is_root())
    {
        auto parent_idx = self.ctr_get_parent_idx(stop_path, level);
        LOGOS_TRY_VOID(self.ctr_remove_branch_content(stop_path, level + 1, 0, parent_idx));

        level++;
    }

    return {};
}


template <typename Ctx>
Expected<void> bt::RemoveBatchPart<Ctx>::ctr_remove_nodes_from_start(this MyType& self, TreePathT& stop_path, const Position& stop_idx)
{

    // A removal up to the end of a leaf that has a next one starts there,
    // at 0: emptied, the leaf would stay in the tree (an empty leaf's keys
    // break the order of its parent's), as ctr_remove_entries() does.
    if (!stop_idx.ltAny(self.ctr_get_leaf_sizes(stop_path.leaf())))
    {
        TreePathT next = stop_path;
        LOGOS_TRY(auto has_next, self.ctr_get_next_node(next, 0));
        if (has_next) {
            stop_path = next;
            return self.ctr_remove_nodes_from_start(stop_path, Position{});
        }
    }

    // Copy on write: the path is changed from the leaf up (as
    // ctr_remove_entries() copies its paths before ctr_remove_nodes()).
    LOGOS_TRY_VOID(self.ctr_cow_clone_path(stop_path, 0));

    // The leaf may be split: the removed prefix ends a leaf of its own.
    Position from{};
    LOGOS_TRY_VOID(self.ctr_remove_leaf_range(stop_path, from, stop_idx));

    if (!stop_path.leaf()->is_root())
    {
        auto parent_idx = self.ctr_get_parent_idx(stop_path, 0);

        LOGOS_TRY_VOID(self.ctr_remove_branch_nodes_from_start(stop_path, 1, parent_idx));
        LOGOS_TRY_VOID(self.ctr_remove_redundant_root(stop_path, 0));
    }

    return {};
}


template <typename Ctx>
Expected<void> bt::RemoveBatchPart<Ctx>::ctr_remove_branch_nodes_at_end(this MyType& self, TreePathT& start_path,
        size_t level,
        size_t start_idx)
{

    auto node_size = self.ctr_get_node_size(start_path[level], 0);
    LOGOS_TRY_VOID(self.ctr_remove_branch_content(start_path, level, start_idx, node_size));

    while (!start_path[level]->is_root())
    {
        auto parent_idx = self.ctr_get_parent_idx(start_path, level);

        auto node_size2 = self.ctr_get_node_size(start_path[level + 1], 0);
        LOGOS_TRY_VOID(self.ctr_remove_branch_content(start_path, level + 1, parent_idx + 1, node_size2));

        level++;
    }

    return {};
}


template <typename Ctx>
Expected<void> bt::RemoveBatchPart<Ctx>::ctr_remove_nodes_at_end(this MyType& self, TreePathT& start_path,
        Position& start_idx)
{

    // A removal from the start of a leaf that has a previous one starts at
    // that one's end, as ctr_remove_entries() does: the leaf goes with the
    // nodes after it instead of staying empty.
    if (start_idx.eqAll(0))
    {
        TreePathT prev = start_path;
        LOGOS_TRY(auto has_prev, self.ctr_get_prev_node(prev, 0));
        if (has_prev) {
            start_path = prev;
            start_idx = self.ctr_get_leaf_sizes(start_path.leaf());
        }
    }

    // Copy on write, as ctr_remove_nodes_from_start().
    LOGOS_TRY_VOID(self.ctr_cow_clone_path(start_path, 0));

    auto node_sizes = self.ctr_get_leaf_sizes(start_path.leaf());

    // The leaf may be split: `start_path` then points to the last part.
    LOGOS_TRY_VOID(self.ctr_remove_leaf_range(start_path, start_idx, node_sizes));

    if (start_path.size() > 1)
    {
        LOGOS_TRY(auto parent, self.ctr_get_node_parent_for_update(start_path, 0));

        auto parent_idx = self.ctr_get_child_idx(parent.as_immutable(), start_path.leaf()->id());

        LOGOS_TRY_VOID(self.ctr_remove_branch_nodes_at_end(start_path, 1, parent_idx + 1));

        return self.ctr_remove_redundant_root(start_path, 0);
    }

    return {};
}

template <typename Ctx>
Expected<void> bt::RemoveBatchPart<Ctx>::ctr_remove_nodes(this MyType& self, TreePathT& start_path,
        const Position& start_idx,

        TreePathT& stop_path,
        Position& stop_idx) {


    if (self.ctr_is_the_same_sode(start_path.leaf(), stop_path.leaf()))
    {
        // The root node of removed subtree
        if ((stop_idx - start_idx).gtAny(0))
        {
            // The leaf may be split (ctr_remove_leaf_range()): the position
            // after the removal is then in the part that held the range.
            Position at = start_idx;
            LOGOS_TRY_VOID(self.ctr_remove_leaf_range(start_path, at, stop_idx));
            LOGOS_TRY_VOID(self.ctr_remove_redundant_root(start_path, 0));
            stop_path = start_path;
            stop_idx = at;
        }
    }
    else
    {
        // The region to remove crosses node boundaries.
        // We need to up the tree until we found the node
        // enclosing the region. See the code branch above.

        auto start_parent_idx = self.ctr_get_parent_idx(start_path, 0);
        auto stop_parent_idx = self.ctr_get_parent_idx(stop_path, 0);

        LOGOS_TRY_VOID(self.ctr_remove_branch_nodes(start_path, start_parent_idx + 1, stop_path, stop_parent_idx, 1));

        auto start_end = self.ctr_get_leaf_sizes(start_path.leaf());

        // Either leaf may be split (ctr_remove_leaf_range()): the start
        // leaf's last part and the stop leaf's first part are next to each
        // other then.
        Position start_at = start_idx;
        LOGOS_TRY_VOID(self.ctr_remove_leaf_range(start_path, start_at, start_end));

        stop_path = start_path;
        LOGOS_TRY_VOID(self.ctr_expect_next_node(stop_path, 0));

        Position stop_from{};
        LOGOS_TRY_VOID(self.ctr_remove_leaf_range(stop_path, stop_from, stop_idx));

        start_path = stop_path;
        LOGOS_TRY_VOID(self.ctr_expect_prev_node(start_path, 0));

        LOGOS_TRY(auto merged, self.ctr_merge_leaf_nodes(start_path, stop_path));
        if (merged)
        {
            stop_path = start_path;
            stop_idx = start_at;
        }
        else {
            stop_idx = Position{};
        }
    }

    return {};
}






template <typename Ctx>
Expected<void> bt::RemoveBatchPart<Ctx>::ctr_remove_branch_nodes(this MyType& self, TreePathT& start_path,
            size_t start_idx,
            TreePathT& stop_path,
            size_t stop_idx,
            size_t level)
{

    if (self.ctr_is_the_same_sode(start_path[level], stop_path[level]))
    {
        // The root node of the removed subtree

        if (stop_idx - start_idx > 0)
        {
            //remove some space within the node
            LOGOS_TRY_VOID(self.ctr_remove_branch_content(start_path, level, start_idx, stop_idx));
            LOGOS_TRY_VOID(self.ctr_remove_redundant_root(start_path, level));

            self.ctr_assign_path_nodes(start_path, stop_path, level);
        }
    }
    else
    {
        // The region to remove crosses node boundaries.
        // We need to up the tree until we found the node
        // enclosing the region. See the code branch above.

        auto start_parent_idx = self.ctr_get_parent_idx(start_path, level);
        auto stop_parent_idx = self.ctr_get_parent_idx(stop_path, level);

        LOGOS_TRY_VOID(self.ctr_remove_branch_nodes(start_path, start_parent_idx + 1, stop_path, stop_parent_idx, level + 1));

        auto start_end = self.ctr_get_node_size(start_path[level], 0);

        LOGOS_TRY_VOID(self.ctr_remove_branch_content(start_path, level, start_idx, start_end));
        self.ctr_assign_path_nodes(start_path, stop_path, level);
        LOGOS_TRY_VOID(self.ctr_expect_next_node(stop_path, level));

        LOGOS_TRY_VOID(self.ctr_remove_branch_content(stop_path, level, 0, stop_idx));
        self.ctr_assign_path_nodes(stop_path, start_path, level);
        LOGOS_TRY_VOID(self.ctr_expect_prev_node(start_path, level));

        LOGOS_TRY(auto merged, self.ctr_merge_branch_nodes(start_path, stop_path, level));
        if (merged)
        {
            self.ctr_assign_path_nodes(start_path, stop_path, level);
        }
    }

    return {};
}


}
