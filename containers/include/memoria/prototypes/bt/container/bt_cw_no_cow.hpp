
// Copyright 2020 Victor Smirnov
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
#include <memoria/prototypes/bt/bt_names.hpp>

#include <memoria/prototypes/bt/factory/assembly.hpp>


#include <vector>
#include <utility>

namespace memoria {

namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write, bt::When::no_cow) NoCoWOpsWPart {
    using MyType = bt::WriteCtr<Ctx>;


    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using TreePathT = typename Ctx::nodes::TreePathT;
    using BlockID = ProfileBlockID<typename Ctx::profile>;
    using Profile = typename Ctx::profile;
    using ApiProfileT = ApiProfile<typename Ctx::profile>;

    Expected<void> ctr_cow_clone_path(this MyType& self, TreePathT& path, size_t level) {
        return {};
    }

    Expected<void> ctr_ref_block(this MyType& self, const TreeNodeConstPtr& block_id) {
        return {};
    }

    Expected<void> ctr_ref_block(this MyType& self, const TreeNodePtr& block_id) {
        return {};
    }


    Expected<void> ctr_unref_block(this MyType& self, const BlockID& block_id)
    {
        LOGOS_TRY(auto block, self.ctr_get_block(block_id));
        return self.ctr_remove_node_recursively(block);
    }

    // A node merged into its sibling goes, without its children: the sibling
    // has them now. (ctr_unref_block() would remove them too.)
    Expected<void> ctr_remove_merged_node(this MyType& self, const BlockID& block_id) {
        return self.store().removeBlock(block_id);
    }

    // A subtree built of new leaves (a batch insertion) that did not fit:
    // its branch nodes go, the leaves stay for the leaf provider to give
    // again. (ctr_unref_block() would remove them too.)
    Expected<void> ctr_remove_built_subtree(this MyType& self, const BlockID& block_id)
    {
        LOGOS_TRY(auto node, self.ctr_get_block(block_id));
        if (node->is_leaf()) {
            return {};
        }

        for (const BlockID& id: self.ctr_get_child_ids(node)) {
            LOGOS_TRY_VOID(self.ctr_remove_built_subtree(id));
        }

        return self.store().removeBlock(block_id);
    }

    // The pair of ctr_ref_block(), which takes nothing without CoW: the node
    // stays. (ctr_unref_block() removes it: the tree's only reference.)
    Expected<void> ctr_release_block_ref(this MyType& self, const BlockID& block_id) {
        return {};
    }

    Expected<void> ctr_resize_block(this MyType& self, TreePathT& path, size_t level, int32_t new_size) {
        return path[level].resize(new_size);
    }

    Expected<void> ctr_update_block_guard(this MyType& self, const TreeNodePtr& node)
    {
        return node.update();
    }

    Expected<void> ctr_update_block_guard(this MyType& self, const TreeNodeConstPtr& node)
    {
        return node.update();
    }


    Expected<void> ctr_remove_all_nodes(this MyType& self, TreePathT& start_path, TreePathT& stop_path)
    {

        // The new root has the old root's node size, as a root made by a
        // split has: a root holds the container's metadata, which a node of
        // the size set for new nodes may have no room for.
        TreeNodeConstPtr root = start_path.root();
        const int32_t root_size = root->header().memory_block_size();
        start_path.clear();
        stop_path.clear();

        LOGOS_TRY(auto new_root, self.ctr_create_root_node(0, true, root_size));

        LOGOS_TRY_VOID(self.ctr_unref_block(root->id()));

        LOGOS_TRY_VOID(self.set_root(new_root->id()));

        start_path.add_root(new_root.as_immutable());

        if (stop_path.size() == 0)
        {
            stop_path.add_root(new_root.as_immutable());
        }

        return {};
    }


    Expected<void> ctr_remove_node_recursively(this MyType& self, const TreeNodeConstPtr& node)
    {

        if (!node->is_leaf())
        {
            for (const BlockID& id: self.ctr_get_child_ids(node))
            {
                LOGOS_TRY(auto child, self.ctr_get_block(id));
                LOGOS_TRY_VOID(self.ctr_remove_node_recursively(child));
            }
        }

        return self.store().removeBlock(node->id());
    }

    void drop(this MyType& self)
    {

        if (self.store().isActive())
        {
            self.for_each_ctr_reference([&](auto prop_name, auto ctr_id){
                self.store().drop_ctr(ctr_id);
            });

            self.mutation_value_or_throw([&]() -> Expected<void> {
                LOGOS_TRY(auto root, self.ctr_get_root_node());
                LOGOS_TRY_VOID(self.ctr_remove_node_recursively(root));
                return self.set_root(BlockID{});
            }());

            self.store().on_ctr_drop(self.name());
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot must be in active state to drop containers").do_throw();
        }
    }

    void cleanup(this MyType& self)
    {
        // The old root's node size: it holds the metadata (see bt_cw_cow.hpp).
        auto old_root = self.mutation_value_or_throw(self.ctr_get_root_node());
        const int32_t root_size = old_root->header().memory_block_size();

        TreeNodePtr new_root = self.mutation_value_or_throw(self.ctr_create_node(0, true, true, root_size));

        // FIXME: This method must preserve root metadata and
        // delegate metadata cleanup to actual containers.

        // FIXME: in case of container refcounting this trick
        // can drop container entirely.
        self.drop();
        return self.mutation_value_or_throw(self.set_root(new_root->id()));
    }


    Expected<void> ctr_remove_redundant_root(this MyType& self, TreePathT& path, size_t level)
    {

        if (level + 1 < path.size())
        {
            auto parent = self.ctr_get_node_parent(path, level);

            if (!parent->is_root())
            {
                LOGOS_TRY_VOID(self.ctr_remove_redundant_root(path, level + 1));
            }

            if (parent->is_root())
            {
                auto size = self.ctr_get_node_size(parent, 0);
                if (size == 1)
                {
                    TreeNodeConstPtr node = path[level];

                    // FIXME redesign it to use tryConvertToRoot(node) instead
                    if (self.ctr_can_convert_to_root(node, parent->root_metadata_size(), parent->header().memory_block_size()))
                    {
                        LOGOS_TRY_VOID(self.ctr_update_block_guard(node));

                        LOGOS_TRY_VOID(self.ctr_node_to_root(node.as_mutable()));
                        LOGOS_TRY_VOID(self.store().removeBlock(parent->id()));
                        LOGOS_TRY_VOID(self.set_root(node->id()));

                        path.remove_root();
                    }
                }
            }
        }

        return {};
    }

    Expected<void> ctr_cow_ref_children_after_merge(this MyType& self, const TreeNodeConstPtr& block)
    {
        return {};
    }

    // No copies, no references: nothing to tell the store.
    void ctr_content_moved_from(this MyType&, const BlockID&) noexcept {}

};

} // namespace bt


}
