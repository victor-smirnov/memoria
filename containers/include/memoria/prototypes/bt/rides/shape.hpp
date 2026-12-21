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

// The shape of a real tree for the interpreter: which elements of every
// stream each node covers, from the leaves' sizes (no aggregate of a branch
// is read). And the child indexes of a path, to start the interpreter where
// a compiled ride starts.

#include <memoria/prototypes/bt/rides/interpreter.hpp>

#include <memoria/prototypes/bt/factory/assembly.hpp>

namespace memoria::bt::rides {

namespace detail {

template <typename Ctx>
struct ShapeBuilder {
    using Node = typename Ctx::nodes::TreeNodeConstPtr;
    static constexpr int Streams = Ctx::layout::table.streams;

    const bt::ReadCtr<Ctx>& ctr;
    ModelTree& tree;
    std::vector<uint64_t> next;

    struct LeafSizesFn {
        template <typename NodeSO>
        void treeNode(const NodeSO& node, std::vector<uint64_t>& sizes) const {
            for (int s = 0; s < Streams; s++) sizes[static_cast<size_t>(s)] = node.size(static_cast<size_t>(s));
        }
    };

    struct ChildrenFn {
        template <typename NodeSO>
        size_t treeNode(const NodeSO& node) const { return node.size(); }
    };

    Expected<int> add(const Node& node)
    {
        const int idx = static_cast<int>(tree.nodes.size());
        tree.nodes.push_back(ModelNode{});
        tree.nodes.back().level = node->level();
        tree.nodes.back().begin = next;

        if (node->is_leaf()) {
            std::vector<uint64_t> sizes(static_cast<size_t>(Streams));
            ctr.leaf_dispatcher().dispatch(node, LeafSizesFn{}, sizes);
            for (int s = 0; s < Streams; s++) next[static_cast<size_t>(s)] += sizes[static_cast<size_t>(s)];
        }
        else {
            const size_t n = ctr.branch_dispatcher().dispatch(node, ChildrenFn{});
            for (size_t c = 0; c < n; c++) {
                LOGOS_TRY(auto child, ctr.ctr_get_node_child(node, c));
                LOGOS_TRY(int ci, add(child));
                tree.nodes[static_cast<size_t>(idx)].children.push_back(ci);
            }
        }
        tree.nodes[static_cast<size_t>(idx)].end = next;
        return idx;
    }
};

}

template <typename Ctx>
Expected<ModelTree> tree_shape(const bt::ReadCtr<Ctx>& ctr)
{
    ModelTree tree;
    tree.streams = Ctx::layout::table.streams;
    tree.data_streams = Ctx::layout::table.data_streams;
    detail::ShapeBuilder<Ctx> b{ctr, tree, std::vector<uint64_t>(static_cast<size_t>(tree.streams), 0)};
    LOGOS_TRY(auto root, ctr.ctr_get_root_node());
    LOGOS_TRY(int r, b.add(root));
    tree.root = r;
    return tree;
}

// The index of every node of the path in its parent, from the root down.
template <typename Ctx>
std::vector<size_t> child_indexes(const bt::ReadCtr<Ctx>& ctr, const typename Ctx::nodes::TreePathT& path)
{
    std::vector<size_t> out;
    for (size_t l = path.size() - 1; l > 0; l--) {
        out.push_back(ctr.ctr_get_child_idx(path[l], path[l - 1]->id()));
    }
    return out;
}

}
