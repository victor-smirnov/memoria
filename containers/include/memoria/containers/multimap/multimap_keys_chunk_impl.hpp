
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

#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/containers/collection/collection_entry_impl.hpp>

#include <memoria/core/tools/arena_buffer.hpp>

#include <memoria/prototypes/bt/bt_structure_chunk.hpp>
#include <memoria/prototypes/bt/rides/standard.hpp>
#include <memoria/containers/multimap/multimap_values_chunk_impl.hpp>

namespace memoria {


template<typename Types>
class MultimapKeysChunkImpl:
        public Types::BlockIterState,
        public MultimapKeysChunk<
            typename Types::KeyType,
            typename Types::ValueType,
            ApiProfile<typename Types::Profile>
        >
{
    using Base = typename Types::BlockIterState;

protected:
    using Profile = typename Types::Profile;
    using CtrSizeT = typename Types::CtrSizeT;

    using Key   = typename Types::KeyType;
    using Value = typename Types::ValueType;

    using KeyView = DTTViewType<Key>;

    using ChunkT = MultimapKeysChunk<Key, Value, ApiProfile<Profile>>;
    using ChunkImplT = MultimapKeysChunkImpl;

    using ValuesChunkT = MultimapValuesChunk<Key, Value, ApiProfile<Profile>>;
    using ValuesChunkImplT = MultimapValuesChunkImpl<Types>;

    using ChunkPtr = IterSharedPtr<ChunkT>;
    using ValuesChunkPtr = IterSharedPtr<ValuesChunkT>;

    using StructureChunkImplT = bt::StructureChunkImpl<Types>;
    using StructureChunkPtr   = IterSharedPtr<StructureChunkImplT>;

    using ShuttleTypes = typename Types::ShuttleTypes;
    using Position = typename Types::Position;

    static constexpr size_t Stream = 0;
    static constexpr size_t Column = 0;
    static constexpr size_t ValuesStream = 1;
    static constexpr size_t StructureStream = Types::StructureStreamIdx;

    using KeysPath = IntList<Stream, 1>;
    using SymsPath = IntList<Types::StructureStreamIdx, 1>;

    CtrSizeT leaf_pos() const { return Base::iter_leaf_position(Stream); }

    CtrSizeT size_;
    bool before_start_ {};


    KeyView view_;

    mutable LWMemHolder view_holder_;
    mutable PkdStamp views_stamp_;

protected:
    virtual void configure_refholder(SharedPtrHolder* owner) {
        view_holder_.set_owner(owner);
    }

    // The holder of the views handed out: they point into the leaf, which
    // they borrow while any of them is alive (packed_checks.hpp).
    LWMemHolder* views_holder() const
    {
        if constexpr (pkd_checks::Checks) {
            view_holder_.set_view_block(keys_struct().top_level(), pkd_checks::borrow_view_block);
        }
        return &view_holder_;
    }

    // The cached views of the leaf were taken now; a use of them after zones
    // of the leaf shift panics (packed_checks.hpp).
    void stamp_views() const
    {
        if constexpr (pkd_checks::Checks) {
            views_stamp_ = PkdStamp(keys_struct().top_level());
        }
    }

    void check_views() const {
        views_stamp_.check("an iterator's cached view of its leaf");
    }

public:

    virtual DTRef<Key> current_key() const {
        if (leaf_pos() < size_ && !before_start_) {
            check_views();
            return make_dt_ref<Key>(views_holder(), view_);
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("EOF/BOF Exception: {} {}", size_, before_start_).do_throw();
        }
    }


    virtual CtrSizeT entry_offset() const {
        return chunk_offset() + entry_offset_in_chunk();
    }

    virtual CtrSizeT collection_size() const {
        return Base::ctr().size();
    }

    virtual CtrSizeT chunk_offset() const
    {
        // The iterator's prefix in its stream: a read, not a ride.
        return Base::iter_leaf_prefix(Stream);
    }

    virtual size_t chunk_size() const {
        return size_;
    }

    virtual size_t entry_offset_in_chunk() const {
        return leaf_pos();
    }

    // The leaf's keys in their packed layout, nothing copied (nothing kept:
    // read from the leaf as it is).
    virtual DTColumnT<Key> keys() const {
        return bt::frame_detail::leaf_column(keys_struct(), Column, views_holder());
    }

    virtual bool is_before_start() const {
        return before_start_;
    }

    virtual void export_frame(FrameRequest request, FrameABI& abi) const
    {
        bt::export_frame<typename Types::ContainerTypeName, Types::DataStreams, Types::StructureStreamIdx>(
            static_cast<const Base&>(*this), request, abi);
        abi.holder = views_holder();

        // The values after the leaf of its last key: of the key's run (one
        // ride, values_chunk()), what is not in the leaf.
        if (request.tail(1) && size_ > 0)
        {
            const size_t last = static_cast<size_t>(size_) - 1;
            const uint64_t run = static_cast<uint64_t>(values_chunk(last)->size());
            auto ss = syms_struct();
            const size_t key_ss = ss.select_fw_eq(last, 0).idx;
            const uint64_t in_leaf = static_cast<uint64_t>(ss.rank_eq(ss.size(), 1) - ss.rank_eq(key_ss + 1, 1));
            abi.streams[1].tail = run - in_leaf;
        }
    }

    virtual bool is_after_end() const {
        return leaf_pos() >= size_;
    }

    virtual ChunkPtr next(CtrSizeT num = 1) const
    {
        return value_or_throw(iter_next(num));
    }

    auto iter_next(CtrSizeT num = 1) const
    {
        return Base::ctr().template ctr_skip_fw<Stream>(this, num);
    }

    // The next key, where this key's values end: in the leaf, a copy at the
    // next position; otherwise next(1).
    Expected<IterSharedPtr<MultimapKeysChunkImpl>> iter_key_end() const
    {
        if (!before_start_ && leaf_pos() + 1 < size_)
        {
            auto end = Base::ctr().make_block_iterator_state(std::type_identity<MultimapKeysChunkImpl>{});
            end->prepare_ride(*this);
            end->finish_ride(static_cast<size_t>(leaf_pos()) + 1, static_cast<size_t>(size_), false);
            end->iter_prefix_source("iter_key_end");
            return std::move(end);
        }
        return iter_next(1);
    }

    virtual ChunkPtr next_chunk() const {
        return value_or_throw(Base::ctr().ctr_next_leaf(this));
    }

    virtual ChunkPtr next_chunk_with_entries() const {
        return value_or_throw(Base::ctr().template ctr_next_leaf_in<Stream>(this));
    }

    virtual ChunkPtr prev(CtrSizeT num = 1) const
    {
        return value_or_throw(Base::ctr().template ctr_skip_bw<Stream>(this, num));
    }

    virtual ChunkPtr prev_chunk() const {
        return value_or_throw(Base::ctr().ctr_prev_leaf(this));
    }

    void reset_state() noexcept
    {
        Base::reset_state();
    }

    void finish_ride(size_t pos, size_t size, bool before_start = false)
    {
        Base::iter_set_leaf_position(pos, Stream);
        size_ = size;
        before_start_ = before_start;

        if (leaf_pos() < size_ && !before_start_) {
            view_ = keys_struct().access(0, leaf_pos());
            stamp_views();
        }
    }

    void describe(ChunkDumpMode mode, std::ostream& out) const override
    {
        println(out, "Position: {}, size: {}, before_start: {}, id::{}", leaf_pos(), size_, before_start_, Base::path().leaf()->id());
        if (mode == ChunkDumpMode::LEAF) {
            Base::ctr().ctr_dump_node(Base::path().leaf());
        }
        else if (mode == ChunkDumpMode::PATH) {
            Base::ctr().ctr_dump_path(Base::path(), 0);
        }
    }


    EmptyType prepare_next_leaf() const {
        return EmptyType {};
    }

    EmptyType prepare_prev_leaf() const {
        return EmptyType {};
    }

    void on_next_leaf(EmptyType) {
        finish_ride(0, keys_struct().size(), false);
    }

    void on_prev_leaf(EmptyType) {
        finish_ride(0, keys_struct().size(), false);
    }

    virtual void iter_reset_caches()
    {
        // The leaf may have changed under the chunk (an insert): its size
        // is read again, not kept from the ride that made the chunk.
        size_ = keys_struct().size();
        if (leaf_pos() < size_ && !before_start_) {
            view_ = keys_struct().access(0, leaf_pos());
            stamp_views();
        }
        else {
            view_ = KeyView{};
        }

    }

    virtual bool is_found(const KeyView& key) const
    {
        if (leaf_pos() < size_ && !before_start_) {
            check_views();
            return view_ == key;
        }

        return false;
    }

    virtual ValuesChunkPtr values_chunk() const {
        return values_chunk(leaf_pos());
    }

    // The values of key `idx` of the leaf: where the first one is and how
    // many there are. When the next key is in the leaf too, both are leaf
    // reads. Otherwise one ride, key_values, goes from the key to the next
    // key and counts the values on the way; the first value is then after
    // the key in its leaf, or before the next key in the ride's final leaf.
    // Only values that start in a leaf between those two take a second
    // ride, to the first value.
    virtual ValuesChunkPtr values_chunk(size_t idx) const
    {
        if (idx >= size_ || before_start_) {
            MEMORIA_MAKE_GENERIC_ERROR("Range check in MuntimapKeysChunk::values_chunk(): {} {}", idx, size_).do_throw();
        }

        auto ss = syms_struct();
        const size_t ss_size = ss.size();
        // The key and the next one by one search.
        const auto [key_sel, next_sel] = ss.select_fw_eq_pair(idx, 0);
        const size_t key_ss = key_sel.idx;
        if (key_ss >= ss_size) {
            MEMORIA_MAKE_GENERIC_ERROR("Can't select key's {} position in the structure stream", idx).do_throw();
        }

        auto ptr = Base::ctr().make_block_iterator_state(std::type_identity<ValuesChunkImplT>{});

        // The place after the key: idx + 1 keys and key_ss - idx values
        // before it (the structure stream's symbols: 0 keys, 1 values). The
        // key's values start there when they start in this leaf, so the
        // values chunk takes the positions as they are, with no select and
        // rank of the leaf's sequence.
        Position after_key{};
        after_key[Stream] = static_cast<CtrSizeT>(idx + 1);
        after_key[ValuesStream] = static_cast<CtrSizeT>(key_ss - idx);
        after_key[StructureStream] = static_cast<CtrSizeT>(key_ss + 1);

        const size_t next_ss = next_sel.idx;
        if (next_ss < ss_size)
        {
            ptr->configure(*this, after_key[ValuesStream], static_cast<CtrSizeT>(next_ss - key_ss - 1), after_key);
            return ptr;
        }

        bt::rides::Result r;
        StructureChunkPtr ss_chunk = make_ss_chunk_iter(key_ss);
        StructureChunkPtr next_key = value_or_throw(
            Base::ctr().template ctr_ride_from<bt::rides::standard::key_values>(ss_chunk.get(), key_ss, uint64_t{1}, &r));
        const CtrSizeT span_size = static_cast<CtrSizeT>(r.acc.also[0]);

        if (key_ss + 1 < ss_size || span_size == 0)
        {
            ptr->configure(*this, after_key[ValuesStream], span_size, after_key);
            return ptr;
        }

        auto final_ss = Base::ctr().leaf_dispatcher().dispatch(next_key->path().leaf(), GetStructFn<SymsPath>{});
        const CtrSizeT values_before = static_cast<CtrSizeT>(final_ss.rank_eq(r.leaf_pos, 1));
        if (values_before >= span_size)
        {
            // The values are right before the next key, at r.leaf_pos.
            Position first{};
            first[Stream] = static_cast<CtrSizeT>(r.leaf_pos) - values_before;
            first[ValuesStream] = values_before - span_size;
            first[StructureStream] = static_cast<CtrSizeT>(r.leaf_pos) - span_size;
            ptr->configure(*next_key, first[ValuesStream], span_size, first);
            return ptr;
        }

        StructureChunkPtr first_value = ss_chunk->select_fw(1, 0, SeqOpType::EQ);
        ptr->configure(*first_value, 0, span_size);
        return ptr;
    }

protected:

    StructureChunkPtr make_ss_chunk_iter(CtrSizeT ss_idx) const
    {
        auto ptr = Base::ctr().make_block_iterator_state(std::type_identity<StructureChunkImplT>{});
        ptr->configure(*this, ss_idx);
        return ptr;
    }

    template <typename StreamPath>
    struct GetStructFn {
        template <typename LeafNodeSO>
        auto treeNode(const LeafNodeSO& node) {
            return node.template substream<StreamPath>();
        }
    };

    const auto keys_struct() const {
        return Base::ctr().leaf_dispatcher().dispatch(Base::path().leaf(), GetStructFn<KeysPath>{});
    }

    const auto syms_struct() const {
        return Base::ctr().leaf_dispatcher().dispatch(Base::path().leaf(), GetStructFn<SymsPath>{});
    }
};

}
