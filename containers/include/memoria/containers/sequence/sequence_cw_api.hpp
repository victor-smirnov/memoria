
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


#include <memoria/containers/sequence/sequence_chunk_impl.hpp>
#include <memoria/containers/sequence/sequence_names.hpp>
#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>


#include <vector>

namespace memoria {

namespace sequence {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) CtrWApiPart {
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
    static constexpr size_t AlphabetSize  = bt::ctr_param_value<Ctx, "alphabet_size">;
    static constexpr size_t BitsPerSymbol = BitsPerSymbolConstexpr(AlphabetSize);

    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using Profile = typename Ctx::profile;


    using CollectionChunkTypes = typename sequence::CtrRApiPart<Ctx>::CollectionChunkTypes;

    using CtrInputBuffer = typename ICtrApiTypes<typename Ctx::name, typename Ctx::profile>::CtrInputBuffer;

public:

    using ChunkT = typename sequence::CtrRApiPart<Ctx>::ChunkT;
    using ChunkPtr = typename sequence::CtrRApiPart<Ctx>::ChunkPtr;

    using SequenceChunkImplT = typename sequence::CtrRApiPart<Ctx>::SequenceChunkImplT;
    using ChunkImplPtr = typename sequence::CtrRApiPart<Ctx>::ChunkImplPtr;


    template <typename LeafPath>
    using TargetType = typename Ctx::layout::template TargetType<LeafPath>;

    using RunT = SSRLERun<BitsPerSymbol>;
    using SymbolT = typename RunT::SymbolT;

    using SeqPath = typename sequence::CtrRApiPart<Ctx>::SeqPath;

    ChunkPtr append(this MyType& self, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self.ctr_mutate([&]() -> Expected<ChunkPtr> {

            LOGOS_TRY(auto iter, self.ctr_seek_entry(self.size()));

            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<SequenceChunkImplT>(jj);
        });
    }

    ChunkPtr prepend(this MyType& self, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self.ctr_mutate([&]() -> Expected<ChunkPtr> {
            LOGOS_TRY(auto iter, self.ctr_seek_entry(0));
            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<SequenceChunkImplT>(jj);
        });
    }

    ChunkPtr insert(this MyType& self, CtrSizeT at, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self.ctr_mutate([&]() -> Expected<ChunkPtr> {

            LOGOS_TRY(auto iter, self.ctr_seek_entry(at));

            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<SequenceChunkImplT>(jj);
        });
    }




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

} // namespace sequence


}

namespace memoria::sequence {

// The write functions of ICtrApi<Sequence<N>>, forwarded to the parts that implement them.
template <typename Ctx, typename Base>
struct WriteApi: Base {
    using Api       = ICtrApi<typename Ctx::name, ApiProfile<typename Ctx::profile>>;
    using CtrSizeT  = typename Api::CtrSizeT;
    using ChunkPtr  = typename Api::ChunkPtr;
    using SymbolT   = typename Api::SymbolT;
    using CtrInputBuffer = typename Api::CtrInputBuffer;

    ChunkPtr insert(CtrSizeT at, CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().sequence::CtrWApiPart<Ctx>::insert(at, producer);
    }

    ChunkPtr append(CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().sequence::CtrWApiPart<Ctx>::append(producer);
    }

    ChunkPtr prepend(CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().sequence::CtrWApiPart<Ctx>::prepend(producer);
    }

    void remove(CtrSizeT from, CtrSizeT to) override {
        return this->adapted().sequence::CtrWApiPart<Ctx>::remove(from, to);
    }

    void remove_from(CtrSizeT from) override {
        return this->adapted().sequence::CtrWApiPart<Ctx>::remove_from(from);
    }

    void remove_up_to(CtrSizeT to) override {
        return this->adapted().sequence::CtrWApiPart<Ctx>::remove_up_to(to);
    }
};

}
