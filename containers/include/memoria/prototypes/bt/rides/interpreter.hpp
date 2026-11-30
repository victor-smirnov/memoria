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

// The interpreter: a ride description run on the model (docs/btfl-rides-
// design.md, "In C++", "Three things make rides debuggable").
//
// The model is the content of the container as plain data (the item 1
// model of model.hpp, seen through a Content: the value of a measure at an
// element) and the shape of the tree (a ModelTree: which elements of each
// stream every node covers). The shape is taken from the real tree
// (tree_shape() in shape.hpp) or made up by a test; the measures of a node
// are computed from the content, element by element, never from the
// tree's aggregates. The walk is the one of walk.hpp, so the interpreter and
// the compiled ride visit the same nodes and their traces compare step by
// step; what differs is how a node is searched: here a loop over the
// children and the elements with the predicate's definition, there the
// packed structs' primitives.
//
// Plain C++, no Memoria node types: it runs in unit tests and in gdb.

#include <memoria/prototypes/bt/rides/sequence.hpp>
#include <memoria/prototypes/bt/rides/walk.hpp>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace memoria::bt::rides {

// The shape of a tree: per node the elements of every stream it covers,
// [begin, end), and its children in order.
struct ModelNode {
    int level{};
    std::vector<int> children;
    std::vector<uint64_t> begin;
    std::vector<uint64_t> end;
};

struct ModelTree {
    int streams{};
    int data_streams{};
    int root{-1};
    std::vector<ModelNode> nodes;
};

// The content, as the measures see it. value(m, stream, i): the measure of
// element i of the stream (SUM: the column's value, 1 for a size; COUNT: 1
// when the symbol is in the class). key(m, i): the key of element i for a
// MAX measure (integer keys only).
//
// The interpreter sums value() over ranges through prefix sums per measure,
// built on first use and kept here; clear() them when the content changes.
struct Content {
    std::function<uint64_t(const Measure&, int, uint64_t)> value;
    std::function<int64_t(const Measure&, uint64_t)> key;
    // For a run (Pred::run): the units of the class element i holds, what
    // value() is at i when the element is all of the class (the allocation
    // map: 1 at the first level-0 bit of a unit of the level).
    std::function<uint64_t(const Measure&, int, uint64_t)> units;

    struct Prefix {
        Measure m;
        int stream;
        std::vector<uint64_t> sums;     // sums[i]: the measure over [0, i)
    };
    mutable std::vector<Prefix> prefixes;

    void clear() const { prefixes.clear(); }

    const std::vector<uint64_t>& prefix(const Measure& m, int stream, uint64_t size) const
    {
        for (const Prefix& p: prefixes) {
            if (p.m == m && p.stream == stream && p.sums.size() == size + 1) return p.sums;
        }
        Prefix p{m, stream, std::vector<uint64_t>(size + 1, 0)};
        for (uint64_t i = 0; i < size; i++) {
            p.sums[i + 1] = p.sums[i] + value(m, stream, i);
        }
        prefixes.push_back(std::move(p));
        return prefixes.back().sums;
    }
};

// ---------------------------------------------------------------------------
// Stream translation in a leaf of the model, through the content's structure
// symbols (count(structure, symbol s) is 1 at a symbol s). Positions are
// relative to the leaf. See driver.hpp for the definition.

// The prefix sums of symbol `s` over the whole structure stream.
inline const std::vector<uint64_t>& model_symbol_sums(const ModelTree& t, const Content& c, int s)
{
    const int S = t.data_streams;
    return c.prefix(count(structure, symbol(s)), S, t.nodes[static_cast<size_t>(t.root)].end[static_cast<size_t>(S)]);
}

// The structure position of position p of stream `stream` in leaf n: the
// place of its element number p, or the leaf's structure size.
inline size_t model_to_structure(const ModelTree& t, const Content& c, int n, int stream, size_t p)
{
    const ModelNode& nd = t.nodes[static_cast<size_t>(n)];
    const size_t S = static_cast<size_t>(t.data_streams);
    const uint64_t b = nd.begin[S], e = nd.end[S];
    if (stream == t.data_streams) return p < e - b ? p : e - b;
    const auto& sums = model_symbol_sums(t, c, stream);
    // The first i in [b, e) with sums[i + 1] - sums[b] > p.
    auto it = std::upper_bound(sums.begin() + static_cast<ptrdiff_t>(b) + 1, sums.begin() + static_cast<ptrdiff_t>(e) + 1, sums[b] + p);
    if (it == sums.begin() + static_cast<ptrdiff_t>(e) + 1) return e - b;
    return static_cast<size_t>(it - sums.begin()) - 1 - b;
}

// The elements of stream `stream` before structure position P of leaf n.
inline size_t model_structure_rank(const ModelTree& t, const Content& c, int n, int stream, size_t P)
{
    if (stream == t.data_streams) return P;
    const ModelNode& nd = t.nodes[static_cast<size_t>(n)];
    const uint64_t b = nd.begin[static_cast<size_t>(t.data_streams)];
    const auto& sums = model_symbol_sums(t, c, stream);
    return sums[b + P] - sums[b];
}

inline LeafRange model_translate_range(const ModelTree& t, const Content& c, int n, int stream, LeafRange xs)
{
    return LeafRange{model_structure_rank(t, c, n, stream, xs.begin), model_structure_rank(t, c, n, stream, xs.end)};
}

// Where a ride from a position starts: the model node at every level of the
// path, leaf first, and the position in the leaf.
struct ModelStart {
    std::vector<int> path;
    size_t leaf_pos{};
};

// The model node path of a tree path given by child indexes from the root
// down (index of the level-L node in its parent, for L = height - 2 .. 0).
inline ModelStart model_start(const ModelTree& t, const std::vector<size_t>& child_indexes_top_down, size_t leaf_pos)
{
    ModelStart s;
    std::vector<int> top_down{t.root};
    int node = t.root;
    for (size_t idx: child_indexes_top_down) {
        node = t.nodes[static_cast<size_t>(node)].children.at(idx);
        top_down.push_back(node);
    }
    s.path.assign(top_down.rbegin(), top_down.rend());
    s.leaf_pos = leaf_pos;
    return s;
}

template <typename P = std::nullptr_t>
class ModelWalker {
    const ModelTree& t_;
    const Content& c_;
    const Ride& r_;
    const P* pred_;
    int stream_;
    std::vector<int> path_;
    size_t start_pos_;
    uint64_t target_;
    int64_t key_;
    bool translated_{};     // a side accumulator is in another stream

    const ModelNode& node(int n) const { return t_.nodes[static_cast<size_t>(n)]; }

    int stream_of(const Measure& m) const {
        return m.stream == structure_stream ? t_.data_streams : m.stream;
    }

    // The measure of element i of the ride's stream.
    uint64_t value(const Measure& m, uint64_t i) const { return c_.value(m, stream_of(m), i); }

    // The measure over the elements [a, b) of its stream.
    uint64_t range(const Measure& m, uint64_t a, uint64_t b) const
    {
        if (a >= b) return 0;
        const int s = stream_of(m);
        const auto& p = c_.prefix(m, s, node(t_.root).end[static_cast<size_t>(s)]);
        return p[b] - p[a];
    }

    uint64_t child_measure(int n, size_t ci, const Measure& m) const {
        const ModelNode& ch = node(node(n).children[ci]);
        const int s = stream_of(m);
        return range(m, ch.begin[static_cast<size_t>(s)], ch.end[static_cast<size_t>(s)]);
    }

    int64_t child_max(int n, size_t ci, const Measure& m) const
    {
        const ModelNode& ch = node(node(n).children[ci]);
        const int s = stream_of(m);
        int64_t mx = INT64_MIN;
        for (uint64_t i = ch.begin[static_cast<size_t>(s)]; i < ch.end[static_cast<size_t>(s)]; i++) {
            mx = std::max(mx, c_.key(m, i));
        }
        return mx;
    }

    // The units of child ci of node n (a run).
    uint64_t child_units(int n, size_t ci, const Measure& m) const
    {
        const ModelNode& ch = node(node(n).children[ci]);
        const int s = stream_of(m);
        uint64_t u = 0;
        for (uint64_t i = ch.begin[static_cast<size_t>(s)]; i < ch.end[static_cast<size_t>(s)]; i++) {
            u += c_.units(m, s, i);
        }
        return u;
    }

    // The positions of a node in the ride's direction from `from`.
    template <typename Fn>
    Step scan(size_t n, size_t from, Fn&& fn) const
    {
        if (n == 0) return Step{no_position, false};
        if (r_.backward()) {
            for (size_t i = (from < n ? from : n - 1) + 1; i > 0; i--) {
                if (fn(i - 1)) return Step{i - 1, true};
            }
        }
        else {
            for (size_t i = from; i < n; i++) {
                if (fn(i)) return Step{i, true};
            }
        }
        return Step{no_position, false};
    }

    std::pair<size_t, size_t> passed(size_t from, size_t n, Step st) const
    {
        if (n == 0) return {0, 0};
        if (r_.backward()) {
            const size_t f = from < n ? from : n - 1;
            return st.found ? std::pair<size_t, size_t>{st.chosen + 1, f + 1} : std::pair<size_t, size_t>{0, f + 1};
        }
        if (from >= n) return {n, n};
        return {from, st.found ? st.chosen : n};
    }

    // The guide's step over the n positions of a node, whose measures are
    // given per position: v(m, i) for additive ones, key(m, i) for MAX.
    template <typename V, typename K, typename U>
    Step guide_step(size_t n, size_t from, Accumulated& acc, bool leaf, V&& v, K&& key, U&& units) const
    {
        const Guide& g = r_.guide;
        const Measure& m = g.m[0];
        switch (g.pred)
        {
            case Pred::leftmost:  return Step{0, true};
            case Pred::rightmost: return Step{leaf ? n : n - 1, true};

            case Pred::ge:
            case Pred::gt:
                if (m.agg == Agg::max) {
                    // From the first position of the node: MAX guides start at the root.
                    for (size_t i = 0; i < n; i++) {
                        int64_t k = key(m, i);
                        if (g.pred == Pred::ge ? k >= key_ : k > key_) return Step{i, true};
                    }
                    return Step{no_position, false};
                }
                return scan(n, from, [&](size_t i) {
                    uint64_t x = v(m, i);
                    if (g.pred == Pred::ge ? acc.guide[0] + x >= target_ : acc.guide[0] + x > target_) return true;
                    acc.guide[0] += x;
                    return false;
                });

            case Pred::reaches:
                if (m.op == SeqOpType::EQ_NLT) {
                    // The packed structs' EQ_NLT: the first position where the
                    // count of the symbol passes the rank, or the count of the
                    // smaller symbols does.
                    Measure eq = m, lt = m;
                    eq.op = SeqOpType::EQ;
                    lt.op = SeqOpType::LT;
                    const uint64_t rank = target_ - acc.guide[0];
                    uint64_t eqc = 0, ltc = 0;
                    Step st = scan(n, from, [&](size_t i) {
                        uint64_t e = v(eq, i), l = m.column > 0 ? v(lt, i) : 0;
                        if (eqc + e > rank || ltc + l > rank) return true;
                        eqc += e;
                        ltc += l;
                        return false;
                    });
                    acc.guide[0] += eqc;
                    return st;
                }
                return scan(n, from, [&](size_t i) {
                    uint64_t x = v(m, i);
                    if (acc.guide[0] + x > target_) return true;
                    acc.guide[0] += x;
                    return false;
                });

            case Pred::run:
                if (!c_.units) throw std::logic_error("a run needs the content's units");
                return scan(n, from, [&](size_t i) {
                    uint64_t x = v(m, i);
                    if (x != units(m, i)) return true;
                    acc.guide[0] += x;
                    acc.guide[1] += v(g.m[1], i);
                    return false;
                });

            case Pred::custom:
                if constexpr (!std::is_same_v<P, std::nullptr_t>) {
                    return scan(n, from, [&](size_t i) {
                        uint64_t x0 = v(g.m[0], i);
                        uint64_t x1 = g.m[1].valid() ? v(g.m[1], i) : 0;
                        if ((*pred_)(acc.guide[0] + x0, acc.guide[1] + x1, target_)) return true;
                        acc.guide[0] += x0;
                        acc.guide[1] += x1;
                        return false;
                    });
                }
                else {
                    throw std::logic_error("a custom ride needs its predicate");
                }
        }
        return Step{no_position, false};
    }

public:
    ModelWalker(const ModelTree& t, const Content& c, const Ride& r, const P* pred, const ModelStart& start,
                uint64_t target, int64_t key):
        t_(t), c_(c), r_(r), pred_(pred), path_(start.path), start_pos_(start.leaf_pos), target_(target), key_(key)
    {
        stream_ = -1;
        if (r.guide.m[0].valid()) stream_ = stream_of(r.guide.m[0]);
        for (const Measure& m: r.also) {
            if (stream_ < 0 && m.valid()) stream_ = stream_of(m);
        }
        if (stream_ < 0) stream_ = 0;
        for (const Measure& m: r.also) {
            if (m.valid() && stream_of(m) != stream_) translated_ = true;
        }
    }

    const std::vector<int>& path() const { return path_; }

    bool ok() const { return true; }
    int root() const { return t_.root; }
    int level(int n) const { return node(n).level; }
    size_t children(int n) const { return node(n).children.size(); }
    int child(int n, size_t i) const { return node(n).children.at(i); }

    void set_path(int level, int n)
    {
        if (static_cast<size_t>(level) >= path_.size()) path_.resize(static_cast<size_t>(level) + 1, -1);
        path_[static_cast<size_t>(level)] = n;
    }

    int height() const { return static_cast<int>(path_.size()); }
    int path_node(int level) const { return path_[static_cast<size_t>(level)]; }

    size_t path_child_index(int level) const
    {
        const auto& ch = node(path_[static_cast<size_t>(level)]).children;
        for (size_t i = 0; i < ch.size(); i++) {
            if (ch[i] == path_[static_cast<size_t>(level) - 1]) return i;
        }
        throw std::logic_error("the start path is not a path of the model tree");
    }

    size_t start_pos() const { return start_pos_; }

    size_t leaf_size(int n) const {
        return node(n).end[static_cast<size_t>(stream_)] - node(n).begin[static_cast<size_t>(stream_)];
    }

    // Stream translation in a leaf of the model (see driver.hpp for the
    // definition): through the content's structure symbols.
    size_t to_structure(int n, size_t p) const {
        return model_to_structure(t_, c_, n, stream_, p);
    }

    LeafRange structure_range(int n, size_t from, size_t size, Step st, bool entered) const
    {
        const size_t S = static_cast<size_t>(t_.data_streams);
        const size_t send = node(n).end[S] - node(n).begin[S];
        LeafRange r;
        if (!r_.backward()) {
            r.begin = entered ? 0 : to_structure(n, from);
            r.end = st.found ? to_structure(n, st.chosen) : send;
        }
        else {
            r.begin = st.found ? to_structure(n, st.chosen) + 1 : 0;
            r.end = entered ? send : (size == 0 ? 0 : to_structure(n, from < size ? from : size - 1) + 1);
        }
        if (r.end < r.begin) r.end = r.begin;
        return r;
    }

    void add_sides(int n, bool leaf, size_t a, size_t b, Accumulated& acc, int64_t sign = 1,
                   const LeafRange* xs = nullptr) const
    {
        for (int i = 0; i < max_side; i++)
        {
            const Measure& m = r_.also[i];
            if (!m.valid()) continue;
            uint64_t v = 0;
            const int ms = stream_of(m);
            if (leaf && ms != stream_) {
                if (!xs) throw std::logic_error("a side accumulator of another stream needs the structure range");
                const uint64_t base = node(n).begin[static_cast<size_t>(ms)];
                LeafRange tr = model_translate_range(t_, c_, n, ms, *xs);
                v = range(m, base + tr.begin, base + tr.end);
            }
            else if (leaf) {
                const uint64_t base = node(n).begin[static_cast<size_t>(ms)];
                v = range(m, base + a, base + b);
            }
            else {
                for (size_t c = a; c < b; c++) v += child_measure(n, c, m);
            }
            acc.also[i] += sign > 0 ? v : 0 - v;
        }
    }

    Step branch_step(int n, size_t from, bool, Accumulated& acc) const
    {
        const size_t cn = children(n);
        Step st = guide_step(cn, from, acc, false,
            [&](const Measure& m, size_t i) { return child_measure(n, i, m); },
            [&](const Measure& m, size_t i) { return child_max(n, i, m); },
            [&](const Measure& m, size_t i) { return child_units(n, i, m); });
        if (r_.guide.pred == Pred::leftmost || r_.guide.pred == Pred::rightmost) {
            add_sides(n, false, 0, st.chosen, acc);
            return st;
        }
        auto [a, b] = passed(from, cn, st);
        add_sides(n, false, a, b, acc);
        return st;
    }

    Step leaf_step(int n, size_t from, bool, bool entered, Accumulated& acc) const
    {
        const size_t size = leaf_size(n);
        auto base = [&](const Measure& m) { return node(n).begin[static_cast<size_t>(stream_of(m))]; };
        Step st = guide_step(size, from, acc, true,
            [&](const Measure& m, size_t i) { return value(m, base(m) + i); },
            [&](const Measure& m, size_t i) { return c_.key(m, base(m) + i); },
            [&](const Measure& m, size_t i) { return c_.units(m, stream_of(m), base(m) + i); });
        if (r_.guide.pred == Pred::leftmost || r_.guide.pred == Pred::rightmost) {
            LeafRange xs;
            if (translated_) xs = structure_range(n, 0, size, st, true);
            add_sides(n, true, 0, st.chosen, acc, 1, &xs);
            return st;
        }
        auto [a, b] = passed(from, size, st);
        LeafRange xs;
        if (translated_) xs = structure_range(n, from, size, st, entered);
        add_sides(n, true, a, b, acc, 1, &xs);
        return st;
    }

    void subtract(int n, size_t c, Accumulated& acc) const
    {
        for (int i = 0; i < max_guide_measures; i++) {
            const Measure& m = r_.guide.m[i];
            if (m.valid() && m.agg != Agg::max) acc.guide[i] -= child_measure(n, c, m);
        }
        add_sides(n, false, c, c + 1, acc, -1);
    }

    void branch_prefix(int n, size_t end, Accumulated& acc) const { add_sides(n, false, 0, end, acc); }
    void leaf_prefix(int n, size_t end, Accumulated& acc) const
    {
        LeafRange xs;
        if (translated_) xs = LeafRange{0, to_structure(n, end)};
        add_sides(n, true, 0, end, acc, 1, &xs);
    }

    bool exact(int n, size_t pos) const
    {
        const Measure& m = r_.guide.m[0];
        if (m.agg != Agg::max || pos >= leaf_size(n)) return false;
        return c_.key(m, node(n).begin[static_cast<size_t>(stream_of(m))] + pos) == key_;
    }
};

struct InterpretedResult {
    Result result;
    std::vector<int> path;  // the model nodes, leaf first
};

// Runs a ride on the model. `target` is the guide's target for SUM and
// COUNT, `key` for MAX.
inline InterpretedResult interpret(const ModelTree& t, const Content& c, const Ride& r, const ModelStart& start,
                                   uint64_t target, int64_t key = 0, Trace* trace = nullptr)
{
    ModelWalker<std::nullptr_t> w(t, c, r, nullptr, start, target, key);
    Result res = walk(w, r, trace);
    return InterpretedResult{res, w.path()};
}

template <typename P>
InterpretedResult interpret(const ModelTree& t, const Content& c, const CustomRide<P>& r, const ModelStart& start,
                            uint64_t target, Trace* trace = nullptr)
{
    ModelWalker<P> w(t, c, r.ride, &r.pred, start, target, 0);
    Result res = walk(w, r.ride, trace);
    return InterpretedResult{res, w.path()};
}

// The stream of a ride's positions on the model (the layout's index).
inline int model_ride_stream(const ModelTree& t, const Ride& r)
{
    auto of = [&](const Measure& m) { return m.stream == structure_stream ? t.data_streams : m.stream; };
    if (r.guide.m[0].valid()) return of(r.guide.m[0]);
    for (const Measure& m: r.also) {
        if (m.valid()) return of(m);
    }
    return 0;
}

struct InterpretedSequenceResult {
    SequenceResult result;
    std::vector<int> path;  // the final leaf's model nodes of the last step, leaf first
};

// Runs a sequence on the model: `args` has one argument per step (a key for
// a MAX guide). Starts and targets follow from the sequence as in
// run_sequence() of driver.hpp; a start translated between streams goes
// through the content's structure symbols.
inline InterpretedSequenceResult interpret(const ModelTree& t, const Content& c, const RideSequence& s, const ModelStart& start,
                                           const std::vector<uint64_t>& args, SequenceTrace* trace = nullptr)
{
    const int n = s.size();
    if (static_cast<int>(args.size()) != n) throw std::logic_error("interpret: one argument per step of the sequence");
    InterpretedSequenceResult out;
    out.result.size = n;
    if (trace) trace->assign(static_cast<size_t>(n), Trace{});

    for (int i = 0; i < n; i++)
    {
        const Ride& r = *s.steps[i].ride;
        ModelStart st;
        switch (step_start(s, i)) {
            case StepStart::root: break;
            case StepStart::caller: st = start; break;
            case StepStart::previous: {
                const int from = model_ride_stream(t, *s.steps[i - 1].ride), to = model_ride_stream(t, r);
                st.path = out.path;
                const int leaf = out.path[0];
                size_t pos = out.result.steps[i - 1].leaf_pos;
                if (from != to) {
                    const size_t sp = model_to_structure(t, c, leaf, from, pos);
                    pos = model_structure_rank(t, c, leaf, to, sp);
                }
                st.leaf_pos = pos;
                break;
            }
        }
        const Result* prev = i ? &out.result.steps[i - 1] : nullptr;
        const uint64_t target = s.steps[i].target.from == TargetFrom::argument ? args[static_cast<size_t>(i)]
                                                                                : step_target(s, i, args[static_cast<size_t>(i)], prev);
        Trace* tr = trace ? &(*trace)[static_cast<size_t>(i)] : nullptr;
        InterpretedResult ir = r.guide.m[0].agg == Agg::max
            ? interpret(t, c, r, st, 0, static_cast<int64_t>(target), tr)
            : interpret(t, c, r, st, target, 0, tr);
        out.result.steps[i] = ir.result;
        out.path = std::move(ir.path);
    }
    return out;
}

}
