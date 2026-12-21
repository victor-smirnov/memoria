
// Copyright 2011-2025 Victor Smirnov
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

#include <memoria/prototypes/bt/tools/bt_tools_vector_tuple.hpp>

#include <memoria/core/packed/packed.hpp>

#include <memoria/core/packed/tools/packed_allocator.hpp>

#include <memoria/prototypes/bt/bt_names.hpp>
#include <memoria/prototypes/bt/tools/bt_tools.hpp>


#include <memoria/prototypes/bt/nodes/branch_node.hpp>
#include <memoria/prototypes/bt/nodes/leaf_node.hpp>
#include <memoria/prototypes/bt/nodes/node_dispatcher.hpp>
#include <memoria/prototypes/bt/nodes/tree_metadata.hpp>
#include <memoria/prototypes/bt/nodes/node_list_builder.hpp>

#include <memoria/prototypes/bt/container/bt_cr_base.hpp>
#include <memoria/prototypes/bt/container/bt_cw_base.hpp>
#include <memoria/prototypes/bt/container/bt_c_tools.hpp>
#include <memoria/prototypes/bt/container/bt_c_tools_pl.hpp>
#include <memoria/prototypes/bt/container/bt_c_checks.hpp>
#include <memoria/prototypes/bt/container/bt_c_insert.hpp>
#include <memoria/prototypes/bt/container/bt_c_branch_common.hpp>
#include <memoria/prototypes/bt/container/bt_c_branch_variable.hpp>
#include <memoria/prototypes/bt/container/bt_c_branch_fixed.hpp>
#include <memoria/prototypes/bt/container/bt_cw_leaf_common.hpp>
#include <memoria/prototypes/bt/container/bt_c_leaf_fixed.hpp>
#include <memoria/prototypes/bt/container/bt_c_find.hpp>
#include <memoria/prototypes/bt/container/bt_cr_walk.hpp>
#include <memoria/prototypes/bt/container/bt_c_block.hpp>
#include <memoria/prototypes/bt/container/bt_cr_cow.hpp>
#include <memoria/prototypes/bt/container/bt_cw_cow.hpp>
#include <memoria/prototypes/bt/container/bt_cw_no_cow.hpp>

#include <memoria/prototypes/bt/bt_iterator.hpp>

#include <memoria/core/types/typelist.hpp>
#include <memoria/core/tools/assert.hpp>
#include <memoria/prototypes/bt/container/bt_c_insert_batch_common.hpp>
#include <memoria/prototypes/bt/container/bt_c_insert_batch_fixed.hpp>
#include <memoria/prototypes/bt/container/bt_c_insert_batch_variable.hpp>
#include <memoria/prototypes/bt/container/bt_c_remove_batch.hpp>
#include <memoria/prototypes/bt/container/bt_c_node_common.hpp>

#include <memoria/profiles/common/common.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>

#include <type_traits>

namespace memoria::bt::factory {

// The B-tree's own candidate parts, in the order of the old part lists: the
// read parts, then the write parts. Each part's annotation says when it is
// selected (the profile's cow slot, fixed or variable branch and leaf
// structs).
inline constexpr PartRef bt_parts[] = {
    {^^bt::BasePart,                "bt"},
    {^^bt::ToolsPart,               "bt"},
    {^^bt::ToolsPLPart,             "bt"},
    {^^bt::ChecksPart,              "bt"},
    {^^bt::FindPart,                "bt"},
    {^^bt::WalkRPart,               "bt"},
    {^^bt::BlockPart,               "bt"},
    {^^bt::CoWOpsRPart,             "bt"},
    {^^bt::LeafFixedPart,           "bt"},

    {^^bt::BaseWPart,               "bt"},
    {^^bt::LeafLayoutPart,          "bt"},
    {^^bt::InsertBatchCommonPart,   "bt"},
    {^^bt::RemoveBatchPart,         "bt"},
    {^^bt::BranchCommonPart,        "bt"},
    {^^bt::LeafWCommonPart,         "bt"},
    {^^bt::InsertPart,              "bt"},
    {^^bt::NodeCommonPart,          "bt"},
    {^^bt::CoWOpsWPart,             "bt"},
    {^^bt::NoCoWOpsWPart,           "bt"},
    {^^bt::InsertBatchFixedPart,    "bt"},
    {^^bt::BranchFixedPart,         "bt"},
    {^^bt::InsertBatchVariablePart, "bt"},
    {^^bt::BranchVariablePart,      "bt"},
};

// The candidates of every container: the B-tree's. The container's own
// parts come from its spec.
template <typename Ctx>
struct TreeParts {
    static constexpr std::span<const PartRef> parts = bt_parts;
};

}

