
// Copyright 2016 Victor Smirnov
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

#include <memoria/prototypes/bt/bt_leaf_scan.hpp>
#include <memoria/prototypes/bt/rides/standard.hpp>


#include <memoria/containers/set/set_names.hpp>
#include <memoria/containers/set/set_tools.hpp>
#include <memoria/containers/set/set_api_impl.hpp>
#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>
#include <memoria/containers/collection/collection_cr_api.hpp>

#include <memoria/api/set/set_api.hpp>

#include <memoria/containers/collection/collection_entry_impl.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_writ_keys.hpp>

#include <vector>

namespace memoria {

namespace set {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) CtrRApiPart {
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

public:
    using CtrInputBuffer = typename ICtrApiTypes<typename Ctx::name, typename Ctx::profile>::CtrInputBuffer;

    using CollectionChunkT = CollectionChunk<Key, ApiProfile<Profile>>;
    using ChunkSharedPtr = IterSharedPtr<CollectionChunkT>;

    struct CollectionChunkTypes: bt::ChunkTypes<Ctx> {
        using CollectionKeyType = Key;
    };


    using CollectionChunkImplT = CollectionChunkImpl<CollectionChunkTypes>;

    using EntriesPath = IntList<0, 1>;



    template <typename LeafPath>
    using TargetType = typename Ctx::layout::template TargetType<LeafPath>;


    using BranchNodeExtData = typename Ctx::nodes::BranchNodeExtData;
    using LeafNodeExtData = typename Ctx::nodes::LeafNodeExtData;
    using ContainerTypeName = typename Ctx::name;

    using WritKeys = bt::WritKeyExtData<Ctx, EntriesPath>;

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

    // A batch of Writ keys is converted to the declared key type as the
    // producer appends to it (writ_key_input.hpp); read_to() fills one too.
    Expected<void> ctr_prepare_batch_input(this const MyType& self, CtrInputBuffer& input)
        requires std::is_same_v<Key, WritKey>
    {
        return WritKeys::prepare_batch(self.leaf_node_ext_data(), input);
    }

    // A filled batch of Writ keys: of the declared key type.
    Expected<void> ctr_check_batch_input(this const MyType& self, const CtrInputBuffer& input)
        requires std::is_same_v<Key, WritKey>
    {
        return WritKeys::check_batch(self.leaf_node_ext_data(), input);
    }

    Expected<IterSharedPtr<CollectionChunkImplT>> ctr_set_find(this const MyType& self, const KeyView& k)
    {
        LOGOS_TRY_VOID(self.ctr_check_key(k));
        return self.template ctr_ride_root<bt::rides::standard::find_key>(std::type_identity<CollectionChunkImplT>{}, k);
    }


    ChunkSharedPtr find(this const MyType& self, const KeyView& key)
    {
        return value_or_throw(self.ctr_set_find(key));
    }





    void read_to(this const MyType& self, CtrInputBuffer& buffer, CtrSizeT start, CtrSizeT length)
    {
        // One leaf scan from `start`: keys() is the whole leaf, the first
        // leaf is read from `start`'s position, the next ones from 0.
        if (length <= 0) {
            return;
        }
        if constexpr (std::is_same_v<Key, WritKey>) {
            value_or_throw(self.ctr_prepare_batch_input(buffer));
        }
        auto ii = value_or_throw(self.ctr_seek_entry(start));
        CtrSizeT cnt{};
        value_or_throw(self.template ctr_scan_leaves<0>(ii.get(), [&](const auto& chunk) {
            auto keys = chunk.keys().subspan(chunk.entry_offset_in_chunk());
            const CtrSizeT n = std::min(static_cast<CtrSizeT>(keys.size()), length - cnt);
            buffer.append(keys.first(static_cast<size_t>(n)));
            cnt += n;
            return cnt < length ? bt::LeafScanStep::go_on() : bt::LeafScanStep::stop();
        }));
    }
};

} // namespace set


}

namespace memoria::set {

// The read functions of ICtrApi<Set<K>>, forwarded to the parts that implement them.
template <typename Ctx, typename Base>
struct ReadApi: Base {
    using Api       = ICtrApi<typename Ctx::name, ApiProfile<typename Ctx::profile>>;
    using CtrSizeT  = typename Api::CtrSizeT;
    using KeyView   = typename Api::KeyView;
    using ChunkPtr  = typename Api::ChunkIteratorPtr;
    using CtrInputBuffer = typename Api::CtrInputBuffer;

    CtrSizeT size() const override {
        return this->adapted().bt::FindPart<Ctx>::size();
    }

    ChunkPtr find(const KeyView& key) const override {
        return this->adapted().set::CtrRApiPart<Ctx>::find(key);
    }

    void read_to(CtrInputBuffer& buffer, CtrSizeT start, CtrSizeT length) const override {
        return this->adapted().set::CtrRApiPart<Ctx>::read_to(buffer, start, length);
    }

    typename Api::ChunkSharedPtr seek_entry(CtrSizeT num) const override {
        return this->adapted().collection::CtrApiRPart<Ctx>::seek_entry(num);
    }
};

}
