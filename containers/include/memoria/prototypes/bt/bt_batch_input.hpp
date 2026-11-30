// Copyright 2016-2025 Victor Smirnov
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

// The batch input of a container: fills leaves from the container's input
// buffer (CtrInputBuffer of the container's API) for ctr_insert_provided_data.
// The buffer holds one substream buffer per leaf struct of every data stream
// and, with two or more data streams, the symbol sequence that interleaves
// them; the structure stream of a leaf is filled from that sequence.

#pragma once

#include <memoria/core/types.hpp>

#include <memoria/core/packed/tools/packed_dispatcher.hpp>
#include <memoria/core/packed/misc/packed_sized_struct.hpp>

#include <memoria/prototypes/bt/nodes/leaf_node.hpp>
#include <memoria/prototypes/bt/nodes/branch_node.hpp>

#include <memoria/prototypes/bt/tools/bt_tools_batch_input.hpp>
#include <memoria/api/common/ctr_input_btss.hpp>

#include <memoria/core/tools/static_array.hpp>

namespace memoria::bt {

// Positions are counted per data stream (DataPositions); a leaf position
// (Position) has the structure stream's position after them when the layout
// has one. With a single data stream the two are the same and the buffer has
// no symbol sequence: the rank of n buffered entries is n.
template <typename CtrT>
class CtrBatchInputProvider: public CtrBatchInputProviderBase<CtrT> {
    using Layout = typename CtrT::Context::layout;

    static constexpr bool HasStructureStream    = Layout::HasStructureStream;
    static constexpr int32_t Streams            = static_cast<int32_t>(Layout::Streams);
    static constexpr int32_t DataStreams        = Layout::DataStreams;
    static constexpr int32_t StructureStreamIdx = Layout::StructureStreamIdx;

    // A leaf that has less free space than this part of its client area is
    // full. The values are those of the two old prototypes; the shapes of
    // the trees the tests build depend on them.
    static constexpr double FreeSpaceThreshold = HasStructureStream ? 0.1 : 0.05;

public:
    using TreeNodePtr       = typename CtrT::Context::nodes::TreeNodePtr;
    using CtrSizeT          = ProfileCtrSizeT<typename CtrT::Context::profile>;
    using Position          = typename Layout::Position;
    using DataPositions     = core::StaticVector<uint64_t, DataStreams>;

    using CtrInputBuffer    = typename ICtrApiTypes<typename CtrT::Context::name, typename CtrT::Context::profile>::CtrInputBuffer;

private:
    DataPositions start_{};
    DataPositions size_{};

    bool finished_{false};

    CtrT& ctr_;

    CtrBatchInputFn<CtrInputBuffer> producer_{};
    CtrInputBuffer& input_buffer_;
    bool reset_buffer_;

public:
    CtrBatchInputProvider(
            CtrT& ctr,
            CtrBatchInputFn<CtrInputBuffer> producer,
            CtrInputBuffer& input_buffer,
            bool reset_buffer = true
    ):
        ctr_(ctr), producer_(producer), input_buffer_(input_buffer),
        reset_buffer_(reset_buffer)
    {}

    CtrT& ctr() {return ctr_;}

    virtual bool hasData()
    {
        if (start_.sum() < size_.sum()) {
            return true;
        }
        else {
            return populate_buffer();
        }
    }

    virtual Position fill(const TreeNodePtr& leaf, const Position& start)
    {
        if constexpr (Layout::LeafDataLength == LeafDataLengthType::FIXED) {
            return fill_fixed(leaf, start);
        }
        else {
            return fill_variable(leaf, start);
        }
    }

private:
    DataPositions buffer_size() const {
        return size_ - start_;
    }

    // The sizes per data stream of the next `idx` buffered entries of the
    // structure (of the next `idx` entries with one data stream).
    DataPositions rank(uint64_t idx) const
    {
        DataPositions rnk;
        if constexpr (HasStructureStream) {
            input_buffer_.symbols().rank_to(start_.sum() + idx, rnk.span());
            return rnk - start_;
        }
        else {
            rnk[0] = idx;
            return rnk;
        }
    }

    bool populate_buffer()
    {
        if (start_.sum() < size_.sum())
        {
            return true;
        }
        else if (!finished_)
        {
            do_populate_iobuffer();

            if (finished_)
            {
                return start_.sum() < size_.sum();
            }
            else {
                return true;
            }
        }
        else {
            return false;
        }
    }

    void do_populate_iobuffer()
    {
        start_.clear();
        size_.clear();

        if (reset_buffer_) {
            clear_ctr_batch_input(input_buffer_);
        }

        finished_ = producer_(input_buffer_);

        reindex_ctr_batch_input(input_buffer_);

        if constexpr (HasStructureStream) {
            const auto& seq = input_buffer_.symbols();
            seq.rank_to(seq.size(), size_.span());
        }
        else {
            size_[0] = ctr_batch_input_size_btss(input_buffer_);
        }
    }

    static DataPositions to_data_positions(const Position& pos)
    {
        DataPositions dp;
        for (int32_t c = 0; c < DataStreams; c++) {
            dp[c] = pos[c];
        }
        return dp;
    }

    // The leaf position of data positions `data_pos` that start at leaf
    // position `ctr_start`, data position `start`.
    static Position to_ctr_positions(const Position& ctr_start, const DataPositions& start, const DataPositions& data_pos)
    {
        Position pos;
        for (int32_t c = 0; c < DataStreams; c++) {
            pos[c] = data_pos[c];
        }

        if constexpr (HasStructureStream) {
            pos[StructureStreamIdx] = ctr_start[StructureStreamIdx] + data_pos.sum() - start.sum();
        }

        return pos;
    }

    // The leaf position of data positions alone: the structure stream at the
    // sum of the data streams (the buffer's own positions).
    static Position to_position(const DataPositions& data_pos)
    {
        Position pos;
        for (int32_t c = 0; c < DataStreams; c++) {
            pos[c] = data_pos[c];
        }

        if constexpr (HasStructureStream) {
            pos[StructureStreamIdx] = data_pos.sum();
        }

        return pos;
    }

    // Fixed-size leaf structs (one data stream): the leaf says how many
    // entries it can take.
    Position fill_fixed(const TreeNodePtr& leaf, const Position& from)
    {
        static_assert(DataStreams == 1, "fixed-size leaves have one data stream");

        Position pos = from;

        while(true)
        {
            auto buffer_sizes = buffer_size()[0];

            if (buffer_sizes == 0)
            {
                if (!populate_buffer())
                {
                    return pos;
                }
                else {
                    buffer_sizes = buffer_size()[0];
                }
            }

            auto capacity = find_capacity(leaf, buffer_sizes);

            if (capacity > 0)
            {
                DataPositions at = to_data_positions(pos);
                DataPositions size = rank(capacity);

                commit_insert_buffer(leaf, at, size);
                start_ += size;

                pos[0] += capacity;

                if (buffer_size()[0] > 0)
                {
                    return pos;
                }
            }
            else {
                return pos;
            }
        }
    }

    size_t find_capacity(const TreeNodePtr& leaf, size_t size)
    {
        auto capacity = ctr_.ctr_get_leaf_node_capacity(leaf.as_immutable());
        return capacity > size ? size : capacity;
    }

    // Variable-size leaf structs: try the whole buffer, then halves of it,
    // while the leaf has free space.
    Position fill_variable(const TreeNodePtr& leaf, const Position& start)
    {
        DataPositions data_start = to_data_positions(start);
        DataPositions pos        = data_start;

        while(true)
        {
            if (!hasData()) {
                break;
            }

            auto inserted = insert_buffer(leaf, pos, buffer_size());

            if (inserted.sum() > 0)
            {
                pos += inserted;

                if (!has_free_space(leaf))
                {
                    break;
                }
            }
            else {
                break;
            }
        }

        return to_ctr_positions(start, data_start, pos);
    }

    DataPositions insert_buffer(const TreeNodePtr& leaf, DataPositions at, const DataPositions& size)
    {
        if (try_insert_buffer(leaf, at, size))
        {
            start_ += size;
            return size;
        }
        else {
            auto imax = size.sum();
            decltype(imax) imin  = 0;
            decltype(imax) start = 0;

            DataPositions tmp = at;

            while (imax > imin && has_free_space(leaf))
            {
                if (imax - 1 != imin)
                {
                    auto mid = imin + ((imax - imin) / 2);

                    auto sizes = rank(mid - start);

                    if (try_insert_buffer(leaf, at, sizes))
                    {
                        imin = mid + 1;

                        start = mid;
                        at += sizes;
                        start_ += sizes;
                    }
                    else {
                        imax = mid - 1;
                    }
                }
                else {
                    auto sizes = rank(1);

                    if (try_insert_buffer(leaf, at, sizes))
                    {
                        start += 1;
                        at += sizes;
                        start_ += sizes;
                    }

                    break;
                }
            }

            return at - tmp;
        }
    }

    struct PrepareInsertBuffersFn
    {
        PkdUpdateStatus status{PkdUpdateStatus::SUCCESS};

        template <
                size_t StreamIdx, size_t AllocatorIdx, size_t Idx, size_t StreamsStartIdx,
                typename StreamObj, typename UpdateState
        >
        void stream(
                StreamObj&& stream,
                PackedAllocator*,
                SizeTList<StreamsStartIdx>,
                const Position& at,
                const Position& starts,
                const Position& sizes,
                const CtrInputBuffer& input_buffer,
                UpdateState& update_state
        )
        {
            if (is_success(status))
            {
                if constexpr (StreamIdx < DataStreams) {
                    status = stream.prepare_insert_io_substream(
                        at[StreamIdx],
                        get_ctr_batch_input_substream<StreamIdx, Idx>(input_buffer),
                        starts[StreamIdx],
                        sizes[StreamIdx],
                        std::get<AllocatorIdx - StreamsStartIdx>(update_state)
                    );
                }
                else {
                    status = stream.prepare_insert_io_substream(
                        at[StreamIdx],
                        input_buffer.symbols(),
                        starts[StreamIdx],
                        sizes[StreamIdx],
                        std::get<AllocatorIdx - StreamsStartIdx>(update_state)
                    );
                }
            }
        }

        // StreamSize takes any number of entries.
        template <
                size_t StreamIdx, size_t AllocatorIdx, size_t Idx, size_t StreamsStartIdx,
                typename ExtData, typename PkdStruct, typename UpdateState
        >
        void stream(
                PackedSizedStructSO<ExtData, PkdStruct>&,
                PackedAllocator*,
                SizeTList<StreamsStartIdx>,
                const Position&,
                const Position&,
                const Position&,
                const CtrInputBuffer&,
                UpdateState&)
        {
            static_assert(StreamIdx < Streams, "");
        }

        template <typename LCtrT, typename NodeT, typename... Args>
        void treeNode(LeafNodeSO<LCtrT, NodeT>& leaf, Args&&... args)
        {
            constexpr size_t StreamsStartIdx = NodeT::StreamsStart;
            return leaf.processSubstreamGroups(
                        *this,
                        leaf.allocator(),
                        SizeTList<StreamsStartIdx>{},
                        std::forward<Args>(args)...
            );
        }
    };


    struct CommitInsertBuffersFn
    {
        template <
                size_t StreamIdx, size_t AllocatorIdx, size_t Idx, size_t StreamsStartIdx,
                typename StreamObj, typename UpdateState
        >
        void stream(
                StreamObj&& stream,
                PackedAllocator*,
                SizeTList<StreamsStartIdx>,
                const Position& at,
                const Position& starts,
                const Position& sizes,
                const CtrInputBuffer& input_buffer,
                UpdateState& update_state
        )
        {
            if constexpr (StreamIdx < DataStreams) {
                stream.commit_insert_io_substream(
                    at[StreamIdx],
                    get_ctr_batch_input_substream<StreamIdx, Idx>(input_buffer),
                    starts[StreamIdx],
                    sizes[StreamIdx],
                    std::get<AllocatorIdx - StreamsStartIdx>(update_state)
                );
            }
            else {
                stream.commit_insert_io_substream(
                    at[StreamIdx],
                    input_buffer.symbols(),
                    starts[StreamIdx],
                    sizes[StreamIdx],
                    std::get<AllocatorIdx - StreamsStartIdx>(update_state)
                );
            }
        }

        template <
                size_t StreamIdx, size_t AllocatorIdx, size_t Idx, size_t StreamsStartIdx,
                typename ExtData, typename PkdStruct, typename UpdateState
        >
        void stream(
                PackedSizedStructSO<ExtData, PkdStruct>& stream,
                PackedAllocator*,
                SizeTList<StreamsStartIdx>,
                const Position& at,
                const Position&,
                const Position& sizes,
                const CtrInputBuffer&,
                UpdateState&)
        {
            static_assert(StreamIdx < Streams, "");
            return stream.insert_space(at[StreamIdx], sizes[StreamIdx]);
        }

        template <typename LCtrT, typename NodeT, typename... Args>
        void treeNode(LeafNodeSO<LCtrT, NodeT>& leaf, Args&&... args)
        {
            constexpr size_t StreamsStartIdx = NodeT::StreamsStart;
            return leaf.processSubstreamGroups(
                  *this,
                  leaf.allocator(),
                  SizeTList<StreamsStartIdx>{},
                  std::forward<Args>(args)...
            );
        }
    };

    bool try_insert_buffer(const TreeNodePtr& leaf, const DataPositions& at, const DataPositions& size)
    {
        auto update_state = ctr().template ctr_make_leaf_update_state<IntList<>>(leaf.as_immutable());

        PrepareInsertBuffersFn fn1;
        ctr().leaf_dispatcher().dispatch(
                    leaf, fn1,
                    to_position(at), to_position(start_), to_position(size),
                    input_buffer_, update_state
        );

        if (is_success(fn1.status))
        {
            commit_insert_buffer(leaf, at, size, update_state);
            return true;
        }

        return false;
    }

    template <typename UpdateState>
    void commit_insert_buffer(const TreeNodePtr& leaf, const DataPositions& at, const DataPositions& size, UpdateState& update_state)
    {
        CommitInsertBuffersFn fn2;
        ctr().leaf_dispatcher().dispatch(
                    leaf, fn2,
                    to_position(at), to_position(start_), to_position(size),
                    input_buffer_, update_state
        );
    }

    void commit_insert_buffer(const TreeNodePtr& leaf, const DataPositions& at, const DataPositions& size)
    {
        auto update_state = ctr().template ctr_make_leaf_update_state<IntList<>>(leaf.as_immutable());
        commit_insert_buffer(leaf, at, size, update_state);
    }

    static float free_space_part(const TreeNodePtr& node)
    {
        float client_area = node->allocator()->client_area();
        float free_space = node->allocator()->free_space();

        return free_space / client_area;
    }

    static bool has_free_space(const TreeNodePtr& node) {
        return free_space_part(node) > FreeSpaceThreshold;
    }
};

}
