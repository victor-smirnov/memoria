
// Copyright 2014 Victor Smirnov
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
#include <memoria/containers/map/map_names.hpp>
#include <memoria/containers/map/map_tools.hpp>
#include <memoria/containers/map/map_chunk_impl.hpp>

#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>

#include <memoria/core/tools/optional.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_writ_keys.hpp>

#include <vector>

namespace memoria {

namespace map {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) CtrRApiPart {
    using MyType = bt::ReadCtr<Ctx>;


    // Types: the context Ctx

    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using Position = typename Ctx::layout::Position;
    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;
    using Profile = typename Ctx::profile;
    using ApiProfileT = ApiProfile<typename Ctx::profile>;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using ShuttleTypes = bt::ShuttleTypes<Ctx>;

    using Key = bt::ctr_param<Ctx, "key">;
    using Value = bt::ctr_param<Ctx, "value">;

    using KeyView   = typename DataTypeTraits<Key>::ViewType;
    using ValueView = typename DataTypeTraits<Value>::ViewType;

    using MapChunkT = MapChunk<Key, Value, ApiProfile<Profile>>;
    using ChunkSharedPtr = IterSharedPtr<MapChunkT>;

    struct MapChunkTypes: bt::ChunkTypes<Ctx> {
      using KeyType = Key;
      using ValueType = Value;
    };

    using ChunkImplT = MapChunkImpl<MapChunkTypes>;


    template <typename LeafPath>
    using TargetType = typename Ctx::layout::template TargetType<LeafPath>;

    using KeysPath = IntList<0, 1>;
    using ValuesPath = IntList<0, 2>;


    using BranchNodeExtData = typename Ctx::nodes::BranchNodeExtData;
    using LeafNodeExtData = typename Ctx::nodes::LeafNodeExtData;
    using ContainerTypeName = typename Ctx::name;

    using WritKeys = bt::WritKeyExtData<Ctx, KeysPath>;

    // A container of Writ keys keeps its declared key type in the keys'
    // ext data (bt_tools_writ_keys.hpp).
    Expected<void> configure_types(this MyType& self, const ContainerTypeName& type_name,
        BranchNodeExtData& branch_node_ext_data,
        LeafNodeExtData& leaf_node_ext_data)
    {
        if constexpr (std::is_same_v<Key, WritKey>) {
            return WritKeys::configure(type_name.key(), branch_node_ext_data, leaf_node_ext_data);
        }
        return {};
    }

    // The declared key type of a container of Writ keys.
    Expected<const DatatypeDescr*> ctr_writ_key_type(this const MyType& self) requires std::is_same_v<Key, WritKey> {
        return WritKeys::key_type(self.leaf_node_ext_data());
    }

    // A key given to the container: for Writ keys, a key image of the
    // declared type (INVALID_ARGUMENT otherwise).
    Expected<void> ctr_check_key(this const MyType& self, const KeyView& key)
    {
        if constexpr (std::is_same_v<Key, WritKey>) {
            return WritKeys::check(self.leaf_node_ext_data(), key);
        }
        else {
            return {};
        }
    }

    ChunkSharedPtr seek_entry(this const MyType& self, CtrSizeT num)
    {
        return value_or_throw(self.ctr_seek_entry(num));
    }

    Expected<IterSharedPtr<ChunkImplT>> ctr_seek_entry(this const MyType& self, CtrSizeT num)
    {
        return self.template ctr_ride_root<bt::rides::standard::seek>(std::type_identity<ChunkImplT>{}, static_cast<uint64_t>(num));
    }

    Expected<IterSharedPtr<ChunkImplT>> ctr_map_find(this const MyType& self, const KeyView& k)
    {
        LOGOS_TRY_VOID(self.ctr_check_key(k));
        return self.template ctr_ride_root<bt::rides::standard::find_key>(std::type_identity<ChunkImplT>{}, k);
    }


    IterSharedPtr<MapChunk<Key, Value, ApiProfileT>> find(this const MyType& self, const KeyView& key)
    {
        return value_or_throw(self.ctr_map_find(key));
    }
};

} // namespace map


}

namespace memoria::map {

// The read functions of ICtrApi<Map<K, V>>.
template <typename Ctx, typename Base>
struct ReadApi: Base {
    using Part      = CtrRApiPart<Ctx>;
    using KeyView   = typename Part::KeyView;
    using CtrSizeT  = ApiProfileCtrSizeT<ApiProfile<typename Ctx::profile>>;
    using ChunkPtr  = IterSharedPtr<MapChunk<typename Part::Key, typename Part::Value, ApiProfile<typename Ctx::profile>>>;

    CtrSizeT size() const override {
        return this->adapted().bt::FindPart<Ctx>::size();
    }

    ChunkPtr find(const KeyView& key) const override {
        return this->adapted().Part::find(key);
    }

    ChunkPtr seek_entry(CtrSizeT num) const override {
        return this->adapted().Part::seek_entry(num);
    }
};

}
