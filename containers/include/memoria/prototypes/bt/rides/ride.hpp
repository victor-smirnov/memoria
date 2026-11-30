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

// A ride as a value (docs/btfl-rides-design.md, "The model" and "In C++").
//
// A Ride is plain constexpr data: the start mode, the guide (a measure and a
// predicate on its accumulated prefix, or a predicate of the caller over two
// measures), and up to four side accumulators. A measure names a column by
// its path in the layout table and an aggregate kind. Nothing here knows the
// layout: check.hpp checks a description against a layout, driver.hpp runs
// it on real nodes, interpreter.hpp on the model.
//
//   constexpr Ride select_with_position = ride({
//       .name  = "select_with_position",
//       .start = from_root,
//       .guide = reaches(count(path(0, 1), symbol(2))),
//       .also  = { size(stream(0)) },
//   });
//
// The target of the guide (a key, a sum, a rank) is an argument of the run,
// not part of the description. No reflection here; clangd can parse it.

#include <memoria/core/types.hpp>

#include <cstddef>
#include <cstdint>
#include <string>

namespace memoria::bt::rides {

// ---------------------------------------------------------------------------
// Measures

enum class Agg: uint8_t { none, sum, max, count };

constexpr const char* agg_name(Agg a) noexcept
{
    switch (a) {
        case Agg::none:  return "none";
        case Agg::sum:   return "SUM";
        case Agg::max:   return "MAX";
        case Agg::count: return "COUNT";
    }
    return "?";
}

// The structure stream of a BTFL layout, whose index the layout gives (the
// number of data streams).
inline constexpr int structure_stream = -1;

struct StreamRef {
    int stream;
};

constexpr StreamRef stream(int s) noexcept { return StreamRef{s}; }
inline constexpr StreamRef structure{structure_stream};

// (stream, substream, column): leaf struct `substream` of `stream`, its index
// `column`.
struct PathRef {
    int stream;
    int substream;
    int column;
};

constexpr PathRef path(int s, int substream, int column = 0) noexcept { return PathRef{s, substream, column}; }

// A symbol class: the symbols `op` `symbol` (EQ: the symbol itself).
//
// The symbol, or the symbol and the class, can be arguments of the run
// instead (symbol_arg(), class_arg()): the description says which measure
// takes them, the run's target carries them (ClassTarget below), and the
// checker checks the measure for every symbol class it may get. So a
// container whose symbol is a run-time value (a Sequence's select, an
// allocation map's level) has one ride, not one per symbol and class.
struct SymbolRef {
    int symbol;
    SeqOpType op;
    bool arg_symbol{};
    bool arg_op{};
};

constexpr SymbolRef symbol(int s) noexcept { return SymbolRef{s, SeqOpType::EQ}; }
constexpr SymbolRef symbols(SeqOpType op, int s) noexcept { return SymbolRef{s, op}; }

// The symbol is the run's argument; the class is EQ.
constexpr SymbolRef symbol_arg() noexcept { return SymbolRef{0, SeqOpType::EQ, true, false}; }

// The symbol and the class are the run's arguments.
constexpr SymbolRef class_arg() noexcept { return SymbolRef{0, SeqOpType::EQ, true, true}; }

struct Measure {
    Agg agg{Agg::none};
    int stream{};
    int substream{};
    int column{};               // for COUNT: the symbol
    SeqOpType op{SeqOpType::EQ}; // for COUNT: the class of the symbol
    bool size{};                // the stream's size: substream 0, column 0
    bool arg_symbol{};          // for COUNT: the symbol is the run's argument
    bool arg_op{};              // for COUNT: the class is the run's argument

    constexpr bool valid() const noexcept { return agg != Agg::none; }
    constexpr bool has_args() const noexcept { return arg_symbol || arg_op; }
    constexpr bool operator==(const Measure&) const = default;
};

// The target of a run whose description takes a symbol (and a class) as
// arguments: the guide's target and the symbol class of every measure
// that takes them. A ride has one symbol class argument at most.
struct ClassTarget {
    uint64_t value{};
    int symbol{};
    SeqOpType op{SeqOpType::EQ};
};

// The measure with the run's symbol class in place of its arguments.
constexpr Measure bind(Measure m, int symbol, SeqOpType op) noexcept
{
    if (m.arg_symbol) m.column = symbol;
    if (m.arg_op) m.op = op;
    m.arg_symbol = m.arg_op = false;
    return m;
}

// The number of elements of a stream: column 0 of its StreamSize struct.
constexpr Measure size(StreamRef s) noexcept {
    return Measure{Agg::sum, s.stream, 0, 0, SeqOpType::EQ, true};
}

constexpr Measure sum(PathRef p) noexcept {
    return Measure{Agg::sum, p.stream, p.substream, p.column, SeqOpType::EQ, false};
}

constexpr Measure max(PathRef p) noexcept {
    return Measure{Agg::max, p.stream, p.substream, p.column, SeqOpType::EQ, false};
}

// The number of symbols of a class in the symbol struct at `p` (stream,
// substream; the column is ignored).
constexpr Measure count(PathRef p, SymbolRef s) noexcept {
    return Measure{Agg::count, p.stream, p.substream, s.symbol, s.op, false, s.arg_symbol, s.arg_op};
}

// The structure stream's symbols are its substream 1 (substream 0 is its
// StreamSize).
constexpr Measure count(StreamRef s, SymbolRef sym) noexcept {
    return Measure{Agg::count, s.stream, 1, sym.symbol, sym.op, false, sym.arg_symbol, sym.arg_op};
}

// Free units of an allocation map level: the symbol is the level.
constexpr Measure free_units(PathRef p, int level) noexcept {
    return Measure{Agg::count, p.stream, p.substream, level, SeqOpType::EQ, false};
}

// Free units of the level the run gives.
constexpr Measure free_units(PathRef p, SymbolRef level) noexcept {
    return Measure{Agg::count, p.stream, p.substream, level.symbol, SeqOpType::EQ, false, level.arg_symbol, false};
}

// ---------------------------------------------------------------------------
// The guide

// The predicates with a known lowering (the table of the design), plus a
// predicate of the caller.
enum class Pred: uint8_t {
    leftmost,   // no measure: the first child, the first position
    rightmost,  // no measure: the last child, the end of the last leaf
    ge,         // SUM: prefix + v >= target; MAX: max >= key
    gt,         // SUM: prefix + v > target; MAX: max > key
    reaches,    // COUNT: prefix + v > rank (the symbol number `rank`, from 0)
    run,        // COUNT over a size, forward: the end of the run of the class
                // from the start, the first child (element) that is not all
                // of the class; the run's length is the guide's accumulator
    custom      // the caller's monotone predicate on the prefixes of up to
                // two additive measures; lowered to a loop
};

constexpr const char* pred_name(Pred p) noexcept
{
    switch (p) {
        case Pred::leftmost:  return "leftmost";
        case Pred::rightmost: return "rightmost";
        case Pred::ge:        return "ge";
        case Pred::gt:        return "gt";
        case Pred::reaches:   return "reaches";
        case Pred::run:       return "run";
        case Pred::custom:    return "custom";
    }
    return "?";
}

inline constexpr int max_guide_measures = 2;

struct Guide {
    Pred pred{Pred::leftmost};
    Measure m[max_guide_measures]{};
    const char* label{""};      // the custom predicate's name

    constexpr int measures() const noexcept {
        int n = 0;
        for (const Measure& x: m) n += x.valid();
        return n;
    }
};

constexpr Guide leftmost() noexcept { return Guide{Pred::leftmost, {}, ""}; }
constexpr Guide rightmost() noexcept { return Guide{Pred::rightmost, {}, ""}; }
constexpr Guide ge(Measure m) noexcept { return Guide{Pred::ge, {m, {}}, ""}; }
constexpr Guide gt(Measure m) noexcept { return Guide{Pred::gt, {m, {}}, ""}; }
constexpr Guide reaches(Measure m) noexcept { return Guide{Pred::reaches, {m, {}}, ""}; }

// The run of the class of COUNT measure `m` from the start, `size` the size
// of its stream: a child is all of the class when its count is the units of
// its size (the allocation map's units of a level).
constexpr Guide run(Measure m, Measure size) noexcept { return Guide{Pred::run, {m, size}, ""}; }

// A predicate of the caller over one or two additive measures, named for
// descriptions and messages. The run passes the callable (see driver.hpp).
constexpr Guide custom(const char* label, Measure a, Measure b = {}) noexcept {
    return Guide{Pred::custom, {a, b}, label};
}

// ---------------------------------------------------------------------------
// Start

enum class Start: uint8_t {
    root,       // descend from the root
    forward,    // from a position forward: climb while not found, then descend
    backward,   // the same backward
    uptree      // the prefix of the side measures at a position; no search
};

constexpr const char* start_name(Start s) noexcept
{
    switch (s) {
        case Start::root:     return "from the root";
        case Start::forward:  return "from a position forward";
        case Start::backward: return "from a position backward";
        case Start::uptree:   return "the prefix at a position (uptree)";
    }
    return "?";
}

enum class Direction: uint8_t { forward, backward };

inline constexpr Start from_root = Start::root;
inline constexpr Direction forward = Direction::forward;
inline constexpr Direction backward = Direction::backward;
inline constexpr Start uptree_prefix = Start::uptree;

constexpr Start from_position(Direction d) noexcept {
    return d == Direction::forward ? Start::forward : Start::backward;
}

// ---------------------------------------------------------------------------
// The ride

inline constexpr int max_side = 4;

struct Ride {
    const char* name{""};
    Start start{Start::root};
    Guide guide{};
    Measure also[max_side]{};

    constexpr int sides() const noexcept {
        int n = 0;
        for (const Measure& x: also) n += x.valid();
        return n;
    }

    constexpr bool backward() const noexcept { return start == Start::backward; }

    // Whether a measure takes the run's symbol class.
    constexpr bool has_args() const noexcept {
        for (const Measure& x: guide.m) if (x.has_args()) return true;
        for (const Measure& x: also) if (x.has_args()) return true;
        return false;
    }
};

// The ride with the run's symbol class in its measures.
constexpr Ride bind(Ride r, int symbol, SeqOpType op) noexcept
{
    for (Measure& x: r.guide.m) if (x.valid()) x = bind(x, symbol, op);
    for (Measure& x: r.also) if (x.valid()) x = bind(x, symbol, op);
    return r;
}

// The description as written; ride() is where a later step can normalize it.
constexpr Ride ride(const Ride& r) noexcept { return r; }

// A ride with a custom predicate carries the callable with it, so that the
// description is still complete before the ride starts.
//
// The predicate is called as pred(prefix0, prefix1, target) with the
// accumulated prefixes of the guide's measures (from the start of the ride,
// including the candidate child or element) and returns whether the target
// is reached. It must be monotone: once true, true for every longer prefix.
template <typename P>
struct CustomRide {
    Ride ride;
    P pred;
};

template <typename P>
constexpr CustomRide<P> ride(const Ride& r, P pred) noexcept { return CustomRide<P>{r, pred}; }

constexpr const Ride& ride_of(const Ride& r) noexcept { return r; }

template <typename P>
constexpr const Ride& ride_of(const CustomRide<P>& r) noexcept { return r.ride; }

// ---------------------------------------------------------------------------
// Text

constexpr const char* op_text(SeqOpType op) noexcept
{
    switch (op) {
        case SeqOpType::EQ:     return "==";
        case SeqOpType::NEQ:    return "!=";
        case SeqOpType::LT:     return "<";
        case SeqOpType::LE:     return "<=";
        case SeqOpType::GT:     return ">";
        case SeqOpType::GE:     return ">=";
        case SeqOpType::EQ_NLT: return "EQ_NLT";
    }
    return "?";
}

constexpr const char* seq_op_name(SeqOpType op) noexcept
{
    switch (op) {
        case SeqOpType::EQ:     return "EQ";
        case SeqOpType::NEQ:    return "NEQ";
        case SeqOpType::LT:     return "LT";
        case SeqOpType::LE:     return "LE";
        case SeqOpType::GT:     return "GT";
        case SeqOpType::GE:     return "GE";
        case SeqOpType::EQ_NLT: return "EQ_NLT";
    }
    return "?";
}

// A small decimal formatter: constexpr std::format is not there yet.
constexpr std::string dec(long long v)
{
    std::string digits;
    bool neg = v < 0;
    unsigned long long u = neg ? 0ull - static_cast<unsigned long long>(v) : static_cast<unsigned long long>(v);
    do {
        digits.push_back(static_cast<char>('0' + u % 10));
        u /= 10;
    }
    while (u);
    std::string out;
    if (neg) out.push_back('-');
    for (std::size_t i = digits.size(); i > 0; i--) out.push_back(digits[i - 1]);
    return out;
}

// String concatenation with push_back: under UBSan's null checks GCC 16.2
// cannot evaluate std::string's append in a constant expression (see
// profiles/slots.hpp).
constexpr void put(std::string& out, const char* s) {
    for (; *s; s++) out.push_back(*s);
}

constexpr void put(std::string& out, const std::string& s) {
    for (char c: s) out.push_back(c);
}

template <typename... Ts>
constexpr std::string str(const Ts&... parts)
{
    std::string out;
    (put(out, parts), ...);
    return out;
}

constexpr std::string stream_text(int s) {
    return s == structure_stream ? std::string("structure") : str("stream ", dec(s));
}

// The measure as written in a description: size(stream 0),
// max(stream 0, substream 1, column 0), count(structure, symbol 0),
// count(stream 0, substream 1, symbols < 2).
constexpr std::string measure_text(const Measure& m)
{
    switch (m.agg) {
        case Agg::none: return "none";
        case Agg::sum:
            if (m.size) return str("size(", stream_text(m.stream), ")");
            return str("sum(", stream_text(m.stream), ", substream ", dec(m.substream), ", column ", dec(m.column), ")");
        case Agg::max:
            return str("max(", stream_text(m.stream), ", substream ", dec(m.substream), ", column ", dec(m.column), ")");
        case Agg::count: {
            std::string where = m.stream == structure_stream
                ? std::string("structure")
                : str(stream_text(m.stream), ", substream ", dec(m.substream));
            std::string sym = m.arg_op
                ? std::string("the symbol class of the run")
                : m.arg_symbol
                    ? (m.op == SeqOpType::EQ ? std::string("the symbol of the run")
                                             : str("symbols ", op_text(m.op), " the symbol of the run"))
                : m.op == SeqOpType::EQ
                ? str("symbol ", dec(m.column))
                : m.op == SeqOpType::EQ_NLT
                    ? str("symbol ", dec(m.column), " EQ_NLT")
                    : str("symbols ", op_text(m.op), " ", dec(m.column));
            return str("count(", where, ", ", sym, ")");
        }
    }
    return "?";
}

constexpr std::string guide_text(const Guide& g)
{
    switch (g.pred) {
        case Pred::leftmost:  return "leftmost";
        case Pred::rightmost: return "rightmost";
        case Pred::ge:        return str(measure_text(g.m[0]), " >= target");
        case Pred::gt:        return str(measure_text(g.m[0]), " > target");
        case Pred::reaches:   return str(measure_text(g.m[0]), " reaches rank");
        case Pred::run:       return str("the run of ", measure_text(g.m[0]), " over ", measure_text(g.m[1]));
        case Pred::custom: {
            std::string out = str(g.label, "(", measure_text(g.m[0]));
            if (g.m[1].valid()) put(out, str(", ", measure_text(g.m[1])));
            put(out, ", target)");
            return out;
        }
    }
    return "?";
}

}
