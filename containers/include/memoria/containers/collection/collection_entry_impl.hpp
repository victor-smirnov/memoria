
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

#include <memoria/api/collection/collection_api.hpp>



#include <memoria/core/tools/arena_buffer.hpp>
#include <memoria/prototypes/bt/bt_frame_export.hpp>


namespace memoria {

template<typename Types>
class CollectionChunkImpl:
        public Types::BlockIterState,
        public CollectionChunk<typename Types::CollectionKeyType, ApiProfile<typename Types::Profile>>
{
    using Base = typename Types::BlockIterState;

protected:
    using Profile = typename Types::Profile;
    using CtrSizeT = typename Types::CtrSizeT;

    using Key = typename Types::CollectionKeyType;

    using KeyView = DTTViewType<Key>;

    using EntryT = CollectionChunk<Key, ApiProfile<Profile>>;
    using EntryIterSharedPtr = IterSharedPtr<EntryT>;
    using ShuttleTypes = typename Types::ShuttleTypes;
    using Position = typename Types::Position;

    static constexpr size_t Stream = 0;
    static constexpr size_t Column = 0;

    using LeafPath = IntList<Stream, 1>;

    CtrSizeT leaf_pos() const { return Base::iter_leaf_position(Stream); }

    size_t size_;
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
    }

    virtual bool is_after_end() const {
        return leaf_pos() >= size_;
    }

    virtual EntryIterSharedPtr next(CtrSizeT num = 1) const
    {
        return value_or_throw(Base::ctr().template ctr_skip_fw<Stream>(this, num));
    }

    virtual EntryIterSharedPtr next_chunk() const {
        return value_or_throw(Base::ctr().ctr_next_leaf(this));
    }

    virtual EntryIterSharedPtr prev(CtrSizeT num = 1) const
    {
        return value_or_throw(Base::ctr().template ctr_skip_bw<Stream>(this, num));
    }

    virtual EntryIterSharedPtr prev_chunk() const {
        return value_or_throw(Base::ctr().ctr_prev_leaf(this));
    }

    void reset_state() noexcept
    {
        Base::reset_state();
    }

    void finish_ride(size_t pos, size_t size, bool before_start)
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

protected:
    struct GetStructFn {
        template <typename LeafNodeSO>
        auto treeNode(const LeafNodeSO& node) {
            return node.template substream<LeafPath>();
        }
    };

    const auto keys_struct() const {
        return Base::ctr().leaf_dispatcher().dispatch(Base::path().leaf(), GetStructFn{});
    }
};

}
