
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

#include <memoria/prototypes/bt/bt_leaf_scan.hpp>
#include <memoria/prototypes/bt/rides/standard.hpp>
#include <memoria/api/sequence/sequence_api.hpp>

#include <memoria/core/tools/arena_buffer.hpp>

namespace memoria {


template<typename Types>
class SequenceChunkImpl:
        public Types::BlockIterState,
        public SequenceChunk<Types::AlphabetSize, ApiProfile<typename Types::Profile>>
{
    using Base = typename Types::BlockIterState;
    using MyType = SequenceChunkImpl;

protected:
    using Profile = typename Types::Profile;
    using CtrSizeT = typename Types::CtrSizeT;

    static constexpr size_t AlphabetSize = Types::AlphabetSize;
    static constexpr size_t BitsPerSymbol = BitsPerSymbolConstexpr(AlphabetSize);

    using ChunkT = SequenceChunk<AlphabetSize, ApiProfile<Profile>>;
    using ChunkPtr = IterSharedPtr<ChunkT>;

    using ShuttleTypes = typename Types::ShuttleTypes;
    using Position = typename Types::Position;

    using RunT = SSRLERun<BitsPerSymbol>;
    using SymbolT = typename RunT::SymbolT;

    static constexpr size_t Stream = 0;
    static constexpr size_t Column = 0;

    using LeafPath = IntList<Stream, 1>;

    CtrSizeT leaf_pos() const { return Base::iter_leaf_position(Stream); }

    CtrSizeT size_;
    bool before_start_ {};

    mutable ArenaBuffer<RunT> runs_{};
    mutable Span<const RunT> span_{};

public:

    virtual const Span<const RunT>& runs() const
    {
        if (MMA_UNLIKELY(!runs_.size())) {
            seq_struct().iterator().read_to(runs_);
            span_ = runs_.span();
        }

        return span_;
    }

    virtual SymbolT current_symbol() const {
        if (!before_start_ && leaf_pos() < size_) {
            return seq_struct().access(leaf_pos());
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR(
                        "Range check in the Sequence chunk iterator: {} {} {}",
                        before_start_, leaf_pos(), size_
            ).do_throw();
        }
    }

    virtual CtrSizeT rank(SymbolT symbol, SeqOpType seq_op) const
    {
        if (seq_op == SeqOpType::EQ_NLT) {
            MEMORIA_MAKE_GENERIC_ERROR("Sequence rank: EQ_NLT is not a symbol class").do_throw();
        }
        auto r = value_or_throw(Base::ctr().template ctr_ride_uptree<bt::rides::standard::rank_class>(
            Base::path(), static_cast<size_t>(leaf_pos()), bt::rides::ClassTarget{0, static_cast<int>(symbol), seq_op}));
        return static_cast<CtrSizeT>(r.acc.also[0]);
    }

    virtual ChunkPtr select_fw(SymbolT symbol, CtrSizeT rank, SeqOpType seq_op) const
    {
        return value_or_throw(Base::ctr().template ctr_ride_fw_from<bt::rides::standard::select_class_fw, Stream>(
            this, bt::rides::ClassTarget{static_cast<uint64_t>(rank), static_cast<int>(symbol), seq_op}));
    }

    virtual ChunkPtr select_bw(SymbolT symbol, CtrSizeT rank, SeqOpType seq_op) const {
        return value_or_throw(Base::ctr().template ctr_ride_bw_from<bt::rides::standard::select_class_bw, Stream>(
            this, bt::rides::ClassTarget{static_cast<uint64_t>(rank), static_cast<int>(symbol), seq_op}));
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
        return value_or_throw(Base::ctr().template ctr_skip_fw<Stream>(this, num));
    }

    virtual ChunkPtr next_chunk() const {
        return value_or_throw(Base::ctr().ctr_next_leaf(this));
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
        span_ = Span<const RunT>{};
        runs_.clear();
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
        span_ = Span<const RunT>{};
        runs_.clear();
    }

    // The runs of the next `len` symbols, leaf by leaf in one leaf scan.
    // Returns what is left of `len` (more than 0 past the end).
    virtual CtrSizeT read_to(CtrSizeT len, std::vector<RunT>& sink) const
    {
        CtrSizeT total{};
        if (len) {
            value_or_throw(Base::ctr().template ctr_scan_leaves<Stream>(this, [&](const MyType& chunk) {
                chunk.read_to_(len, sink, total);
                return len ? bt::LeafScanStep::go_on() : bt::LeafScanStep::stop();
            }));
        }
        return len;
    }

private:
    void read_to_(CtrSizeT& len, std::vector<RunT>& sink, CtrSizeT& total) const
    {
        CtrSizeT limit = (leaf_pos() + len <= size_) ? len : (size_ - leaf_pos());

        auto rr = seq_struct().symbol_runs(leaf_pos(), limit);
        sink.insert(sink.end(), rr.begin(), rr.end());

        auto num = count_symbols_in(to_const_span(rr));
        total += num;

        len -= limit;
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
