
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

#include <memoria/api/common/dt_input.hpp>
#include <memoria/api/common/ctr_ranges.hpp>
#include <memoria/api/common/ctr_api_btss.hpp>

#include <memoria/api/collection/collection_api.hpp>

#include <memoria/api/set/set_api_factory.hpp>

#include <memory>

namespace memoria {

// A set's frames: a stream of keys.
template <typename Key>
constexpr FrameSpec frame_spec<Set<Key>> = FrameSpecBuilder()
    .stream("entries").substream("key", ^^Key)
    .build();

template <typename Key, typename Profile> 
struct ICtrApi<Set<Key>, Profile>: public ICtrApi<Collection<Key>, Profile> {
    using KeyView   = DTTViewType<Key>;
    using ApiTypes  = ICtrApiTypes<Set<Key>, Profile>;

    using DataTypeT     = Key;
    using CtrSizeT      = ApiProfileCtrSizeT<Profile>;

    using CtrInputBuffer = typename ApiTypes::CtrInputBuffer;

    using ChunkIteratorPtr = IterSharedPtr<CollectionChunk<Key, Profile>>;

    // Removal by position, which remove(key) below would hide.
    using ICtrApi<Collection<Key>, Profile>::remove;


    virtual void read_to(CtrInputBuffer& buffer, CtrSizeT start, CtrSizeT length) const = 0;

    virtual ApiProfileCtrSizeT<Profile> size() const = 0;

    virtual ChunkIteratorPtr find(const KeyView& key) const = 0;


    virtual bool remove(const KeyView& key) MEMORIA_READ_ONLY_API

    virtual bool upsert(const KeyView& key) MEMORIA_READ_ONLY_API

    // The keys of the virtual functions above, as the API profile takes
    // them (ValueFor, api/common/dt_input.hpp; as Map's).

    template <typename K>
        requires ValueFor<K, Key, Profile>
    ChunkIteratorPtr find(const K& key) const {
        return find(dt_input<Key, Profile>(key));
    }

    // Derived (api/common/ctr_ranges.hpp): find() and the key found.
    template <typename K>
        requires ValueFor<K, Key, Profile>
    bool contains(const K& key) const {
        return ctr::contains(*this, key);
    }

    template <typename K>
        requires ValueFor<K, Key, Profile>
    bool remove(const K& key) {
        return remove(dt_input<Key, Profile>(key));
    }

    template <typename K>
        requires ValueFor<K, Key, Profile>
    bool upsert(const K& key) {
        return upsert(dt_input<Key, Profile>(key));
    }

    template <typename K>
        requires (!ValueFor<K, Key, Profile>)
    ChunkIteratorPtr find(const K&) const = delete(MEMORIA_NOT_A_VALUE_FOR);

    template <typename K>
        requires (!ValueFor<K, Key, Profile>)
    bool contains(const K&) const = delete(MEMORIA_NOT_A_VALUE_FOR);

    template <typename K>
        requires (!ValueFor<K, Key, Profile>)
    bool remove(const K&) = delete(MEMORIA_NOT_A_VALUE_FOR);

    template <typename K>
        requires (!ValueFor<K, Key, Profile>)
    bool upsert(const K&) = delete(MEMORIA_NOT_A_VALUE_FOR);

    virtual ChunkIteratorPtr append(CtrBatchInputFn<CtrInputBuffer> producer) MEMORIA_READ_ONLY_API

    virtual ChunkIteratorPtr prepend(CtrBatchInputFn<CtrInputBuffer> producer) MEMORIA_READ_ONLY_API

    virtual ChunkIteratorPtr insert(const KeyView& before, CtrBatchInputFn<CtrInputBuffer> producer) MEMORIA_READ_ONLY_API

    // fn(key) for every key. Derived (ctr::entries).
    template <typename Fn>
    void for_each(Fn&& fn) const
    {
        for (auto k: ctr::entries(*this)) {
            fn(k);
        }
    }

    MMA_DECLARE_ICTRAPI();
};

}
