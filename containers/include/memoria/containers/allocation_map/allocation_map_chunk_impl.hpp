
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

#include <memoria/prototypes/bt/rides/standard.hpp>
#include <memoria/api/allocation_map/allocation_map_api.hpp>
#include <memoria/core/tools/arena_buffer.hpp>


namespace memoria {


template<typename Types>
class AllocationMapChunkImpl final:
        public Types::BlockIterState,
        public AllocationMapChunk<ApiProfile<typename Types::Profile>>
{
    using Base = typename Types::BlockIterState;
    using MyType = AllocationMapChunkImpl;
    using ChunkImpl = AllocationMapChunkImpl;

protected:
    using Profile = typename Types::Profile;
    using CtrSizeT = typename Types::CtrSizeT;

    using ChunkT = AllocationMapChunk<ApiProfile<Profile>>;
    using ChunkPtr = IterSharedPtr<ChunkT>;
    using ChunkImplPtr = IterSharedPtr<ChunkImpl>;

    using ShuttleTypes = typename Types::ShuttleTypes;
    using Position = typename Types::Position;

    using ApiProfileT = ApiProfile<Profile>;
    using AllocationMetadataT = AllocationMetadata<ApiProfileT>;

    static constexpr size_t Stream = 0;

    using LeafPath = IntList<Stream, 1>;

public:
    CtrSizeT leaf_pos() const { return Base::iter_leaf_position(Stream); }

protected:

    CtrSizeT size_;
    bool before_start_ {};

public:


    // The container API keeps raw integers; the ride paths below are typed
    // (bt/rides/coords.hpp).
    virtual CtrSizeT rank(size_t level) const {
        return iter_rank(bt::rides::Level{static_cast<uint32_t>(level)}).value();
    }

    // The free units of the level before the iterator's position.
    bt::rides::Rank iter_rank(bt::rides::Level level) const
    {
        // The units before the unit of the position: the ride counts the
        // units that start before a position, so it runs at the first bit of
        // the position's unit (in this leaf: leaves start at unit
        // boundaries, which the clamp keeps to).
        const uint64_t mask = (uint64_t{1} << level.value()) - 1;
        const uint64_t into_unit = static_cast<uint64_t>(entry_offset()) & mask;
        const uint64_t lp = static_cast<uint64_t>(leaf_pos());
        const size_t at = static_cast<size_t>(lp > into_unit ? lp - into_unit : 0);
        auto r = value_or_throw(Base::ctr().template ctr_ride_uptree<bt::rides::standard::rank_free>(
            Base::path(), at, bt::rides::ClassTarget{0, static_cast<int>(level.value()), SeqOpType::EQ}));
        return bt::rides::Rank{static_cast<bt::rides::CoordValue>(r.acc.also[0])};
    }

    virtual ChunkPtr select_fw(size_t level, CtrSizeT rank) const {
        return value_or_throw(iter_select_fw(bt::rides::Level{static_cast<uint32_t>(level)}, bt::rides::Rank{rank}));
    }

    // The free unit number `rank` of the level from the iterator's unit on.
    auto iter_select_fw(bt::rides::Level level, bt::rides::Rank rank) const
    {
        return Base::ctr().template ctr_ride_fw_from<bt::rides::standard::select_free_fw, Stream>(
            this, bt::rides::ClassTarget{static_cast<uint64_t>(rank.value()), static_cast<int>(level.value()), SeqOpType::EQ});
    }


    virtual std::tuple<CtrSizeT, ChunkPtr> count_fw() const
    {
        bt::rides::UnitCount cnt;
        ChunkImplPtr next;
        std::tie(cnt, next) = value_or_throw(iter_count_fw(bt::rides::Level{0}));
        return std::tuple<CtrSizeT, ChunkPtr>{cnt.value(), next};
    }

    // The run of free units of the level from the iterator's unit: its
    // length in units of the level, and the iterator after it.
    Expected<std::tuple<bt::rides::UnitCount, ChunkImplPtr>> iter_count_fw(bt::rides::Level level) const
    {
        bt::rides::Result r;
        const bt::rides::ClassTarget target{0, static_cast<int>(level.value()), SeqOpType::EQ};
        auto ride = [&]() {
            return Base::ctr().template ctr_ride_fw_from<bt::rides::standard::count_free_run, Stream>(this, target, &r);
        };
        LOGOS_TRY(auto tgt, ride());
        return std::tuple<bt::rides::UnitCount, ChunkImplPtr>{
            bt::rides::UnitCount{static_cast<bt::rides::CoordValue>(tgt ? r.acc.guide[0] : 0), level},
            tgt
        };
    }

    // The iterator's level-0 position.
    bt::rides::StreamPos<0> iter_level0_pos() const {
        return bt::rides::StreamPos<0>{static_cast<bt::rides::CoordValue>(entry_offset())};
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


    virtual bool is_before_start() const {
        return before_start_;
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

    virtual ChunkPtr next_chunk() const {
        return value_or_throw(Base::ctr().ctr_next_leaf(this));
    }

    auto iter_next_chunk() const {
        return Base::ctr().ctr_next_leaf(this);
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

    EmptyType prepare_next_leaf() const {
        return EmptyType {};
    }

    EmptyType prepare_prev_leaf() const {
        return EmptyType {};
    }

    void on_next_leaf(EmptyType) {
        finish_ride(0, seq_struct().size(), false);
    }

    void on_prev_leaf(EmptyType) {
        finish_ride(0, seq_struct().size(), false);
    }

    virtual void iter_reset_caches()
    {
        // The leaf may have changed under the chunk (an insert): its size
        // is read again, not kept from the ride that made the chunk.
        size_ = seq_struct().size();
    }


    Expected<void> iter_clone_path()
    {
        LOGOS_TRY_VOID(Base::ctr().writable_cow_clone_path(Base::path(), 0));

        return {};
    }


    struct GetBitsFn {
        template <typename T>
        size_t treeNode(T&& node_so, int32_t level, int32_t pos) const noexcept
        {
            auto bitmap = node_so.template substream_by_idx<1>();
            size_t bm_size = bitmap.data()->size(level);
            (void)bm_size;
            MEMORIA_ASSERT(pos, <, bm_size);
            MEMORIA_ASSERT(pos, >=, 0);

            return bitmap.data()->get_bit(level, pos);
        }
    };

    size_t iter_get_bit(int32_t level) const
    {
        return Base::ctr().leaf_dispatcher().dispatch(Base::path().leaf(), GetBitsFn(), level, leaf_pos() >> level);
    }


    struct PopulateLeafFn {
        template <typename T>
        void treeNode(T&& node_so, Span<const AllocationMetadataT> leaf_allocations, bool set_bits, CtrSizeT base) const
        {
            auto bitmap = node_so.template substream<IntList<0, 1>>();

            if (set_bits) {
                for (auto alc: leaf_allocations) {
                    int32_t pos = (alc.position() - base) >> alc.level();
                    bitmap.set_bits(alc.level(), pos, alc.size_at_level());
                }
            }
            else {
                constexpr size_t Levels = std::remove_pointer_t<decltype(bitmap)>::LEVELS;
                bool levels[Levels]{false,};

                for (auto alc: leaf_allocations) {
                    int32_t pos = (alc.position() - base) >> alc.level();
                    bitmap.clear_bits_opt(alc.level(), pos, alc.size_at_level());
                    levels[alc.level()] = true;
                }

                for (size_t ll = 0; ll < Levels; ll++) {
                    if (levels[ll]) {
                        bitmap.rebuild_bitmaps(ll);
                    }
                }
            }

            return bitmap.reindex(false);
        }
    };

    Expected<void> iter_populate_leaf(Span<const AllocationMetadataT> leaf_allocations, bool set_bits, CtrSizeT leaf_base)
    {
        Base::ctr().leaf_dispatcher().dispatch(Base::path().leaf(), PopulateLeafFn(), leaf_allocations, set_bits, leaf_base);
        LOGOS_TRY_VOID(Base::ctr().writable_update_path(Base::path(), 0));

        return {};
    }

    virtual CtrSizeT level0_pos() const {
        return entry_offset();
    }

    virtual CtrSizeT leaf_size() const {
        return size_;
    }

    // The leaf's bitmap, to read while the chunk is not moved and its leaf not
    // updated.
    virtual const PkdAllocationMap<PkdAllocationMapTypes>* bitmap() const {
        return seq_struct().data().raw();
    }


    virtual AnyID leaf_id() const {
        return AnyID::wrap(Base::path().leaf()->id());
    }

    virtual size_t current_bit(size_t level) const {
        size_t idx = leaf_pos() >> level;
        return seq_struct().data()->get_bit(level, idx);
    }

protected:
    struct GetStructFn {
        template <typename LeafNodeSO>
        auto treeNode(const LeafNodeSO& node) {
            return node.template substream<LeafPath>();
        }
    };

    const auto seq_struct() const {
        return Base::ctr().leaf_dispatcher().dispatch(Base::path().leaf(), GetStructFn{});
    }
};

}
