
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

#include <memoria/core/container/macros.hpp>
#include <memoria/core/tools/generic_error.hpp>

#include <memoria/profiles/common/container_operations.hpp>
#include <memoria/prototypes/bt/bt_names.hpp>

namespace memoria {

MEMORIA_V1_CONTAINER_PART_BEGIN(bt::WalkWName)

    using typename Base::Types;
    using typename Base::TreeNodePtr;
    using typename Base::TreeNodeConstPtr;
    using typename Base::Profile;
    using typename Base::CtrID;
    using typename Base::BlockID;


    // A copy of the tree under a new name (not used by the containers yet:
    // their clone() is not supported).
    Expected<CtrID> ctr_clone(CtrID new_name)
    {
        if (new_name.is_null()) {
            new_name = IDTools<CtrID>::make_random();
        }

        auto& self = this->self();

        LOGOS_TRY(auto root_id, self.store().getRootID(new_name));
        if (!root_id.is_null()) {
            return make_error(ErrorCode::CONFLICT, "Requested container name of {} is already in use.", new_name);
        }

        LOGOS_TRY(TreeNodeConstPtr root, self.ctr_get_root_node());

        LOGOS_TRY(TreeNodePtr new_root, self.ctr_clone_tree(root));

        auto new_meta = self.ctr_get_ctr_root_metadata(new_root.as_immutable());
        new_meta.model_name() = new_name;

        LOGOS_TRY_VOID(self.ctr_set_ctr_root_metadata(new_root, new_meta));
        LOGOS_TRY_VOID(self.store().setRoot(new_name, new_root->id()));

        return new_name;
    }


private:

    Expected<TreeNodePtr> ctr_clone_tree(const TreeNodeConstPtr& node)
    {
        auto& self = this->self();

        LOGOS_TRY(auto new_block, self.store().cloneBlock(node.shared(), self.name()));
        TreeNodePtr new_node = new_block;

        if (!node->is_leaf())
        {
            auto ids = self.ctr_get_child_ids(node);
            for (size_t idx = 0; idx < ids.size(); idx++)
            {
                LOGOS_TRY(auto child, self.ctr_get_block(ids[idx]));
                LOGOS_TRY(TreeNodePtr new_child, self.ctr_clone_tree(child));
                LOGOS_TRY_VOID(self.ctr_set_child_id(new_node, idx, new_child->id()));
            }
        }

        return new_node;
    }

//    void ctr_traverse_tree(const TreeNodeConstPtr& node, ContainerWalker<Profile>* walker)
//    {
//        auto& self = this->self();

//        self.ctr_begin_node(node, walker);

//        if (!node->is_leaf())
//        {
//            auto node_size = self.ctr_get_node_size(node, 0);

//            self.ctr_for_all_ids(node, 0, node_size, [&self, walker](const BlockID& id) {
//                auto child = self.ctr_get_block(id);
//                return self.ctr_traverse_tree(child, walker);
//            });
//        }

//        self.ctr_end_node(node, walker);
//    }

MEMORIA_V1_CONTAINER_PART_END


#define M_TYPE      MEMORIA_V1_CONTAINER_TYPE(bt::WalkWName)
#define M_PARAMS    MEMORIA_V1_CONTAINER_TEMPLATE_PARAMS

#undef M_TYPE
#undef M_PARAMS

}
