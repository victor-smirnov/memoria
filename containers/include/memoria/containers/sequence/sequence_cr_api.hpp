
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
#include <memoria/containers/sequence/sequence_chunk_impl.hpp>
#include <memoria/containers/sequence/sequence_names.hpp>
#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>


#include <vector>

namespace memoria {

namespace sequence {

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
    static constexpr size_t AlphabetSize  = bt::ctr_param_value<Ctx, "alphabet_size">;
    static constexpr size_t BitsPerSymbol = BitsPerSymbolConstexpr(AlphabetSize);

    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using Profile = typename Ctx::profile;


    using CtrApiTypes = ICtrApiTypes<typename Ctx::name, Profile>;

    struct CollectionChunkTypes: bt::ChunkTypes<Ctx> {
        static constexpr size_t AlphabetSize = bt::ctr_param_value<Ctx, "alphabet_size">;
    };


public:

    using ChunkT = SequenceChunk<AlphabetSize, ApiProfile<Profile>>;
    using ChunkPtr = IterSharedPtr<ChunkT>;

    using SequenceChunkImplT = SequenceChunkImpl<CollectionChunkTypes>;
    using ChunkImplPtr = IterSharedPtr<SequenceChunkImplT>;


    template <typename LeafPath>
    using TargetType = typename Ctx::layout::template TargetType<LeafPath>;

    using RunT = SSRLERun<BitsPerSymbol>;
    using SymbolT = typename RunT::SymbolT;

    static constexpr size_t Stream = 0;

    using SeqPath = IntList<Stream, 1>;

    using BranchNodeExtData = typename Ctx::nodes::BranchNodeExtData;
    using LeafNodeExtData = typename Ctx::nodes::LeafNodeExtData;
    using ContainerTypeName = typename Ctx::name;

    void configure_types(this MyType& self, const ContainerTypeName& type_name,
        BranchNodeExtData& branch_node_ext_data,
        LeafNodeExtData& leaf_node_ext_data) {

    }


    ChunkPtr seek_entry(this const MyType& self, CtrSizeT num)
    {
        return value_or_throw(self.ctr_seek_entry(num));
    }

    Expected<ChunkImplPtr> ctr_seek_entry(this const MyType& self, CtrSizeT num)
    {
        return self.template ctr_ride_root<bt::rides::standard::seek>(std::type_identity<SequenceChunkImplT>{}, static_cast<uint64_t>(num));
    }


    ChunkPtr select(this const MyType& self, SymbolT symbol, CtrSizeT rank, SeqOpType seq_op) {
        return value_or_throw(self.template ctr_ride_root<bt::rides::standard::select_class>(
                    std::type_identity<SequenceChunkImplT>{}, bt::rides::ClassTarget{static_cast<uint64_t>(rank), static_cast<int>(symbol), seq_op}));
    }

    CtrSizeT rank(this const MyType& self, CtrSizeT pos, SymbolT symbol, SeqOpType seq_op)
    {
        ChunkImplPtr chunk = value_or_throw(self.ctr_seek_entry(pos));
        return chunk->rank(symbol, seq_op);
    }

    // The symbols of the class in [start, end), in two rides: a descent to
    // `start`, then a skip of `end - start` from there that counts the class
    // (rides::standard::rank_range with the class as the run's argument).
    CtrSizeT rank(this const MyType& self, CtrSizeT start, CtrSizeT end, SymbolT symbol, SeqOpType seq_op)
    {
        if (seq_op == SeqOpType::EQ_NLT) {
            MEMORIA_MAKE_GENERIC_ERROR("Sequence::rank(start, end): EQ_NLT is a select, not a symbol class").do_throw();
        }

        const CtrSizeT size = self.size();
        end = std::min(end, size);
        if (start >= end) {
            return CtrSizeT{};
        }

        const auto cls = [&](CtrSizeT value) {
            return bt::rides::ClassTarget{static_cast<uint64_t>(value), static_cast<int>(symbol), seq_op};
        };
        ChunkImplPtr at_start = value_or_throw(self.template ctr_ride_root<bt::rides::standard::seek_rank_class>(
            std::type_identity<SequenceChunkImplT>{}, cls(start)));

        bt::rides::Result r;
        value_or_throw(self.template ctr_ride_from<bt::rides::standard::skip_fw_count_class>(
            at_start.get(), static_cast<size_t>(at_start->iter_leaf_position(0)), cls(end - start), &r));
        return static_cast<CtrSizeT>(r.acc.also[0]);
    }
};

} // namespace sequence


}

namespace memoria::sequence {

// The read functions of ICtrApi<Sequence<N>>, forwarded to the parts that implement them.
template <typename Ctx, typename Base>
struct ReadApi: Base {
    using Api       = ICtrApi<typename Ctx::name, ApiProfile<typename Ctx::profile>>;
    using CtrSizeT  = typename Api::CtrSizeT;
    using ChunkPtr  = typename Api::ChunkPtr;
    using SymbolT   = typename Api::SymbolT;
    using CtrInputBuffer = typename Api::CtrInputBuffer;

    CtrSizeT size() const override {
        return this->adapted().bt::FindPart<Ctx>::size();
    }

    ChunkPtr seek_entry(CtrSizeT pos) const override {
        return this->adapted().sequence::CtrRApiPart<Ctx>::seek_entry(pos);
    }

    ChunkPtr select(SymbolT symbol, CtrSizeT rank, SeqOpType seq_op) const override {
        return this->adapted().sequence::CtrRApiPart<Ctx>::select(symbol, rank, seq_op);
    }

    CtrSizeT rank(CtrSizeT pos, SymbolT symbol, SeqOpType seq_op) const override {
        return this->adapted().sequence::CtrRApiPart<Ctx>::rank(pos, symbol, seq_op);
    }

    CtrSizeT rank(CtrSizeT start, CtrSizeT end, SymbolT symbol, SeqOpType seq_op) const override {
        return this->adapted().sequence::CtrRApiPart<Ctx>::rank(start, end, symbol, seq_op);
    }
};

}
