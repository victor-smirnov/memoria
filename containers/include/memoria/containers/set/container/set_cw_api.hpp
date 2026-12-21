
// Copyright 2016-2025 Victor Smirnov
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
#include <memoria/containers/set/set_names.hpp>
#include <memoria/containers/set/set_tools.hpp>
#include <memoria/containers/set/set_api_impl.hpp>
#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>
#include <memoria/containers/collection/collection_cr_api.hpp>
#include <memoria/containers/collection/collection_cw_api.hpp>

#include <memoria/api/set/set_api.hpp>
#include <memoria/api/common/ordered_batch.hpp>

#include <memoria/containers/collection/collection_entry_impl.hpp>

#include <vector>

namespace memoria {

namespace set {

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

    using Key = bt::ctr_param<Ctx, "key">;

    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;

    using KeyView   = typename DataTypeTraits<Key>::ViewType;

    using Profile = typename Ctx::profile;

    using CtrApiTypes = ICtrApiTypes<typename Ctx::name, Profile>;

    using CtrInputBuffer = typename ICtrApiTypes<typename Ctx::name, typename Ctx::profile>::CtrInputBuffer;

public:

    using CollectionChunkT = CollectionChunk<Key, ApiProfile<Profile>>;
    using ChunkSharedPtr = IterSharedPtr<CollectionChunkT>;


    using CollectionChunkTypes = typename collection::CtrApiRPart<Ctx>::CollectionChunkTypes;
    using CollectionChunkImplT = typename collection::CtrApiRPart<Ctx>::CollectionChunkImplT;

    using EntriesPath = typename set::CtrRApiPart<Ctx>::EntriesPath;



    template <typename LeafPath>
    using TargetType = typename Ctx::layout::template TargetType<LeafPath>;


    using BranchNodeExtData = typename Ctx::nodes::BranchNodeExtData;
    using LeafNodeExtData = typename Ctx::nodes::LeafNodeExtData;
    using ContainerTypeName = typename Ctx::name;

    // The keys around position `pos`, owned: the bounds of a batch there
    // (api/common/ordered_batch.hpp).
    KeyBounds<Key> ctr_key_bounds(this const MyType& self, CtrSizeT pos)
    {
        KeyBounds<Key> bounds;
        const auto size = self.size();
        if (pos > 0) {
            bounds.lower = DTValue<Key>(dt_view<Key>(self.seek_entry(pos - 1)->current_key()));
        }
        if (pos < size) {
            bounds.upper = DTValue<Key>(dt_view<Key>(self.seek_entry(pos)->current_key()));
        }
        return bounds;
    }

    ChunkSharedPtr append(this MyType& self, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        producer = ordered_batches<Key>(std::move(producer), self.ctr_key_bounds(self.size()),
                                        self.template ctr_batch_key_bytes<Key>());
        return self.ctr_mutate([&]() -> Expected<ChunkSharedPtr> {

            LOGOS_TRY(auto iter, self.ctr_seek_entry(self.size()));

            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<CollectionChunkImplT>(jj);
        });
    }

    ChunkSharedPtr prepend(this MyType& self, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        producer = ordered_batches<Key>(std::move(producer), self.ctr_key_bounds(0),
                                        self.template ctr_batch_key_bytes<Key>());
        return self.ctr_mutate([&]() -> Expected<ChunkSharedPtr> {
            LOGOS_TRY(auto iter, self.ctr_seek_entry(0));
            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<CollectionChunkImplT>(jj);
        });
    }

    ChunkSharedPtr insert(this MyType& self, const KeyView& before, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        // Before the mutation: a refused key leaves the snapshot usable.
        value_or_throw(self.ctr_check_key(before));
        // `before` is a place, not a key of the set (Q-R2: a generic error
        // inside the mutation failed the snapshot). INVALID_ARGUMENT before
        // anything changes.
        if (self.find(before)->is_found(before)) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "Set::insert(): {} is a key of the set; insert() takes the place of a key it has not "
                "(upsert() a key it has)", before));
        }
        producer = ordered_batches<Key>(std::move(producer),
                                        self.ctr_key_bounds(self.find(before)->entry_offset()),
                                        self.template ctr_batch_key_bytes<Key>());
        return self.ctr_mutate([&]() -> Expected<ChunkSharedPtr> {
            LOGOS_TRY(auto iter, self.ctr_set_find(before));
            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<CollectionChunkImplT>(jj);
        });
    }

    /**
     * Returns true if set is already containing the element
     */
    bool upsert(this MyType& self, const KeyView& k)
    {
        value_or_throw(self.ctr_check_key(k));
        self.template ctr_check_key_bytes<Key>(k);
        // Q-R2: a key larger than a leaf failed the snapshot; refused
        // before the mutation (as Map's entries).
        if constexpr (!DataTypeTraits<Key>::isFixedSize) {
            const size_t data_size = bt::ctr_view_data_size<Key>(k);
            const int32_t leaf_size = value_or_throw(self.ctr_new_leaf_size());
            if (data_size > static_cast<size_t>(leaf_size) / 8) {
                const bool fits = value_or_throw(
                    self.template ctr_entry_fits_empty_leaf<0>(set::KeyEntry<KeyView, CtrSizeT>(k)));
                if (MMA_UNLIKELY(!fits)) {
                    throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                        "Set::upsert(): a key of {} bytes does not fit a leaf of {} bytes of container {}",
                        data_size, leaf_size, self.name()));
                }
            }
        }
        return self.ctr_mutate([&]() -> Expected<bool> {
            LOGOS_TRY(auto iter, self.ctr_set_find(k));

            if (iter->is_found(k)) {
                return true;
            }
            else {
                LOGOS_TRY_VOID(self.ctr_insert_entry(
                    std::move(iter),
                    set::KeyEntry<KeyView, CtrSizeT>(k)
                ));

                return false;
            }
        });
    }

    /**
     * Returns true if the set contained the element
     */
    bool remove(this MyType& self, const KeyView& key)
    {
        value_or_throw(self.ctr_check_key(key));
        return self.ctr_mutate_freeing([&]() -> Expected<bool> {
            LOGOS_TRY(auto iter, self.ctr_set_find(key));

            if (iter->is_found(key))
            {
                auto idx = iter->iter_leaf_position();
                LOGOS_TRY_VOID(self.ctr_remove_entry(iter->path(), idx));

                return true;
            }

            return false;
        });
    }

};

} // namespace set


}

namespace memoria::set {

// The write functions of ICtrApi<Set<K>>, forwarded to the parts that implement them.
template <typename Ctx, typename Base>
struct WriteApi: Base {
    using Api       = ICtrApi<typename Ctx::name, ApiProfile<typename Ctx::profile>>;
    using CtrSizeT  = typename Api::CtrSizeT;
    using KeyView   = typename Api::KeyView;
    using ChunkPtr  = typename Api::ChunkIteratorPtr;
    using CtrInputBuffer = typename Api::CtrInputBuffer;

    bool remove(const KeyView& key) override {
        return this->adapted().set::CtrWApiPart<Ctx>::remove(key);
    }

    bool upsert(const KeyView& key) override {
        return this->adapted().set::CtrWApiPart<Ctx>::upsert(key);
    }

    ChunkPtr append(CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().set::CtrWApiPart<Ctx>::append(producer);
    }

    ChunkPtr prepend(CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().set::CtrWApiPart<Ctx>::prepend(producer);
    }

    ChunkPtr insert(const KeyView& before, CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().set::CtrWApiPart<Ctx>::insert(before, producer);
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
