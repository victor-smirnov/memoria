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

#include <memoria/api/common/ctr_api_btss.hpp>
#include <memoria/core/memory/object_pool.hpp>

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

    // Inserts `entry` into stream 0 at the iterator; splits the leaf in a half
    // when the entry does not fit.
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
            CtrSizeT split_pos = div_2(self.ctr_leaf_sizes(path.leaf())[0]);
            LOGOS_TRY_VOID(self.ctr_split_leaf(path, Position::create(0, split_pos)));

            if (split_pos <= idx) {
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

            LOGOS_TRY(auto status1, self.template ctr_try_insert_stream_entry<0>(path, idx, entry));
            if (!status1){
                return make_error(ErrorCode::INVALID_ARGUMENT, "The entry does not fit into a leaf of container {}", self.name());
            }
        }

        iter->iter_reset_caches();

        LOGOS_TRY_VOID(self.ctr_update_path(path, 0));
        iter->iter_prefix_source("an insert or update of an entry");

        return std::move(iter);
    }

    // Updates the entry at the iterator in substream SubstreamPath of stream
    // 0; splits the leaf in a half when the new entry does not fit.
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
            CtrSizeT split_pos = div_2(self.ctr_leaf_sizes(path.leaf())[0]);
            LOGOS_TRY_VOID(self.ctr_split_leaf(path, Position::create(0, split_pos)));

            if (split_pos <= idx) {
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

            LOGOS_TRY(auto status1, self.template ctr_try_update_stream_entry<SubstreamPath>(path, idx, entry));
            if (!status1){
                return make_error(ErrorCode::INVALID_ARGUMENT, "The entry does not fit into a leaf of container {}", self.name());
            }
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

        bt::CtrBatchInputProvider<MyType> streaming(self, producer, *buf.get());
        return self.ctr_insert_streaming(std::move(iter), streaming);
    }

    // Inserts the content of `input_buffer` at the iterator.
    Expected<BlockIteratorStatePtr> ctr_insert_batch(this MyType& self, BlockIteratorStatePtr&& iter, CtrInputBuffer& input_buffer)
    {
        auto producer = [](CtrInputBuffer&){
            return true;
        };

        bt::CtrBatchInputProvider<MyType> streaming(self, producer, input_buffer, false);
        return self.ctr_insert_streaming(std::move(iter), streaming);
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
