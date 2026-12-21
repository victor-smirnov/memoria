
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

#include <memoria/prototypes/bt/bt_names.hpp>

#include <memoria/prototypes/bt/factory/assembly.hpp>

#include <limits>
#include <optional>
#include <vector>

namespace memoria {

namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) BlockPart {
    using MyType = bt::ReadCtr<Ctx>;

public:
    // Types: the context Ctx

    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using Position = typename Ctx::layout::Position;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using TreePathT = typename Ctx::nodes::TreePathT;
    using ProfileT = typename Ctx::profile;
    using BlockID = ProfileBlockID<typename Ctx::profile>;
    using CtrID = ProfileCtrID<typename Ctx::profile>;
    using ROAllocatorPtr = SnpSharedPtr<ProfileStoreType<typename Ctx::profile>>;

    struct PackedStructsFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.packed_structs(std::forward<decltype(args)>(args)...);
        }
    };

    // A node of this container's tree. It holds the container and the block, so
    // reading the node and walking to its children looks nothing up again.
    class CtrBlockImpl: public CtrBlock<ApiProfile<ProfileT>> {
        using CtrBlockPtrT = CtrBlockPtr<ApiProfile<ProfileT>>;

        CtrSharedPtr<MyType> ctr_;
        TreeNodeConstPtr block_;
        mutable std::optional<std::vector<BlockID>> child_ids_;

    public:
        CtrBlockImpl(CtrSharedPtr<MyType> ctr, TreeNodeConstPtr block):
            ctr_(std::move(ctr)),
            block_(std::move(block))
        {}

        virtual bool is_leaf() const {
            return block_->is_leaf();
        }

        virtual AnyID block_id() const {
            return block_->id().as_any_id();
        }

        virtual AnyID block_uid() const {
            return block_->uid().as_any_id();
        }

        virtual bool is_root() const {
            return block_->is_root();
        }

        virtual size_t level() const {
            return static_cast<size_t>(block_->level());
        }

        virtual size_t size_bytes() const {
            return static_cast<size_t>(block_->header().memory_block_size());
        }

        virtual AnyID next_leaf_id() const
        {
            const auto& id = block_->next_leaf_id();
            if (id.is_set()) {
                return id.as_any_id();
            }
            return AnyID{};
        }

        virtual const void* data() const {
            return &block_->header();
        }

        virtual std::vector<CtrBlockPtrT> children() const
        {
            std::vector<CtrBlockPtrT> children;
            auto& ids = this->ids();
            children.reserve(ids.size());
            for (const auto& id: ids) {
                children.push_back(std::make_shared<CtrBlockImpl>(ctr_, value_or_throw(ctr_->ctr_get_block(id))));
            }
            return children;
        }

        virtual size_t children_count() const {
            return ids().size();
        }

        virtual void for_each_child_id(const std::function<void (size_t, AnyID)>& fn) const
        {
            auto& ids = this->ids();
            for (size_t c = 0; c < ids.size(); c++) {
                fn(c, ids[c].as_any_id());
            }
        }

        virtual CtrBlockPtrT child(size_t idx) const
        {
            auto& ids = this->ids();
            if (idx >= ids.size()) {
                MEMORIA_MAKE_GENERIC_ERROR("Node {} has no child {}: {} children", block_->id(), idx, ids.size()).do_throw();
            }
            return std::make_shared<CtrBlockImpl>(ctr_, value_or_throw(ctr_->ctr_get_block(ids[idx])));
        }

        virtual Optional<size_t> child_index(const AnyID& child_id) const
        {
            if (!is_a<BlockID>(child_id)) {
                return Optional<size_t>{};
            }
            auto id = cast_to<BlockID>(child_id);
            auto& ids = this->ids();
            for (size_t c = 0; c < ids.size(); c++) {
                if (ids[c] == id) {
                    return c;
                }
            }
            return Optional<size_t>{};
        }

        virtual void generate_data_events(IBlockDataEventHandler& handler) const {
            ctr_->ctr_generate_data_events(block_, handler);
        }

        virtual std::vector<PackedStructInfo> packed_structs() const {
            return ctr_->node_dispatcher().dispatch(block_, PackedStructsFn());
        }

        virtual Expected<void> validate() const {
            return ctr_->ctr_validate_node(block_);
        }

        virtual void describe(std::ostream& out) const {
            ctr_->ctr_dump_node(block_, out);
        }

    public:
        const std::vector<BlockID>& ids() const
        {
            if (!child_ids_) {
                std::vector<BlockID> ids;
                if (!block_->is_leaf()) {
                    ids = ctr_->ctr_get_child_ids(block_);
                }
                child_ids_ = std::move(ids);
            }
            return *child_ids_;
        }
    };

    // The container API (CtrReferenceable) still throws: these are the
    // boundary (TEMPORARY, value_or_throw()).
    size_t tree_height(this const MyType& self) {
        return value_or_throw(self.ctr_get_root_node())->level() + 1;
    }

    CtrStats stats(this const MyType& self, bool count_nodes) {
        return value_or_throw(self.ctr_stats(count_nodes));
    }

    Expected<CtrStats> ctr_stats(this const MyType& self, bool count_nodes)
    {

        CtrStats stats;
        LOGOS_TRY(auto root, self.ctr_get_root_node());
        stats.height = root->level() + 1;
        LOGOS_TRY(auto sizes, self.ctr_sizes());
        stats.size = sizes[0];
        stats.root_id = self.root().as_any_id();

        if (count_nodes)
        {
            stats.has_node_counts = true;
            std::vector<TreeNodeConstPtr> stack{root};
            while (!stack.empty())
            {
                TreeNodeConstPtr node = std::move(stack.back());
                stack.pop_back();

                stats.bytes += node->header().memory_block_size();
                if (node->is_leaf()) {
                    stats.leaf_nodes++;
                }
                else {
                    stats.branch_nodes++;
                    // Through the references' hashes (E1, M-R20).
                    const size_t size = self.ctr_get_branch_node_size(node);
                    for (size_t c = 0; c < size; c++) {
                        LOGOS_TRY(auto child, self.ctr_get_node_child(node, c));
                        stack.push_back(std::move(child));
                    }
                }
            }
        }

        return stats;
    }

    CtrBlockPtr<ApiProfile<ProfileT>> root_block(this MyType& self)
    {
        return std::make_shared<CtrBlockImpl>(self.shared_self_typed(), value_or_throw(self.ctr_get_root_node()));
    }

    CtrBlockPtr<ApiProfile<ProfileT>> find_block(this MyType& self, const AnyID& block_id)
    {
        return std::make_shared<CtrBlockImpl>(self.shared_self_typed(), value_or_throw(self.ctr_get_block(cast_to<BlockID>(block_id))));
    }

    CtrSharedPtr<MyType> shared_self_typed(this MyType& self) {
        return memoria_static_pointer_cast<MyType>(self.shared_self());
    }
};

} // namespace bt


}
