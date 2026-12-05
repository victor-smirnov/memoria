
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


#include <memoria/prototypes/bt/rides/standard.hpp>
#include <memoria/containers/multimap/multimap_names.hpp>
#include <memoria/containers/multimap/multimap_tools.hpp>
#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>

#include <memoria/core/tools/static_array.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_writ_keys.hpp>

#include <memoria/api/multimap/multimap_api.hpp>

#include <memoria/containers/multimap/multimap_keys_chunk_impl.hpp>
#include <memoria/containers/multimap/multimap_values_chunk_impl.hpp>

#include <vector>

namespace memoria {

namespace multimap {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) CtrRApiPart {
    using MyType = bt::ReadCtr<Ctx>;

public:
    // Types: the context Ctx

public:
    using Profile = typename Ctx::profile;
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using Position = typename Ctx::layout::Position;
    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using CtrSizesT = typename Ctx::layout::CtrSizesT;
    using ApiProfileT = ApiProfile<typename Ctx::profile>;
    using ShuttleTypes = bt::ShuttleTypes<Ctx>;

    using Key = bt::ctr_param<Ctx, "key">;
    using Value = bt::ctr_param<Ctx, "value">;

    using KeyView   = typename DataTypeTraits<Key>::ViewType;
    using ValueView = typename DataTypeTraits<Value>::ViewType;

    using CtrApiTypes = ICtrApiTypes<typename Ctx::name, ApiProfileT>;

    using BranchNodeExtData = typename Ctx::nodes::BranchNodeExtData;
    using LeafNodeExtData = typename Ctx::nodes::LeafNodeExtData;
    using ContainerTypeName = typename Ctx::name;

    using KeysChunkT = MultimapKeysChunk<Key, Value, ApiProfileT>;
    using KeysChunkPtrT = IterSharedPtr<KeysChunkT>;

    struct MultimapChunkTypes: bt::ChunkTypes<Ctx> {
      using KeyType = Key;
      using ValueType = Value;
    };


    using KeysChunkImplT = MultimapKeysChunkImpl<MultimapChunkTypes>;
    using KeysChunkImplPtrT = IterSharedPtr<KeysChunkImplT>;

    using KeysPath = IntList<0, 1>;


public:
    using CtrInputBuffer = typename ICtrApiTypes<typename Ctx::name, typename Ctx::profile>::CtrInputBuffer;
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

    // A batch of Writ keys is converted to the declared key type as the
    // producer appends to it (writ_key_input.hpp).
    Expected<void> ctr_prepare_batch_input(this const MyType& self, CtrInputBuffer& input)
        requires std::is_same_v<Key, WritKey>
    {
        return WritKeys::prepare_batch(self.leaf_node_ext_data(), input.keys());
    }

    // A filled batch of Writ keys: of the declared key type.
    Expected<void> ctr_check_batch_input(this const MyType& self, const CtrInputBuffer& input)
        requires std::is_same_v<Key, WritKey>
    {
        return WritKeys::check_batch(self.leaf_node_ext_data(), input.keys());
    }


    Expected<IterSharedPtr<KeysChunkImplT>> ctr_map_find(this const MyType& self, const KeyView& k)
    {
        LOGOS_TRY_VOID(self.ctr_check_key(k));
        return self.template ctr_ride_root<bt::rides::standard::find_key>(std::type_identity<KeysChunkImplT>{}, k);
    }

    Expected<IterSharedPtr<KeysChunkImplT>> ctr_seek_key(this const MyType& self, CtrSizeT num)
    {
        return self.template ctr_ride_root<bt::rides::standard::seek>(std::type_identity<KeysChunkImplT>{}, static_cast<uint64_t>(num));
    }


    KeysChunkPtrT find_key(this const MyType& self, KeyView key) {
        return value_or_throw(self.ctr_map_find(key));
    }

    KeysChunkPtrT seek_key(this const MyType& self, CtrSizeT pos) {
        return value_or_throw(self.ctr_seek_key(pos));
    }

    bool contains(this const MyType& self, const KeyView& key)
    {
        auto iter = value_or_throw(self.ctr_map_find(key));
        return iter->is_found(key);
    }

public:
};

} // namespace multimap


}

namespace memoria::multimap {

// The read functions of ICtrApi<Multimap<K, V>>, forwarded to the parts that implement them.
template <typename Ctx, typename Base>
struct ReadApi: Base {
    using Api       = ICtrApi<typename Ctx::name, ApiProfile<typename Ctx::profile>>;
    using CtrSizeT  = typename Api::CtrSizeT;
    using KeyView   = typename Api::KeyView;
    using KeysChunkPtrT = typename Api::KeysChunkPtrT;
    using CtrInputBuffer = typename Api::CtrInputBuffer;

    KeysChunkPtrT find_key(KeyView key) const override {
        return this->adapted().multimap::CtrRApiPart<Ctx>::find_key(key);
    }

    KeysChunkPtrT seek_key(CtrSizeT pos) const override {
        return this->adapted().multimap::CtrRApiPart<Ctx>::seek_key(pos);
    }

    bool contains(const KeyView& key) const override {
        return this->adapted().multimap::CtrRApiPart<Ctx>::contains(key);
    }

    CtrSizeT size() const override {
        return this->adapted().bt::FindPart<Ctx>::size();
    }
};

}
