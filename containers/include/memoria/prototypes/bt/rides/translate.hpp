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

// Stream translation (docs/btfl-rides-design.md, "The model"): positions of
// a data stream to positions of the structure stream and back.
//
//   select<S>(ctr, StreamPos<S> k)     the structure position of element k
//                                      of data stream S
//   rank<S>(ctr, StructurePos<Ctx> p)  the elements of data stream S before
//                                      structure position p
//
// In a leaf they are leaf operations on the structure stream's symbol
// sequence (leaf_select, leaf_rank). Across the tree they are rides guided
// by a symbol count (select_in) or by the structure size with a side
// accumulator of the data stream (rank_in, standard.hpp).
//
// With one data stream there is no structure stream: the structure position
// is the position of stream 0 (StructurePos<Ctx> is StreamPos<0>), and both
// are the identity, with no ride (if constexpr on the layout).
//
// The positions are typed: a position of stream S and a structure position
// convert only through these functions.

#include <memoria/prototypes/bt/rides/driver.hpp>
#include <memoria/prototypes/bt/rides/standard.hpp>

namespace memoria::bt::rides {

template <typename Ctx>
struct StreamsOf {
    static constexpr bool has_structure = Ctx::layout::HasStructureStream;
    // The stream index of structure positions: the structure stream, or
    // stream 0 with one data stream.
    static constexpr int structure = has_structure ? Ctx::layout::StructureStreamIdx : 0;
    static constexpr int data_streams = Ctx::layout::DataStreams;
};

template <typename Ctx>
using StructurePos = StreamPos<StreamsOf<Ctx>::structure>;

// ---------------------------------------------------------------------------
// In a leaf

namespace detail {

template <typename Ctx, typename LeafSO>
auto leaf_symbols(const LeafSO& leaf) {
    return leaf.template substream<IntList<StreamsOf<Ctx>::structure, 1>>();
}

}

// The structure position of position p of data stream S in the leaf: the
// place of its element number p; the leaf's structure size when p is the
// stream's size or more.
template <typename Ctx, int S, typename LeafSO>
StructurePos<Ctx> leaf_select(const LeafSO& leaf, StreamPos<S> p)
{
    static_assert(S >= 0 && S < StreamsOf<Ctx>::data_streams, "leaf_select: S is a data stream");
    if constexpr (!StreamsOf<Ctx>::has_structure) {
        return StructurePos<Ctx>{p.value()};
    }
    else {
        auto seq = detail::leaf_symbols<Ctx>(leaf);
        using Q = pkd::Query<decltype(seq)>;
        return StructurePos<Ctx>{Q::count_search_fw(seq, static_cast<size_t>(S), 0, Rank{p.value()}, SeqOpType::EQ).idx};
    }
}

// The elements of data stream S before structure position p of the leaf.
template <typename Ctx, int S, typename LeafSO>
StreamPos<S> leaf_rank(const LeafSO& leaf, StructurePos<Ctx> p)
{
    static_assert(S >= 0 && S < StreamsOf<Ctx>::data_streams, "leaf_rank: S is a data stream");
    if constexpr (!StreamsOf<Ctx>::has_structure) {
        return StreamPos<S>{p.value()};
    }
    else {
        auto seq = detail::leaf_symbols<Ctx>(leaf);
        using Q = pkd::Query<decltype(seq)>;
        return StreamPos<S>{Q::count_prefix(seq, static_cast<size_t>(S), 0, p.value(), SeqOpType::EQ).value()};
    }
}

// ---------------------------------------------------------------------------
// Across the tree

// The structure position of element k of data stream S; the structure size
// when the stream has k elements or fewer.
template <int S, typename Ctx>
Expected<StructurePos<Ctx>> select(const bt::ReadCtr<Ctx>& ctr, StreamPos<S> k, Trace* trace = nullptr)
{
    static_assert(S >= 0 && S < StreamsOf<Ctx>::data_streams, "select: S is a data stream");
    if constexpr (!StreamsOf<Ctx>::has_structure) {
        return StructurePos<Ctx>{k.value()};
    }
    else {
        LOGOS_TRY(auto r, run<standard::select_in<S>>(ctr, root_start<typename Ctx::nodes::TreePathT>(), k.value(), trace));
        return StructurePos<Ctx>{r.result.acc.also[0]};
    }
}

// The elements of data stream S before structure position p.
template <int S, typename Ctx>
Expected<StreamPos<S>> rank(const bt::ReadCtr<Ctx>& ctr, StructurePos<Ctx> p, Trace* trace = nullptr)
{
    static_assert(S >= 0 && S < StreamsOf<Ctx>::data_streams, "rank: S is a data stream");
    if constexpr (!StreamsOf<Ctx>::has_structure) {
        return StreamPos<S>{p.value()};
    }
    else {
        LOGOS_TRY(auto r, run<standard::rank_in<S>>(ctr, root_start<typename Ctx::nodes::TreePathT>(), p.value(), trace));
        return StreamPos<S>{r.result.acc.also[0]};
    }
}

}
