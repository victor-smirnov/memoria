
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

#include <memoria/api/common/ctr_api_btfl.hpp>
#include <memoria/api/common/dt_input.hpp>
#include <memoria/core/tools/span.hpp>
#include <memoria/api/multimap/multimap_api_factory.hpp>
#include <memoria/api/common/frame.hpp>

#include <memory>
#include <tuple>

namespace memoria {

// A multimap's frames: keys, and values in runs of keys.
template <typename Key, typename Value>
constexpr FrameSpec frame_spec<Multimap<Key, Value>> = FrameSpecBuilder()
    .stream("keys").substream("key", ^^Key)
    .stream("values").runs_of("keys").substream("value", ^^Value)
    .build();

template <typename Key, typename Value, typename Profile>
struct MultimapValuesChunk;

template <typename Key, typename Value, typename Profile>
struct MultimapKeysChunk: ChunkIteratorBase<MultimapKeysChunk<Key, Value, Profile>, Profile> {

    using Base = ChunkIteratorBase<MultimapKeysChunk<Key, Value, Profile>, Profile>;

    using typename Base::CtrSizeT;
    using typename Base::ChunkPtr;

    using KeyView = DTTViewType<Key>;
    using ValuesChunkPtr = IterSharedPtr<MultimapValuesChunk<Key, Value, Profile>>;

    virtual DTRef<Key> current_key() const = 0;
    virtual DTColumnT<Key> keys() const = 0;

    //virtual ChunkPtr read_to(BatchDTBuffer<Key>& buffer, CtrSizeT num) const = 0;

    virtual bool is_found(const KeyView& key) const = 0;

    virtual ValuesChunkPtr values_chunk() const = 0;
    virtual ValuesChunkPtr values_chunk(size_t idx) const = 0;

    // The chunk's leaf as a frame of its container's schema (frame_spec,
    // api/common/frame.hpp; docs/ctr-api-design.md, section 11); the tail
    // of "values" is the run of the leaf's last key after the leaf.
    virtual void export_frame(FrameRequest request, FrameABI& abi) const = 0;
};


template <typename Key, typename Value, typename Profile>
struct MultimapValuesChunk: ChunkIteratorBase<MultimapValuesChunk<Key, Value, Profile>, Profile> {

    using Base = ChunkIteratorBase<MultimapValuesChunk<Key, Value, Profile>, Profile>;

    using typename Base::CtrSizeT;
    using typename Base::ChunkPtr;

    using ValueView = DTTViewType<Value>;
    using KeysChunkPtr = IterSharedPtr<MultimapKeysChunk<Key, Value, Profile>>;

    virtual ~MultimapValuesChunk() noexcept = default;

    virtual DTRef<Value> current_value() const = 0;

    virtual DTColumnT<Value> values() const = 0;

    //virtual ChunkPtr read_to(BatchDTBuffer<Value>& buffer, CtrSizeT num) const = 0;

    virtual bool is_found(const ValueView& key) const = 0;

    virtual KeysChunkPtr my_key() const = 0;

    virtual CtrSizeT size() const = 0;
};





template <typename Key_, typename Value_, typename Profile>
struct ICtrApi<Multimap<Key_, Value_>, Profile>: public CtrReferenceable<Profile> {
public:
    using Key = Key_;
    using Value = Value_;

    using KeyView   = DTTViewType<Key>;
    using ValueView = DTTViewType<Value>;

    using ApiTypes  = ICtrApiTypes<Multimap<Key, Value>, Profile>;

    using KeysChunkT    = MultimapKeysChunk<Key, Value, Profile>;
    using KeysChunkPtrT = IterSharedPtr<KeysChunkT>;

    using CtrInputBuffer = typename ApiTypes::CtrInputBuffer;

public:

    
    static constexpr int32_t DataStreams = 2;
    using CtrSizeT  = ApiProfileCtrSizeT<Profile>;
    using CtrSizesT = ApiProfileCtrSizesT<Profile, DataStreams + 1>;
    

    virtual KeysChunkPtrT find_key(KeyView key) const = 0;
    virtual KeysChunkPtrT seek_key(CtrSizeT pos) const = 0;

    virtual bool contains(const KeyView& key) const = 0;
    virtual bool remove(const KeyView& key) MEMORIA_READ_ONLY_API

    virtual bool remove_all(const KeyView& from, const KeyView& to) MEMORIA_READ_ONLY_API //[from, to)
    virtual bool remove_from(const KeyView& from) MEMORIA_READ_ONLY_API //[from, end)
    virtual bool remove_before(const KeyView& up_to) MEMORIA_READ_ONLY_API //[begin, up_to)

    // The keys [from, to) by position (seek_key()), with their values: no
    // search, so it works whatever the order of the keys (a batch may
    // insert keys out of order). INVALID_ARGUMENT unless
    // from <= to <= size(), before anything changes.
    virtual void remove_keys(CtrSizeT from, CtrSizeT to) MEMORIA_READ_ONLY_API

    virtual CtrSizeT size() const = 0;

    bool upsert(KeyView key, Span<const ValueView> data)
    {
        return upsert(key, [&](CtrInputBuffer& buff) {
            buff.symbols().append_run(0, 1);
            buff.keys().append(key);

            if (data.size() > 0) {
                buff.symbols().append_run(1, data.size());
                buff.values().append(data);
            }

            return true;
        });
    }

    // returns true if the entry was updated, and false if new entry was inserted
    virtual bool upsert(KeyView key, CtrBatchInputFn<CtrInputBuffer> producer) MEMORIA_READ_ONLY_API

    void append_entry(KeyView key, Span<const ValueView> data)
    {
        return append_entries([&](auto& buff){
            buff.symbols().append_run(0, 1);
            buff.keys().append(key);

            buff.symbols().append_run(1, data.size());
            buff.values().append(data);

            return true;
        });
    }

    virtual void append_entries(CtrBatchInputFn<CtrInputBuffer> producer) MEMORIA_READ_ONLY_API

    void prepend_entry(KeyView key, Span<const ValueView> data)
    {
        return prepend_entries([&](auto& buff){
            buff.symbols().append_run(0, 1);
            buff.keys().append(key);

            buff.symbols().append_run(1, data.size());
            buff.values().append(data);

            return true;
        });
    }


    virtual void prepend_entries(CtrBatchInputFn<CtrInputBuffer> producer) MEMORIA_READ_ONLY_API

    void insert_entry(KeyView before, KeyView key, Span<const ValueView> data)
    {
        return insert_entries(before, [&](auto& buff){
            buff.symbols().append_run(0, 1);
            buff.keys().append(key);

            buff.symbols().append_run(1, data.size());
            buff.values().append(data);

            return true;
        });
    }

    virtual void insert_entries(KeyView before, CtrBatchInputFn<CtrInputBuffer> producer) MEMORIA_READ_ONLY_API

    // The names L3's concepts take (Chunked, Searchable, Removable;
    // docs/ctr-api-design.md, section 5, "Multimap: groups"), over the
    // functions above: the keys are the entries, each with its run of values.

    KeysChunkPtrT seek_entry(CtrSizeT pos) const {
        return seek_key(pos);
    }

    KeysChunkPtrT find(const KeyView& key) const {
        return find_key(key);
    }

    template <typename K>
        requires ValueFor<K, Key, Profile>
    KeysChunkPtrT find(const K& key) const {
        return find_key(dt_input<Key, Profile>(key));
    }

    template <typename K>
        requires (!ValueFor<K, Key, Profile>)
    KeysChunkPtrT find(const K&) const = delete(MEMORIA_NOT_A_VALUE_FOR);

    void remove(CtrSizeT from, CtrSizeT to) {
        remove_keys(from, to);
    }

    void append(CtrBatchInputFn<CtrInputBuffer> producer) {
        append_entries(std::move(producer));
    }

    void prepend(CtrBatchInputFn<CtrInputBuffer> producer) {
        prepend_entries(std::move(producer));
    }

    void insert(const KeyView& before, CtrBatchInputFn<CtrInputBuffer> producer) {
        insert_entries(before, std::move(producer));
    }

    MMA_DECLARE_ICTRAPI();
};

}

// Multimap<RowId, Value>: a heap of rows whose ids the container gives.
#include <memoria/api/multimap/rowid_multimap_api.hpp>
