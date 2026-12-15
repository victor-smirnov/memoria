
// Copyright 2020-2025 Victor Smirnov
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
struct MEMORIA_PART(bt::Access::write) CtrWApiPart {
    using MyType = bt::WriteCtr<Ctx>;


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

    using ChunkT = typename alcmap::CtrRApiPart<Ctx>::ChunkT;
    using ChunkPtr = typename alcmap::CtrRApiPart<Ctx>::ChunkPtr;
    using LeafPath = typename alcmap::CtrRApiPart<Ctx>::LeafPath;

    using AlcMapChunkTypes = typename alcmap::CtrRApiPart<Ctx>::AlcMapChunkTypes;

    using ChunkImplT = typename alcmap::CtrRApiPart<Ctx>::ChunkImplT;
    using ChunkImplPtr = typename alcmap::CtrRApiPart<Ctx>::ChunkImplPtr;



    struct ExpandBitmapFn {
        template <typename T>
        CtrSizeT treeNode(T&& node_so, CtrSizeT size) const
        {
            auto sizes_stream  = node_so.template substream_by_idx<0>();
            auto bitmap_stream = node_so.template substream_by_idx<1>();

            CtrSizeT space = bitmap_stream.data()->available_space();

            CtrSizeT inserted;

            if (size > space) {
                inserted = space;
            }
            else {
                inserted = size;
            }

            bitmap_stream.data()->enlarge(static_cast<int32_t>(inserted));

            sizes_stream.data()->size() = bitmap_stream.data()->size();

            return inserted;
        }
    };

    CtrSizeT ctr_enlarge_leaf(this MyType& self, const TreeNodePtr& node, CtrSizeT l0_size, bool update_path = true)
    {
        return self.leaf_dispatcher().dispatch(node, ExpandBitmapFn(), l0_size);
    }

    CtrSizeT expand(this MyType& self, CtrSizeT l0_size)
    {
        return self.ctr_mutate([&]() -> Expected<CtrSizeT> {
            CtrSizeT accum{};

            if (MMA_LIKELY(l0_size > 0))
            {
                LOGOS_TRY(auto ii, self.ctr_alcmap_seek_end());

                TreePathT& path = ii->path();

                LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));
                auto inserted = self.ctr_enlarge_leaf(path.leaf().as_mutable(), l0_size);

                if (inserted > 0) {
                    LOGOS_TRY_VOID(self.ctr_update_path(path, 0));
                }

                accum += inserted;

                while (accum < l0_size)
                {
                    LOGOS_TRY(auto leaf_inserted, self.ctr_append_leaf(path, l0_size - accum));
                    accum += leaf_inserted;
                }
            }

            return accum;
        }, 2);
    }

    void shrink(this MyType& self, CtrSizeT up_to) {
        return self.ctr_mutate([&]() -> Expected<void> {

            LOGOS_TRY(auto ii_start, self.ctr_alcmap_seek(up_to));
            return self.ctr_trim_tree(ii_start->path());
        }, 2);
    }


    CtrSizeT allocate(this MyType& self, int32_t level,
            CtrSizeT required,
            ArenaBuffer<ALCMeta>& buffer) {
        auto size0 = buffer.size();
        auto total = self.find_unallocated(level, required, buffer);

        if (total >= required) {
            self.setup_bits(buffer.span(size0), true, [](){}); // mark all regions as allocated
        }

        return total;
    }





    Expected<CtrSizeT> ctr_append_leaf(this MyType& self, TreePathT& path, CtrSizeT size)
    {

        if (MMA_LIKELY(size > 0))
        {
            if (path.size() == 1) {
                LOGOS_TRY_VOID(self.ctr_create_new_root_block(path));
            }

            LOGOS_TRY(auto new_leaf, self.ctr_create_node(0, false, true));

            auto leaf_inserted   = self.ctr_enlarge_leaf(new_leaf, size);
            auto leaf_max        = self.ctr_get_node_max_keys(new_leaf.as_immutable());
            auto branch_capacity = self.ctr_get_branch_node_capacity(path[1]);

            int32_t parent_idx;
            auto branch_size = self.ctr_get_branch_node_size(path[1]);
            if (MMA_UNLIKELY(branch_capacity == 0))
            {
                LOGOS_TRY_VOID(self.ctr_split_path(path, 1, branch_size));
                LOGOS_TRY_VOID(self.ctr_expect_next_node(path, 1));

                parent_idx = 0;
            }
            else {
                parent_idx = branch_size;
            }

            LOGOS_TRY(auto status, self.ctr_insert_to_branch_node(path, 1, parent_idx, leaf_max, new_leaf->id()));
            assert_success(status);

            path[0] = new_leaf.as_immutable();
            LOGOS_TRY_VOID(self.ctr_ref_block(new_leaf));
            return leaf_inserted;
        }
        else {
            return CtrSizeT{};
        }
    }


    Expected<void> ctr_trim_tree(this MyType& self, TreePathT& start_path)
    {

        if (start_path.size() > 1)
        {
            LOGOS_TRY_VOID(self.ctr_cow_clone_path(start_path, 0));
            auto parent_idx = self.ctr_get_parent_idx(start_path, 0);
            LOGOS_TRY_VOID(self.ctr_remove_branch_nodes_at_end(start_path, 1, parent_idx + 1));
            return self.ctr_remove_redundant_root(start_path, 0);
        }

        return {};
    }

    // Calls `leaf_updater` once per leaf with the (sorted) allocations that
    // fall into it; an allocation crossing a leaf boundary is cut there.
    // Each leaf is found anew by position, so the updater (and anything run
    // between leaves) may change the tree.
    Expected<void> ctr_for_allocations(this MyType& self, Span<ALCMeta> allocations,
            const std::function<Expected<void> (ChunkImplPtr, Span<const ALCMeta>, CtrSizeT)>& leaf_updater)
    {

        ArenaBuffer<ALCMeta> buf;
        Optional<ALCMeta> rest;

        size_t start = 0;
        while (start < allocations.size() || rest)
        {
            ALCMeta first = rest ? rest.value() : allocations[start];
            LOGOS_TRY(auto ii, self.ctr_alcmap_seek(first.position()));
            if (!is_valid_chunk(ii)) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "Allocation {} is outside of the allocation map", first);
            }

            CtrSizeT leaf_base  = ii->iter_leaf_prefix(0);
            CtrSizeT leaf_limit = leaf_base + ii->chunk_size();

            buf.clear();

            auto add = [&](ALCMeta alc) -> bool {
                if (alc.position() + alc.size1() <= leaf_limit) {
                    buf.push_back(alc);
                    return true;
                }
                else {
                    // Units of the allocation's level that fit in this leaf.
                    CtrSizeT head_units = (leaf_limit - alc.position()) >> alc.level();
                    buf.push_back(alc.take(head_units));
                    rest = alc;
                    return false;
                }
            };

            bool whole = true;
            if (rest) {
                ALCMeta alc = rest.value();
                rest = Optional<ALCMeta>{};
                whole = add(alc);
            }

            while (whole && start < allocations.size() && allocations[start].position() < leaf_limit) {
                whole = add(allocations[start]);
                start++;
            }

            LOGOS_TRY_VOID(leaf_updater(ii, buf.span(), leaf_base));
        }

        return {};
    }

    void setup_bits(this MyType& self, Span<ALCMeta> allocations,
            bool set_bits,
            const OnLeafListener& on_leaf)
    {
        return self.ctr_mutate([&]() -> Expected<void> {

            std::sort(allocations.begin(), allocations.end());

            if (allocations.size() > 0)
            {
                LOGOS_TRY_VOID(self.ctr_for_allocations(allocations, [&](ChunkImplPtr ii, Span<const ALCMeta> leaf_alc, CtrSizeT leaf_base) -> Expected<void> {
                    LOGOS_TRY_VOID(self.store().with_no_reentry_expected(self.name(), [&]() -> Expected<void> {
                        LOGOS_TRY_VOID(ii->iter_clone_path());
                        return ii->iter_populate_leaf(leaf_alc, set_bits, leaf_base);
                    }));

                    self.ctr_reentry_point(on_leaf);
                    return {};
                }));
            }

            return {};
        });
    }




    void touch_bits(this MyType& self, Span<ALCMeta> allocations, const OnLeafListener& on_leaf)
    {
        return self.ctr_mutate([&]() -> Expected<void> {
            LOGOS_TRY_VOID(self.ctr_for_allocations(allocations, [&](ChunkImplPtr ii, Span<const ALCMeta>, CtrSizeT) -> Expected<void> {
                LOGOS_TRY_VOID(self.store().with_no_reentry_expected(self.name(), [&]() -> Expected<void> {
                    return ii->iter_clone_path();
                }));
                self.ctr_reentry_point(on_leaf);
                return {};
            }));

            return {};
        });
    }

    CtrSizeT mark_allocated(this MyType& self, const ALCMeta& alc) {
        return self.mark_allocated(alc.position(), alc.level(), alc.size_at_level());
    }


    CtrSizeT mark_allocated(this MyType& self, CtrSizeT pos, int32_t level, CtrSizeT size)
    {
        return self.ctr_mutate([&]() -> Expected<CtrSizeT> {
            LOGOS_TRY(auto ii, self.ctr_alcmap_seek(pos));
            return self.ctr_setup_bits(std::move(ii), level, size, true);
        });
    }

    CtrSizeT mark_unallocated(this MyType& self, CtrSizeT pos, int32_t level, CtrSizeT size)
    {
        return self.ctr_mutate([&]() -> Expected<CtrSizeT> {
            LOGOS_TRY(auto ii, self.ctr_alcmap_seek(pos));
            return self.ctr_setup_bits(std::move(ii), level, size, false);
        });
    }

    struct PopulateAllocationPoolFn {

        template <typename CtrT, typename NodeT>
        bool treeNode(LeafNodeSO<CtrT, NodeT>& node_so, CtrSizeT base, AllocationPoolT& pool, size_t level)
        {
            auto ss = node_so.template substream<IntList<0, 1>>();
            return ss.populate_allocation_pool(base, pool, level);
        }
    };


    // Moves free blocks of the level, and of the levels above it, from the
    // allocation map into the pool, one leaf at a time, until the pool has
    // no room for another extent of the level.
    //
    // Updating a leaf copies its path (copy-on-write), and those copies are
    // allocated from the pool. So a leaf is updated only while the pool
    // holds at least 'leaf_update_cost' L0 blocks. Smaller extents are not
    // returned to the map here: that is an update with its own cost, which
    // the caller budgets (see AllocationPool::drain()). A pool with a refill
    // target stops the refill when it is reached.
    bool populate_allocation_pool(this MyType& self, AllocationPoolT& pool, int32_t level, CtrSizeT leaf_update_cost)
    {
        return self.ctr_mutate([&]() -> Expected<bool> {
            const bt::rides::Level lvl{static_cast<uint32_t>(level)};
            LOGOS_TRY(auto ii, self.ctr_alcmap_select0(lvl, bt::rides::Rank{0}));

            uint64_t cnt = 0;
            while (
                is_valid_chunk(ii) &&
                pool.has_room(level) &&
                !pool.refill_done() &&
                pool.level0_total() >= static_cast<uint64_t>(leaf_update_cost)
            )
            {
                CtrSizeT base = ii->iter_leaf_prefix(0);
                LOGOS_TRY_VOID(self.ctr_cow_clone_path(ii->path(), 0));

                bool updated = self.leaf_dispatcher().dispatch(
                            ii->path().leaf().as_mutable(),
                            PopulateAllocationPoolFn(),
                            base,
                            pool,
                            level
                );

                if (!updated) {
                    break;
                }

                cnt++;
                LOGOS_TRY_VOID(self.ctr_update_path(ii->path(), 0));

                LOGOS_TRY(ii, ii->iter_next_chunk());
                if (is_valid_chunk(ii)) {
                    LOGOS_TRY(ii, ii->iter_select_fw(lvl, bt::rides::Rank{0}));
                }
            }

            return cnt > 0;
        });
    }


    struct SetClearBitsFn {
        template <typename T>
        CtrSizeT treeNode(T&& node_so, size_t start, size_t level, CtrSizeT size, bool set_bits) const
        {
            auto bitmap = node_so.template substream_by_idx<1>();
            size_t bm_size = bitmap.data()->size(level);
            size_t limit = (start + size) < bm_size ? (start + size) : bm_size;

            if (set_bits) {
                bitmap.data()->set_bits(level, start, limit - start);
            }
            else {
                bitmap.data()->clear_bits(level, start, limit - start);
            }

            bitmap.data()->reindex();

            return CtrSizeT(limit - start);
        }
    };

    // Sets or clears `size` units of `level` from the iterator's position,
    // leaf by leaf in one leaf scan; each leaf's path is cloned and updated.
    Expected<CtrSizeT> ctr_setup_bits(this MyType& self, ChunkImplPtr&& iter, size_t level, CtrSizeT size, bool set_bits)
    {
        size_t local_pos = iter->iter_leaf_position() >> level;
        CtrSizeT accum{};
        if (size <= 0) {
            return accum;
        }

        LOGOS_TRY_VOID(self.template ctr_scan_leaves<0>(iter.get(), [&](auto& chunk) -> Expected<bt::LeafScanStep> {
            LOGOS_TRY_VOID(self.ctr_cow_clone_path(chunk.path(), 0));
            auto processed = self.leaf_dispatcher().dispatch(chunk.path().leaf(), SetClearBitsFn(), local_pos, level, size - accum, set_bits);
            accum += processed;
            LOGOS_TRY_VOID(self.ctr_update_path(chunk.path(), 0));

            local_pos = 0;
            return accum < size ? bt::LeafScanStep::go_on() : bt::LeafScanStep::stop();
        }));

        return accum;
    }



};

// A new leaf's size stream holds the size of its bitmap.
template <typename Ctx>
struct MEMORIA_PART(bt::Access::write, bt::When::always, true) LeafLayoutPart: bt::LeafLayoutPart<Ctx> {
    using MyType = bt::WriteCtr<Ctx>;
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;

    // A leaf's bitmap grows by whole branches of bits (ValuesPerBranch): a
    // leaf holds one at least, or expand() would append empty leaves for
    // ever (ctr_leaf_entry_space()).
    static size_t ctr_leaf_min_streams_space()
    {
        using Bitmap = PkdAllocationMap<PkdAllocationMapTypes>;
        return PackedAllocatable::round_up_bytes(::memoria::StreamSize::compute_block_size(0))
            + PackedAllocatable::round_up_bytes(Bitmap::block_size(Bitmap::ValuesPerBranch));
    }

    struct LayoutLeafNodeFn {
        template <typename T>
        void treeNode(T&& node_so) const
        {
            node_so.layout();

            auto sizes_stream  = node_so.template substream_by_idx<0>();
            auto bitmap_stream = node_so.template substream_by_idx<1>();

            sizes_stream.data()->size() = bitmap_stream.data()->size();
        }
    };

    void ctr_layout_leaf_node(this const MyType& self, const TreeNodePtr& node)
    {
        return self.leaf_dispatcher().dispatch(node, LayoutLeafNodeFn());
    }
};

} // namespace alcmap


}

namespace memoria::alcmap {

// The write functions of ICtrApi<AllocationMap>, forwarded to the parts that implement them.
template <typename Ctx, typename Base>
struct WriteApi: Base {
    using Api       = ICtrApi<typename Ctx::name, ApiProfile<typename Ctx::profile>>;
    using CtrSizeT  = typename Api::CtrSizeT;
    using ChunkPtr  = typename Api::ChunkPtr;
    using ALCMeta   = typename Api::ALCMeta;
    using OnLeafListener = typename Api::OnLeafListener;

    CtrSizeT expand(CtrSizeT blocks) override {
        return this->adapted().alcmap::CtrWApiPart<Ctx>::expand(blocks);
    }

    void shrink(CtrSizeT size) override {
        return this->adapted().alcmap::CtrWApiPart<Ctx>::shrink(size);
    }

    CtrSizeT allocate(int32_t level, CtrSizeT required, ArenaBuffer<ALCMeta>& buffer) override {
        return this->adapted().alcmap::CtrWApiPart<Ctx>::allocate(level, required, buffer);
    }

    void setup_bits(Span<ALCMeta> allocations, bool set_bits, const OnLeafListener& listener) override {
        return this->adapted().alcmap::CtrWApiPart<Ctx>::setup_bits(allocations, set_bits, listener);
    }

    void touch_bits(Span<ALCMeta> allocations, const OnLeafListener& listener) override {
        return this->adapted().alcmap::CtrWApiPart<Ctx>::touch_bits(allocations, listener);
    }

    CtrSizeT mark_allocated(CtrSizeT pos, int32_t level, CtrSizeT size) override {
        return this->adapted().alcmap::CtrWApiPart<Ctx>::mark_allocated(pos, level, size);
    }

    CtrSizeT mark_allocated(const ALCMeta& allocation) override {
        return this->adapted().alcmap::CtrWApiPart<Ctx>::mark_allocated(allocation);
    }

    CtrSizeT mark_unallocated(CtrSizeT pos, int32_t level, CtrSizeT size) override {
        return this->adapted().alcmap::CtrWApiPart<Ctx>::mark_unallocated(pos, level, size);
    }

    bool populate_allocation_pool(AllocationPool<ApiProfile<typename Ctx::profile>, Api::LEVELS>& pool, int32_t level, CtrSizeT leaf_update_cost) override {
        return this->adapted().alcmap::CtrWApiPart<Ctx>::populate_allocation_pool(pool, level, leaf_update_cost);
    }
};

}
