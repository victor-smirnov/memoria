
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


#include <memoria/prototypes/bt/rides/standard.hpp>
#include <memoria/containers/collection/collection_entry_impl.hpp>
#include <memoria/containers/collection/collection_names.hpp>
#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>


#include <vector>

namespace memoria {

namespace collection {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) CtrApiRPart {
    using MyType = bt::ReadCtr<Ctx>;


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

    struct CollectionChunkTypes: bt::ChunkTypes<Ctx> {
        using CollectionKeyType = Key;
    };


public:

    using CollectionChunkT = CollectionChunk<Key, ApiProfile<Profile>>;
    using ChunkSharedPtr = IterSharedPtr<CollectionChunkT>;

    using CollectionChunkImplT = CollectionChunkImpl<CollectionChunkTypes>;

    template <typename LeafPath>
    using TargetType = typename Ctx::layout::template TargetType<LeafPath>;


    using BranchNodeExtData = typename Ctx::nodes::BranchNodeExtData;
    using LeafNodeExtData = typename Ctx::nodes::LeafNodeExtData;
    using ContainerTypeName = typename Ctx::name;

    ChunkSharedPtr seek_entry(this const MyType& self, CtrSizeT num)
    {
        return value_or_throw(self.ctr_seek_entry(num));
    }

    Expected<IterSharedPtr<CollectionChunkImplT>> ctr_seek_entry(this const MyType& self, CtrSizeT num)
    {
        return self.template ctr_ride_root<bt::rides::standard::seek>(std::type_identity<CollectionChunkImplT>{}, static_cast<uint64_t>(num));
    }
};

} // namespace collection


}
