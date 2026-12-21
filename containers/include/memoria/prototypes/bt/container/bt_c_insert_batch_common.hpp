
// Copyright 2015 Victor Smirnov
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
#include <memoria/prototypes/bt/factory/assembly.hpp>

#include <memoria/prototypes/bt/tools/bt_tools_batch_input.hpp>

#include <vector>
#include <algorithm>

namespace memoria {

namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) InsertBatchCommonPart {
    using MyType = bt::WriteCtr<Ctx>;


    using BlockID = ProfileBlockID<typename Ctx::profile>;
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using Position = typename Ctx::layout::Position;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;

    using TreePathT = typename Ctx::nodes::TreePathT;

    class Checkpoint {
        TreeNodePtr head_;
        size_t size_;
    public:
        Checkpoint(TreeNodePtr head, size_t size): head_(head), size_(size) {}

        TreeNodePtr head() const {return head_;}
        size_t size() const {return size_;}
    };


    struct ILeafProvider {
        virtual Expected<TreeNodePtr> get_leaf() = 0;

        virtual Checkpoint checkpoint() = 0;

        virtual void rollback(const Checkpoint& chekpoint) = 0;

        virtual CtrSizeT size() const = 0;
    };

    class InsertBatchResult {
        size_t idx_;
        CtrSizeT subtree_size_;
    public:
        InsertBatchResult(size_t idx, CtrSizeT size): idx_(idx), subtree_size_(size) {}

        size_t local_pos() const {return idx_;}
        size_t idx() const {return idx_;}
        CtrSizeT subtree_size() const {return subtree_size_;}
    };

    // A subtree built of a leaf provider's leaves that did not fit in the
    // node: its branch nodes go, its leaves stay for the provider, rolled
    // back, to give again.
    Expected<void> ctr_remove_subtree(this MyType& self, const BlockID& node_id)
    {
        return self.ctr_remove_built_subtree(node_id);
    }




    class ListLeafProvider: public ILeafProvider {
        TreeNodePtr   head_;
        CtrSizeT size_ = 0;
        MyType& ctr_;

    public:
        ListLeafProvider(MyType& ctr, TreeNodePtr head, CtrSizeT size):
            head_(head), size_(size), ctr_(ctr)
        {}

        virtual CtrSizeT size() const
        {
            return size_;
        }

        // The list is as long as size(): asking past its end is a bug.
        virtual Expected<TreeNodePtr> get_leaf()
        {
            if (MMA_UNLIKELY(!head_.isSet())) {
                panic("Leaf list is empty");
            }

            auto node = head_;

            TreeNodePtr block;

            if (head_->next_leaf_id()) {
                LOGOS_TRY(auto next, ctr_.store().getBlock(head_->next_leaf_id()));
                block = static_cast_block<TreeNodePtr>(std::move(next));
            }

            head_ = block.as_mutable();
            size_--;
            return std::move(node);
        }

        virtual Checkpoint checkpoint() {
            return Checkpoint(head_, size_);
        }


        virtual void rollback(const Checkpoint& checkpoint)
        {
            size_   = checkpoint.size();
            head_   = checkpoint.head();
        }
    };



    class BatchInsertionState {
        int64_t inserted_ = 0;
        int64_t total_;
    public:
        BatchInsertionState(int64_t total): total_(total) {}

        int64_t& inserted() {
            return inserted_;
        }

        bool shouldMoveUp() const {
            return inserted_ <= total_ / 3;
        }

        bool has_more() const {
            return inserted_ < total_;
        }

        void next_pass()
        {
            total_ -= inserted_;
            inserted_ = 0;
        }
    };



    Expected<size_t> ctr_insert_subtree_one_pass(this MyType& self, TreePathT& path,
            size_t level,
            size_t idx,
            ILeafProvider& leaf_provider,
            BatchInsertionState& state);


    class LeafList {
        CtrSizeT size_{};
        TreeNodePtr head_;
        TreeNodePtr tail_;

        MyType& ctr_;

    public:
        LeafList(MyType& ctr): ctr_(ctr) {}

        // After an error the list is dropped without do_finish(): its nodes
        // keep a reference each, which leaks only in a snapshot that has
        // failed and is rolled back (docs/error-model.md).
        virtual ~LeafList() = default;

        CtrSizeT size() const {return size_;}
        void set_size(CtrSizeT& size) {size_ = size;}

        TreeNodePtr& head() {return head_;}
        TreeNodePtr& tail() {return tail_;}

        // Drops the references the list holds on its nodes (ctr_ref_block()
        // in ctr_create_leaf_data_list()). Without CoW there are none, and
        // the nodes, in the tree now, stay: ctr_unref_block() would remove
        // them.
        Expected<void> do_finish()
        {
            TreeNodePtr node = head_;
            while (node)
            {
                auto next_id = node->next_leaf_id();
                LOGOS_TRY_VOID(ctr_.ctr_release_block_ref(node->id()));

                if (next_id.is_set()) {
                    LOGOS_TRY(auto next, ctr_.store().getBlock(next_id));
                    node = static_cast_block<TreeNodePtr>(std::move(next));
                }
                else {
                    node = TreeNodePtr();
                }
            }

            head_ = TreeNodePtr();
            return {};
        }
    };


    template <typename Provider>
    Expected<Position> ctr_insert_data_into_leaf(this MyType& self, TreePathT& path, const Position& pos, Provider& provider)
    {

        auto has_data = provider.hasData();
        if (has_data)
        {
            // The leaf may belong to an older snapshot: copy the path first.
            LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));

            TreeNodeConstPtr leaf = path.leaf();
            LOGOS_TRY(auto end_pos, self.ctr_insert_data_into_leaf(leaf, pos, provider));

            if ((end_pos - pos).sum() > 0) {
                LOGOS_TRY_VOID(self.ctr_update_path(path, 0));
            }

            return end_pos;
        }

        return pos;
    }

    template <typename Provider>
    Expected<Position> ctr_insert_data_into_leaf(this MyType& self, const TreeNodeConstPtr& leaf, const Position& pos, Provider& provider)
    {

        auto has_data = provider.hasData();
        if (has_data)
        {
            LOGOS_TRY_VOID(self.ctr_update_block_guard(leaf));

            auto end = provider.fill(leaf.as_mutable(), pos);
            return end;
        }

        return pos;
    }





    //template <typename Provider>
    Expected<void> ctr_insert_provided_data(this MyType& self, TreePathT& path, Position& pos, bt::CtrBatchInputProviderBase<MyType>& provider)
    {
        LOGOS_TRY(auto last_pos, self.ctr_insert_data_into_leaf(path, pos, provider));

        // The leaf is full and the data goes on: the rest goes into new
        // leaves after this one, once nothing follows the insertion point
        // in it. Otherwise the leaf is split there first, at a run's boundary
        // (ctr_leaf_split_point()): before the insertion point the insert
        // goes on in the right half, after it in the left one; either may be
        // split again.
        while (provider.hasData())
        {
            if (self.ctr_is_at_the_end(path.leaf(), last_pos)) {
                // The rest starts where this leaf's part ends: with no new
                // leaves (the producer's last call added nothing), that is
                // the end of the insertion.
                pos = last_pos;
                return self.ctr_insert_data_rest(path, pos, provider);
            }

            const Position split_at = self.ctr_leaf_split_point(path.leaf(), last_pos);
            LOGOS_TRY_VOID(self.ctr_split_leaf(path, split_at));
            if (split_at.sum() < last_pos.sum()) {
                LOGOS_TRY_VOID(self.ctr_expect_next_node(path, 0));
                last_pos = last_pos - split_at;
            }

            LOGOS_TRY(last_pos, self.ctr_insert_data_into_leaf(path, last_pos, provider));
        }

        pos = last_pos;
        return {};
    }



    template <typename Provider>
    Expected<std::shared_ptr<LeafList>> ctr_create_leaf_data_list(this MyType& self, Provider& provider)
    {

        auto leaf_list = std::make_shared<LeafList>(self);

        CtrSizeT total = 0;
        TreeNodePtr& head = leaf_list->head();
        TreeNodePtr current;

        LOGOS_TRY(auto meta, self.ctr_get_root_metadata());
        size_t block_size = meta.memory_block_size();

        while (true)
        {
            auto has_data = provider.hasData();

            if (!has_data) {
                break;
            }

            LOGOS_TRY(auto node, self.ctr_create_node(0, false, true, block_size));
            LOGOS_TRY_VOID(self.ctr_ref_block(node));

            LOGOS_TRY_VOID(self.ctr_insert_data_into_leaf(node.as_immutable(), Position(), provider));

            if (MMA_UNLIKELY(self.ctr_leaf_sizes(node.as_immutable()).sum() == 0))
            {
                // A new leaf of the container's smallest size or larger
                // (ctr_node_size()) takes an entry; one that does not fit
                // an empty leaf is an error, not a loop of empty leaves.
                int32_t node_size = node->header().memory_block_size();
                BlockID node_id = node->id();
                node = TreeNodePtr{};
                // The list's reference (ctr_ref_block() above) is its only
                // one.
                LOGOS_TRY_VOID(self.ctr_unref_block(node_id));
                return make_error(ErrorCode::INVALID_ARGUMENT,
                    "An entry does not fit an empty leaf of {} bytes", node_size);
            }

            if (head.isSet()){
                current->next_leaf_id() = node->id();
            }
            else {
                head = node;
            }

            current = node;
            total++;
        }

        leaf_list->set_size(total);
        leaf_list->tail() = current;

        return leaf_list;
    }




    template <typename Provider>
    Expected<void> ctr_insert_data_rest(this MyType& self, TreePathT& path, Position& end_pos, Provider& provider)
    {

        LOGOS_TRY(auto leaf_list, self.ctr_create_leaf_data_list(provider));

        if (leaf_list->size())
        {
            ListLeafProvider list_provider(self, leaf_list->head(), leaf_list->size());
            BatchInsertionState insertion_state(leaf_list->size());

            if (path.leaf()->is_root())
            {
                LOGOS_TRY_VOID(self.ctr_create_new_root_block(path));
            }

            auto parent_idx = self.ctr_get_parent_idx(path, 0);
            size_t last_insertion_idx{};

            while (insertion_state.has_more())
            {
                LOGOS_TRY(auto insertion_idx, self.ctr_insert_subtree_one_pass(
                                path,
                                1,
                                parent_idx + 1,
                                list_provider,
                                insertion_state
                ));

                last_insertion_idx = insertion_idx;
                parent_idx = insertion_idx - 1;

                insertion_state.next_pass();
            }

            // The path ends after the inserted data, and so does end_pos: at
            // the start of the leaf after the inserted leaves, at the end of
            // the last inserted leaf, or where that leaf ended in the leaf it
            // was merged into.
            auto parent_size = self.ctr_get_branch_node_size(path[1]);
            if (last_insertion_idx < parent_size)
            {
                LOGOS_TRY(auto child, self.ctr_get_node_child(path[1], last_insertion_idx));
                path[0] = child;

                TreePathT prev_path = path;
                LOGOS_TRY_VOID(self.ctr_expect_prev_node(prev_path, 0));
                Position inserted_end = self.ctr_leaf_sizes(prev_path.leaf());

                LOGOS_TRY(auto has_merge, self.ctr_merge_leaf_nodes(prev_path, path));
                if (has_merge) {
                    path = prev_path;
                    end_pos = inserted_end;
                }
                else {
                    end_pos = Position{};
                }
            }
            else {
                LOGOS_TRY(auto child, self.ctr_get_node_child(path[1], last_insertion_idx - 1));
                path[0] = child;
                end_pos = self.ctr_leaf_sizes(path.leaf());
            }

            LOGOS_TRY_VOID(leaf_list->do_finish());
        }

        return {};
    }
};

} // namespace bt


template <typename Ctx>
Expected<size_t> bt::InsertBatchCommonPart<Ctx>::ctr_insert_subtree_one_pass(this MyType& self, TreePathT& path,
        size_t level,
        size_t idx,
        ILeafProvider& leaf_provider,
        BatchInsertionState& state)
{

    LOGOS_TRY(auto insertion_result, self.ctr_insert_batch_to_node(path, level, idx, leaf_provider));
    state.inserted() += insertion_result.subtree_size();

    if (state.has_more())
    {
        if (state.shouldMoveUp())
        {
            auto node_size = self.ctr_get_branch_node_size(path[level]);
            if (insertion_result.idx() < node_size)
            {
                LOGOS_TRY_VOID(self.ctr_split_path(path, level, insertion_result.idx()));
                LOGOS_TRY(auto insertion_result5, self.ctr_insert_batch_to_node(path, level, insertion_result.idx(), leaf_provider));
                state.inserted() += insertion_result5.subtree_size();

                if (!state.has_more()) {
                    return insertion_result5.idx();
                }
            }
            else if (path[level]->is_root())
            {
                 LOGOS_TRY_VOID(self.ctr_create_new_root_block(path));
            }

            auto parent_idx = self.ctr_get_parent_idx(path, level);

            LOGOS_TRY(auto parent_insertion_result, self.ctr_insert_subtree_one_pass(
                            path,
                            level + 1,
                            parent_idx + 1,
                            leaf_provider,
                            state
            ));


            auto parent_size = self.ctr_get_branch_node_size(path[level + 1]);
            if (parent_insertion_result < parent_size)
            {
                LOGOS_TRY(auto child, self.ctr_get_node_child(path[level + 1], parent_insertion_result));
                path[level] = child;

                if (state.has_more())
                {
                    // Without a split at this level the child is the old next
                    // sibling, which may be a committed snapshot's (M-R11: the
                    // insert into it hit "trying to update immutable node").
                    LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, level));
                    LOGOS_TRY(auto insertion_result4, self.ctr_insert_batch_to_node(path, level, 0, leaf_provider));
                    state.inserted() += insertion_result4.subtree_size();

                    return insertion_result4.idx();
                }
                else {
                    return 0;
                }
            }
            else {
                LOGOS_TRY(auto child, self.ctr_get_node_child(path[level + 1], parent_insertion_result - 1));
                path[level] = child;
                return self.ctr_get_branch_node_size(child);
            }
        }
        else {
            size_t last_idx = insertion_result.idx();
            auto node_size = self.ctr_get_branch_node_size(path[level]);

            if (last_idx < node_size)
            {
                LOGOS_TRY_VOID(self.ctr_split_path(path, level, last_idx));

                LOGOS_TRY(auto insertion_result2, self.ctr_insert_batch_to_node(path, level, last_idx, leaf_provider));
                state.inserted() += insertion_result2.subtree_size();

                if (state.has_more())
                {
                    LOGOS_TRY_VOID(self.ctr_expect_next_node(path, level));
                    LOGOS_TRY(auto insertion_result3, self.ctr_insert_batch_to_node(path, level, 0, leaf_provider));
                    state.inserted() += insertion_result3.subtree_size();

                    return insertion_result3.idx();
                }
                else {
                    return insertion_result2.idx();
                }
            }
            else {
                LOGOS_TRY_VOID(self.ctr_split_path(path, level, last_idx));
                LOGOS_TRY_VOID(self.ctr_expect_next_node(path, level));

                LOGOS_TRY(auto insertion_result6, self.ctr_insert_batch_to_node(path, level, 0, leaf_provider));
                state.inserted() += insertion_result6.subtree_size();

                return insertion_result6.idx();
            }
        }
    }
    else {
        return insertion_result.idx();
    }
}



}
