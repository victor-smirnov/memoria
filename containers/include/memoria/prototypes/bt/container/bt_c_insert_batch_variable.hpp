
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

#include <vector>
#include <algorithm>

namespace memoria {

namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write, bt::When::branch_variable) InsertBatchVariablePart {
    using MyType = bt::WriteCtr<Ctx>;


    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using BlockID = ProfileBlockID<typename Ctx::profile>;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using TreePathT = typename Ctx::nodes::TreePathT;
    using Checkpoint = typename bt::InsertBatchCommonPart<Ctx>::Checkpoint;
    using ILeafProvider = typename bt::InsertBatchCommonPart<Ctx>::ILeafProvider;
    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;

public:
    class InsertBatchResult {
        size_t idx_;
        CtrSizeT subtree_size_;
    public:
        InsertBatchResult(size_t idx, CtrSizeT size): idx_(idx), subtree_size_(size) {}

        size_t idx() const {return idx_;}

        CtrSizeT subtree_size() const {return subtree_size_;}
    };

    struct InsertChildrenFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.insert_entries(std::forward<decltype(args)>(args)...);
        }
    };

    // A child made and not yet in the node, with the provider's place
    // before it.
    struct PendingChild {
        Checkpoint checkpoint;
        TreeNodePtr child;
        BranchNodeEntry keys;
    };

    // Children go into the node in groups (BranchNodeSO::insert_entries():
    // each stream grows once a group). A group is as large as the node's free
    // space at the bytes per child so far (from its first child alone), a
    // little less; one that does not fit is halved, and the node is full when
    // one child does not fit. Only leaves go in groups: they are made before
    // (the provider's list), and one that does not fit costs nothing. A
    // subtree is built when it goes in, one by one
    // (docs/packed-performance.md 5.18).
    Expected<InsertBatchResult> ctr_insert_subtree(this MyType& self, TreePathT& path,
            size_t level,
            size_t idx,
            ILeafProvider& provider,
            std::function<Expected<TreeNodePtr> ()> child_fn,
            bool update_hierarchy)
    {

        TreeNodeConstPtr node = path[level];
        // The node gets new children: without CoW it is changed in place, and
        // the store must know it (an LMDB writer writes only the blocks
        // marked updated).
        LOGOS_TRY_VOID(self.ctr_update_block_guard(node));

        CtrSizeT provider_size0 = provider.size();
        TreeNodePtr last_child{};

        const bool groups = level == 1;
        const size_t free0 = node->allocator()->free_space();

        std::vector<PendingChild> pending;
        size_t c = 0;
        bool full = false;
        while (!full)
        {
            size_t group = 1;
            if (groups && c > 0) {
                const size_t used = free0 - node->allocator()->free_space();
                const size_t free = node->allocator()->free_space();
                group = used > 0 ? std::max<size_t>(1, free * c * 95 / (used * 100)) : c;
            }

            while (pending.size() < group && provider.size() > 0)
            {
                auto checkpoint = provider.checkpoint();
                LOGOS_TRY(auto child, child_fn());
                if (MMA_UNLIKELY(!child.isSet())) {
                    panic("Subtree is null");
                }
                auto keys = self.ctr_get_node_max_keys(child.as_immutable());
                pending.push_back(PendingChild{std::move(checkpoint), std::move(child), std::move(keys)});
            }

            if (pending.empty()) {
                break;
            }

            size_t n = pending.size();
            while (true)
            {
                PkdUpdateStatus status = self.branch_dispatcher().dispatch(node.as_mutable(), InsertChildrenFn(), idx + c, n,
                    [&](size_t i) -> const BranchNodeEntry& { return pending[i].keys; },
                    [&](size_t i) { return pending[i].child->id(); }
                );
                if (is_success(status)) {
                    break;
                }
                if (n == 1) {
                    n = 0;
                    full = true;
                    break;
                }
                n /= 2;
            }

            for (size_t i = 0; i < n; i++) {
                if (pending[i].child->is_leaf()) {
                    LOGOS_TRY_VOID(self.ctr_ref_block(pending[i].child));
                }
            }
            if (n > 0) {
                last_child = pending[n - 1].child;
                c += n;
                pending.erase(pending.begin(), pending.begin() + n);
            }
        }

        // The children that did not fit: the provider gives them again.
        if (!pending.empty()) {
            provider.rollback(pending.front().checkpoint);
            for (auto& p: pending) {
                if (!p.child->is_leaf()) {
                    LOGOS_TRY_VOID(self.ctr_remove_subtree(p.child->id()));
                }
            }
        }

        // The index after the inserted children, whether the node took them
        // all or filled up (as the fixed-size variant's): the callers go on
        // or end there.
        idx += c;

        if (last_child) {
            LOGOS_TRY_VOID(self.complete_tree_path(path, last_child.as_immutable()));
        }

        if (update_hierarchy) {
            LOGOS_TRY_VOID(self.ctr_update_path(path, level));
        }

        return InsertBatchResult(idx, provider_size0 - provider.size());
    }


    Expected<TreeNodePtr> ctr_build_subtree(this MyType& self, ILeafProvider& provider, size_t level)
    {

        if (provider.size() > 0)
        {
            if (level >= 1)
            {
                LOGOS_TRY(auto node, self.ctr_create_node(level, false, false));
                LOGOS_TRY_VOID(self.ctr_ref_block(node));

                size_t height = level + 1;
                TreePathT path = TreePathT::build(node.as_immutable(), height);

                LOGOS_TRY_VOID(self.ctr_insert_subtree(path, level, 0, provider, [&self, level, &provider]() {
                    return self.ctr_build_subtree(provider, level - 1);
                }, false));

                return node;
            }
            else {
                return provider.get_leaf();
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
        return self.ctr_insert_subtree(path, level, idx, provider, [&provider, &level, &self]() {
            return self.ctr_build_subtree(provider, level - 1);
        },
        update_hierarchy);
    }
};

} // namespace bt


}
