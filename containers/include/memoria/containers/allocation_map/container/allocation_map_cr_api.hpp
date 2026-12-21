
// Copyright 2020 Victor Smirnov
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


#include <memoria/prototypes/bt/bt_leaf_scan.hpp>
#include <memoria/prototypes/bt/rides/standard.hpp>
#include <memoria/containers/allocation_map/allocation_map_names.hpp>
#include <memoria/containers/allocation_map/allocation_map_tools.hpp>
#include <memoria/containers/allocation_map/allocation_map_api_impl.hpp>


#include <memoria/containers/allocation_map/allocation_map_chunk_impl.hpp>


#include <memoria/api/allocation_map/allocation_map_api.hpp>

#include <memoria/prototypes/bt/nodes/branch_node_so.hpp>
#include <memoria/prototypes/bt/nodes/leaf_node_so.hpp>

#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>
#include <memoria/core/memory/memory.hpp>

#include <memoria/core/tools/optional.hpp>


#include <memoria/store/swmr/common/allocation_pool.hpp>

#include <vector>

namespace memoria {

namespace alcmap {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) CtrRApiPart {
    using MyType = bt::ReadCtr<Ctx>;


    using ContainerTypeName = typename Ctx::name;
    using BranchNodeExtData = typename Ctx::nodes::BranchNodeExtData;
    using LeafNodeExtData = typename Ctx::nodes::LeafNodeExtData;
    using Profile = typename Ctx::profile;
    using ApiProfileT = ApiProfile<typename Ctx::profile>;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreePathT = typename Ctx::nodes::TreePathT;
    using Position = typename Ctx::layout::Position;
    using OnLeafListener = typename ICtrApi<AllocationMap, ApiProfile<typename Ctx::profile>>::OnLeafListener;
    using ShuttleTypes = bt::ShuttleTypes<Ctx>;

    static constexpr int32_t LEVELS = ICtrApi<AllocationMap, ApiProfile<typename Ctx::profile>>::LEVELS;

    using ALCMeta           = AllocationMetadata<ApiProfileT>;
    using AllocationPoolT   = AllocationPool<ApiProfileT, LEVELS>;

    using ChunkT = AllocationMapChunk<ApiProfile<Profile>>;
    using ChunkPtr = IterSharedPtr<ChunkT>;
    using LeafPath = IntList<0, 1>;

    struct AlcMapChunkTypes: bt::ChunkTypes<Ctx> {
    };

    using ChunkImplT = AllocationMapChunkImpl<AlcMapChunkTypes>;
    using ChunkImplPtr = IterSharedPtr<ChunkImplT>;



    void configure_types(this MyType& self, const ContainerTypeName& type_name,
        BranchNodeExtData& branch_node_ext_data,
        LeafNodeExtData& leaf_node_ext_data)  {

    }

    Expected<ChunkImplPtr> ctr_alcmap_seek(this const MyType& self, CtrSizeT pos)
    {
        return self.template ctr_ride_root<bt::rides::standard::seek>(std::type_identity<ChunkImplT>{}, static_cast<uint64_t>(pos));
    }

    ChunkPtr seek(this const MyType& self, CtrSizeT pos) {
        return value_or_throw(self.ctr_alcmap_seek(pos));
    }

    // The free unit number `rank` (from 0) of a level. Typed: item 1 found
    // this call with the level and the rank swapped, which does not compile
    // now.
    Expected<ChunkImplPtr> ctr_alcmap_select0(this const MyType& self, bt::rides::Level level, bt::rides::Rank rank)
    {
        return self.template ctr_ride_root<bt::rides::standard::select_free>(
            std::type_identity<ChunkImplT>{},
            bt::rides::ClassTarget{static_cast<uint64_t>(rank.value()), static_cast<int>(level.value()), SeqOpType::EQ});
    }

    Expected<ChunkImplPtr> ctr_alcmap_seek_end(this const MyType& self)
    {
        LOGOS_TRY(auto size, self.ctr_size());
        return self.ctr_alcmap_seek(size);
    }



    CtrSizeT rank(this const MyType& self, size_t level, CtrSizeT pos)
    {
        return value_or_throw([&]() -> Expected<CtrSizeT> {
            LOGOS_TRY(auto ii, self.ctr_alcmap_seek(pos));
            return static_cast<CtrSizeT>(ii->iter_rank(bt::rides::Level{static_cast<uint32_t>(level)}).value());
        }());
    }

    // The leaves the (sorted) allocations touch: one leaf scan from the
    // first one, skipping (a ride from the scan's position, not from the
    // root) to the next allocation that starts in a later leaf.
    CtrSizeT count_leaves(this const MyType& self, Span<const ALCMeta> allocations)
    {
        return value_or_throw([&]() -> Expected<CtrSizeT> {
            CtrSizeT leaves = 0;
            if (allocations.size() == 0) {
                return leaves;
            }

            const CtrSizeT first = allocations[0].position();
            LOGOS_TRY(auto ii, self.ctr_alcmap_seek(first));
            if (!is_valid_chunk(ii) || ii->is_after_end()) {
                MEMORIA_MAKE_GENERIC_ERROR("Position {} is out of the allocation map range", first).do_throw();
            }

            size_t idx = 0;
            CtrSizeT pos = first;
            LOGOS_TRY(bool done, self.template ctr_scan_leaves<0>(ii.get(), [&](const auto& chunk) {
                const CtrSizeT leaf_limit = chunk.iter_leaf_prefix(0) + chunk.chunk_size();
                leaves++;

                while (idx < allocations.size() && allocations[idx].limit() <= leaf_limit) {
                    idx++;
                }
                if (idx == allocations.size()) {
                    return bt::LeafScanStep::stop();
                }

                // Either the next allocation starts in a later leaf, or the
                // current one continues past this leaf.
                pos = std::max(leaf_limit, static_cast<CtrSizeT>(allocations[idx].position()));
                return pos == leaf_limit ? bt::LeafScanStep::go_on()
                                         : bt::LeafScanStep::skip_to(static_cast<uint64_t>(pos));
            }));
            if (!done) {
                MEMORIA_MAKE_GENERIC_ERROR("Position {} is out of the allocation map range", pos).do_throw();
            }

            return leaves;
        }());
    }

    // A run of `len` units of a level from level-0 position `pos`, as
    // allocations of at most ALC_SIZE_MAX - 1 units each.
    static void push_pieces(ArenaBuffer<ALCMeta>& buffer, bt::rides::StreamPos<0> pos, bt::rides::UnitCount len)
    {
        using namespace bt::rides;
        const UnitCount max_units{static_cast<CoordValue>(ALCMeta::ALC_SIZE_MAX - 1), len.level};
        while (len.value() > 0) {
            const UnitCount n = len < max_units ? len : max_units;
            buffer.push_back(ALCMeta::from_ln(static_cast<CtrSizeT>(pos.value()), static_cast<CtrSizeT>(n.value()),
                                              static_cast<int32_t>(len.level.value())));
            pos = pos + level0(n);
            len -= n;
        }
    }

    // The free units of the level in order, run by run, until `required` are
    // found. Counted and selected in units of the level (typed: item 1 found
    // both done at level 0).
    CtrSizeT find_unallocated(this MyType& self, int32_t level,
        CtrSizeT required,
        ArenaBuffer<ALCMeta>& buffer)
    {
        return value_or_throw([&]() -> Expected<CtrSizeT> {
            using namespace bt::rides;
            const Level lvl{static_cast<uint32_t>(level)};
            const UnitCount wanted{static_cast<CoordValue>(required), lvl};

            LOGOS_TRY(auto ii, self.ctr_alcmap_select0(lvl, Rank{0}));

            UnitCount sum{0, lvl};
            while (is_valid_chunk(ii))
            {
                const StreamPos<0> pos = ii->iter_level0_pos();
                UnitCount len;
                LOGOS_TRY(auto count, ii->iter_count_fw(lvl));
                std::tie(len, ii) = std::move(count);

                if (sum + len < wanted)
                {
                    self.push_pieces(buffer, pos, len);
                    LOGOS_TRY(ii, ii->iter_select_fw(lvl, Rank{0}));
                    sum += len;
                }
                else {
                    const UnitCount remainder = wanted - sum;
                    self.push_pieces(buffer, pos, remainder);
                    sum += remainder;
                    break;
                }
            }

            return static_cast<CtrSizeT>(sum.value());
        }());
    }


    struct ScanUnallocatedFn {
        template <typename T>
        void treeNode(T&& node_so, ArenaBuffer<ALCMeta>& arena, CtrSizeT offset) const
        {
            auto bitmap_stream_so = node_so.template substream_by_idx<1>();
            const auto bitmaps = bitmap_stream_so.data();

            for (int32_t lvl = LEVELS - 1; lvl >= 0; lvl--)
            {
                ALCMeta meta;
                int32_t size = bitmaps->size(lvl);
                int32_t rank = bitmaps->sum(lvl);

                if (rank > 0) {
                    // There are unallocated blocks, scan the bitmap for them.
                    for (int32_t c = 0; c < size; c++)
                    {
                        bool upper_size_is_occupied = true;
                        if (lvl < LEVELS - 1) {
                            upper_size_is_occupied = bitmaps->get_bit(lvl + 1, c / 2);
                        }

                        if (upper_size_is_occupied && !bitmaps->get_bit(lvl, c))
                        {
                            if (!meta.size_at_level()) {
                                meta = ALCMeta::from_ln((c << lvl) + offset, 1, lvl);
                            }
                            else if (meta.fits(1)) {
                                meta.enlarge1(1);
                            }
                            else {
                                arena.push_back(meta);
                                meta = ALCMeta::from_ln((c << lvl) + offset, 1, lvl);
                            }
                        }
                        else if (meta.size_at_level()) {
                            arena.push_back(meta);
                            meta = ALCMeta();
                        }
                    }

                    if (meta.size_at_level()) {
                        arena.push_back(meta);
                    }
                }
            }
        }
    };


    void scan(this const MyType& self, const std::function<bool (Span<ALCMeta>)>& fn)
    {
        return value_or_throw([&]() -> Expected<void> {

            const bt::rides::Level level{0};
            LOGOS_TRY(auto iter, self.ctr_alcmap_select0(level, bt::rides::Rank{0}));

            ArenaBuffer<ALCMeta> arena;

            while (is_valid_chunk(iter))
            {
                // The leaf's first bit; the iterator is at its first free one.
                CtrSizeT offset = iter->iter_leaf_prefix(0);

                arena.clear();
                self.leaf_dispatcher().dispatch(
                            iter->path().leaf(),
                            ScanUnallocatedFn(),
                            arena,
                            offset
                );

                if (arena.size()) {
                    if (!fn(arena.span())) {
                        return {};
                    }
                }


                LOGOS_TRY(iter, iter->iter_next_chunk());

                if (is_valid_chunk(iter)) {
                    LOGOS_TRY(iter, iter->iter_select_fw(level, bt::rides::Rank{0}));
                }
                else {
                    break;
                }
            }

            return {};
        }());
    }



    struct UnallocatedFn {
        template <typename CtrT, typename BranchNode>
        CtrSizeT treeNode(const BranchNodeSO<CtrT, BranchNode>& node_so, int32_t level)
        {
            auto ss = node_so.template substream<IntList<0, 1>>();
            return ss.sum(level);
        }

        template <typename CtrT, typename BranchNode>
        void treeNode(const BranchNodeSO<CtrT, BranchNode>& node_so, Span<CtrSizeT>& ranks)
        {
            auto ss = node_so.template substream<IntList<0, 1>>();

            for (int32_t ll = 0; ll < LEVELS; ll++) {
                ranks[ll] = ss.sum(ll);
            }
        }

        template <typename CtrT, typename BranchNode>
        CtrSizeT treeNode(const LeafNodeSO<CtrT, BranchNode>& node_so, int32_t level)
        {
            auto ss = node_so.template substream<IntList<0, 1>>();
            return ss.sum(level);
        }

        template <typename CtrT, typename BranchNode>
        void treeNode(const LeafNodeSO<CtrT, BranchNode>& node_so, Span<CtrSizeT>& ranks)
        {
            auto ss = node_so.template substream<IntList<0, 1>>();

            for (int32_t ll = 0; ll < LEVELS; ll++) {
                ranks[ll] = ss.sum(ll);
            }
        }
    };

    CtrSizeT unallocated_at(this const MyType& self, int32_t level)
    {
        return value_or_throw([&]() -> Expected<CtrSizeT> {
            LOGOS_TRY(auto root_node, self.ctr_get_root_node());
            return self.node_dispatcher().dispatch(root_node, UnallocatedFn(), level);
        }());
    }

    void unallocated(this const MyType& self, Span<CtrSizeT> ranks)
    {
        return value_or_throw([&]() -> Expected<void> {
            LOGOS_TRY(auto root_node, self.ctr_get_root_node());
            self.node_dispatcher().dispatch(root_node, UnallocatedFn(), ranks);
            return {};
        }());
    }

    Optional<AllocationMapEntryStatus> get_allocation_status(this const MyType& self, int32_t level, CtrSizeT position)
    {
        return value_or_throw([&]() -> Expected<Optional<AllocationMapEntryStatus>> {

            LOGOS_TRY(auto ii, self.ctr_alcmap_seek(position));

            if (is_valid_chunk(ii))
            {
                auto bit_status = ii->iter_get_bit(level);
                AllocationMapEntryStatus status = static_cast<AllocationMapEntryStatus>(bit_status);
                return status;
            }

            return Optional<AllocationMapEntryStatus>{};
        }());
    }


    bool check_allocated(this const MyType& self, const ALCMeta& meta)
    {
        for (CtrSizeT c = 0; c < meta.size_at_level(); c++) {
            auto status = self.get_allocation_status(meta.level(), meta.position() + (c << meta.level()));
            if ((!status) || status.value() == AllocationMapEntryStatus::FREE) {
                return false;
            }
        }

        return true;
    }




    class CompareHelper: public AllocationMapCompareHelper<ApiProfileT> {
        ChunkPtr my_ii_;
        ChunkPtr other_ii_;

        int32_t my_idx_{};
        int32_t other_idx_{};
        int32_t level_{};

        int32_t my_bit_{};
        int32_t other_bit_{};

        CtrSizeT my_base_{};
        CtrSizeT other_base_{};

    public:
        CompareHelper(
                ChunkPtr my_ii,
                ChunkPtr other_ii
        ): my_ii_(my_ii), other_ii_(other_ii)
        {}


        AnyID my_id() const {return my_ii_->leaf_id();}
        AnyID other_id() const {return other_ii_->leaf_id();}

        int32_t my_idx() const {return my_idx_;}
        int32_t other_idx() const {return other_idx_;}
        int32_t level() const {return level_;}

        int32_t my_bit() const {return my_bit_;}
        int32_t other_bit() const {return other_bit_;}

        CtrSizeT my_base() const {
            return my_base_;
        }

        CtrSizeT other_base() const {
            return other_base_;
        }

        void dump_my_leaf() {my_ii_->dump();}
        void dump_other_leaf() {other_ii_->dump();}

        void set_my_idx(int32_t v) {
            my_idx_ = v;
        }

        void set_other_idx(int32_t v) {
            other_idx_ = v;
        }

        void set_level(int32_t v) {
            level_ = v;
        }

        void set_my_bit(int32_t v) {
            my_bit_ = v;
        }

        void set_other_bit(int32_t v) {
            other_bit_ = v;
        }

        void add_to_my_base(CtrSizeT v) {
            my_base_ += v;
        }

        void add_to_other_base(CtrSizeT v) {
            other_base_ += v;
        }
    };


    CtrSizeT compare_with(this const MyType& self, CtrSharedPtr<ICtrApi<AllocationMap, ApiProfileT>> other,
        const std::function<bool (AllocationMapCompareHelper<ApiProfileT>&)>& consumer) {
        auto my_ii = self.seek(0);
        auto other_ii = other->seek(0);

        CompareHelper helper(my_ii, other_ii);

        CtrSizeT mismatches = 0;

        int32_t my_pos = 0;
        int32_t other_pos = 0;

        while (is_valid_chunk(my_ii))
        {
            auto my_bitmap = my_ii->bitmap();
            auto other_bitmap = other_ii->bitmap();

            int32_t my_limit = my_bitmap->size();
            int32_t other_limit = other_bitmap->size();

            auto fn = [&](int32_t my_idx, int32_t other_idx, int32_t level, int32_t my_value, int32_t other_value) {                
                mismatches++;

                helper.set_my_idx(my_idx);
                helper.set_other_idx(other_idx);
                helper.set_level(level);

                helper.set_my_bit(my_value);
                helper.set_other_bit(other_value);

                return consumer(helper);
            };

            if (my_limit - my_pos <= other_limit - other_pos)
            {
                int32_t size = my_limit - my_pos;
                bool do_continue = my_bitmap->compare_with(other_bitmap, my_pos, other_pos, size, fn);

                if (!do_continue) {
                    break;
                }

                other_pos += size;

                my_ii = my_ii->next_chunk();

                if (!is_valid_chunk(my_ii)) {
                    break;
                }

                my_pos = 0;
                helper.add_to_my_base(my_limit);
            }
            else {
                int32_t size = other_limit - other_pos;
                bool do_continue = my_bitmap->compare_with(other_bitmap, my_pos, other_pos, size, fn);

                if (!do_continue) {
                    break;
                }

                my_pos += size;

                other_ii = other_ii->next_chunk();

                if (!is_valid_chunk(other_ii)) {
                    break;
                }

                other_pos = 0;
                helper.add_to_other_base(other_limit);
            }
        }

        return mismatches;
    }

    void dump(this const MyType& self, ChunkDumpMode mode = ChunkDumpMode::LEAF, std::ostream& out = std::cout) {

        auto ii = self.iterator();
        while (is_valid_chunk(ii)) {
            ii->dump(mode, out);
            ii = ii->next_chunk();
        }
    }
};

} // namespace alcmap


}

namespace memoria::alcmap {

// The read functions of ICtrApi<AllocationMap>, forwarded to the parts that implement them.
template <typename Ctx, typename Base>
struct ReadApi: Base {
    using Api       = ICtrApi<typename Ctx::name, ApiProfile<typename Ctx::profile>>;
    using CtrSizeT  = typename Api::CtrSizeT;
    using ChunkPtr  = typename Api::ChunkPtr;
    using ALCMeta   = typename Api::ALCMeta;
    using OnLeafListener = typename Api::OnLeafListener;

    CtrSizeT size() const override {
        return this->adapted().bt::FindPart<Ctx>::size();
    }

    ChunkPtr seek(CtrSizeT position) const override {
        return this->adapted().alcmap::CtrRApiPart<Ctx>::seek(position);
    }

    Optional<AllocationMapEntryStatus> get_allocation_status(int32_t level, CtrSizeT position) const override {
        return this->adapted().alcmap::CtrRApiPart<Ctx>::get_allocation_status(level, position);
    }

    bool check_allocated(const ALCMeta& meta) const override {
        return this->adapted().alcmap::CtrRApiPart<Ctx>::check_allocated(meta);
    }

    CtrSizeT rank(size_t level, CtrSizeT pos) const override {
        return this->adapted().alcmap::CtrRApiPart<Ctx>::rank(level, pos);
    }

    CtrSizeT count_leaves(Span<const ALCMeta> allocations) const override {
        return this->adapted().alcmap::CtrRApiPart<Ctx>::count_leaves(allocations);
    }

    CtrSizeT find_unallocated(int32_t level, CtrSizeT required, ArenaBuffer<ALCMeta>& buffer) override {
        return this->adapted().alcmap::CtrRApiPart<Ctx>::find_unallocated(level, required, buffer);
    }

    void scan(const std::function<bool (Span<ALCMeta>)>& fn) const override {
        return this->adapted().alcmap::CtrRApiPart<Ctx>::scan(fn);
    }

    CtrSizeT unallocated_at(int32_t level) const override {
        return this->adapted().alcmap::CtrRApiPart<Ctx>::unallocated_at(level);
    }

    void unallocated(Span<CtrSizeT> ranks) const override {
        return this->adapted().alcmap::CtrRApiPart<Ctx>::unallocated(ranks);
    }

    CtrSizeT compare_with(CtrSharedPtr<Api> other, const std::function<bool (AllocationMapCompareHelper<ApiProfile<typename Ctx::profile>>&)>& consumer) const override {
        return this->adapted().alcmap::CtrRApiPart<Ctx>::compare_with(other, consumer);
    }

    void describe(ChunkDumpMode mode, std::ostream& out) const override {
        return this->adapted().alcmap::CtrRApiPart<Ctx>::dump(mode, out);
    }
};

}
