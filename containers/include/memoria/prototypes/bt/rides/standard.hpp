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

// The rides of the current shuttles, as descriptions (docs/btfl-rides-
// design.md, "Item 2: done"). Item 5 moves the containers' operations onto
// them; for now the model tests run them on real trees against the
// interpreter and the item 1 reference queries.
//
// Paths: substream 0 of a stream is its StreamSize; substream 1 is the key
// struct of a Map, Set or Multimap key stream, the symbol sequence of a
// Sequence, the bitmap of the allocation map.

#include <memoria/prototypes/bt/rides/ride.hpp>
#include <memoria/prototypes/bt/rides/sequence.hpp>

namespace memoria::bt::rides::standard {

// Find (MAX): the first key not less than (greater than) the target, from
// the root, with the key's position.
inline constexpr Ride find_ge = ride({
    .name  = "find_ge",
    .start = from_root,
    .guide = ge(max(path(0, 1))),
    .also  = {size(stream(0))},
});

inline constexpr Ride find_gt = ride({
    .name  = "find_gt",
    .start = from_root,
    .guide = gt(max(path(0, 1))),
    .also  = {size(stream(0))},
});

// The containers' find: the first key not less than the target, without
// side accumulators (the iterator's prefixes come from the path).
inline constexpr Ride find_key = ride({
    .name  = "find_key",
    .start = from_root,
    .guide = ge(max(path(0, 1))),
});

// Find (SUM) on the size: where the prefix of the size reaches the target.
// GT is the seek (element number `target`); GE the element before it.
inline constexpr Ride find_sum_ge = ride({
    .name  = "find_sum_ge",
    .start = from_root,
    .guide = ge(size(stream(0))),
});

inline constexpr Ride seek = ride({
    .name  = "seek",
    .start = from_root,
    .guide = gt(size(stream(0))),
});

// Skip forward and backward by `target` elements from a position, in data
// stream S (the chunks' next(n) and prev(n)), and in stream 0.
template <int S>
inline constexpr Ride skip_fw_in = ride({
    .name  = "skip_fw",
    .start = from_position(forward),
    .guide = gt(size(stream(S))),
});

template <int S>
inline constexpr Ride skip_bw_in = ride({
    .name  = "skip_bw",
    .start = from_position(backward),
    .guide = gt(size(stream(S))),
});

inline constexpr const Ride& skip_fw = skip_fw_in<0>;
inline constexpr const Ride& skip_bw = skip_bw_in<0>;

// Select: the symbol of the class number `target` (from 0), from the root
// with its position, and from a position forward and backward.
template <int Symbol, SeqOpType Op>
inline constexpr Ride select = ride({
    .name  = "select",
    .start = from_root,
    .guide = reaches(count(path(0, 1), symbols(Op, Symbol))),
    .also  = {size(stream(0))},
});

template <int Symbol, SeqOpType Op>
inline constexpr Ride select_fw = ride({
    .name  = "select_fw",
    .start = from_position(forward),
    .guide = reaches(count(path(0, 1), symbols(Op, Symbol))),
    .also  = {size(stream(0))},
});

template <int Symbol, SeqOpType Op>
inline constexpr Ride select_bw = ride({
    .name  = "select_bw",
    .start = from_position(backward),
    .guide = reaches(count(path(0, 1), symbols(Op, Symbol))),
    .also  = {size(stream(0))},
});

// The containers' select and rank, with the symbol class as the run's
// argument (ClassTarget: the rank, the symbol, the class): from the root,
// from a position forward and backward, and the uptree rank at a position,
// in the symbols of stream 0, and in the structure stream.
inline constexpr Ride select_class = ride({
    .name  = "select_class",
    .start = from_root,
    .guide = reaches(count(path(0, 1), class_arg())),
});

inline constexpr Ride select_class_fw = ride({
    .name  = "select_class_fw",
    .start = from_position(forward),
    .guide = reaches(count(path(0, 1), class_arg())),
});

inline constexpr Ride select_class_bw = ride({
    .name  = "select_class_bw",
    .start = from_position(backward),
    .guide = reaches(count(path(0, 1), class_arg())),
});

inline constexpr Ride rank_class = ride({
    .name  = "rank_class",
    .start = uptree_prefix,
    .guide = leftmost(),
    .also  = {count(path(0, 1), class_arg())},
});

// Sequence::rank(start, end) with the class as the run's argument: a
// descent to `start` that counts the class before it, then a skip of
// `end - start` elements from there that counts the class on the way.
inline constexpr Ride seek_rank_class = ride({
    .name  = "seek_rank_class",
    .start = from_root,
    .guide = gt(size(stream(0))),
    .also  = {count(path(0, 1), class_arg())},
});

inline constexpr Ride skip_fw_count_class = ride({
    .name  = "skip_fw_count_class",
    .start = from_position(forward),
    .guide = gt(size(stream(0))),
    .also  = {count(path(0, 1), class_arg())},
});

inline constexpr Ride structure_select_fw = ride({
    .name  = "structure_select_fw",
    .start = from_position(forward),
    .guide = reaches(count(structure, class_arg())),
});

// Rank: the symbols of the class before a position, as an uptree prefix at
// an iterator's path, and as one descent (the position, with the count of a
// class and of every symbol as side accumulators).
template <int Symbol, SeqOpType Op>
inline constexpr Ride rank_uptree = ride({
    .name  = "rank_uptree",
    .start = uptree_prefix,
    .guide = leftmost(),
    .also  = {count(path(0, 1), symbols(Op, Symbol)), size(stream(0))},
});

template <int Symbol, SeqOpType Op>
inline constexpr Ride seek_rank = ride({
    .name  = "seek_rank",
    .start = from_root,
    .guide = gt(size(stream(0))),
    .also  = {count(path(0, 1), symbols(Op, Symbol)), count(path(0, 1), symbols(SeqOpType::NEQ, Symbol))},
});

// A skip forward that counts a symbol class on the way.
template <int Symbol, SeqOpType Op>
inline constexpr Ride skip_fw_count = ride({
    .name  = "skip_fw_count",
    .start = from_position(forward),
    .guide = gt(size(stream(0))),
    .also  = {count(path(0, 1), symbols(Op, Symbol))},
});

// The model's EQ_NLT at any rank: the symbol `Symbol` number `target`, or
// the first smaller symbol before it. A predicate over two measures, which
// lowers to a loop.
struct EqNlt {
    constexpr bool operator()(uint64_t eq, uint64_t lt, uint64_t rank) const noexcept {
        return eq > rank || lt > 0;
    }
};

template <int Symbol>
inline constexpr auto select_eq_nlt = ride(Ride{
    .name  = "select_eq_nlt",
    .start = from_root,
    .guide = custom("eq_nlt", count(path(0, 1), symbol(Symbol)), count(path(0, 1), symbols(SeqOpType::LT, Symbol))),
    .also  = {size(stream(0))},
}, EqNlt{});

// The allocation map: the free unit number `target` of a level, with its
// level-0 position; the free units of a level before a level-0 position.
template <int Level>
inline constexpr Ride select0 = ride({
    .name  = "select0",
    .start = from_root,
    .guide = reaches(free_units(path(0, 1), Level)),
    .also  = {size(stream(0))},
});

template <int Level>
inline constexpr Ride seek_free_units = ride({
    .name  = "seek_free_units",
    .start = from_root,
    .guide = gt(size(stream(0))),
    .also  = {free_units(path(0, 1), Level)},
});

// The allocation map with the level as the run's argument (ClassTarget,
// class EQ): the free unit number `target` of the level from the root and
// from a position, and the free units of the level before a position.
inline constexpr Ride select_free = ride({
    .name  = "select_free",
    .start = from_root,
    .guide = reaches(free_units(path(0, 1), symbol_arg())),
});

inline constexpr Ride select_free_fw = ride({
    .name  = "select_free_fw",
    .start = from_position(forward),
    .guide = reaches(free_units(path(0, 1), symbol_arg())),
});

inline constexpr Ride rank_free = ride({
    .name  = "rank_free",
    .start = uptree_prefix,
    .guide = leftmost(),
    .also  = {free_units(path(0, 1), symbol_arg())},
});

// The run of free units of the level from a position (the allocation
// map's count_fw): the iterator after it, and its length in units as the
// guide's accumulator.
inline constexpr Ride count_free_run = ride({
    .name  = "count_free_run",
    .start = from_position(forward),
    .guide = run(free_units(path(0, 1), symbol_arg()), size(stream(0))),
});

// Multimap: from a key's structure position, the next key, with the values
// on the way: their number as structure symbols, the structure positions
// passed, and the values passed in stream 1 (stream translation: the ride's
// positions are in the structure stream).
inline constexpr Ride next_key_with_values = ride({
    .name  = "next_key_with_values",
    .start = from_position(forward),
    .guide = reaches(count(structure, symbol(0))),
    .also  = {count(structure, symbol(1)), size(structure), size(stream(1))},
});

// Multimap: key number `target` from the root, with the values before it
// (the ordinal of its first value in stream 1) and its structure position.
// The ride's positions are in stream 0; both side accumulators are
// translated.
inline constexpr Ride seek_key = ride({
    .name  = "seek_key",
    .start = from_root,
    .guide = gt(size(stream(0))),
    .also  = {size(stream(1)), size(structure)},
});

// Stream translation across the tree (translate.hpp): the structure position
// of element number `target` of data stream S, and the elements of data
// stream S before structure position `target`. The first is guided by the
// count of symbol S, the second by the structure size with a side
// accumulator of stream S, translated in the final leaf.
template <int S>
inline constexpr Ride select_in = ride({
    .name  = "select_in",
    .start = from_root,
    .guide = reaches(count(structure, symbol(S))),
    .also  = {size(structure)},
});

template <int S>
inline constexpr Ride rank_in = ride({
    .name  = "rank_in",
    .start = from_root,
    .guide = gt(size(structure)),
    .also  = {size(stream(S))},
});

// ---------------------------------------------------------------------------
// Sequences of rides (sequence.hpp)

// Sequence::rank(start, end): a descent to `start` (argument 0) counting the
// class on the way, then a skip on to `end` (argument 1, made relative to
// where the descent ended) counting the class. The rank of [start, end) is
// the second step's side accumulator 0; the first step's is rank(start).
template <int Symbol, SeqOpType Op>
inline constexpr RideSequence rank_range = ride_sequence({
    .name  = "rank_range",
    .steps = {
        {&seek_rank<Symbol, Op>, argument()},
        {&skip_fw_count<Symbol, Op>, argument_minus_guide()},
    },
});

// Multimap: from a key's structure position (inclusive) to the next key,
// with the key's values as structure symbols and in stream 1. The key itself
// is symbol 0 number 0, so the target is 1.
inline constexpr Ride key_values = ride({
    .name  = "key_values",
    .start = from_position(forward),
    .guide = reaches(count(structure, symbol(0))),
    .also  = {count(structure, symbol(1)), size(stream(1))},
});

// Multimap: the values window of key number `k` (argument 0; argument 1 is
// 1): the key from the root, with the ordinal of its first value and its
// structure position, then from there the next key, with the number of its
// values. The second step starts at the key's position translated from
// stream 0 to the structure stream.
inline constexpr RideSequence values_window = ride_sequence({
    .name  = "values_window",
    .steps = {
        {&seek_key, argument()},
        {&key_values, argument()},
    },
});

// The rightmost descent: the end of the container, with its size.
inline constexpr Ride end = ride({
    .name  = "end",
    .start = from_root,
    .guide = rightmost(),
    .also  = {size(stream(0))},
});

}
