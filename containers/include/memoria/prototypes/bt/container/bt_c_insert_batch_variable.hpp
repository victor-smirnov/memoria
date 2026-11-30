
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

    struct InsertChildFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.insert(std::forward<decltype(args)>(args)...);
        }
    };
    Expected<InsertBatchResult> ctr_insert_subtree(this MyType& self, TreePathT& path,
            size_t level,
            size_t idx,
            ILeafProvider& provider,
            std::function<Expected<TreeNodePtr> ()> child_fn,
            bool update_hierarchy)
    {

        TreeNodeConstPtr node = path[level];

        CtrSizeT provider_size0 = provider.size();
        TreeNodePtr last_child{};

        size_t c = 0;
        while(provider.size() > 0)
        {
            auto checkpoint = provider.checkpoint();

            LOGOS_TRY(auto child, child_fn());
            if (MMA_UNLIKELY(!child.isSet())) {
                panic("Subtree is null");
            }

            auto sums = self.ctr_get_node_max_keys(child.as_immutable());
            PkdUpdateStatus ins_res = self.branch_dispatcher().dispatch(node.as_mutable(), InsertChildFn(), idx + c, sums, child->id());
            if (is_success(ins_res)) {
                c += 1;
                last_child = child;

                if (child->is_leaf()) {
                    LOGOS_TRY_VOID(self.ctr_ref_block(child));
                }
            }
            else {
                provider.rollback(checkpoint);
                if (!child->is_leaf()) {
                    LOGOS_TRY_VOID(self.ctr_remove_subtree(child->id()));
                }
                idx += c;
                break;
            }
        }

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
