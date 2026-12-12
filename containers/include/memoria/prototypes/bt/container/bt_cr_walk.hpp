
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
#include <memoria/core/tools/generic_error.hpp>

#include <memoria/profiles/common/container_operations.hpp>
#include <memoria/prototypes/bt/bt_names.hpp>

namespace memoria {

namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) WalkRPart {
    using MyType = bt::ReadCtr<Ctx>;


    // Types: the context Ctx
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using Profile = typename Ctx::profile;
    using CtrID = ProfileCtrID<typename Ctx::profile>;
    using BlockID = ProfileBlockID<typename Ctx::profile>;


    Expected<void> ctr_walk_tree(this const MyType& self, ContainerWalker<Profile>* walker)
    {

        LOGOS_TRY(auto root, self.ctr_get_root_node());

        walker->beginCtr(
            TypeNameFactory<typename Ctx::name>::name().data(),
            self.name(),
            root->id()
        );

        LOGOS_TRY_VOID(self.ctr_traverse_tree(root, walker));

        walker->endCtr();
        return {};
    }

    // FIXME: error handling
    void ctr_begin_node(this const MyType& self, const TreeNodeConstPtr& node, ContainerWalker<Profile>* walker)
    {
        if (node->is_root())
        {
            if (node->is_leaf())
            {
                walker->rootLeaf(node.block()->as_header());
            }
            else {
                walker->beginRoot(node.block()->as_header());
            }
        }
        else if (node->is_leaf())
        {
            walker->leaf(node.block()->as_header());
        }
        else {
            walker->ctr_begin_node(node.block()->as_header());
        }
    }

    // TODO: error handling
    void ctr_end_node(this const MyType& self, const TreeNodeConstPtr& node, ContainerWalker<Profile>* walker)
    {
        if (node->is_root())
        {
            if (!node->is_leaf())
            {
                walker->endRoot();
            }
        }
        else if (!node->is_leaf())
        {
            walker->ctr_end_node();
        }
    }



public:

    Expected<void> ctr_traverse_tree(this const MyType& self, const TreeNodeConstPtr& node, ContainerWalker<Profile>* walker)
    {

        self.ctr_begin_node(node, walker);

        if (!node->is_leaf())
        {
            // Through the references' hashes (E1), as a descent loads them
            // (M-R20, M-R12's open item: by ID only, S3).
            const size_t size = self.ctr_get_branch_node_size(node);
            for (size_t c = 0; c < size; c++) {
                LOGOS_TRY(auto child, self.ctr_get_node_child(node, c));
                LOGOS_TRY_VOID(self.ctr_traverse_tree(child, walker));
            }
        }

        self.ctr_end_node(node, walker);
        return {};
    }
};

} // namespace bt



}
