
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


#include <memoria/containers/multimap/multimap_names.hpp>
#include <memoria/containers/multimap/multimap_tools.hpp>
#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>

#include <memoria/core/tools/static_array.hpp>

#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/common/ordered_batch.hpp>

#include <memoria/containers/multimap/multimap_keys_chunk_impl.hpp>
#include <memoria/containers/multimap/multimap_values_chunk_impl.hpp>

#include <vector>

namespace memoria {

namespace multimap {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) CtrWApiPart {
    using MyType = bt::WriteCtr<Ctx>;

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

    using KeysChunkT = typename multimap::CtrRApiPart<Ctx>::KeysChunkT;
    using KeysChunkPtrT = typename multimap::CtrRApiPart<Ctx>::KeysChunkPtrT;

    using MultimapChunkTypes = typename multimap::CtrRApiPart<Ctx>::MultimapChunkTypes;


    using KeysChunkImplT = typename multimap::CtrRApiPart<Ctx>::KeysChunkImplT;
    using KeysChunkImplPtrT = typename multimap::CtrRApiPart<Ctx>::KeysChunkImplPtrT;

    using KeysPath = typename multimap::CtrRApiPart<Ctx>::KeysPath;


    using CtrInputBuffer = typename ICtrApiTypes<typename Ctx::name, typename Ctx::profile>::CtrInputBuffer;

public:





    // The keys around key number `pos`, owned: the bounds of a batch there
    // (api/common/ordered_batch.hpp).
    KeyBounds<Key> ctr_key_bounds(this const MyType& self, CtrSizeT pos)
    {
        KeyBounds<Key> bounds;
        if (pos > 0) {
            bounds.lower = DTValue<Key>(dt_view<Key>(self.seek_key(pos - 1)->current_key()));
        }
        if (pos < self.size()) {
            bounds.upper = DTValue<Key>(dt_view<Key>(self.seek_key(pos)->current_key()));
        }
        return bounds;
    }

    void append_entries(this MyType& self, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        producer = ordered_batches<Key>(std::move(producer), self.ctr_key_bounds(self.size()));
        return self.ctr_mutate([&]() -> Expected<void> {
            LOGOS_TRY(auto ii, self.ctr_seek_key(self.size()));
            LOGOS_TRY_VOID(self.ctr_insert_batch(std::move(ii), producer));

            return {};
        });
    }

    void prepend_entries(this MyType& self, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        producer = ordered_batches<Key>(std::move(producer), self.ctr_key_bounds(0));
        return self.ctr_mutate([&]() -> Expected<void> {
            LOGOS_TRY(auto ii, self.ctr_seek_key(CtrSizeT{}));
            LOGOS_TRY_VOID(self.ctr_insert_batch(std::move(ii), producer));

            return {};
        });
    }




    // A key is checked before the mutation: a refused key leaves the
    // snapshot usable.
    void insert_entries(this MyType& self, KeyView before, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        value_or_throw(self.ctr_check_key(before));
        producer = ordered_batches<Key>(std::move(producer),
                                        self.ctr_key_bounds(self.find_key(before)->entry_offset()));
        return self.ctr_mutate([&]() -> Expected<void> {
            LOGOS_TRY(auto ii, self.ctr_map_find(before));
            LOGOS_TRY_VOID(self.ctr_insert_batch(std::move(ii), producer));

            return {};
        });
    }

    bool upsert(this MyType& self, KeyView key, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        value_or_throw(self.ctr_check_key(key));
        return self.ctr_mutate([&]() -> Expected<bool> {
            LOGOS_TRY(auto ii, self.ctr_map_find(key));

            if (ii->is_found(key))
            {
                // The new entry first, after the old one, then the old one
                // removed by its position, which the insertion does not
                // move: a producer that fails leaves the old entry
                // (ctr_insert_batch()).
                const auto old = static_cast<uint64_t>(ii->iter_global_position(0));
                LOGOS_TRY(auto jj, ii->iter_key_end());
                LOGOS_TRY_VOID(self.ctr_insert_batch(std::move(jj), producer));
                LOGOS_TRY_VOID(self.ctr_remove_positions(old, 1));
                return true;
            }

            LOGOS_TRY_VOID(self.ctr_insert_batch(std::move(ii), producer));
            return false;
        }, 2);
    }





    bool remove(this MyType& self, const KeyView& key)
    {
        value_or_throw(self.ctr_check_key(key));
        return self.ctr_mutate_freeing([&]() -> Expected<bool> {
            LOGOS_TRY(auto ii, self.ctr_map_find(key));
            if (ii->is_found(key))
            {
                LOGOS_TRY(auto jj, ii->iter_key_end());
                LOGOS_TRY_VOID(self.ctr_remove_range(std::move(ii), std::move(jj)));
                return true;
            }

            return false;
        }, 2);
    }


    bool remove_all(this MyType& self, const KeyView& from, const KeyView& to)
    {
        value_or_throw(self.ctr_check_key(from));
        value_or_throw(self.ctr_check_key(to));
        return self.ctr_mutate_freeing([&]() -> Expected<bool> {
            LOGOS_TRY(auto ii, self.ctr_map_find(from));
            LOGOS_TRY(auto jj, self.ctr_map_find(to));

            // [from, to) with `from` at or after `to`: no keys (the
            // reversed iterators reached the leaves' removal and aborted).
            if (ii->iter_global_position(0) >= jj->iter_global_position(0)) {
                return false;
            }

            LOGOS_TRY_VOID(self.ctr_remove_range(std::move(ii), std::move(jj)));

            return true;
        }, 2);
    }

    bool remove_from(this MyType& self, const KeyView& from)
    {
        value_or_throw(self.ctr_check_key(from));
        return self.ctr_mutate_freeing([&]() -> Expected<bool> {
            LOGOS_TRY(auto ii, self.ctr_map_find(from));
            LOGOS_TRY(auto jj, self.ctr_seek_key(self.size()));

            LOGOS_TRY_VOID(self.ctr_remove_range(std::move(ii), std::move(jj)));
            return true;
        }, 2);
    }


    // The keys [from, to) by position, with their values.
    void remove_keys(this MyType& self, CtrSizeT from, CtrSizeT to)
    {
        // Before the mutation: a refused range leaves the snapshot usable.
        const CtrSizeT size = self.size();
        if (from > to || to > size) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "Multimap::remove_keys: [{}, {}) is not a range of keys of [0, {})", from, to, size).error());
        }
        return self.ctr_mutate([&]() -> Expected<void> {
            return self.ctr_remove_positions(static_cast<uint64_t>(from), static_cast<uint64_t>(to - from));
        }, 2);
    }

    bool remove_before(this MyType& self, const KeyView& to)
    {
        value_or_throw(self.ctr_check_key(to));
        return self.ctr_mutate_freeing([&]() -> Expected<bool> {
            LOGOS_TRY(auto ii, self.ctr_seek_key(0));
            LOGOS_TRY(auto jj, self.ctr_map_find(to));

            LOGOS_TRY_VOID(self.ctr_remove_range(std::move(ii), std::move(jj)));
            return true;
        }, 2);
    }


public:
};

} // namespace multimap


}

namespace memoria::multimap {

// The write functions of ICtrApi<Multimap<K, V>>, forwarded to the parts that implement them.
template <typename Ctx, typename Base>
struct WriteApi: Base {
    using Api       = ICtrApi<typename Ctx::name, ApiProfile<typename Ctx::profile>>;
    using CtrSizeT  = typename Api::CtrSizeT;
    using KeyView   = typename Api::KeyView;
    using KeysChunkPtrT = typename Api::KeysChunkPtrT;
    using CtrInputBuffer = typename Api::CtrInputBuffer;

    bool remove(const KeyView& key) override {
        return this->adapted().multimap::CtrWApiPart<Ctx>::remove(key);
    }

    bool remove_all(const KeyView& from, const KeyView& to) override {
        return this->adapted().multimap::CtrWApiPart<Ctx>::remove_all(from, to);
    }

    bool remove_from(const KeyView& from) override {
        return this->adapted().multimap::CtrWApiPart<Ctx>::remove_from(from);
    }

    bool remove_before(const KeyView& up_to) override {
        return this->adapted().multimap::CtrWApiPart<Ctx>::remove_before(up_to);
    }

    void remove_keys(CtrSizeT from, CtrSizeT to) override {
        return this->adapted().multimap::CtrWApiPart<Ctx>::remove_keys(from, to);
    }

    bool upsert(KeyView key, CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().multimap::CtrWApiPart<Ctx>::upsert(key, producer);
    }

    void append_entries(CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().multimap::CtrWApiPart<Ctx>::append_entries(producer);
    }

    void prepend_entries(CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().multimap::CtrWApiPart<Ctx>::prepend_entries(producer);
    }

    void insert_entries(KeyView before, CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().multimap::CtrWApiPart<Ctx>::insert_entries(before, producer);
    }
};

}
