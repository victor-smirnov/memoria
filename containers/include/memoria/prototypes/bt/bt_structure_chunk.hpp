// Copyright 2022-2025 Victor Smirnov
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

#include <memoria/core/packed/sseq/packed_ssrle_seq.hpp>

namespace memoria::bt {

// A position in the structure stream of a layout that has one: the symbol
// sequence that interleaves the data streams. Multimap's chunks use it to
// go from a key to its values.
template<typename Types>
class StructureChunkImpl: public Types::BlockIterState {
    using Base = typename Types::BlockIterState;

protected:
    using CtrSizeT = typename Types::CtrSizeT;
    using ShuttleTypes = typename Types::ShuttleTypes;
    using TreePathT = typename Types::TreePathT;

    static constexpr size_t Stream = Types::StructureStreamIdx;
    using LeafPath = IntList<Stream, 1>;

    // One symbol per data stream.
    static constexpr size_t AlphabetSize  = Types::DataStreams;
    static constexpr size_t BitsPerSymbol = BitsPerSymbolConstexpr(AlphabetSize);

    using ChunkT    = StructureChunkImpl;
    using ChunkPtr  = IterSharedPtr<ChunkT>;
    using SymbolT   = typename SSRLERun<BitsPerSymbol>::SymbolT;

    CtrSizeT size_{};
    bool before_start_{};

    CtrSizeT leaf_pos() const { return Base::iter_leaf_position(Stream); }

public:
    StructureChunkImpl() {}

    // At the position of another chunk (its path and its prefixes).
    void configure(const Base& at, CtrSizeT ss_position)
    {
        Base::iter_copy_path(at);
        size_ = seq_struct().size();

        Base::iter_set_leaf_position(ss_position, Stream);
    }

    ChunkPtr select_fw(SymbolT symbol, CtrSizeT rank, SeqOpType seq_op) const
    {
        return value_or_throw(Base::ctr().template ctr_ride_fw_from<rides::standard::structure_select_fw, static_cast<int>(Stream)>(
            this, rides::ClassTarget{static_cast<uint64_t>(rank), static_cast<int>(symbol), seq_op}));
    }

    CtrSizeT entry_offset() const {
        return chunk_offset() + entry_offset_in_chunk();
    }

    CtrSizeT chunk_offset() const
    {
        // The iterator's prefix in its stream: a read, not a ride.
        return Base::iter_leaf_prefix(Stream);
    }

    CtrSizeT entry_offset_in_chunk() const {
        return leaf_pos();
    }

    void reset_state() noexcept {
        Base::reset_state();
    }

    void finish_ride(size_t pos, size_t size, bool before_start)
    {
        Base::iter_set_leaf_position(pos, Stream);
        size_ = size;
        before_start_ = before_start;
    }

    void iter_reset_caches() {}

protected:
    struct GetStructFn {
        template <typename LeafNodeSO>
        auto treeNode(const LeafNodeSO& node) {
            return node.template substream<LeafPath>();
        }
    };

    auto seq_struct() const {
        return Base::ctr().leaf_dispatcher().dispatch(Base::path().leaf(), GetStructFn{});
    }
};

}
