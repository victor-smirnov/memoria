
// Copyright 2013-2025 Victor Smirnov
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
#include <memoria/api/collection/collection_api.hpp>

#include <memoria/containers/collection/collection_entry_impl.hpp>

#include <memoria/containers/vector/vctr_names.hpp>

#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>
#include <memoria/containers/collection/collection_cr_api.hpp>

#include <memoria/api/vector/vector_api.hpp>


namespace memoria {

namespace mvector {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) CtrApiRPart {
    using MyType = bt::ReadCtr<Ctx>;


public:
    // Types: the context Ctx


    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using Position = typename Ctx::layout::Position;
    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using Profile = typename Ctx::profile;
    using ApiProfileT = ApiProfile<typename Ctx::profile>;

public:
    using Value = bt::ctr_param<Ctx, "value">;
    using ValueDataType = bt::ctr_param<Ctx, "value">;
    using ViewType  = DTTViewType<ValueDataType>;
    using CtrApiTypes = ICtrApiTypes<typename Ctx::name, Profile>;

    using BufferT = typename ICtrApiTypes<typename Ctx::name, typename Ctx::profile>::CtrInputBuffer;

    using CtrInputBuffer = typename ICtrApiTypes<typename Ctx::name, typename Ctx::profile>::CtrInputBuffer;

    using CollectionChunkT = CollectionChunk<Value, ApiProfile<Profile>>;
    using ChunkSharedPtr = IterSharedPtr<CollectionChunkT>;

    struct CollectionChunkTypes: bt::ChunkTypes<Ctx> {
        using CollectionKeyType = Value;
    };


    using CollectionChunkImplT = CollectionChunkImpl<CollectionChunkTypes>;

    using EntriesPath = IntList<0, 1>;



    template <typename LeafPath>
    using TargetType = typename Ctx::layout::template TargetType<LeafPath>;

public:

    using BranchNodeExtData = typename Ctx::nodes::BranchNodeExtData;
    using LeafNodeExtData = typename Ctx::nodes::LeafNodeExtData;
    using ContainerTypeName = typename Ctx::name;

    void configure_types(this MyType& self, const ContainerTypeName& type_name,
        BranchNodeExtData& branch_node_ext_data,
        LeafNodeExtData& leaf_node_ext_data) {

    }


    // Appends the elements [start, start + length) to the buffer, fewer if
    // the vector ends before.
    void read_to(this const MyType& self, BufferT& buffer, CtrSizeT start, CtrSizeT length)
    {
        // One leaf scan from `start`: keys() is the whole leaf, the first
        // leaf is read from `start`'s position, the next ones from 0.
        if (length <= 0) {
            return;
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


    DTView<Value> get(this const MyType& self, CtrSizeT pos)
    {
        auto iter = value_or_throw(self.ctr_seek_entry(pos));
        return iter->current_key();
    }
};

} // namespace mvector


}

namespace memoria::mvector {

// The read functions of ICtrApi<Vector<V>>, forwarded to the parts that implement them.
template <typename Ctx, typename Base>
struct ReadApi: Base {
    using Api       = ICtrApi<typename Ctx::name, ApiProfile<typename Ctx::profile>>;
    using CtrSizeT  = typename Api::CtrSizeT;
    using ChunkPtr  = typename Api::ChunkIteratorPtr;
    using CtrInputBuffer = typename Api::CtrInputBuffer;
    using DataType  = typename Api::DataTypeT;
    using ViewType  = typename Api::ViewType;

    CtrSizeT size() const override {
        return this->adapted().bt::FindPart<Ctx>::size();
    }

    void read_to(CtrInputBuffer& buffer, CtrSizeT start, CtrSizeT length) const override {
        return this->adapted().mvector::CtrApiRPart<Ctx>::read_to(buffer, start, length);
    }

    DTView<DataType> get(CtrSizeT pos) const override {
        return this->adapted().mvector::CtrApiRPart<Ctx>::get(pos);
    }

    typename Api::ChunkSharedPtr seek_entry(CtrSizeT num) const override {
        return this->adapted().collection::CtrApiRPart<Ctx>::seek_entry(num);
    }
};

}
