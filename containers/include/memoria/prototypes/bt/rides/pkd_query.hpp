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

// The query contract of packed structs (docs/btfl-rides-design.md, "The
// query contract of packed structs").
//
// Query<SO> adapts the sparse object of a packed struct to one set of
// signatures per aggregate kind, the same in branches and in leaves:
//
//   SUM    sum_search_fw / sum_search_bw (so, column, start, target, gt)
//          sum_prefix (so, column, start, end), sum_total (so, column),
//          sum_element (so, column, i)
//   MAX    max_search (so, column, key, gt), from the first position only;
//          max_element (so, column, i)
//   COUNT  count_search_fw / count_search_bw (so, symbol, start, rank, op),
//          count_prefix (so, symbol, start, end, op),
//          count_total (so, symbol, op), count_element (so, symbol, i, op)
//
// A search starts at `start` (inclusive) with the target already reduced by
// what the ride accumulated, and returns the position found and the measure
// it passed (excluding the position). Forward, not found is position size()
// with the measure of [start, size); backward, not found is npos with the
// measure of [0, start]. A COUNT search's target and result are Ranks.
//
// The adaptors hide the differences of the structs: sum() vs sum_for_rank()
// vs rank() for a range, their argument orders, the leaf's select vs the
// branch's find_for_select, the allocation map's units, and the size struct,
// whose searches are position arithmetic. A struct answers what its adaptor
// defines; the concepts below say which operations those are, and
// caps_of<SO>() turns them into the plain StructCaps the checker reads, so
// that a missing operation is reported with the measure and the struct.
// PackedEmptyStruct answers nothing.

#include <memoria/prototypes/bt/rides/check.hpp>
#include <memoria/prototypes/bt/rides/coords.hpp>

#include <memoria/core/packed/datatype_buffer/packed_datatype_buffer_so.hpp>
#include <memoria/core/packed/datatype_buffer/packed_datatype_opt_buffer_so.hpp>
#include <memoria/core/packed/misc/packed_empty_struct_so.hpp>
#include <memoria/core/packed/misc/packed_sized_struct_so.hpp>
#include <memoria/core/packed/sseq/packed_allocation_map_so.hpp>
#include <memoria/core/packed/sseq/packed_ssrle_seq_so.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>

namespace memoria::bt::rides::pkd {

inline constexpr size_t npos = std::numeric_limits<size_t>::max();

template <typename V>
struct Found {
    size_t idx;     // the position found; size() (forward) or npos (backward) when not found
    V passed;       // the measure from the start to the position, the position excluded
};

constexpr bool symbol_matches(uint64_t s, uint64_t symbol, SeqOpType op) noexcept
{
    switch (op) {
        case SeqOpType::EQ:  return s == symbol;
        case SeqOpType::NEQ: return s != symbol;
        case SeqOpType::LT:  return s < symbol;
        case SeqOpType::LE:  return s <= symbol;
        case SeqOpType::GT:  return s > symbol;
        case SeqOpType::GE:  return s >= symbol;
        default:             return false;
    }
}

// ---------------------------------------------------------------------------
// The adaptors

// A struct that answers nothing.
template <typename SO>
struct NoQuery {
    static constexpr StructKind kind = StructKind::other;
    static size_t size(const SO& so) { return so.size(); }
};

template <typename SO>
struct EmptyQuery {
    static constexpr StructKind kind = StructKind::empty;
    static size_t size(const SO& so) { return so.size(); }
};

template <typename SO>
struct UnorderedQuery {
    static constexpr StructKind kind = StructKind::unordered;
    static size_t size(const SO& so) { return so.size(); }
};

// PackedDataTypeBuffer, SUM. In branches it holds the SUM columns of every
// group, the symbol counts of a symbol struct among them; so it answers SUM
// and COUNT.
template <typename SO>
struct SumBufferQuery {
    static constexpr StructKind kind = StructKind::sum_buffer;
    using SumValue = uint64_t;

    static size_t size(const SO& so) { return so.size(); }

    static Found<SumValue> sum_search_fw(const SO& so, size_t column, size_t start, SumValue target, bool gt)
    {
        const size_t size = so.size();
        if (start >= size) {
            return Found<SumValue>{size, 0};
        }
        auto r = so.findForward(gt ? SearchType::GT : SearchType::GE, column, start, target);
        size_t idx = r.local_pos();
        if (idx < start) {
            // GE with target 0 over zero values before start.
            idx = start;
            return Found<SumValue>{idx, 0};
        }
        return Found<SumValue>{idx, static_cast<SumValue>(r.prefix())};
    }

    static Found<SumValue> sum_search_bw(const SO& so, size_t column, size_t start, SumValue target, bool gt)
    {
        const size_t size = so.size();
        if (size == 0 || start == npos) {
            return Found<SumValue>{npos, 0};
        }
        if (start >= size) start = size - 1;
        auto r = gt ? so.findGTBackward(column, start, target) : so.findGEBackward(column, start, target);
        if (r.local_pos() <= start) {
            return Found<SumValue>{r.local_pos(), static_cast<SumValue>(r.prefix())};
        }
        return Found<SumValue>{npos, static_cast<SumValue>(so.sum(column, 0, start + 1))};
    }

    static SumValue sum_prefix(const SO& so, size_t column, size_t start, size_t end) {
        return start < end ? static_cast<SumValue>(so.sum(column, start, end)) : 0;
    }

    static SumValue sum_total(const SO& so, size_t column) {
        return static_cast<SumValue>(so.sum(column));
    }

    static SumValue sum_element(const SO& so, size_t column, size_t i) {
        return static_cast<SumValue>(so.access(column, i));
    }

    // COUNT over the symbol columns. `symbol` is the symbol's column in this
    // struct; a class other than EQ adds columns from 0, so the struct must
    // hold the symbols only (the checker sees to it).

    static Rank count_prefix(const SO& so, size_t symbol, size_t start, size_t end, SeqOpType op) {
        return start < end ? Rank{static_cast<uint64_t>(so.sum_for_rank(start, end, symbol, op))} : Rank{0};
    }

    static Rank count_total(const SO& so, size_t symbol, SeqOpType op) {
        return count_prefix(so, symbol, 0, so.size(), op);
    }

    static Rank count_element(const SO& so, size_t symbol, size_t i, SeqOpType op) {
        return count_prefix(so, symbol, i, i + 1, op);
    }

    static Found<Rank> count_search_fw(const SO& so, size_t symbol, size_t start, Rank rank, SeqOpType op)
    {
        const size_t size = so.size();
        if (start >= size) {
            return Found<Rank>{size, Rank{0}};
        }
        auto r = so.find_for_select_fw(start, rank.value(), symbol, op);
        const size_t idx = r.idx < size ? r.idx : size;
        if (op == SeqOpType::EQ_NLT) {
            // The struct returns the prefix of whichever search won; the
            // ride accumulates the symbol's own count.
            return Found<Rank>{idx, count_prefix(so, symbol, start, idx, SeqOpType::EQ)};
        }
        return Found<Rank>{idx, Rank{static_cast<uint64_t>(r.rank)}};
    }

    static Found<Rank> count_search_bw(const SO& so, size_t symbol, size_t start, Rank rank, SeqOpType op)
    {
        const size_t size = so.size();
        if (size == 0 || start == npos) {
            return Found<Rank>{npos, Rank{0}};
        }
        if (start >= size) start = size - 1;
        auto r = so.find_for_select_bw(start, rank.value(), symbol, op);
        const SeqOpType pass_op = op == SeqOpType::EQ_NLT ? SeqOpType::EQ : op;
        if (r.idx <= start) {
            return Found<Rank>{r.idx, count_prefix(so, symbol, r.idx + 1, start + 1, pass_op)};
        }
        return Found<Rank>{npos, count_prefix(so, symbol, 0, start + 1, pass_op)};
    }
};

// PackedDataTypeBuffer and PackedDataTypeOptBuffer, MAX: a binary search
// from the first position of the node, nothing from a start position and
// nothing backward.
template <typename SO>
struct MaxBufferQuery {
    static constexpr StructKind kind = StructKind::max_buffer;

    static size_t size(const SO& so) { return so.size(); }

    template <typename K>
    static Found<uint64_t> max_search(const SO& so, size_t column, const K& key, bool gt)
    {
        const size_t size = so.size();
        if (size == 0) {
            return Found<uint64_t>{0, 0};
        }
        auto r = gt ? so.find_fw_gt(column, key) : so.find_fw_ge(column, key);
        return Found<uint64_t>{r.local_pos() < size ? r.local_pos() : size, 0};
    }

    // The key at a position; plain buffers only (the optional buffer of a
    // Multimap branch has gaps).
    static auto max_element(const SO& so, size_t column, size_t i)
        requires std::same_as<decltype(std::declval<const SO&>().access(size_t{}, size_t{})), typename SO::ViewType>
    {
        return so.access(column, i);
    }
};

// PackedSizedStruct: the stream's size. Column 0 counts one per element, so
// its searches and prefixes are position arithmetic.
template <typename SO>
struct SizedQuery {
    static constexpr StructKind kind = StructKind::sized;
    using SumValue = uint64_t;

    static size_t size(const SO& so) { return so.size(); }

    // GE t reaches at the t-th element, GT t at the one after it; t = 0 is
    // the first element either way.
    static uint64_t steps(uint64_t target, bool gt) { return gt ? target : (target ? target - 1 : 0); }

    static Found<SumValue> sum_search_fw(const SO& so, size_t, size_t start, SumValue target, bool gt)
    {
        const size_t size = so.size();
        if (start >= size) return Found<SumValue>{size, 0};
        const uint64_t n = steps(target, gt);
        if (n < size - start) return Found<SumValue>{start + n, n};
        return Found<SumValue>{size, size - start};
    }

    static Found<SumValue> sum_search_bw(const SO& so, size_t, size_t start, SumValue target, bool gt)
    {
        const size_t size = so.size();
        if (size == 0 || start == npos) return Found<SumValue>{npos, 0};
        if (start >= size) start = size - 1;
        const uint64_t n = steps(target, gt);
        if (n <= start) return Found<SumValue>{start - n, n};
        return Found<SumValue>{npos, start + 1};
    }

    static SumValue sum_prefix(const SO&, size_t, size_t start, size_t end) { return start < end ? end - start : 0; }
    static SumValue sum_total(const SO& so, size_t) { return so.size(); }
    static SumValue sum_element(const SO&, size_t, size_t) { return 1; }
};

// PkdSSRLESeq: a symbol sequence. Every class, and EQ_NLT both ways.
template <typename SO>
struct SymbolsQuery {
    static constexpr StructKind kind = StructKind::symbols;
    using SeqSizeT = typename SO::SeqSizeT;
    using SymbolT = typename SO::SymbolT;

    static size_t size(const SO& so) { return so.size(); }

    static Rank count_prefix(const SO& so, size_t symbol, size_t start, size_t end, SeqOpType op)
    {
        if (start >= end) return Rank{0};
        const SeqOpType o = op == SeqOpType::EQ_NLT ? SeqOpType::EQ : op;
        return Rank{static_cast<uint64_t>(so.rank(SeqSizeT{start}, SeqSizeT{end}, static_cast<SymbolT>(symbol), o))};
    }

    static Rank count_total(const SO& so, size_t symbol, SeqOpType op) {
        return count_prefix(so, symbol, 0, so.size(), op);
    }

    static Rank count_element(const SO& so, size_t symbol, size_t i, SeqOpType op) {
        return Rank{symbol_matches(static_cast<uint64_t>(so.access(SeqSizeT{i})), symbol, op) ? 1u : 0u};
    }

    static Found<Rank> count_search_fw(const SO& so, size_t symbol, size_t start, Rank rank, SeqOpType op)
    {
        const size_t size = so.size();
        if (start >= size) return Found<Rank>{size, Rank{0}};
        auto r = so.select_fw(SeqSizeT{start}, SeqSizeT{rank.value()}, static_cast<SymbolT>(symbol), op);
        const size_t idx = static_cast<size_t>(r.idx);
        if (idx < size) {
            // Found: exactly `rank` symbols of the class passed, except for
            // EQ_NLT stopped early by a smaller symbol.
            return Found<Rank>{idx, op == SeqOpType::EQ_NLT ? count_prefix(so, symbol, start, idx, op) : rank};
        }
        return Found<Rank>{size, count_prefix(so, symbol, start, size, op)};
    }

    static Found<Rank> count_search_bw(const SO& so, size_t symbol, size_t start, Rank rank, SeqOpType op)
    {
        const size_t size = so.size();
        if (size == 0 || start == npos) return Found<Rank>{npos, Rank{0}};
        if (start >= size) start = size - 1;
        auto r = so.select_bw(SeqSizeT{start}, SeqSizeT{rank.value()}, static_cast<SymbolT>(symbol), op);
        const size_t idx = static_cast<size_t>(r.idx);
        if (idx <= start) {
            return Found<Rank>{idx, op == SeqOpType::EQ_NLT ? count_prefix(so, symbol, idx + 1, start + 1, op) : rank};
        }
        return Found<Rank>{npos, count_prefix(so, symbol, 0, start + 1, op)};
    }
};

// PkdAllocationMap. A position of the leaf is a level-0 bit; its symbol
// `level` counts free units of that level, each at its first level-0 bit
// (units_from): the units in [start, end) are the ones that start there. A
// search returns the first level-0 bit of the unit found. The conversions
// are the typed ones of coords.hpp.
template <typename SO>
struct AllocMapQuery {
    static constexpr StructKind kind = StructKind::alloc_map;

    static size_t size(const SO& so) { return so.size(); }

    static Level level_of(size_t symbol) { return Level{static_cast<uint32_t>(symbol)}; }

    static Rank count_prefix(const SO& so, size_t symbol, size_t start, size_t end, SeqOpType)
    {
        if (start >= end) return Rank{0};
        const Level level = level_of(symbol);
        return so.rank(units_from(StreamPos<0>{end}, level)) - so.rank(units_from(StreamPos<0>{start}, level));
    }

    static Rank count_total(const SO& so, size_t symbol, SeqOpType) {
        return so.total(level_of(symbol));
    }

    // The run of free units of the level from the unit of `start`: the
    // first level-0 bit of the first unit after it (size() when the run
    // goes to the end), and its length in units.
    static Found<Rank> count_run_fw(const SO& so, size_t symbol, size_t start)
    {
        const size_t size = so.size();
        if (start >= size) return Found<Rank>{size, Rank{0}};
        const Level level = level_of(symbol);
        const UnitPos unit = units_at(StreamPos<0>{start}, level);
        const UnitCount run = so.count_free(unit);
        const UnitPos after = unit + run;
        if (after < UnitPos{so.units(level).value(), level}) {
            return Found<Rank>{static_cast<size_t>(level0(after).value()), Rank{run.value()}};
        }
        return Found<Rank>{size, Rank{run.value()}};
    }

    // The units of the level in `size` level-0 bits: what a child of that
    // size holds when all of it is in the run.
    static uint64_t run_units(size_t symbol, uint64_t size) {
        return units_in(Count{static_cast<CoordValue>(size)}, level_of(symbol)).value();
    }

    static Found<Rank> count_search_fw(const SO& so, size_t symbol, size_t start, Rank rank, SeqOpType)
    {
        const size_t size = so.size();
        if (start >= size) return Found<Rank>{size, Rank{0}};
        auto r = so.select0(units_from(StreamPos<0>{start}, level_of(symbol)), rank);
        if (r.found) {
            return Found<Rank>{static_cast<size_t>(level0(r.unit).value()), r.passed};
        }
        return Found<Rank>{size, r.passed};
    }
};

// ---------------------------------------------------------------------------
// Which adaptor a sparse object gets

template <typename SO>
struct QueryOfH {
    using Type = NoQuery<SO>;
};

template <typename E, typename P>
struct QueryOfH<PackedDataTypeBufferSO<E, P>> {
    static constexpr DTOrdering ordering = PackedDataTypeBufferSO<E, P>::Ordering;
    using Type = std::conditional_t<ordering == DTOrdering::SUM, SumBufferQuery<PackedDataTypeBufferSO<E, P>>,
                 std::conditional_t<ordering == DTOrdering::MAX, MaxBufferQuery<PackedDataTypeBufferSO<E, P>>,
                                    UnorderedQuery<PackedDataTypeBufferSO<E, P>>>>;
};

template <typename E, typename P>
struct QueryOfH<PackedDataTypeOptBufferSO<E, P>> {
    using Type = MaxBufferQuery<PackedDataTypeOptBufferSO<E, P>>;
};

template <typename E, typename P>
struct QueryOfH<PackedSizedStructSO<E, P>> {
    using Type = SizedQuery<PackedSizedStructSO<E, P>>;
};

template <typename E, typename P>
struct QueryOfH<PackedEmptyStructSO<E, P>> {
    using Type = EmptyQuery<PackedEmptyStructSO<E, P>>;
};

template <typename E, typename P>
struct QueryOfH<PackedSSRLESeqSO<E, P>> {
    using Type = SymbolsQuery<PackedSSRLESeqSO<E, P>>;
};

template <typename E, typename P>
struct QueryOfH<PackedAllocationMapSO<E, P>> {
    using Type = AllocMapQuery<PackedAllocationMapSO<E, P>>;
};

template <typename SO>
using Query = typename QueryOfH<std::remove_cvref_t<SO>>::Type;

// ---------------------------------------------------------------------------
// The concepts, one per operation and aggregate kind, over the adaptor

template <typename Q, typename SO>
concept SumSearchFw = requires (const SO& so, size_t i, uint64_t v) {
    { Q::sum_search_fw(so, i, i, v, true) } -> std::same_as<Found<uint64_t>>;
};

template <typename Q, typename SO>
concept SumSearchBw = requires (const SO& so, size_t i, uint64_t v) {
    { Q::sum_search_bw(so, i, i, v, true) } -> std::same_as<Found<uint64_t>>;
};

template <typename Q, typename SO>
concept SumPrefix = requires (const SO& so, size_t i) {
    { Q::sum_prefix(so, i, i, i) } -> std::same_as<uint64_t>;
};

template <typename Q, typename SO>
concept SumTotal = requires (const SO& so, size_t i) {
    { Q::sum_total(so, i) } -> std::same_as<uint64_t>;
};

template <typename Q, typename SO>
concept SumElement = requires (const SO& so, size_t i) {
    { Q::sum_element(so, i, i) } -> std::same_as<uint64_t>;
};

template <typename Q, typename SO>
concept MaxSearchNode = requires (const SO& so, size_t i, const typename SO::ViewType& key) {
    { Q::max_search(so, i, key, true) } -> std::same_as<Found<uint64_t>>;
};

template <typename Q, typename SO>
concept MaxElement = requires (const SO& so, size_t i) {
    Q::max_element(so, i, i);
};

template <typename Q, typename SO>
concept CountSearchFw = requires (const SO& so, size_t i, Rank r, SeqOpType op) {
    { Q::count_search_fw(so, i, i, r, op) } -> std::same_as<Found<Rank>>;
};

template <typename Q, typename SO>
concept CountSearchBw = requires (const SO& so, size_t i, Rank r, SeqOpType op) {
    { Q::count_search_bw(so, i, i, r, op) } -> std::same_as<Found<Rank>>;
};

template <typename Q, typename SO>
concept CountPrefix = requires (const SO& so, size_t i, SeqOpType op) {
    { Q::count_prefix(so, i, i, i, op) } -> std::same_as<Rank>;
};

template <typename Q, typename SO>
concept CountTotal = requires (const SO& so, size_t i, SeqOpType op) {
    { Q::count_total(so, i, op) } -> std::same_as<Rank>;
};

template <typename Q, typename SO>
concept CountRunFw = requires (const SO& so, size_t i, uint64_t v) {
    { Q::count_run_fw(so, i, i) } -> std::same_as<Found<Rank>>;
    { Q::run_units(i, v) } -> std::same_as<uint64_t>;
};

template <typename Q, typename SO>
concept CountElement = requires (const SO& so, size_t i, SeqOpType op) {
    { Q::count_element(so, i, i, op) } -> std::same_as<Rank>;
};

// The concept of each aggregate kind: what a guide or a side accumulator of
// that kind needs at least. The operations beyond it (backward, element)
// are checked one by one by the ride checker.
template <typename SO, typename Q = Query<SO>>
concept SumStruct = SumSearchFw<Q, SO> && SumPrefix<Q, SO> && SumTotal<Q, SO>;

template <typename SO, typename Q = Query<SO>>
concept MaxStruct = MaxSearchNode<Q, SO>;

template <typename SO, typename Q = Query<SO>>
concept CountStruct = CountSearchFw<Q, SO> && CountPrefix<Q, SO> && CountTotal<Q, SO>;

// The operations as the plain bits the checker reads.
template <typename SO>
constexpr StructCaps caps_of(const char* name)
{
    using Q = Query<SO>;
    StructCaps c;
    c.kind = Q::kind;
    c.name = name;

    if constexpr (SumSearchFw<Q, SO>) c.sum |= q_search_fw;
    if constexpr (SumSearchBw<Q, SO>) c.sum |= q_search_bw;
    if constexpr (SumPrefix<Q, SO>) c.sum |= q_prefix;
    if constexpr (SumTotal<Q, SO>) c.sum |= q_total;
    if constexpr (SumElement<Q, SO>) c.sum |= q_element;
    if constexpr (Q::kind == StructKind::sized) c.sum |= q_arith;

    if constexpr (MaxSearchNode<Q, SO>) c.max |= q_search_node;
    if constexpr (MaxElement<Q, SO>) c.max |= q_element;

    if constexpr (CountSearchFw<Q, SO>) c.count |= q_search_fw;
    if constexpr (CountSearchBw<Q, SO>) c.count |= q_search_bw;
    if constexpr (CountPrefix<Q, SO>) c.count |= q_prefix;
    if constexpr (CountTotal<Q, SO>) c.count |= q_total;
    if constexpr (CountElement<Q, SO>) c.count |= q_element;
    if constexpr (CountRunFw<Q, SO>) c.count |= q_run;
    if constexpr (Q::kind == StructKind::symbols || Q::kind == StructKind::sum_buffer) c.count |= q_classes | q_nlt;
    return c;
}

}
