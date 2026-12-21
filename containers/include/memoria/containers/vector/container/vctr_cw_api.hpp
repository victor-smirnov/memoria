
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


#include <memoria/prototypes/bt/container/bt_cw_leaf_common.hpp>
#include <memoria/containers/vector/vctr_names.hpp>

#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>
#include <memoria/containers/collection/collection_cr_api.hpp>
#include <memoria/containers/collection/collection_cw_api.hpp>

#include <memoria/api/vector/vector_api.hpp>

#include <memoria/prototypes/bt/tools/bt_tools.hpp>

namespace memoria {

namespace mvector {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) CtrApiWPart {
    using MyType = bt::WriteCtr<Ctx>;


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

    using CtrInputBuffer = typename ICtrApiTypes<typename Ctx::name, typename Ctx::profile>::CtrInputBuffer;

    using ValuesPath = IntList<0, 1>;

public:

    using CollectionChunkT = CollectionChunk<Value, ApiProfile<Profile>>;
    using ChunkSharedPtr = IterSharedPtr<CollectionChunkT>;


    using CollectionChunkTypes = typename collection::CtrApiRPart<Ctx>::CollectionChunkTypes;
    using CollectionChunkImplT = typename collection::CtrApiRPart<Ctx>::CollectionChunkImplT;

    // An insert's position is in [0, size] (Q-R17: past the end it was an
    // append, where remove() and set() refuse a position out of range).
    void check_insert_at(this const MyType& self, CtrSizeT at)
    {
        const CtrSizeT size = self.size();
        if (MMA_UNLIKELY(at > size)) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "Vector::insert(): position {} is not in [0, {}]", at, size));
        }
    }

    ChunkSharedPtr insert(this MyType& self, CtrSizeT at, CtrInputBuffer& buffer)
    {
        self.check_insert_at(at);
        return self.ctr_mutate([&]() -> Expected<ChunkSharedPtr> {

            LOGOS_TRY(auto iter, self.ctr_seek_entry(at));

            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), buffer));
            return memoria_static_pointer_cast<CollectionChunkImplT>(jj);
        });
    }

    ChunkSharedPtr insert(this MyType& self, CtrSizeT at, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        self.check_insert_at(at);
        return self.ctr_mutate([&]() -> Expected<ChunkSharedPtr> {

            LOGOS_TRY(auto iter, self.ctr_seek_entry(at));

            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<CollectionChunkImplT>(jj);
        });
    }


    template <typename T, size_t SubstreamIdx = 0>
    class ValueBuffer {
        const T& value_;
    public:
        ValueBuffer(const T& value): value_(value) {}

        const auto& get(bt::StreamTag<0>, bt::StreamTag<SubstreamIdx>, size_t) const {
            return value_;
        }
    };


    // Q-R2: past the end the value was written past the leaf's data (a
    // fixed-size one into the leaf's padding, a Varchar's offsets out of
    // bounds); a value larger than a leaf failed the snapshot. Both are
    // refused before the mutation, INVALID_ARGUMENT.
    // An entry of one value (the leaf's size substream, then the value):
    // what an empty leaf is tried with.
    template <typename T>
    class ValueEntry {
        const T& value_;
        CtrSizeT zero_{};
    public:
        ValueEntry(const T& value): value_(value) {}

        const auto& get(bt::StreamTag<0>, bt::StreamTag<0>, size_t) const {
            return zero_;
        }
        const auto& get(bt::StreamTag<0>, bt::StreamTag<1>, size_t) const {
            return value_;
        }
    };

    void set(this MyType& self, CtrSizeT pos, ViewType view)
    {
        const CtrSizeT size = self.size();
        if (MMA_UNLIKELY(pos >= size)) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "Vector::set(): position {} is not in [0, {})", pos, size));
        }
        if constexpr (!DataTypeTraits<ValueDataType>::isFixedSize) {
            const size_t data_size = bt::ctr_view_data_size<ValueDataType>(view);
            const int32_t leaf_size = value_or_throw(self.ctr_new_leaf_size());
            if (data_size > static_cast<size_t>(leaf_size) / 8) {
                const bool fits = value_or_throw(
                    self.template ctr_entry_fits_empty_leaf<0>(ValueEntry<ViewType>(view)));
                if (MMA_UNLIKELY(!fits)) {
                    throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                        "Vector::set(): a value of {} bytes does not fit a leaf of {} bytes of container {}",
                        data_size, leaf_size, self.name()));
                }
            }
        }
        return self.ctr_mutate([&]() -> Expected<void> {
            LOGOS_TRY(auto iter, self.ctr_seek_entry(pos));

            LOGOS_TRY_VOID(self.template ctr_update_entry2<ValuesPath>(std::move(iter), ValueBuffer<ViewType>(view)));

            return {};
        });
    }

    ChunkSharedPtr prepend(this MyType& self, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self.ctr_mutate([&]() -> Expected<ChunkSharedPtr> {

            LOGOS_TRY(auto iter, self.ctr_seek_entry(0));

            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<CollectionChunkImplT>(jj);
        });
    }

    ChunkSharedPtr append(this MyType& self, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self.ctr_mutate([&]() -> Expected<ChunkSharedPtr> {

            LOGOS_TRY(auto iter, self.ctr_seek_entry(self.size()));

            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<CollectionChunkImplT>(jj);
        });
    }
};

} // namespace mvector


}

namespace memoria::mvector {

// The write functions of ICtrApi<Vector<V>>, forwarded to the parts that implement them.
template <typename Ctx, typename Base>
struct WriteApi: Base {
    using Api       = ICtrApi<typename Ctx::name, ApiProfile<typename Ctx::profile>>;
    using CtrSizeT  = typename Api::CtrSizeT;
    using ChunkPtr  = typename Api::ChunkIteratorPtr;
    using CtrInputBuffer = typename Api::CtrInputBuffer;
    using DataType  = typename Api::DataTypeT;
    using ViewType  = typename Api::ViewType;

    ChunkPtr insert(CtrSizeT at, CtrInputBuffer& buffer) override {
        return this->adapted().mvector::CtrApiWPart<Ctx>::insert(at, buffer);
    }

    ChunkPtr insert(CtrSizeT at, CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().mvector::CtrApiWPart<Ctx>::insert(at, producer);
    }

    void set(CtrSizeT pos, const ViewType& view) override {
        return this->adapted().mvector::CtrApiWPart<Ctx>::set(pos, view);
    }

    ChunkPtr prepend(CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().mvector::CtrApiWPart<Ctx>::prepend(producer);
    }

    ChunkPtr append(CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().mvector::CtrApiWPart<Ctx>::append(producer);
    }

    void remove(CtrSizeT from, CtrSizeT to) override {
        return this->adapted().collection::CtrApiWPart<Ctx>::remove(from, to);
    }

    void remove_from(CtrSizeT from) override {
        return this->adapted().collection::CtrApiWPart<Ctx>::remove_from(from);
    }

    void remove_up_to(CtrSizeT pos) override {
        return this->adapted().collection::CtrApiWPart<Ctx>::remove_up_to(pos);
    }
};

}
