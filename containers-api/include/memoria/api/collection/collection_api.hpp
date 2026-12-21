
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

#include <memoria/api/common/ctr_api_btss.hpp>

#include <memoria/api/collection/collection_api_factory.hpp>

#include <memoria/api/common/ctr_batch_input.hpp>
#include <memoria/api/common/frame.hpp>

#include <memory>

namespace memoria {

template <typename Key, typename Profile>
struct CollectionChunk: ChunkIteratorBase<CollectionChunk<Key, Profile>, Profile> {

    using Base = ChunkIteratorBase<CollectionChunk<Key, Profile>, Profile>;


    using typename Base::CtrSizeT;
    using typename Base::ChunkPtr;

    using KeyView = DTTViewType<Key>;

    virtual DTRef<Key> current_key() const = 0;
    virtual DTColumnT<Key> keys() const = 0;

    // The chunk's leaf as a frame of its container's schema (frame_spec,
    // api/common/frame.hpp; docs/ctr-api-design.md, section 11).
    virtual void export_frame(FrameRequest request, FrameABI& abi) const = 0;



    virtual bool is_found(const KeyView& key) const = 0;

    // fn(key) for the entry of the chunk and the ones after it, to the end
    // of the container.
    template <typename Fn>
    void for_each_remaining(Fn&& fn) const
    {
        if (this->is_after_end()) {
            return;
        }

        auto span = this->keys();
        for (size_t c = this->entry_offset_in_chunk(); c < this->chunk_size(); c++) {
            fn(span[c]);
        }

        for (auto next = this->next_chunk(); is_valid_chunk(next); next = next->next_chunk()) {
            auto span = next->keys();
            for (size_t c = 0; c < next->chunk_size(); c++) {
                fn(span[c]);
            }
        }
    }
};


template <typename Key, typename Profile> 
struct ICtrApi<Collection<Key>, Profile>: public CtrReferenceable<Profile> {

    using Base = CtrReferenceable<Profile>;

    using KeyView   = DTTViewType<Key>;
    using ApiTypes  = ICtrApiTypes<Collection<Key>, Profile>;

    using ChunkSharedPtr = IterSharedPtr<CollectionChunk<Key, Profile>>;

    using DataTypeT     = Key;
    using CtrSizeT      = ApiProfileCtrSizeT<Profile>;

    ChunkSharedPtr first_entry() const {
        return seek_entry(0);
    }

    // The last entry; of an empty container, the chunk after its end.
    ChunkSharedPtr last_entry() const {
        CtrSizeT size = this->size();
        return seek_entry(size ? size - 1 : 0);
    }

    virtual ChunkSharedPtr seek_entry(CtrSizeT num) const = 0;
    virtual CtrSizeT size() const = 0;

    virtual void remove(CtrSizeT from, CtrSizeT to) MEMORIA_READ_ONLY_API
    virtual void remove_from(CtrSizeT from) MEMORIA_READ_ONLY_API
    virtual void remove_up_to(CtrSizeT pos) MEMORIA_READ_ONLY_API

    MMA_DECLARE_ICTRAPI();
};

}
