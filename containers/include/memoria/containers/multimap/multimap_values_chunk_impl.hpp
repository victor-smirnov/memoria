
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
#include <memoria/core/tools/optional.hpp>

namespace memoria {

template <typename Types> class MultimapKeysChunkImpl;

template<typename Types>
class MultimapValuesChunkImpl:
        public Types::BlockIterState,
        public MultimapValuesChunk<
            typename Types::KeyType,
            typename Types::ValueType,
            ApiProfile<typename Types::Profile>
        >
{
    using Base = typename Types::BlockIterState;

protected:
    using Profile  = typename Types::Profile;
    using CtrSizeT = typename Types::CtrSizeT;
    using typename Base::TreePathT;

    using Key = typename Types::KeyType;
    using Value = typename Types::ValueType;

    using ValueView = DTTViewType<Value>;

    using ChunkT = MultimapValuesChunk<Key, Value, ApiProfile<Profile>>;
    using ChunkImplT = MultimapValuesChunkImpl;

    using KeysChunkT = MultimapKeysChunk<Key, Value, ApiProfile<Profile>>;
    using KeysChunkImplT = MultimapKeysChunkImpl<Types>;


    using ChunkPtr = IterSharedPtr<ChunkT>;
    using KeysChunkPtr = IterSharedPtr<KeysChunkT>;

    using ShuttleTypes = typename Types::ShuttleTypes;
    using Position = typename Types::Position;


    static constexpr size_t Stream = 1;
    static constexpr size_t Column = 0;


    using KeysPath = IntList<0, 1>;
    using ValuesPath = IntList<Stream, 1>;

    CtrSizeT leaf_pos() const { return Base::iter_leaf_position(Stream); }

    size_t size_;
    bool before_start_ {};

    CtrSizeT leaf_run_start_{};
    CtrSizeT leaf_run_size_{};

    CtrSizeT run_offset_{};
    CtrSizeT run_size_{};

    mutable Optional<ValueView> view_;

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
            view_holder_.set_view_block(values_struct().top_level(), pkd_checks::borrow_view_block);
        }
        return &view_holder_;
    }

    // The cached views of the leaf were taken now; a use of them after zones
    // of the leaf shift panics (packed_checks.hpp).
    void stamp_views() const
    {
        if constexpr (pkd_checks::Checks) {
            views_stamp_ = PkdStamp(values_struct().top_level());
        }
    }

    void check_views() const {
        views_stamp_.check("an iterator's cached view of its leaf");
    }

public:

    // At the position of another chunk (its path and its prefixes).
    void configure(const Base& at, CtrSizeT value_off, CtrSizeT run_size)
    {
        Base::iter_copy_path(at);
        size_ = values_struct().size();
        run_size_ = run_size;
        leaf_run_start_ = value_off;
        Base::iter_set_leaf_position(value_off, Stream);
        run_offset_ = 0;

        update_run_size();
    }

    // The same, with the positions in the leaf known (a value's place in the
    // leaf of `at`): no select and rank of the leaf's sequence.
    void configure(const Base& at, CtrSizeT value_off, CtrSizeT run_size, const Position& leaf_positions)
    {
        Base::iter_copy_path(at);
        size_ = values_struct().size();
        run_size_ = run_size;
        leaf_run_start_ = value_off;
        Base::iter_set_leaf_positions(leaf_positions);
        run_offset_ = 0;

        update_run_size();
    }

    void update_run_size()
    {
        CtrSizeT run_remainder = run_size_ - run_offset_;

        if (leaf_run_start_ + run_remainder <= size_) {
            leaf_run_size_ = run_remainder;
        }
        else {
            leaf_run_size_ = size_ - leaf_run_start_;
        }
    }

    virtual CtrSizeT size() const {
        return run_size_;
    }

    virtual DTRef<Value> current_value() const
    {
        if (leaf_pos() < size_ && !before_start_) {
            if (!view_) {
                init_current();
            }
            check_views();
            return make_dt_ref<Value>(views_holder(), view_.value());
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("EOF/BOF Exception: {} {}", size_, before_start_).do_throw();
        }
    }

    virtual CtrSizeT entry_offset() const {
        return run_offset_;
    }

    virtual CtrSizeT chunk_offset() const
    {

        return CtrSizeT{};
    }

    virtual size_t chunk_size() const {
        return leaf_run_size_;
    }

    virtual size_t entry_offset_in_chunk() const {
        return leaf_pos() - leaf_run_start_;
    }

    // The run's part in the leaf, in its packed layout, nothing copied.
    virtual DTColumnT<Value> values() const {
        return bt::frame_detail::leaf_column(values_struct(), Column, views_holder()).subspan(leaf_run_start_, leaf_run_size_);
    }

    virtual bool is_before_start() const {
        return before_start_;
    }

    virtual bool is_after_end() const {
        return leaf_pos() >= size_ || run_offset_ >= run_size_;
    }

    virtual ChunkPtr next(CtrSizeT num = 1) const
    {
        CtrSizeT delta;

        if (run_offset_ + num <= run_size_) {
            delta = num;
        }
        else {
            delta = run_size_ - run_offset_;
        }
        auto next_ptr = value_or_throw(Base::ctr().template ctr_skip_fw<Stream>(this, delta));

        next_ptr->run_offset_ += delta;
        next_ptr->before_start_ = false;

        if (leaf_pos() + delta >= size_) {
            next_ptr->leaf_run_start_ = 0;
        }

        next_ptr->update_run_size();

        return next_ptr;
    }


    virtual ChunkPtr prev(CtrSizeT num = 1) const
    {
        CtrSizeT delta;
        bool before_start;

        if (num <= run_offset_) {
            delta = num;
            before_start = false;
        }
        else {
            delta = run_offset_;
            before_start = true;
        }
        auto prev_ptr = value_or_throw(Base::ctr().template ctr_skip_bw<Stream>(this, delta));

        prev_ptr->run_offset_ -= delta;
        prev_ptr->before_start_ = before_start;

        return prev_ptr;
    }

    virtual ChunkPtr next_chunk() const
    {
        CtrSizeT remainder = (leaf_run_start_ + leaf_run_size_) - leaf_pos();
        return next(remainder);
    }

    virtual ChunkPtr prev_chunk() const {
        CtrSizeT prefix = leaf_pos() - leaf_run_start_;
        return prev(prefix);
    }

    void reset_state() noexcept
    {
        Base::reset_state();
        view_.reset();
    }

    void prepare_ride(const ChunkImplT& src)
    {
        Base::prepare_ride(src);
        run_size_ = src.run_size_;
        run_offset_ = src.run_offset_;
    }

    void finish_ride(size_t pos, size_t size, bool before_start)
    {
        Base::iter_set_leaf_position(pos, Stream);
        size_ = size;
        before_start_ = before_start;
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


    virtual void iter_reset_caches()
    {
        // The leaf may have changed under the chunk (an insert): its size
        // is read again, not kept from the ride that made the chunk.
        size_ = values_struct().size();
        update_run_size();
        if (leaf_pos() < size_ && !before_start_) {
            view_ = values_struct().access(0, leaf_pos());
            stamp_views();
        }
        else {
            view_.reset();
        }

    }

    virtual bool is_found(const ValueView& key) const
    {
        if (leaf_pos() < size_ && !before_start_) {
            init_current();
            return view_.value() == key;
        }

        return false;
    }

    virtual KeysChunkPtr my_key() const {
        return KeysChunkPtr{};
    }

protected:
    void init_current() const {
        view_ = values_struct().access(Column, leaf_pos());
        stamp_views();
    }


    template <typename StreamPath>
    struct GetStructFn {
        template <typename LeafNodeSO>
        auto treeNode(const LeafNodeSO& node) {
            return node.template substream<StreamPath>();
        }
    };

    const auto values_struct() const {
        return Base::ctr().leaf_dispatcher().dispatch(Base::path().leaf(), GetStructFn<ValuesPath>{});
    }};

}
