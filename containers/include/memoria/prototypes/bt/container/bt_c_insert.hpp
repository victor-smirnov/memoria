// Copyright 2011-2025 Victor Smirnov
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

#include <memoria/prototypes/bt/tools/bt_tools.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/bt_batch_input.hpp>
#include <memoria/prototypes/bt/bt_structure_chunk.hpp>

#include <memoria/api/common/ctr_api_btss.hpp>
#include <memoria/core/memory/object_pool.hpp>

#include <exception>

namespace memoria::bt {

// Insertion at an iterator: one entry (a single data stream), or a batch
// from the container's input buffer (any number of streams).
template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) InsertPart {
    using MyType = bt::WriteCtr<Ctx>;

    using Position = typename Ctx::layout::Position;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;

    using BlockIteratorStatePtr = IterSharedPtr<bt::BlockIterState<Ctx>>;

    using CtrInputBuffer = typename ICtrApiTypes<typename Ctx::name, typename Ctx::profile>::CtrInputBuffer;

    static constexpr bool HasStructureStream = Ctx::layout::HasStructureStream;

    // Splits the iterator's leaf at `split_pos` and moves the iterator (its
    // position idx in the leaf) to the half the position is in now: the
    // right one when split_pos < idx, or split_pos == idx and not
    // `stay_left`.
    Expected<void> ctr_split_leaf_at_iter(this MyType& self, BlockIteratorStatePtr& iter,
        CtrSizeT split_pos, CtrSizeT& idx, bool stay_left)
    {
        auto& path = iter->path();
        LOGOS_TRY_VOID(self.ctr_split_leaf(path, Position::create(0, split_pos)));

        if (split_pos < idx || (split_pos == idx && !stay_left)) {
            // To the right half: the left half is before the leaf now.
            const bool carry = iter->iter_prefix_valid();
            Position p = carry ? iter->iter_leaf_prefix() : Position{};
            Position left = self.ctr_leaf_sizes(path.leaf());
            LOGOS_TRY(auto has_next, self.ctr_get_next_node(path, 0));
            assert_success(has_next);
            idx -= split_pos;
            if (carry) {
                p += left;
                iter->iter_set_leaf_prefix(p);
            }
        }

        // The iterator stays at the entry (it was set at the split
        // position, which is the entry only by chance).
        iter->iter_set_leaf_position(idx);
        return {};
    }

    // Makes room for an entry at the iterator, after `try_entry` (an insert
    // or an update there) has failed, and tries again after each step:
    //  1. the leaf is split in a half (the room for ordinary entries), when
    //     it has two entries at least; a root leaf of fewer is made an
    //     ordinary leaf (of a new root), which has more room;
    //  2. at the entry: it is at the start of a leaf, alone with what follows
    //     it (an update: also split after it, alone in its leaf);
    //  3. an insert: before the entry, an empty leaf for it alone.
    // An entry that does not fit even then does not fit an empty leaf: the
    // container refuses such ones before a mutation (Map), it is an error.
    template <typename TryFn>
    Expected<void> ctr_make_room_for_entry(this MyType& self, BlockIteratorStatePtr& iter, bool update,
        TryFn&& try_entry)
    {
        auto& path = iter->path();
        CtrSizeT idx = iter->iter_leaf_position();

        // A half of one entry is none: no empty leaf stays in the tree.
        bool done = false;
        CtrSizeT size0 = self.ctr_leaf_sizes(path.leaf())[0];
        if (size0 > 1) {
            LOGOS_TRY_VOID(self.ctr_split_leaf_at_iter(iter, div_2(size0), idx, false));
            LOGOS_TRY(done, try_entry(idx));
        }
        else if (path.leaf()->is_root()) {
            // A root leaf has less room (the container's metadata): it
            // becomes an ordinary leaf of a new root.
            LOGOS_TRY_VOID(self.ctr_create_new_root_block(path));
            LOGOS_TRY(done, try_entry(idx));
        }

        if (!done && idx > 0) {
            LOGOS_TRY_VOID(self.ctr_split_leaf_at_iter(iter, idx, idx, false));
            LOGOS_TRY(done, try_entry(idx));
        }

        if (!done)
        {
            CtrSizeT size = self.ctr_leaf_sizes(path.leaf())[0];
            if (update) {
                if (size > 1) {
                    LOGOS_TRY_VOID(self.ctr_split_leaf_at_iter(iter, 1, idx, true));
                    LOGOS_TRY(done, try_entry(idx));
                }
            }
            else if (size > 0) {
                LOGOS_TRY_VOID(self.ctr_split_leaf_at_iter(iter, 0, idx, true));
                LOGOS_TRY(done, try_entry(idx));
            }
        }

        if (!done) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "The entry does not fit into a leaf of container {}", self.name());
        }

        return {};
    }

    // Inserts `entry` into stream 0 at the iterator; makes room when the
    // entry does not fit (ctr_make_room_for_entry()).
    template <typename Entry>
    Expected<BlockIteratorStatePtr> ctr_insert_entry(this MyType& self, BlockIteratorStatePtr&& iter,
        const Entry& entry)
    {
        static_assert(!HasStructureStream, "ctr_insert_entry: one entry needs a single data stream");

        auto& path = iter->path();

        CtrSizeT idx = iter->iter_leaf_position();

        LOGOS_TRY(auto status0, self.template ctr_try_insert_stream_entry<0>(path, idx, entry));

        if (!status0)
        {
            LOGOS_TRY_VOID(self.ctr_make_room_for_entry(iter, false, [&](CtrSizeT at) {
                return self.template ctr_try_insert_stream_entry<0>(path, at, entry);
            }));
        }

        iter->iter_reset_caches();

        LOGOS_TRY_VOID(self.ctr_update_path(path, 0));
        iter->iter_prefix_source("an insert or update of an entry");

        return std::move(iter);
    }

    // Updates the entry at the iterator in substream SubstreamPath of stream
    // 0; makes room when the new entry does not fit
    // (ctr_make_room_for_entry()).
    template <typename SubstreamPath, typename Entry>
    Expected<BlockIteratorStatePtr> ctr_update_entry2(this MyType& self, BlockIteratorStatePtr&& iter,
        const Entry& entry)
    {
        static_assert(!HasStructureStream, "ctr_update_entry2: one entry needs a single data stream");

        auto& path = iter->path();

        CtrSizeT idx = iter->iter_leaf_position();
        LOGOS_TRY(auto status0, self.template ctr_try_update_stream_entry<SubstreamPath>(path, idx, entry));

        if (!status0)
        {
            LOGOS_TRY_VOID(self.ctr_make_room_for_entry(iter, true, [&](CtrSizeT at) {
                return self.template ctr_try_update_stream_entry<SubstreamPath>(path, at, entry);
            }));
        }

        iter->iter_reset_caches();

        LOGOS_TRY_VOID(self.ctr_update_path(path, 0));
        iter->iter_prefix_source("an insert or update of an entry");

        return std::move(iter);
    }

    // Inserts what `producer` writes into a pooled input buffer, at the
    // iterator. The iterator ends after the inserted data.
    Expected<BlockIteratorStatePtr> ctr_insert_batch(this MyType& self, BlockIteratorStatePtr&& iter,
            CtrBatchInputFn<CtrInputBuffer> producer)
    {
        auto buf = get_reusable_shared_instance<CtrInputBuffer>(self.store().object_pools());

        // The container tells the buffer what it takes (the key type of
        // Writ keys), before the producer runs.
        if constexpr (requires { self.ctr_prepare_batch_input(*buf.get()); }) {
            LOGOS_TRY_VOID(self.ctr_prepare_batch_input(*buf.get()));
        }

        // Where the batch goes, by position in stream 0 (BTSS) or in the
        // structure stream (BTFL: a batch may have no element of stream 0):
        // the part inserted before an error of the producer is removed from
        // there, by positions (the batch's keys may be out of order, and a
        // search would not find them).
        constexpr bool FL = Ctx::layout::HasStructureStream;
        constexpr size_t PosStream = FL ? static_cast<size_t>(Ctx::layout::StructureStreamIdx) : 0;
        const auto start = static_cast<uint64_t>(iter->iter_global_position(PosStream));

        bt::CtrBatchInputProvider<MyType> streaming(self, producer, *buf.get());
        LOGOS_TRY(auto end, self.ctr_insert_streaming(std::move(iter), streaming));
        const uint64_t consumed = FL ? streaming.consumed_elements() : streaming.consumed();

        // The iterator ends after the inserted entries.
        MEMORIA_ASSERT(static_cast<uint64_t>(end->iter_global_position(PosStream)), ==, start + consumed);

        if (MMA_UNLIKELY(static_cast<bool>(streaming.producer_error()))) {
            if constexpr (FL) {
                LOGOS_TRY_VOID(self.ctr_remove_ss_positions(start, consumed));
            }
            else {
                LOGOS_TRY_VOID(self.ctr_remove_positions(start, consumed));
            }
            // The tree is as before the batch: the error leaves as an
            // exception, past ctr_mutate(), and the snapshot stays usable.
            std::rethrow_exception(streaming.producer_error());
        }

        return std::move(end);
    }

    // Removes `size` entries of stream 0 from position `start` (in a BTFL
    // container, keys with their values), by positions: the part of a batch
    // inserted before its producer failed, say.
    Expected<void> ctr_remove_positions(this MyType& self, uint64_t start, uint64_t size)
    {
        if (size == 0) {
            return {};
        }

        // The container's own seek by position in stream 0: its chunk sets
        // the positions of every stream.
        using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
        auto seek = [&](uint64_t pos) {
            if constexpr (requires { self.ctr_seek_key(CtrSizeT{}); }) {
                return self.ctr_seek_key(static_cast<CtrSizeT>(pos));
            }
            else {
                return self.ctr_seek_entry(static_cast<CtrSizeT>(pos));
            }
        };

        LOGOS_TRY(auto from, seek(start));
        LOGOS_TRY(auto to, seek(start + size));
        LOGOS_TRY_VOID(self.ctr_remove_range(std::move(from), std::move(to)));
        return {};
    }

    // Removes `size` elements of the structure stream of a BTFL container
    // from position `start`, whatever data streams they are of, by
    // positions.
    Expected<void> ctr_remove_ss_positions(this MyType& self, uint64_t start, uint64_t size)
        requires Ctx::layout::HasStructureStream
    {
        if (size == 0) {
            return {};
        }

        static constexpr rides::Ride seek_ss = rides::ride({
            .name  = "seek_ss",
            .start = rides::from_root,
            .guide = rides::gt(rides::size(rides::stream(static_cast<int>(Ctx::layout::StructureStreamIdx)))),
        });
        using ChunkT = bt::StructureChunkImpl<bt::ChunkTypes<Ctx>>;

        LOGOS_TRY(auto from, self.template ctr_ride_root<seek_ss>(std::type_identity<ChunkT>{}, start));
        LOGOS_TRY(auto to, self.template ctr_ride_root<seek_ss>(std::type_identity<ChunkT>{}, start + size));
        LOGOS_TRY_VOID(self.ctr_remove_range(std::move(from), std::move(to)));
        return {};
    }

    // Inserts the content of `input_buffer` at the iterator.
    Expected<BlockIteratorStatePtr> ctr_insert_batch(this MyType& self, BlockIteratorStatePtr&& iter, CtrInputBuffer& input_buffer)
    {
        // A filled buffer: checked that it was filled for this container.
        if constexpr (requires { self.ctr_check_batch_input(input_buffer); }) {
            LOGOS_TRY_VOID(self.ctr_check_batch_input(input_buffer));
        }

        auto producer = [](CtrInputBuffer&){
            return true;
        };

        bt::CtrBatchInputProvider<MyType> streaming(self, producer, input_buffer, false);
        LOGOS_TRY(auto end, self.ctr_insert_streaming(std::move(iter), streaming));
        // A buffer whose structure is refused inserts nothing.
        if (MMA_UNLIKELY(static_cast<bool>(streaming.producer_error()))) {
            std::rethrow_exception(streaming.producer_error());
        }
        return std::move(end);
    }

    Expected<BlockIteratorStatePtr> ctr_insert_streaming(this MyType& self, BlockIteratorStatePtr&& iter,
            bt::CtrBatchInputProvider<MyType>& streaming)
    {
        Position pos = iter->iter_leaf_positions();

        LOGOS_TRY_VOID(self.ctr_insert_provided_data(iter->path(), pos, streaming));

        // An insert that fills a leaf to its end (a split, then the rest)
        // ends at the end of that leaf; the entry after the inserted ones is
        // the first of the next leaf, so the iterator goes there.
        {
            constexpr size_t Last = HasStructureStream ? static_cast<size_t>(Ctx::layout::StructureStreamIdx) : 0;
            Position sizes = self.ctr_leaf_sizes(iter->path().leaf());
            if (pos[Last] >= sizes[Last]) {
                auto next = iter->path();
                LOGOS_TRY(auto has_next, self.ctr_get_next_node(next, 0));
                if (has_next) {
                    iter->path() = next;
                    pos = Position{};
                }
            }
        }

        // The insert may end in another leaf, after leaves it created: the
        // prefixes are computed again, by one uptree ride.
        iter->iter_set_leaf_positions(pos);
        iter->iter_set_leaf_prefix(iter->iter_uptree_prefix());
        iter->iter_prefix_source("a batch insert");
        iter->iter_reset_caches();

        return std::move(iter);
    }
};

}
