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

// The walk of a ride over a tree: the four start modes, the climb and the
// descent, the not-found policy. It is one function over a walker that
// knows the nodes and does the work of one node (a branch step, a leaf
// step); driver.hpp has the walker of real nodes, interpreter.hpp the
// walker of the model. So a compiled ride and the interpreter take the same
// path by construction, and differ where they may: in how a node's measures
// are computed (the packed structs' primitives against element loops over
// the model's content).
//
// The not-found policy is derived from the monoid of the measures: a
// forward search that does not find in the root (or, from a position, in
// any node up to the root) has accumulated every measure from the start to
// the end of the tree; the ride ends after the end, at the end of the last
// leaf. This is where clamping to the last child and subtracting its measure
// at every level leads; the walk goes there directly. Backward, the same
// before the start: the first leaf, position 0. A descent into a child that
// its parent found does not fail with consistent aggregates; if it does, the
// walk clamps to the last (first) child and subtracts that child's measures.
//
// What a walker provides (Node is its node handle):
//
//   bool ok()                               no error so far (a block read)
//   Node root(); int level(Node); size_t children(Node)
//   Node child(Node, size_t)                and records it in the path
//   void set_path(int level, Node)
//   int height()                            the start path's levels
//   Node path_node(int level)               the start path
//   size_t path_child_index(int level)      the index of path_node(level - 1) in path_node(level)
//   size_t start_pos()                      the start position in the leaf
//   size_t leaf_size(Node)                  in the ride's stream
//   Step branch_step(Node, size_t from, bool bw, Accumulated&)
//   Step leaf_step(Node, size_t from, bool bw, bool entered, Accumulated&)
//                                           entered: the ride came into the
//                                           leaf from its parent (or the root
//                                           is the leaf), so it starts at the
//                                           leaf's edge; otherwise at `from`
//   void subtract(Node, size_t child, Accumulated&)
//   void branch_prefix(Node, size_t end, Accumulated&)     uptree, the side measures
//   void leaf_prefix(Node, size_t end, Accumulated&)
//   bool exact(Node leaf, size_t pos)       MAX: the key at pos is the target

#include <memoria/prototypes/bt/rides/result.hpp>

namespace memoria::bt::rides {

struct Step {
    size_t chosen;      // no_position when not found
    bool found;
};

// A range of positions in a leaf, [begin, end).
struct LeafRange {
    size_t begin{};
    size_t end{};
};

template <typename W>
Result walk(W& w, const Ride& r, Trace* trace)
{
    Result res;
    Accumulated acc{};
    const bool bw = r.start == Start::backward;

    auto record = [&](int level, bool climbing, size_t from, size_t to, Step st, const Accumulated& before) {
        if (trace) {
            trace->push_back(TraceStep{level, climbing, from, to, st.found ? st.chosen : no_position, st.found, before, acc});
        }
    };

    auto branch_step = [&](auto node, int level, size_t from, bool climbing) {
        Accumulated before = acc;
        Step st = w.branch_step(node, from, bw, acc);
        record(level, climbing, from, bw ? 0 : w.children(node), st, before);
        return st;
    };

    auto leaf_step = [&](auto node, size_t from, bool climbing) {
        Accumulated before = acc;
        Step st = w.leaf_step(node, from, bw, !climbing, acc);
        record(0, climbing, from, bw ? 0 : w.leaf_size(node), st, before);
        return st;
    };

    auto finish_leaf = [&](auto leaf, Step st) {
        res.leaf_size = w.leaf_size(leaf);
        res.found = st.found;
        if (st.found) {
            res.leaf_pos = st.chosen;
            res.exact = w.exact(leaf, st.chosen);
        }
        else if (bw) {
            res.leaf_pos = 0;
            res.before_start = true;
        }
        else {
            res.leaf_pos = res.leaf_size;
            res.after_end = true;
        }
    };

    // Down from child `c` of `node` (at `level`) to a leaf.
    auto descend = [&](auto node, int level, size_t c) {
        while (level > 0)
        {
            node = w.child(node, c);
            if (!w.ok()) return;
            level--;
            w.set_path(level, node);
            if (level > 0)
            {
                const size_t n = w.children(node);
                Step st = branch_step(node, level, bw ? n - 1 : 0, false);
                if (st.found) {
                    c = st.chosen;
                }
                else {
                    c = bw ? 0 : n - 1;
                    w.subtract(node, c, acc);
                    if (trace) trace->back().after = acc;
                }
            }
        }
        const size_t size = w.leaf_size(node);
        Step st = leaf_step(node, bw ? (size ? size - 1 : 0) : 0, false);
        finish_leaf(node, st);
    };

    // Not found up to the root: after the end (forward) or before the start.
    auto past_the_ends = [&]() {
        auto node = w.root();
        if (!w.ok()) return;
        int level = w.level(node);
        w.set_path(level, node);
        while (level > 0) {
            const size_t n = w.children(node);
            node = w.child(node, bw ? 0 : n - 1);
            if (!w.ok()) return;
            level--;
            w.set_path(level, node);
        }
        finish_leaf(node, Step{no_position, false});
    };

    switch (r.start)
    {
        case Start::root: {
            auto node = w.root();
            if (!w.ok()) return res;
            const int level = w.level(node);
            w.set_path(level, node);
            if (level == 0) {
                Step st = leaf_step(node, 0, false);
                finish_leaf(node, st);
            }
            else {
                Step st = branch_step(node, level, 0, false);
                if (st.found) {
                    descend(node, level, st.chosen);
                }
                else {
                    past_the_ends();
                }
            }
            break;
        }

        case Start::uptree: {
            const int h = w.height();
            auto leaf = w.path_node(0);
            const size_t pos = w.start_pos();
            Accumulated before = acc;
            w.leaf_prefix(leaf, pos, acc);
            record(0, true, 0, pos, Step{pos, true}, before);
            for (int l = 1; l < h; l++) {
                auto node = w.path_node(l);
                const size_t idx = w.path_child_index(l);
                before = acc;
                w.branch_prefix(node, idx, acc);
                record(l, true, 0, idx, Step{idx, true}, before);
            }
            res.found = true;
            res.leaf_pos = pos;
            res.leaf_size = w.leaf_size(leaf);
            break;
        }

        case Start::forward:
        case Start::backward: {
            const int h = w.height();
            auto leaf = w.path_node(0);
            Step st = leaf_step(leaf, w.start_pos(), true);
            if (st.found) {
                finish_leaf(leaf, st);
                break;
            }
            bool done = false;
            for (int l = 1; l < h && !done; l++)
            {
                auto node = w.path_node(l);
                const size_t idx = w.path_child_index(l);
                const size_t n = w.children(node);
                if (bw ? idx == 0 : idx + 1 >= n) {
                    continue;   // nothing beside the path in this node
                }
                Step bst = branch_step(node, l, bw ? idx - 1 : idx + 1, true);
                if (bst.found) {
                    descend(node, l, bst.chosen);
                    done = true;
                }
            }
            if (!done) {
                past_the_ends();
            }
            break;
        }
    }

    res.acc = acc;
    return res;
}

}
