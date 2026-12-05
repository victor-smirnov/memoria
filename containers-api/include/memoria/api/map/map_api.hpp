
// Copyright 2017-2025 Victor Smirnov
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

#include <memoria/api/common/ctr_api_btss.hpp>
#include <memoria/api/collection/collection_api.hpp>
#include <memoria/core/datatypes/dt_values.hpp>
#include <memoria/api/common/dt_input.hpp>
#include <memoria/api/common/ctr_ranges.hpp>

#include <memoria/core/datatypes/traits.hpp>
#include <memoria/core/reflection/typehash.hpp>

#include <memoria/api/map/map_api_factory.hpp>
#include <memoria/api/common/frame.hpp>

namespace memoria {

// A map's frames: a stream of entries, a key and a value each.
template <typename Key, typename Value>
constexpr FrameSpec frame_spec<Map<Key, Value>> = FrameSpecBuilder()
    .stream("entries").substream("key", ^^Key).substream("value", ^^Value)
    .build();

template <typename Key, typename Value, typename Profile>
struct MapChunk: ChunkIteratorBase<MapChunk<Key, Value, Profile>, Profile> {
    using Base = ChunkIteratorBase<MapChunk<Key, Value, Profile>, Profile>;

    using typename Base::ChunkPtr;
    using typename Base::CtrSizeT;

    using KeyView   = DTTViewType<Key>;
    using ValueView = DTTViewType<Value>;

    virtual DTRef<Key> current_key() const = 0;
    virtual DTRef<Value> current_value() const = 0;

    virtual DTColumnT<Key> keys() const = 0;
    virtual DTColumnT<Value> values() const = 0;

    // The chunk's leaf as a frame of its container's schema (frame_spec,
    // api/common/frame.hpp; docs/ctr-api-design.md, section 11).
    virtual void export_frame(FrameRequest request, FrameABI& abi) const = 0;

    virtual bool is_found(const KeyView& key) const = 0;

    // fn(key, value) for the entry of the chunk and the ones after it, to
    // the end of the container.
    template <typename Fn>
    void for_each_remaining(Fn&& fn) const
    {
        if (this->is_after_end()) {
            return;
        }

        auto keys_span   = this->keys();
        auto values_span = this->values();
        for (size_t c = this->entry_offset_in_chunk(); c < this->chunk_size(); c++) {
            fn(keys_span[c], values_span[c]);
        }

        for (auto next = this->next_chunk(); is_valid_chunk(next); next = next->next_chunk()) {
            auto keys_span = next->keys();
            auto values_span = next->values();
            for (size_t c = 0; c < next->chunk_size(); c++) {
                fn(keys_span[c], values_span[c]);
            }
        }
    }
};


template <typename Key, typename Value, typename Profile>
struct ICtrApi<Map<Key, Value>, Profile>: public CtrReferenceable<Profile> {

    using KeyView   = DTTViewType<Key>;
    using ValueView = DTTViewType<Value>;

    using ApiTypes  = ICtrApiTypes<Map<Key, Value>, Profile>;

    using CtrSizeT = ApiProfileCtrSizeT<Profile>;

    using ChunkIteratorPtr = IterSharedPtr<MapChunk<Key, Value, Profile>>;

    using CtrInputBuffer = typename ApiTypes::CtrInputBuffer;

    virtual void remove(CtrSizeT from, CtrSizeT to) MEMORIA_READ_ONLY_API

    virtual void remove_from(CtrSizeT from) MEMORIA_READ_ONLY_API
    virtual void remove_up_to(CtrSizeT pos) MEMORIA_READ_ONLY_API

    virtual ApiProfileCtrSizeT<Profile> size() const = 0;
    virtual bool upsert_key(const KeyView& key, const ValueView& value) MEMORIA_READ_ONLY_API
    virtual bool remove_key(const KeyView& key) MEMORIA_READ_ONLY_API

    // kb-anchor: ctr.map.find
    virtual ChunkIteratorPtr find(const KeyView& key) const = 0;
    virtual ChunkIteratorPtr append(CtrBatchInputFn<CtrInputBuffer> producer) MEMORIA_READ_ONLY_API

    virtual ChunkIteratorPtr prepend(CtrBatchInputFn<CtrInputBuffer> producer) MEMORIA_READ_ONLY_API


    virtual ChunkIteratorPtr insert(const KeyView& before, CtrBatchInputFn<CtrInputBuffer> producer) MEMORIA_READ_ONLY_API

    ChunkIteratorPtr first_entry() const {
        return seek_entry(0);
    }

    virtual ChunkIteratorPtr seek_entry(CtrSizeT num) const = 0;

    // The last entry; of an empty container, the chunk after its end.
    ChunkIteratorPtr last_entry() const
    {
        CtrSizeT size = this->size();
        return seek_entry(size ? size - 1 : 0);
    }

    // The owned value the API returns: DTValue<Value>, or the API
    // profile's (profiles/bindings.hpp).
    using OwnedValue = profiles::ApiValueT<Profile, Value>;

    // The value of the entry removed or replaced, owned: the leaf that held
    // it is changed.
    virtual Optional<OwnedValue> remove_and_return(const KeyView& key) MEMORIA_READ_ONLY_API
    virtual Optional<OwnedValue> replace_and_return(const KeyView& key, const ValueView& value) MEMORIA_READ_ONLY_API

    using ValueFn = std::function<Optional<DTRef<Value>> (Optional<DTRef<Value>>)>;

    virtual void with_value(KeyView key, ValueFn value_fn) MEMORIA_READ_ONLY_API

    // The keys and values of the virtual functions above, as the API
    // profile takes them (ValueFor, api/common/dt_input.hpp): std::string
    // for Varchar, an int for BigInt. A type it does not take is an error
    // here, not a conversion the virtual's parameter would make (a
    // uint64_t to a BigInt key, a double to an integer).

    template <typename K, typename V>
        requires ValueFor<K, Key, Profile> && ValueFor<V, Value, Profile>
    bool upsert_key(const K& key, const V& value) {
        return upsert_key(dt_input<Key, Profile>(key), dt_input<Value, Profile>(value));
    }

    template <typename K>
        requires ValueFor<K, Key, Profile>
    bool remove_key(const K& key) {
        return remove_key(dt_input<Key, Profile>(key));
    }

    template <typename K>
        requires ValueFor<K, Key, Profile>
    ChunkIteratorPtr find(const K& key) const {
        return find(dt_input<Key, Profile>(key));
    }

    template <typename K>
        requires ValueFor<K, Key, Profile>
    Optional<OwnedValue> remove_and_return(const K& key) {
        return remove_and_return(dt_input<Key, Profile>(key));
    }

    template <typename K, typename V>
        requires ValueFor<K, Key, Profile> && ValueFor<V, Value, Profile>
    Optional<OwnedValue> replace_and_return(const K& key, const V& value) {
        return replace_and_return(dt_input<Key, Profile>(key), dt_input<Value, Profile>(value));
    }

    template <typename K>
        requires ValueFor<K, Key, Profile>
    void with_value(const K& key, ValueFn value_fn) {
        with_value(dt_input<Key, Profile>(key), std::move(value_fn));
    }

    template <typename K, typename V>
        requires (!(ValueFor<K, Key, Profile> && ValueFor<V, Value, Profile>))
    bool upsert_key(const K&, const V&) = delete(MEMORIA_NOT_A_VALUE_FOR);

    template <typename K>
        requires (!ValueFor<K, Key, Profile>)
    bool remove_key(const K&) = delete(MEMORIA_NOT_A_VALUE_FOR);

    template <typename K>
        requires (!ValueFor<K, Key, Profile>)
    ChunkIteratorPtr find(const K&) const = delete(MEMORIA_NOT_A_VALUE_FOR);

    template <typename K>
        requires (!ValueFor<K, Key, Profile>)
    Optional<OwnedValue> remove_and_return(const K&) = delete(MEMORIA_NOT_A_VALUE_FOR);

    template <typename K, typename V>
        requires (!(ValueFor<K, Key, Profile> && ValueFor<V, Value, Profile>))
    Optional<OwnedValue> replace_and_return(const K&, const V&) = delete(MEMORIA_NOT_A_VALUE_FOR);

    template <typename K>
        requires (!ValueFor<K, Key, Profile>)
    void with_value(const K&, ValueFn) = delete(MEMORIA_NOT_A_VALUE_FOR);

    // fn(key, value) for every entry; fn(keys, values) for every chunk's
    // spans. Derived (api/common/ctr_ranges.hpp: ctr::entries, ctr::chunks).
    template <typename Fn>
    void for_each(Fn&& fn) const
    {
        for (auto [k, v]: ctr::entries(*this)) {
            fn(k, v);
        }
    }

    template <typename Fn>
    void for_each_chunk(Fn&& fn) const
    {
        for (auto [keys, values]: ctr::chunks(*this)) {
            fn(keys, values);
        }
    }

    MMA_DECLARE_ICTRAPI();
};

}
