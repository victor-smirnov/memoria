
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
struct MEMORIA_PART(bt::Access::write, bt::When::cow) CoWOpsWPart {
    using MyType = bt::WriteCtr<Ctx>;


    using ApiProfileT = ApiProfile<typename Ctx::profile>;

    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using TreePathT = typename Ctx::nodes::TreePathT;
    using SnapshotID = ProfileSnapshotID<typename Ctx::profile>;
    using BlockID = ProfileBlockID<typename Ctx::profile>;
    using Profile = typename Ctx::profile;
    using BlockType = ProfileBlockType<typename Ctx::profile>;
    using ContainerTypeName = typename Ctx::name;

    bool ctr_is_mutable_node(this const MyType& self, const TreeNodeConstPtr& node) {
        return node->header().snapshot_id() == self.snapshot_id();
    }


    Expected<void> ctr_cow_clone_path(this MyType& self, TreePathT& path, size_t level)
    {

        size_t path_size = path.size();

        if (level < path_size && !self.ctr_is_mutable_node(path[level].as_immutable()))
        {
            LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, level + 1));

            LOGOS_TRY(auto new_node, self.ctr_clone_block(path[level].as_immutable()));
            // The copy has the node's children.
            self.ctr_content_moved_from(path[level]->id());

            if (level + 1 < path_size)
            {
                LOGOS_TRY_VOID(self.ctr_ref_block(new_node));

                auto parent_idx = self.ctr_get_parent_idx(path, level);
                LOGOS_TRY(auto old_child_id, self.ctr_set_child_id(path[level + 1].as_mutable(), parent_idx, new_node->id()));

                LOGOS_TRY_VOID(self.ctr_unref_block(old_child_id));
            }
            else {
                LOGOS_TRY_VOID(self.set_root(new_node->id()));
            }

            path[level] = new_node.as_immutable();
        }

        self.ctr_check_path(path, level);
        return {};
    }

    Expected<void> ctr_ref_block(this MyType& self, TreeNodeConstPtr block)
    {
        block.clear_orphan();
        return self.store().ref_block(block->id());
    }

    Expected<void> ctr_ref_block(this MyType& self, TreeNodePtr block)
    {
        block.clear_orphan();
        return self.store().ref_block(block->id());
    }



    struct RefLeafChildren {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.cow_ref_children(std::forward<decltype(args)>(args)...);
        }
    };
    Expected<TreeNodePtr> ctr_clone_block(this MyType& self, const TreeNodeConstPtr& src)
    {

        LOGOS_TRY(auto new_block_tmp, self.store().cloneBlock(src, self.name()));
        TreeNodePtr new_block = new_block_tmp;

        LOGOS_TRY_VOID(self.ctr_cow_ref_children_after_merge(new_block.as_immutable()));

        return new_block;
    }



    struct CopyDataToFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.copy_node_data_to(std::forward<decltype(args)>(args)...);
        }
    };
    Expected<void> ctr_resize_block(this MyType& self, TreePathT& path, size_t level, int32_t new_size)
    {

        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, level));

        bool root = path[level]->is_root();
        bool leaf = path[level]->is_leaf();

        // The node's own level: `level` indexes the path, which may start
        // above the leaves (ctr_upsize_node_2x()'s path is the root alone).
        LOGOS_TRY(auto new_node, self.ctr_create_node(path[level]->level(), root, leaf, new_size));

        // A root may be a branch (its properties grow it): the node
        // dispatcher, not the leaves'. The copy's children (a leaf's
        // references) are its own: the old node, unreferenced below or by
        // set_root(), releases its.
        self.node_dispatcher().dispatch_1st_const(path[level], new_node, CopyDataToFn());
        LOGOS_TRY_VOID(self.ctr_cow_ref_children_after_merge(new_node.as_immutable()));
        self.ctr_content_moved_from(path[level]->id());

        if (MMA_UNLIKELY(root))
        {
            LOGOS_TRY_VOID(self.set_root(new_node->id()));
        }
        else {
            auto parent_idx = self.ctr_get_parent_idx(path, level);
            LOGOS_TRY(auto old_child, self.ctr_set_child_id(path[level + 1].as_mutable(), parent_idx, new_node->id()));
            LOGOS_TRY_VOID(self.ctr_ref_block(new_node));
            LOGOS_TRY_VOID(self.ctr_unref_block(old_child));
        }

        path[level] = new_node.as_immutable();
        return {};
    }

    // Updating a node of an older snapshot is a bug of the update code: it
    // must clone the path first. That the snapshot can be updated at all is
    // checked once per mutation, by ctr_mutate()'s reservation, and by the
    // store's createBlock()/cloneBlock(), not per node here.
    Expected<void> ctr_update_block_guard(this MyType& self, const TreeNodePtr& node)
    {
        if (MMA_UNLIKELY(!self.ctr_is_mutable_node(node.as_immutable()))) {
            panic("CoW error: trying to update immutable node {}", node->id());
        }

        return {};
    }

    Expected<void> ctr_update_block_guard(this MyType& self, const TreeNodeConstPtr& node)
    {
        if (MMA_UNLIKELY(!self.ctr_is_mutable_node(node))) {
            panic("CoW error: trying to update immutable node {}", node->id());
        }

        return {};
    }



public:
    Expected<void> ctr_remove_all_nodes(this MyType& self, TreePathT& start_path, TreePathT& stop_path)
    {
        // The new root has the old root's node size, as a root made by a
        // split has: a root holds the container's metadata, which a node of
        // the size set for new nodes may have no room for.
        const int32_t root_size = start_path.root()->header().memory_block_size();

        start_path.clear();
        stop_path.clear();

        LOGOS_TRY(auto new_root, self.ctr_create_root_node(0, true, root_size));

        LOGOS_TRY_VOID(self.set_root(new_root->id()));

        start_path.add_root(new_root.as_immutable());

        if (stop_path.size() == 0)
        {
            stop_path.add_root(new_root.as_immutable());
        }

        return {};
    }


    void drop(this MyType& self)
    {

        if (self.store().isActive())
        {
            // A reference a store refuses (a system container's ID, set
            // before references were checked) is refused here, before any
            // referenced container is dropped.
            self.for_each_ctr_reference([&](auto, auto ctr_id) {
                value_or_throw(self.store().check_ctr_reference(ctr_id));
            });
            self.for_each_ctr_reference([&](auto prop_name, auto ctr_id) {
                    self.store().drop_ctr(ctr_id);
            });

            self.mutation_value_or_throw(self.set_root(BlockID{}));

            self.store().on_ctr_drop(self.name());
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot must be in active state to drop containers").do_throw();
        }
    }


    void cleanup(this MyType& self)
    {
        return self.ctr_mutate([&]() -> Expected<void> {
            // The old root's node size, as ctr_remove_all_nodes(): the root
            // holds the metadata, which a node of the size for new nodes may
            // have no room for (a root grown for properties panicked here).
            LOGOS_TRY(auto root, self.ctr_get_root_node());
            const int32_t root_size = root->header().memory_block_size();

            LOGOS_TRY(TreeNodePtr new_root, self.ctr_create_node(0, true, true, root_size));

            return self.set_root(new_root->id());
        });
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
                        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, level));

                        node = path[level];

                        LOGOS_TRY_VOID(self.ctr_update_block_guard(node));
                        LOGOS_TRY_VOID(self.ctr_node_to_root(node.as_mutable()));

                        LOGOS_TRY_VOID(self.set_root(node->id()));

                        path.remove_root();
                    }
                }
            }
        }

        return {};
    }

    // The children of the node went to another node: a store that counts
    // no children's references frees it alone (docs/oltp-store-design.md,
    // P3).
    void ctr_content_moved_from(this MyType& self, const BlockID& block_id) noexcept {
        self.store().content_moved_from(block_id);
    }

    // References the children of a node whose content was copied into
    // another one (a clone, a merge). Reads the node only, so it may belong
    // to an older snapshot.
    Expected<void> ctr_cow_ref_children_after_merge(this MyType& self, const TreeNodeConstPtr& block)
    {

        if (self.store().cow_has_counters())
        {
            if (!block->is_leaf())
            {
                for (const BlockID& child_id: self.ctr_get_child_ids(block)) {
                    LOGOS_TRY_VOID(self.store().ref_block(child_id));
                }
            }
            else {
                Expected<void> result;
                self.leaf_dispatcher().dispatch(block, RefLeafChildren(), self, &result);
                return result;
            }
        }

        return {};
    }
};

} // namespace bt


}
