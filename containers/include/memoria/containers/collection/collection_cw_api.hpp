
// Copyright 2022 Victor Smirnov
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


#include <memoria/containers/collection/collection_entry_impl.hpp>
#include <memoria/containers/collection/collection_names.hpp>
#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>


#include <vector>

namespace memoria {

namespace collection {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) CtrApiWPart {
    using MyType = bt::WriteCtr<Ctx>;


    using ApiProfileT = ApiProfile<typename Ctx::profile>;

public:
    // Types: the context Ctx

    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using Position = typename Ctx::layout::Position;
    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;
    using ShuttleTypes = bt::ShuttleTypes<Ctx>;
    using TreePathT = typename Ctx::nodes::TreePathT;

public:
    using Key = bt::ctr_param<Ctx, "key">;

    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;

    using KeyView   = typename DataTypeTraits<Key>::ViewType;

    using Profile = typename Ctx::profile;

    using CtrApiTypes = ICtrApiTypes<typename Ctx::name, Profile>;

    using CollectionChunkTypes = typename collection::CtrApiRPart<Ctx>::CollectionChunkTypes;


public:

    using CollectionChunkT = typename collection::CtrApiRPart<Ctx>::CollectionChunkT;
    using ChunkSharedPtr = typename collection::CtrApiRPart<Ctx>::ChunkSharedPtr;

    using CollectionChunkImplT = typename collection::CtrApiRPart<Ctx>::CollectionChunkImplT;

    template <typename LeafPath>
    using TargetType = typename Ctx::layout::template TargetType<LeafPath>;


    void remove(this MyType& self, CtrSizeT from, CtrSizeT to)
    {
        self.check_remove_range(from, to);
        return self.ctr_mutate_freeing([&]() -> Expected<void> {
            LOGOS_TRY_VOID(self.ctr_remove(from, to));

            return {};
        }, 2);
    }

    void remove_from(this MyType& self, CtrSizeT from) {
        self.check_remove_range(from, self.size());
        return self.ctr_mutate_freeing([&]() -> Expected<void> {
            LOGOS_TRY_VOID(self.ctr_remove_from(from));

            return {};
        }, 2);
    }

    void remove_up_to(this MyType& self, CtrSizeT pos) {
        self.check_remove_range(0, pos);
        return self.ctr_mutate_freeing([&]() -> Expected<void> {
            LOGOS_TRY_VOID(self.ctr_remove_up_to(pos));

            return {};
        }, 2);
    }
};

} // namespace collection


}
