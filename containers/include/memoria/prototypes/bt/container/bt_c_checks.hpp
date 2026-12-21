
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

#include <iostream>

#include <memoria/prototypes/bt/factory/assembly.hpp>

#include <memoria/prototypes/bt/bt_names.hpp>
#include <memoria/prototypes/bt/nodes/branch_node_so.hpp>

namespace memoria {

namespace bt {

template <typename T>
inline constexpr bool is_branch_node_so = false;

template <typename CtrT, typename NodeType>
inline constexpr bool is_branch_node_so<BranchNodeSO<CtrT, NodeType>> = true;

}

namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) ChecksPart {
    using MyType = bt::ReadCtr<Ctx>;


    using BlockID = ProfileBlockID<typename Ctx::profile>;
    using TreePathT = typename Ctx::nodes::TreePathT;
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;

    // The container API (TEMPORARY boundary): I/O errors end the check with
    // an exception, corrupt nodes are findings.
    void check(this const MyType& self, const CheckResultConsumerFn& fn) {
        value_or_throw(self.ctr_check_tree(fn));
    }

    void ctr_check_path(this const MyType& self, const TreePathT& path, size_t level = 0)
    {



    }

    // With asserts on: `path` against the tree. Its root is the container's
    // root, the path is as high as the tree, and each node is the child its
    // parent in the path names, the node the store gives for it. A panic
    // naming `where` otherwise. Nothing without asserts. A failed read of a
    // node is the store's error, returned: the operation that checks fails
    // with it as with any read of its own (a mutation fails the snapshot).
    Expected<void> ctr_check_path_in_tree(this const MyType& self, const TreePathT& path, const char* where)
    {
#ifndef NDEBUG
        LOGOS_TRY(auto root, self.ctr_get_root_node());
        if (MMA_UNLIKELY(path.size() != root->level() + 1)) {
            panic("{}: the path has {} levels, the tree {}", where, path.size(), root->level() + 1);
        }
        if (MMA_UNLIKELY(path[path.size() - 1]->id() != root->id())) {
            panic("{}: the path's root is {}, the tree's {}", where, path[path.size() - 1]->id(), root->id());
        }
        for (size_t ll = 0; ll + 1 < path.size(); ll++)
        {
            auto idx = self.ctr_find_child_idx(path[ll + 1], path[ll]->id());
            if (MMA_UNLIKELY(idx == std::numeric_limits<size_t>::max())) {
                panic("{}: node {} at level {} is not a child of the path's node {}",
                      where, path[ll]->id(), ll, path[ll + 1]->id());
            }
            LOGOS_TRY(auto child, self.ctr_get_node_child(path[ll + 1], idx));
            if (MMA_UNLIKELY(child != path[ll])) {
                panic("{}: the path holds another copy of node {} at level {}", where, path[ll]->id(), ll);
            }
        }
#else
        (void)self; (void)path; (void)where;
#endif
        return {};
    }

    // Two paths the update code expects to share their upper part. They are
    // built by the code itself, so a difference is a bug.
    void ctr_check_same_paths(this const MyType& self, const TreePathT& left_path,
            const TreePathT& right_path,
            size_t level = 0)
    {
        if (MMA_UNLIKELY(left_path.size() != right_path.size())) {
            panic("Path sizes are different: {} {}", left_path.size(), right_path.size());
        }

        for (size_t ll = level; ll < left_path.size(); ll++)
        {
            if (MMA_UNLIKELY(left_path[ll] != right_path[ll])) {
                panic(
                    "Path nodes are not equal at the level {} :: {} {}",
                    ll,
                    left_path[ll]->id(),
                    right_path[ll]->id()
                );
            }
        }
    }

public:
    Expected<void> ctr_check_tree(this const MyType& self, const CheckResultConsumerFn& fn) ;

    struct CheckContentFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.check(std::forward<decltype(args)>(args)...);
        }
    };
    struct ValidateNodeFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.validate(std::forward<decltype(args)>(args)...);
        }
    };

    struct IsBranchTypeFn {
        template <typename NodeSO>
        bool treeNode(NodeSO&&) const {
            return bt::is_branch_node_so<std::remove_cvref_t<NodeSO>>;
        }
    };

    // Whether the node's block type is a branch, whatever its header says:
    // the children of a branch are readable even when its header is not.
    bool ctr_is_branch_type(this const MyType& self, const TreeNodeConstPtr& node) {
        return self.node_dispatcher().dispatch(node, IsBranchTypeFn());
    }

    // Load-time validation of a node (LeafNodeSO/BranchNodeSO::validate()).
    Expected<void> ctr_validate_node(this const MyType& self, const TreeNodeConstPtr& node)
    {
        return self.node_dispatcher().dispatch(node, ValidateNodeFn());
    }
    // The node's own checks; with a structure stream, also that a leaf's
    // structure stream has one symbol per entry of the data streams.
    void ctr_check_content(this const MyType& self, const TreeNodeConstPtr& node, const CheckResultConsumerFn& fn)
    {
        self.node_dispatcher().dispatch(node, CheckContentFn(), fn);

        if constexpr (Ctx::layout::HasStructureStream)
        {
            if (node->is_leaf())
            {
                auto sizes = self.ctr_get_leaf_stream_sizes(node);

                ProfileCtrSizeT<typename Ctx::profile> data_streams_size = 0;
                for (int32_t c = 0; c < Ctx::layout::DataStreams; c++) {
                    data_streams_size += sizes[c];
                }

                auto structure_size = sizes[Ctx::layout::StructureStreamIdx];
                if (data_streams_size != structure_size)
                {
                    fn(CheckSeverity::ERROR, format_u8("Leaf streams sizes check failed: {} {}", data_streams_size, structure_size));
                }
            }
        }
    }

public:
    // A node the store can't load because it fails load-time validation is a
    // finding; the walk skips its subtree. Other errors (I/O) end the check.
    Expected<bool> ctr_check_loaded(this const MyType& self, Expected<TreeNodeConstPtr>& node,
            const BlockID& node_id,
            const CheckResultConsumerFn& fn)
    {
        if (node) {
            return true;
        }

        if (has_error_code(node.error(), ErrorCode::CORRUPT_DATA)) {
            fn(CheckSeverity::ERROR, format_u8("Node {} of container {} is corrupt: {}", node_id, self.name(), to_string(node.error())));
            return false;
        }

        return std::unexpected(std::move(node.error()));
    }

    Expected<void> ctr_check_tree_structure(this const MyType& self, const TreeNodeConstPtr& parent,
            size_t parent_idx,
            size_t level,
            const TreeNodeConstPtr& node,
            const CheckResultConsumerFn& fn,
            bool parent_valid = true) ;


    template <typename Node1, typename Node2>
    void ctr_check_typed_node_content(this const MyType& self, Node1&& node,
            Node2&& parent,
            size_t parent_idx,
            const CheckResultConsumerFn& fn);

    struct CheckTypedNodeContentFn {
        const MyType& me_;
        auto treeNode(auto&& node, auto&&... args) const {
            return me_.ctr_check_typed_node_content(std::forward<decltype(node)>(node), std::forward<decltype(args)>(args)...);
        }
    };
};

} // namespace bt


template <typename Ctx>
Expected<void> bt::ChecksPart<Ctx>::ctr_check_tree(this const MyType& self, const CheckResultConsumerFn& fn)
{
    // A dropped container: no root (ctr_get_root_node() refuses it).
    if (!self.root().isSet()) {
        fn(CheckSeverity::ERROR, format_u8("No root node is specified for container {}", self.name()));
        return {};
    }
    auto root_res = self.ctr_get_root_node();
    LOGOS_TRY(auto loaded, self.ctr_check_loaded(root_res, self.root(), fn));
    if (!loaded) {
        return {};
    }

    auto root = std::move(*root_res);
    if (root)
    {
        return self.ctr_check_tree_structure(TreeNodeConstPtr(), 0, root->level(), root, fn);
    }
    else {
        fn(CheckSeverity::ERROR, format_u8("No root node is specified for container {}", self.name()));
    }

    return {};
}


// ------------------------ PRIVATE API -----------------------------


template <typename Ctx>
Expected<void> bt::ChecksPart<Ctx>::ctr_check_tree_structure(this const MyType& self, const TreeNodeConstPtr& parent,
        size_t parent_idx,
        size_t level,
        const TreeNodeConstPtr& node,
        const CheckResultConsumerFn& fn,
        bool parent_valid)
{

    bool allocated = self.store().is_allocated(node->id());
    if (!allocated) {
        fn(CheckSeverity::ERROR, format_u8("Node {} is not marked as allocated in the store", node->id()));
    }

    if (node->level() != level) {
        fn(CheckSeverity::ERROR, format_u8("Invalid tree node level for node {}. Expected: {}, actual: {}", node->id(), level, node->level()));
    }

    self.store().check_storage(node, fn);

    // A node that fails validation is reported, and its content and keys
    // are not checked: they are not safe to read. The walk goes on to its
    // children, so their blocks are still accounted for; reading the child
    // ids of a corrupt node can still fail, which inside introspection's
    // AssertionScope is an error value.
    auto validation = self.ctr_validate_node(node);
    bool valid = validation.has_value();
    if (!valid) {
        fn(CheckSeverity::ERROR, format_u8("Node {} of container {} is corrupt: {}", node->id(), self.name(), to_string(validation.error())));
    }
    else {
        self.ctr_check_content(node, fn);
    }

    if (!node->is_root() && valid && parent_valid)
    {
        // A branch with no children fails validation ("no children").
        self.tree_dispatcher().dispatchTree(parent, node, CheckTypedNodeContentFn(self), parent_idx, fn);
    }

    // A corrupt node's children are walked when its block is a branch: a
    // block of a leaf with a header that says branch has none to read.
    if (!node->is_leaf() && (valid || self.ctr_is_branch_type(node)))
    {
        auto children = self.ctr_get_node_size(node, 0);

        for (size_t c = 0; c < children; c++)
        {
            auto child_id = self.ctr_get_child_id(node, c);
            auto child_res = self.ctr_get_node_child(node, c);
            LOGOS_TRY(auto loaded, self.ctr_check_loaded(child_res, child_id, fn));
            if (!loaded) {
                continue;
            }
            auto child = std::move(*child_res);

            int child_idx = self.ctr_get_child_idx(node, child_id);

            if (child_idx != c)
            {
                fn(CheckSeverity::ERROR, format_u8("child.idx != child_idx :: {} {} {} {}", node->id(), child->id(), c, child_idx));
            }

            if (child->id() != child_id)
            {
                fn(CheckSeverity::ERROR, format_u8("child.id != child_id :: {} {} {}", child->id(), child->id(), child_id));
            }

            LOGOS_TRY_VOID(self.ctr_check_tree_structure(node, c, level - 1, child, fn, valid));
        }
    }
    // A leaf above level 0 fails validation, or its parent's read of it.

    return {};
}

template <typename Ctx>
template <typename Node1, typename Node2>
void bt::ChecksPart<Ctx>::ctr_check_typed_node_content(this const MyType& self, Node1&& parent,
        Node2&& node,
        size_t parent_idx,
        const CheckResultConsumerFn& fn)
{
    BranchNodeEntry sums;
    node.max(sums);

    auto keys = parent.keysAt(parent_idx);
    if (sums != keys) {
        fn(CheckSeverity::ERROR,
                    format_u8(
                        "Invalid child->parent nodes chain :: {} {} for node.id={} parent.id={}, parent_idx={}",
                        (SBuf() << sums).str(),
                        (SBuf() << keys).str(),
                        node.node()->id(),
                        parent.node()->id(),
                        parent_idx
                    )
        );
    }
}

}
