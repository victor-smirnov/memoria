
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

#include <memoria/prototypes/bt/nodes/branch_node.hpp>
#include <memoria/prototypes/bt/nodes/leaf_node.hpp>

#include <vector>
#include <algorithm>

namespace memoria {

namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write, bt::When::branch_fixed) InsertBatchFixedPart {
    using MyType = bt::WriteCtr<Ctx>;



    using BlockID = ProfileBlockID<typename Ctx::profile>;
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using TreePathT = typename Ctx::nodes::TreePathT;

    using Checkpoint = typename bt::InsertBatchCommonPart<Ctx>::Checkpoint;
    using ILeafProvider = typename bt::InsertBatchCommonPart<Ctx>::ILeafProvider;


public:
    class InsertBatchResult {
        size_t idx_;
        CtrSizeT subtree_size_;
    public:
        InsertBatchResult(size_t idx, CtrSizeT size): idx_(idx), subtree_size_(size) {}

        size_t idx() const {return idx_;}
        CtrSizeT subtree_size() const {return subtree_size_;}
    };

    class BranchNodeEntryT {
        BranchNodeEntry accum_;
        BlockID child_id_;
        TreeNodePtr node_;
    public:
        BranchNodeEntryT(const BranchNodeEntryT& accum, const BlockID& id, TreeNodePtr node):
            accum_(accum), child_id_(id)
        {}

        BranchNodeEntryT(): accum_(), child_id_(), node_()
        {}

        const BranchNodeEntry& accum() const {return accum_;}
        const BlockID& child_id() const {return child_id_;}

        BranchNodeEntry& accum() {return accum_;}
        BlockID& child_id() {return child_id_;}
        TreeNodePtr& child_node() {return node_;}
    };


    struct CommitInsertChildrenFn {
        template <typename CtrT, typename NodeT, typename UpdateState>
        void treeNode(BranchNodeSO<CtrT, NodeT>& node, size_t from, size_t to, const BranchNodeEntryT* entries, UpdateState& update_state)
        {
            auto old_size = node.size();

            node.processAll(*this, from, to, entries, update_state);

            size_t idx = 0;
            PackedAllocatorUpdateState& state = bt::get_allocator_update_state(update_state);
            return node.commit_insert_values(old_size, from, to - from, state, [entries, &idx](){
                return entries[idx++].child_id();
            });
        }

        template <size_t ListIdx, typename StreamType, typename UpdateState>
        void stream(StreamType& obj, size_t from, size_t to, const BranchNodeEntryT* entries, UpdateState& update_state)
        {
            return obj.commit_insert(from, to - from, std::get<ListIdx>(update_state), [entries](size_t column, size_t idx) -> const auto& {
                return std::get<ListIdx>(entries[idx].accum())[column];
            });
        }
    };

    Expected<InsertBatchResult> ctr_insert_subtree(this MyType& self, TreePathT& path, size_t level, size_t idx, ILeafProvider& provider, std::function<Expected<TreeNodePtr> ()> child_fn, bool update_hierarchy)
    {

        TreeNodeConstPtr node = path[level];
        // The node gets new children: without CoW it is changed in place, and
        // the store must know it (an LMDB writer writes only the blocks
        // marked updated).
        LOGOS_TRY_VOID(self.ctr_update_block_guard(node));

        auto capacity = self.ctr_get_branch_node_capacity(node);
        CtrSizeT provider_size0  = provider.size();
        const size_t batch_size = 32;

        size_t max = idx;

        for (size_t c = 0; c < capacity; c+= batch_size)
        {
            BranchNodeEntryT subtrees[batch_size];

            size_t i, batch_max = (c + batch_size) < capacity ? batch_size : (capacity - c);
            for (i = 0; i < batch_max && provider.size() > 0; i++)
            {
                LOGOS_TRY(auto child, child_fn());

                auto max = self.ctr_get_node_max_keys(child.as_immutable());
                subtrees[i].accum()         = max;
                subtrees[i].child_id()      = child->id();
                subtrees[i].child_node()    = child;
            }

            auto update_state = self.ctr_make_branch_update_state(node);
            self.branch_dispatcher().dispatch(node.as_mutable(), CommitInsertChildrenFn(), idx + c, idx + c + i, subtrees, update_state);

            max = idx + c + i;

            if (i < batch_max) {
                break;
            }
        }

        if (update_hierarchy){
            LOGOS_TRY_VOID(self.ctr_update_path(path, level));
        }

        return InsertBatchResult(max, provider_size0 - provider.size());
    }


    Expected<TreeNodePtr> ctr_build_subtree(this MyType& self, ILeafProvider& provider, size_t level)
    {

        if (provider.size() > 0)
        {
            if (level >= 1)
            {
                LOGOS_TRY(auto node, self.ctr_create_node(level, false, false));
                LOGOS_TRY_VOID(self.ctr_ref_block(node));

                self.ctr_layout_branch_node(node);

                TreePathT path;
                path.add_root(node.as_immutable());

                LOGOS_TRY_VOID(self.ctr_insert_subtree(path, 0, 0, provider, [&self, level, &provider]() {
                    return self.ctr_build_subtree(provider, level - 1);
                }, false));


                return node;
            }
            else {
                LOGOS_TRY(auto leaf, provider.get_leaf());

                LOGOS_TRY_VOID(self.ctr_ref_block(leaf));

                return leaf;
            }
        }
        else {
            return TreeNodePtr{};
        }
    }



    Expected<InsertBatchResult> ctr_insert_batch_to_node(this MyType& self, TreePathT& path,
            size_t level,
            size_t idx,
            ILeafProvider& provider,
            bool update_hierarchy = true)
    {
        return self.ctr_insert_subtree(path, level, idx, provider, [&provider, level, &self]() {
            return self.ctr_build_subtree(provider, level - 1);
        },
        update_hierarchy);
    }
};

} // namespace bt


}
