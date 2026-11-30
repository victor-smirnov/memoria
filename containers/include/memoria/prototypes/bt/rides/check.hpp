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

// The checker of ride descriptions and describe(), on plain data
// (docs/btfl-rides-design.md, "In C++").
//
// check() takes the layout table (factory/layout_plain.hpp), a table of what
// the packed struct of every leaf and branch struct can answer (StructCaps,
// built from the query concepts of pkd_query.hpp by caps.hpp), and a ride,
// and returns one message per problem in the description's terms: an
// unknown path, a measure branches do not index, a predicate with no
// lowering for the measure's aggregate, a start mode the guide cannot do, a
// side accumulator the ride cannot add. It is a template over the tables, so
// the same call runs on LayoutPlain and vectors at run time (the unit tests)
// and on the static tables the compiler built (checked<...>() in driver.hpp,
// which throws the messages at compile time).
//
// describe() is the description and its lowering per node level: which
// struct, which column, which primitive.
//
// No reflection here.

#include <memoria/prototypes/bt/rides/ride.hpp>
#include <memoria/prototypes/bt/factory/layout_plain.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace memoria::bt::rides {

using factory::GroupRow;
using factory::LeafRow;
using factory::StreamRow;

// What a packed struct is, as far as rides are concerned.
enum class StructKind: uint8_t {
    sized,      // PackedSizedStruct: the stream's size (StreamSize)
    sum_buffer, // PackedDataTypeBuffer, SUM
    max_buffer, // PackedDataTypeBuffer or PackedDataTypeOptBuffer, MAX
    unordered,  // a data buffer without an index
    empty,      // PackedEmptyStruct: answers access() only
    symbols,    // PkdSSRLESeq
    alloc_map,  // PkdAllocationMap: free units per level
    other
};

constexpr const char* kind_name(StructKind k) noexcept
{
    switch (k) {
        case StructKind::sized:      return "size struct";
        case StructKind::sum_buffer: return "SUM buffer";
        case StructKind::max_buffer: return "MAX buffer";
        case StructKind::unordered:  return "unordered buffer";
        case StructKind::empty:      return "empty struct";
        case StructKind::symbols:    return "symbol sequence";
        case StructKind::alloc_map:  return "allocation map";
        case StructKind::other:      return "other";
    }
    return "?";
}

// The operations of the query contract (pkd_query.hpp), one bit each.
enum QueryOp: uint32_t {
    q_search_fw   = 1u << 0,  // search from a start position forward, target reduced
    q_search_bw   = 1u << 1,  // the same backward
    q_search_node = 1u << 2,  // search from the first position of the node only
    q_prefix      = 1u << 3,  // the measure over [start, end)
    q_total       = 1u << 4,  // the measure of the whole struct
    q_element     = 1u << 5,  // the measure of one element (a loop's step)
    q_classes     = 1u << 6,  // COUNT: the classes NEQ, LT, LE, GT, GE besides EQ
    q_nlt         = 1u << 7,  // COUNT: EQ_NLT searches
    q_arith       = 1u << 8,  // SUM: the struct is the size; searches are arithmetic
    q_run         = 1u << 9   // COUNT: the run of the class from a position (the allocation map)
};

constexpr const char* query_op_name(uint32_t op) noexcept
{
    switch (op) {
        case q_search_fw:   return "search_fw";
        case q_search_bw:   return "search_bw";
        case q_search_node: return "search_node";
        case q_prefix:      return "prefix";
        case q_total:       return "total";
        case q_element:     return "element";
        case q_classes:     return "symbol classes";
        case q_nlt:         return "EQ_NLT search";
        case q_arith:       return "size arithmetic";
        case q_run:         return "run";
    }
    return "?";
}

// What one packed struct answers, per aggregate kind.
struct StructCaps {
    StructKind kind{StructKind::other};
    const char* name{""};
    uint32_t sum{};
    uint32_t max{};
    uint32_t count{};

    constexpr uint32_t ops(Agg a) const noexcept {
        return a == Agg::sum ? sum : a == Agg::max ? max : a == Agg::count ? count : 0;
    }
};

// ---------------------------------------------------------------------------
// Resolving a measure against the layout

struct Resolved {
    int stream{-1};         // the layout's stream index
    LeafRow leaf{};
    GroupRow group{};
    int branch_column{};    // the column (for COUNT, the symbol's column) in the branch struct
    StructCaps leaf_caps{};
    StructCaps branch_caps{};
    std::string error;      // empty when the measure names a column branches index
};

template <typename L>
constexpr int resolve_stream(const L& l, int s) noexcept {
    return s == structure_stream ? (factory::has_structure_stream(l) ? l.data_streams : -1) : s;
}

template <typename L, typename C>
constexpr Resolved resolve(const L& l, const C& caps, const Measure& m)
{
    Resolved r;
    const std::string what = measure_text(m);

    if (m.stream == structure_stream && !factory::has_structure_stream(l)) {
        r.error = str(what, ": the layout has no structure stream (it has ", dec(l.data_streams), " data stream)");
        return r;
    }
    r.stream = resolve_stream(l, m.stream);
    const int streams = static_cast<int>(l.stream_rows.size());
    if (r.stream < 0 || r.stream >= streams) {
        r.error = str(what, ": unknown path: no stream ", dec(m.stream), ", the layout has ", dec(streams), " streams");
        return r;
    }

    const StreamRow& srow = l.stream_rows[static_cast<std::size_t>(r.stream)];
    if (m.substream < 0 || m.substream >= srow.leafs) {
        r.error = str(what, ": unknown path: stream ", dec(r.stream), " has ", dec(srow.leafs),
                      " leaf structs, no substream ", dec(m.substream));
        return r;
    }

    r.leaf = l.leafs[static_cast<std::size_t>(srow.first_leaf + m.substream)];
    r.group = l.groups[static_cast<std::size_t>(r.leaf.branch)];
    r.leaf_caps = caps.leafs[static_cast<std::size_t>(r.leaf.leaf)];
    r.branch_caps = caps.branches[static_cast<std::size_t>(r.leaf.branch)];
    r.branch_column = r.leaf.offset + m.column;

    if (m.size && r.leaf_caps.kind != StructKind::sized) {
        r.error = str(what, ": substream 0 of stream ", dec(r.stream), " is ", r.leaf_caps.name,
                      ", not the stream's size struct");
        return r;
    }

    if (r.leaf.columns == 0 || r.group.indexes == 0 || r.branch_caps.kind == StructKind::empty) {
        r.error = str(what, ": branches do not index it: the leaf struct ", r.leaf_caps.name,
                      " has no indexes, and its branch struct is ", r.branch_caps.name);
        return r;
    }

    if (m.column < 0 || m.column >= r.leaf.columns) {
        r.error = str(what, ": unknown path: the leaf struct ", r.leaf_caps.name, " has ", dec(r.leaf.columns),
                      m.agg == Agg::count ? " symbols, no symbol " : " indexed columns, no column ", dec(m.column));
        return r;
    }

    const factory::Search want = m.agg == Agg::max ? factory::Search::max : factory::Search::sum;
    if (r.group.search != want) {
        r.error = str(what, ": the column is indexed by ", factory::to_string(r.group.search).data(),
                      " in branches (", r.branch_caps.name, "), the measure is ", agg_name(m.agg));
        return r;
    }

    if (m.agg == Agg::count && r.leaf_caps.count == 0) {
        r.error = str(what, ": the leaf struct ", r.leaf_caps.name, " is a ", kind_name(r.leaf_caps.kind),
                      ", not a symbol struct; COUNT needs one");
        return r;
    }
    return r;
}

// ---------------------------------------------------------------------------
// The checker

namespace detail {

constexpr std::string missing(const Resolved& r, const Measure& m, bool leaf, uint32_t op, const char* why)
{
    const StructCaps& c = leaf ? r.leaf_caps : r.branch_caps;
    return str(measure_text(m), ": the ", leaf ? "leaf" : "branch", " struct ", c.name, " (",
               kind_name(c.kind), ") has no ", query_op_name(op), " for ", agg_name(m.agg), "; ", why);
}

// Whether a struct answers `op` for the measure's aggregate.
constexpr bool has(const StructCaps& c, Agg a, uint32_t op) noexcept {
    return (c.ops(a) & op) != 0;
}

// The symbol class of a COUNT measure sums columns 0 .. of the branch
// struct; it needs the struct to hold the symbols and nothing else.
constexpr std::string class_problem(const Resolved& r, const Measure& m)
{
    if (m.agg != Agg::count || m.op == SeqOpType::EQ || m.op == SeqOpType::EQ_NLT) return {};
    if (!has(r.leaf_caps, Agg::count, q_classes)) {
        return missing(r, m, true, q_classes, "count the symbol itself (EQ)");
    }
    if (!has(r.branch_caps, Agg::count, q_classes)) {
        return missing(r, m, false, q_classes, "count the symbol itself (EQ)");
    }
    if (r.leaf.offset != 0 || r.group.indexes != r.leaf.columns) {
        return str(measure_text(m), ": a symbol class adds columns 0 to ", dec(r.group.indexes - 1),
                   " of the branch struct ", r.branch_caps.name, ", which holds other columns besides the ",
                   dec(r.leaf.columns), " symbols (they start at ", dec(r.leaf.offset), ")");
    }
    return {};
}

// Whether positions of stream `from` translate to stream `to` in a leaf
// (layout stream indexes): through the leaf symbol sequence of the
// structure stream, select of symbol `from` (unless `from` is the structure
// stream) and rank of symbol `to` (unless `to` is).
template <typename L, typename C>
constexpr std::string translation_problem(const L& l, const C& caps, int from, int to)
{
    if (!factory::has_structure_stream(l)) {
        return str("the layout has no structure stream to translate positions with");
    }
    const int S = l.data_streams;
    Resolved r = resolve(l, caps, count(structure, symbol(0)));
    if (!r.error.empty()) {
        return str("the structure stream's symbols: ", r.error);
    }
    if (from != S && !has(r.leaf_caps, Agg::count, q_search_fw)) {
        return str("the leaf struct ", r.leaf_caps.name, " of the structure stream has no search_fw for COUNT; translating selects with it");
    }
    if (to != S && !has(r.leaf_caps, Agg::count, q_prefix)) {
        return str("the leaf struct ", r.leaf_caps.name, " of the structure stream has no prefix for COUNT; translating ranks with it");
    }
    return {};
}

}

template <typename L, typename C>
constexpr std::vector<std::string> check_bound(const L& l, const C& caps, const Ride& ride);

// A ride whose measures take the run's symbol class is checked for every
// class it may get (symbol 0, which every symbol struct has; the run's
// symbol is checked against the struct when the ride runs): each class
// once, a problem once.
template <typename L, typename C>
constexpr std::vector<std::string> check(const L& l, const C& caps, const Ride& ride)
{
    if (!ride.has_args()) {
        return check_bound(l, caps, ride);
    }

    // EQ_NLT is a select, not a class a side accumulator counts: a ride
    // whose class argument is in its side accumulators only (a rank) does
    // not take it.
    bool any_op = false, guide_op = false;
    for (const Measure& x: ride.guide.m) guide_op = guide_op || x.arg_op;
    for (const Measure& x: ride.also) any_op = any_op || x.arg_op;
    any_op = any_op || guide_op;

    constexpr SeqOpType all_ops[] = {SeqOpType::EQ, SeqOpType::NEQ, SeqOpType::LT, SeqOpType::LE,
                                     SeqOpType::GT, SeqOpType::GE, SeqOpType::EQ_NLT};
    std::vector<std::string> out;
    for (SeqOpType op: all_ops)
    {
        if (!any_op && op != SeqOpType::EQ) break;
        if (!guide_op && op == SeqOpType::EQ_NLT) continue;
        for (const std::string& p: check_bound(l, caps, bind(ride, 0, op))) {
            std::string msg = any_op ? str(p, " (with the run's class ", seq_op_name(op), ")") : p;
            bool seen = false;
            for (const std::string& q: out) seen = seen || q == msg;
            if (!seen) out.push_back(msg);
        }
    }
    return out;
}

template <typename L, typename C>
constexpr std::vector<std::string> check_bound(const L& l, const C& caps, const Ride& ride)
{
    std::vector<std::string> out;
    auto problem = [&](const std::string& what) {
        out.push_back(str("ride '", ride.name, "': ", what));
    };

    const Guide& g = ride.guide;
    const bool from_position = ride.start == Start::forward || ride.start == Start::backward;
    const bool bw = ride.start == Start::backward;
    const uint32_t search = bw ? q_search_bw : q_search_fw;

    // The guide.
    int guide_stream = -1;
    Resolved gr[max_guide_measures]{};
    bool guide_ok = true;

    if (g.pred == Pred::leftmost || g.pred == Pred::rightmost)
    {
        if (g.measures() != 0) {
            problem(str("the guide ", pred_name(g.pred), " reads no measure, it has ", dec(g.measures())));
        }
        if (from_position) {
            problem(str("guide ", pred_name(g.pred), ": a leftmost or rightmost descent starts from the root, not ",
                        start_name(ride.start)));
        }
    }
    else
    {
        if (ride.start == Start::uptree) {
            problem(str("guide ", guide_text(g), ": an uptree prefix searches nothing; its guide must be leftmost"));
        }

        if (g.pred == Pred::run) {
            if (g.measures() != 2 || !g.m[1].size) {
                problem(str("the guide run reads a COUNT measure and the size of its stream, it has ", dec(g.measures()),
                            g.measures() == 2 ? " measures, the second not a size" : " measures"));
                guide_ok = false;
            }
            if (ride.start == Start::backward) {
                problem(str("guide ", guide_text(g), ": a run is searched forward only"));
            }
        }
        else if (g.measures() < 1 || (g.pred != Pred::custom && g.measures() != 1)) {
            problem(str("the guide ", pred_name(g.pred), " reads ", g.pred == Pred::custom ? "one or two measures" : "one measure",
                        ", it has ", dec(g.measures())));
            guide_ok = false;
        }

        for (int i = 0; i < max_guide_measures && guide_ok; i++)
        {
            const Measure& m = g.m[i];
            if (!m.valid()) continue;
            gr[i] = resolve(l, caps, m);
            if (!gr[i].error.empty()) {
                problem(str("guide: ", gr[i].error));
                guide_ok = false;
                continue;
            }
            if (guide_stream < 0) {
                guide_stream = gr[i].stream;
            }
            else if (guide_stream != gr[i].stream) {
                problem(str("guide ", guide_text(g), ": its measures are in streams ", dec(guide_stream), " and ",
                            dec(gr[i].stream), "; a leaf position is in one stream"));
                guide_ok = false;
            }
        }

        for (int i = 0; i < max_guide_measures && guide_ok; i++)
        {
            const Measure& m = g.m[i];
            if (!m.valid()) continue;
            const Resolved& r = gr[i];
            std::string cp = detail::class_problem(r, m);
            if (!cp.empty()) {
                problem(str("guide: ", cp));
                continue;
            }

            switch (g.pred) {
                case Pred::ge:
                case Pred::gt:
                    if (m.agg == Agg::count) {
                        problem(str("guide ", guide_text(g), ": ", pred_name(g.pred),
                                    " has no lowering for COUNT; a COUNT guide reaches a rank (reaches)"));
                    }
                    else if (m.agg == Agg::max) {
                        if (from_position) {
                            problem(str("guide ", guide_text(g), " ", start_name(ride.start),
                                        ": MAX structs have no start-relative search (", r.branch_caps.name,
                                        " answers find_fw_ge/gt from its first child only); a MAX guide starts from the root"));
                        }
                        else {
                            if (!detail::has(r.branch_caps, Agg::max, q_search_node)) {
                                problem(str("guide: ", detail::missing(r, m, false, q_search_node, "a MAX guide needs it")));
                            }
                            if (!detail::has(r.leaf_caps, Agg::max, q_search_node)) {
                                problem(str("guide: ", detail::missing(r, m, true, q_search_node, "a MAX guide needs it")));
                            }
                        }
                    }
                    else {
                        if (!detail::has(r.branch_caps, Agg::sum, search)) {
                            problem(str("guide: ", detail::missing(r, m, false, search, "the guide searches with it")));
                        }
                        if (!detail::has(r.leaf_caps, Agg::sum, search) && !detail::has(r.leaf_caps, Agg::sum, q_arith)) {
                            problem(str("guide: ", detail::missing(r, m, true, search,
                                        "the guide searches with it (and it is not the size, which needs no search)")));
                        }
                    }
                    break;

                case Pred::reaches:
                    if (m.agg != Agg::count) {
                        problem(str("guide ", guide_text(g), ": reaches has no lowering for ", agg_name(m.agg),
                                    "; a ", agg_name(m.agg), " guide is ge or gt"));
                    }
                    else {
                        if (!detail::has(r.branch_caps, Agg::count, search)) {
                            problem(str("guide: ", detail::missing(r, m, false, search, "the guide selects with it")));
                        }
                        if (!detail::has(r.leaf_caps, Agg::count, search)) {
                            problem(str("guide: ", detail::missing(r, m, true, search, "the guide selects with it")));
                        }
                        if (m.op == SeqOpType::EQ_NLT) {
                            if (!detail::has(r.branch_caps, Agg::count, q_nlt)) {
                                problem(str("guide: ", detail::missing(r, m, false, q_nlt, "select EQ or a symbol class")));
                            }
                            if (!detail::has(r.leaf_caps, Agg::count, q_nlt)) {
                                problem(str("guide: ", detail::missing(r, m, true, q_nlt, "select EQ or a symbol class")));
                            }
                        }
                    }
                    break;

                case Pred::run:
                    if (i == 0) {
                        if (m.agg != Agg::count) {
                            problem(str("guide ", guide_text(g), ": a run is of a COUNT measure, ", measure_text(m), " is ",
                                        agg_name(m.agg)));
                        }
                        else if (!detail::has(r.leaf_caps, Agg::count, q_run)) {
                            problem(str("guide: ", detail::missing(r, m, true, q_run, "a run ends in the leaf with it")));
                        }
                        else if (!detail::has(r.branch_caps, Agg::count, q_prefix)) {
                            problem(str("guide: ", detail::missing(r, m, false, q_prefix, "a run adds children one by one")));
                        }
                    }
                    else if (!detail::has(r.branch_caps, Agg::sum, q_prefix)) {
                        problem(str("guide: ", detail::missing(r, m, false, q_prefix, "a run reads the children's sizes")));
                    }
                    break;

                case Pred::custom:
                    if (m.agg == Agg::max) {
                        problem(str("guide ", guide_text(g), ": a custom predicate reads additive prefixes; ",
                                    measure_text(m), " is MAX"));
                    }
                    else if (m.op == SeqOpType::EQ_NLT) {
                        problem(str("guide ", guide_text(g), ": ", measure_text(m),
                                    ": EQ_NLT is not a symbol class; a custom predicate counts the classes it needs"));
                    }
                    else {
                        if (!detail::has(r.branch_caps, m.agg, q_prefix)) {
                            problem(str("guide: ", detail::missing(r, m, false, q_prefix, "a custom predicate adds children one by one")));
                        }
                        if (!detail::has(r.leaf_caps, m.agg, q_element)) {
                            problem(str("guide: ", detail::missing(r, m, true, q_element, "a custom predicate adds elements one by one")));
                        }
                    }
                    break;

                default:
                    break;
            }
        }
    }

    // The side accumulators.
    int side_stream = guide_stream;
    for (int i = 0; i < max_side; i++)
    {
        const Measure& m = ride.also[i];
        if (!m.valid()) continue;

        Resolved r = resolve(l, caps, m);
        if (!r.error.empty()) {
            problem(str("side accumulator ", dec(i), ": ", r.error));
            continue;
        }
        if (m.agg == Agg::max) {
            problem(str("side accumulator ", measure_text(m), ": a side accumulator adds prefixes; MAX is not additive"));
            continue;
        }
        if (m.op == SeqOpType::EQ_NLT) {
            problem(str("side accumulator ", measure_text(m), ": EQ_NLT is not a symbol class"));
            continue;
        }
        if (side_stream < 0) {
            side_stream = r.stream;
        }
        else if (side_stream != r.stream) {
            // Stream translation: in a leaf the range the ride passed is
            // translated through the structure stream's symbols, select of
            // the ride's stream symbol and rank of the side's.
            std::string tp = detail::translation_problem(l, caps, side_stream, r.stream);
            if (!tp.empty()) {
                problem(str("side accumulator ", measure_text(m), " is in stream ", dec(r.stream), ", the ride's positions are in stream ",
                            dec(side_stream), ": ", tp));
                continue;
            }
        }
        std::string cp = detail::class_problem(r, m);
        if (!cp.empty()) {
            problem(str("side accumulator ", cp));
            continue;
        }
        if (!detail::has(r.branch_caps, m.agg, q_prefix)) {
            problem(str("side accumulator ", detail::missing(r, m, false, q_prefix, "a side accumulator adds the prefix of the children it passes")));
        }
        if (!detail::has(r.leaf_caps, m.agg, q_prefix) && !detail::has(r.leaf_caps, m.agg, q_arith)) {
            problem(str("side accumulator ", detail::missing(r, m, true, q_prefix, "a side accumulator adds the prefix up to the position")));
        }
    }

    if (ride.start == Start::uptree && ride.sides() == 0) {
        problem("an uptree prefix with no side accumulators computes nothing");
    }

    return out;
}

// The stream of a ride's positions: the guide's, or the side measures'.
template <typename L>
constexpr int ride_stream(const L& l, const Ride& r) noexcept
{
    if (r.guide.m[0].valid()) return resolve_stream(l, r.guide.m[0].stream);
    for (const Measure& m: r.also) {
        if (m.valid()) return resolve_stream(l, m.stream);
    }
    return 0;
}

constexpr std::string problems_text(const std::vector<std::string>& problems)
{
    std::string out;
    for (std::size_t i = 0; i < problems.size(); i++) {
        if (i) out.push_back('\n');
        put(out, problems[i]);
    }
    return out;
}

// ---------------------------------------------------------------------------
// describe()

namespace detail {

constexpr std::string sym_args(const Measure& m) {
    return str(dec(m.column), ", ", m.op == SeqOpType::EQ_NLT ? "EQ_NLT" : seq_op_name(m.op));
}

}

// The primitive a measure lowers to in a branch (leaf = false) or a leaf,
// for the guide (side = false) or as a side accumulator.
constexpr std::string lowering(const Resolved& r, const Measure& m, Pred p, bool bw, bool leaf, bool side)
{
    const StructKind k = leaf ? r.leaf_caps.kind : r.branch_caps.kind;
    const int col = leaf ? m.column : r.branch_column;
    const char* ge_gt = p == Pred::gt ? "GT" : "GE";

    if (side) {
        if (k == StructKind::sized) return bw ? "start - position (size arithmetic)" : "position - start (size arithmetic)";
        if (k == StructKind::symbols) return str("rank(start, position, ", detail::sym_args(m), ")");
        if (k == StructKind::alloc_map) return str("rank(units_from(position, level ", dec(m.column), ")) - rank(units_from(start, level ", dec(m.column), "))");
        if (m.agg == Agg::count) {
            return bw ? str("sum_for_rank(child + 1, start + 1, ", dec(col), ", ", seq_op_name(m.op), ")")
                      : str("sum_for_rank(start, child, ", dec(col), ", ", seq_op_name(m.op), ")");
        }
        return bw ? str("sum(", dec(col), ", child + 1, start + 1)") : str("sum(", dec(col), ", start, child)");
    }

    if (p == Pred::custom) {
        if (leaf) {
            if (k == StructKind::sized) return "a loop over elements, 1 each";
            if (k == StructKind::symbols) return str("a loop over elements, access(i) in class (", detail::sym_args(m), ")");
            return str("a loop over elements, access(", dec(col), ", i)");
        }
        return m.agg == Agg::count
            ? str("a loop over children, sum_for_rank(i, i + 1, ", dec(col), ", ", seq_op_name(m.op), ")")
            : str("a loop over children, access(", dec(col), ", i)");
    }

    switch (m.agg) {
        case Agg::sum:
            if (leaf && k == StructKind::sized) {
                return bw ? "position arithmetic: start - (target - prefix)" : "position arithmetic: start + (target - prefix)";
            }
            return bw ? str("find", ge_gt, "Backward(", dec(col), ", start, target - prefix)")
                      : str("findForward(", ge_gt, ", ", dec(col), ", start, target - prefix)");
        case Agg::max:
            return str(p == Pred::gt ? "find_fw_gt(" : "find_fw_ge(", dec(col), ", key)");
        case Agg::count:
            if (leaf && k == StructKind::alloc_map) {
                return str("select0(units_from(start, level ", dec(m.column), "), rank - prefix), units of level ",
                           dec(m.column), " to level-0 positions");
            }
            if (leaf) {
                return str(bw ? "select_bw(start, rank - prefix, " : "select_fw(start, rank - prefix, ", detail::sym_args(m), ")");
            }
            return str(bw ? "find_for_select_bw(start, rank - prefix, " : "find_for_select_fw(start, rank - prefix, ",
                       dec(col), ", ", m.op == SeqOpType::EQ_NLT ? "EQ_NLT" : seq_op_name(m.op), ")");
        default:
            return "?";
    }
}

template <typename L, typename C>
constexpr std::string describe(const L& l, const C& caps, const Ride& ride)
{
    std::string out = str("ride '", ride.name, "': ", start_name(ride.start), "\n");
    const bool bw = ride.backward();
    const Guide& g = ride.guide;

    put(out, str("  guide: ", guide_text(g), "\n"));
    if (g.pred == Pred::leftmost || g.pred == Pred::rightmost) {
        put(out, str("    branch: the ", g.pred == Pred::leftmost ? "first" : "last", " child\n"));
        put(out, str("    leaf: ", g.pred == Pred::leftmost ? "position 0" : "the end", "\n"));
    }
    for (const Measure& m: g.m)
    {
        if (!m.valid()) continue;
        Resolved r = resolve(l, caps, m);
        if (!r.error.empty()) {
            put(out, str("    error: ", r.error, "\n"));
            continue;
        }
        put(out, str("    ", measure_text(m), ":\n"));
        put(out, str("      branch: struct ", dec(r.leaf.branch), " ", r.branch_caps.name, ", column ", dec(r.branch_column),
                     ": ", lowering(r, m, g.pred, bw, false, false), "\n"));
        put(out, str("      leaf: struct ", dec(r.leaf.leaf), " ", r.leaf_caps.name, ", ",
                     m.agg == Agg::count ? "symbol " : "column ", dec(m.column), ": ",
                     lowering(r, m, g.pred, bw, true, false), "\n"));
    }

    for (const Measure& m: ride.also)
    {
        if (!m.valid()) continue;
        Resolved r = resolve(l, caps, m);
        put(out, str("  also: ", measure_text(m), "\n"));
        if (!r.error.empty()) {
            put(out, str("    error: ", r.error, "\n"));
            continue;
        }
        put(out, str("    branch: struct ", dec(r.leaf.branch), " ", r.branch_caps.name, ", column ", dec(r.branch_column),
                     ": ", lowering(r, m, g.pred, bw, false, true), "\n"));
        const int rs = ride_stream(l, ride);
        if (r.stream != rs && factory::has_structure_stream(l)) {
            // Stream translation: the passed range in structure positions,
            // then in positions of the side's stream.
            Resolved sr = resolve(l, caps, count(structure, symbol(0)));
            const int S = l.data_streams;
            std::string how = rs == S
                ? std::string("the passed structure positions")
                : str("the passed positions of stream ", dec(rs), " as structure positions (select_fw(0, p, ", dec(rs), ", EQ))");
            if (r.stream != S) {
                put(how, str(", as positions of stream ", dec(r.stream), " (rank(0, P, ", dec(r.stream), ", EQ))"));
            }
            put(out, str("    leaf: translated through struct ", dec(sr.leaf.leaf), " ", sr.leaf_caps.name, ": ", how, "\n"));
        }
        put(out, str("    leaf: struct ", dec(r.leaf.leaf), " ", r.leaf_caps.name, ": ",
                     lowering(r, m, g.pred, bw, true, true), "\n"));
    }

    if (ride.start == Start::uptree) {
        put(out, "  not found: none, no search\n");
    }
    else if (g.pred == Pred::leftmost || g.pred == Pred::rightmost) {
        put(out, "  not found: none, the descent always finds\n");
    }
    else if (bw) {
        put(out, "  not found: before the start: the first leaf, position 0, everything from the start back accumulated\n");
    }
    else {
        put(out, str("  not found: after the end: the last leaf, position = its size, everything from the start on accumulated",
                     g.m[0].agg == Agg::max ? " (the MAX guide accumulates nothing)" : "", "\n"));
    }

    std::vector<std::string> problems = check(l, caps, ride);
    for (const std::string& p: problems) {
        put(out, str("  problem: ", p, "\n"));
    }
    return out;
}

}
