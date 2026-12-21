
// Copyright 2015-2025 Victor Smirnov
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

#include <memoria/prototypes/bt/nodes/leaf_node_so.hpp>
#include <memoria/core/tools/generic_error.hpp>

#include <vector>

namespace memoria {

namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read, bt::When::leaf_fixed) LeafFixedPart {
    using MyType = bt::ReadCtr<Ctx>;


    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;

    struct GetStreamCapacityFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.single_stream_capacity(std::forward<decltype(args)>(args)...);
        }
    };

    // How many entries a leaf of fixed-size structs can take; such leaves
    // have one data stream (bt::CtrBatchInputProvider).
    size_t ctr_get_leaf_node_capacity(this const MyType& self, const TreeNodeConstPtr& node, int max_hops = 100)
    {
        return self.leaf_dispatcher().dispatch(node, GetStreamCapacityFn(), max_hops);
    }
};

} // namespace bt



}
