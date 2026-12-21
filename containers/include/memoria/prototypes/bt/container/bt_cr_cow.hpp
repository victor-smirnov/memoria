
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
struct MEMORIA_PART(bt::Access::read, bt::When::cow) CoWOpsRPart {
    using MyType = bt::ReadCtr<Ctx>;


    using ApiProfileT = ApiProfile<typename Ctx::profile>;

    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using TreePathT = typename Ctx::nodes::TreePathT;
    using SnapshotID = ProfileSnapshotID<typename Ctx::profile>;
    using BlockID = ProfileBlockID<typename Ctx::profile>;
    using Profile = typename Ctx::profile;
    using BlockType = ProfileBlockType<typename Ctx::profile>;
    using ContainerTypeName = typename Ctx::name;

    Expected<void> ctr_unref_block(this MyType& self, const BlockID& block_id)
    {
        return self.store().unref_block(block_id);
    }

    // A node merged into its sibling goes, without its children: the
    // sibling has them (ctr_cow_ref_children_after_merge() referenced them
    // for it).
    Expected<void> ctr_remove_merged_node(this MyType& self, const BlockID& block_id)
    {
        return self.store().unref_block(block_id);
    }

    // A subtree built of new leaves (a batch insertion) that did not fit:
    // its branch nodes go; the leaves, referenced by the provider's list
    // too, stay.
    Expected<void> ctr_remove_built_subtree(this MyType& self, const BlockID& block_id)
    {
        return self.store().unref_block(block_id);
    }

    // Drops a reference taken with ctr_ref_block() by a holder outside the
    // tree (a list of new leaves).
    Expected<void> ctr_release_block_ref(this MyType& self, const BlockID& block_id)
    {
        return self.store().unref_block(block_id);
    }
};

} // namespace bt


}
