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

// The compiled ride: one generic driver specialized by the description
// (docs/btfl-rides-design.md, "In C++").
//
//   auto r = rides::run<find_key>(ctr, rides::from_root_start(), key);
//
// The description is a constexpr object passed by reference as a template
// argument; checked<Layout>() runs the checker on it at compile time, so a
// ride that does not fit the container's layout does not compile, with the
// checker's messages. Everything else is static: the layout gives the
// branch and leaf struct and the column of every measure, the predicate the
// primitive (the adaptors of pkd_query.hpp), the start mode the walk
// (walk.hpp). The node functors are dispatched by node type, as every node
// access of the B-tree is; the ride has no virtual call.
//
// A ride has no side effect on the tree: it reads nodes and returns a
// Result and the path to the final leaf. Its work per node depends only on
// the node and the accumulated measures.

#include <memoria/prototypes/bt/rides/caps.hpp>
#include <memoria/prototypes/bt/rides/walk.hpp>

#include <memoria/prototypes/bt/factory/assembly.hpp>

#include <bit>
#include <optional>
#include <tuple>
#include <utility>

namespace memoria::bt::rides {

// Where a ride starts: nothing from the root, a path and a position in the
// leaf otherwise (in the ride's stream).
template <typename TreePathT>
struct RideStart {
    TreePathT path;
    size_t leaf_pos{};
};

// The child indexes a ride read and chose on its way, by level (1 and up):
// the index of the start path's child at the levels it climbed, and the
// child it took at the levels it descended. The iterator's prefixes follow
// from them without another search for a child (bt_c_find.hpp).
//
// An index is set with its level's bit; the others are not initialized, and
// a copy copies the set ones only: a ride sets a few levels (the tree's
// height), and the indexes are made, returned and taken apart on every ride.
inline constexpr size_t max_ride_levels = 32;

struct RideIndexes {
    uint32_t started[max_ride_levels];  // the start path's child at level l
    uint32_t chosen[max_ride_levels];   // the child taken at level l
    uint32_t started_levels{};          // bit l: started[l] is set
    uint32_t chosen_levels{};           // bit l: chosen[l] is set

    RideIndexes() noexcept {}
    RideIndexes(const RideIndexes& other) noexcept { copy_from(other); }
    RideIndexes& operator=(const RideIndexes& other) noexcept {
        copy_from(other);
        return *this;
    }

    bool has_started(size_t l) const noexcept { return (started_levels >> l) & 1u; }
    bool has_chosen(size_t l) const noexcept { return (chosen_levels >> l) & 1u; }

    void set_started(size_t l, size_t idx) noexcept {
        started[l] = static_cast<uint32_t>(idx);
        started_levels |= 1u << l;
    }

    void set_chosen(size_t l, size_t idx) noexcept {
        chosen[l] = static_cast<uint32_t>(idx);
        chosen_levels |= 1u << l;
    }

private:
    void copy_from(const RideIndexes& other) noexcept
    {
        started_levels = other.started_levels;
        chosen_levels = other.chosen_levels;
        for (uint32_t m = started_levels; m; m &= m - 1) {
            const int l = std::countr_zero(m);
            started[l] = other.started[l];
        }
        for (uint32_t m = chosen_levels; m; m &= m - 1) {
            const int l = std::countr_zero(m);
            chosen[l] = other.chosen[l];
        }
    }
};

// The compiled ride's result: the Result and the path to its final leaf (an
// uptree ride leaves it empty: it ends where it started), with the child
// indexes of the ride.
template <typename TreePathT>
struct CompiledResult {
    Result result;
    TreePathT path;
    RideIndexes indexes;
};

// run_into()'s result: the path is the one the ride was given.
struct RideOutcome {
    Result result;
    RideIndexes indexes;
};

// No per-container finish hook.
struct NoFinish {
    template <typename LeafSO>
    void operator()(const LeafSO&, const Result&) const {}
};

namespace detail {

// A measure's place in the layout, all static.
template <typename Ctx, Measure M>
struct Lowered {
    static constexpr const auto& table = Ctx::layout::table;
    using Paths = typename Ctx::layout::Paths;

    static constexpr int stream = resolve_stream(table, M.stream);
    using LeafPath = IntList<stream, M.substream>;
    using BranchPath = typename Paths::template BranchPathOfLeaf<LeafPath>;

    static constexpr size_t leaf_column = static_cast<size_t>(M.column);
    static constexpr size_t branch_offset = static_cast<size_t>(Paths::template leaf_offset<LeafPath>);
    static constexpr size_t branch_column = branch_offset + static_cast<size_t>(M.column);

    template <typename NodeSO>
    static auto leaf(const NodeSO& node) { return node.template substream<LeafPath>(); }

    template <typename NodeSO>
    static auto branch(const NodeSO& node) { return node.template substream<BranchPath>(); }

    template <bool Leaf, typename NodeSO>
    static auto get(const NodeSO& node) {
        if constexpr (Leaf) return node.template substream<LeafPath>();
        else return node.template substream<BranchPath>();
    }
};

template <typename T>
constexpr uint64_t raw(const T& v) noexcept { return static_cast<uint64_t>(v); }

constexpr uint64_t raw(Rank r) noexcept { return r.value(); }

constexpr uint64_t raw(const ClassTarget& t) noexcept { return t.value; }

template <typename T>
constexpr bool is_class_target = std::is_same_v<T, ClassTarget>;

struct FinishFn {
    template <typename NodeSO, typename F, typename R>
    void treeNode(const NodeSO& node, F& f, const R& r) const { f(node, r); }
};

}

template <typename Ctx, const auto& RD, typename Target, typename Finish>
class CompiledWalker {
public:
    static constexpr const Ride& R = ride_of(RD);
    static constexpr bool custom = R.guide.pred == Pred::custom;
    static constexpr bool BW = R.start == Start::backward;

    using Ctr = bt::ReadCtr<Ctx>;
    using Node = typename Ctx::nodes::TreeNodeConstPtr;
    using TreePathT = typename Ctx::nodes::TreePathT;

    static constexpr int stream = ride_stream(Ctx::layout::table, R);
    using SizePath = IntList<stream, 0>;

    template <int I> using G = detail::Lowered<Ctx, R.guide.m[I]>;
    template <int I> using S = detail::Lowered<Ctx, R.also[I]>;

    // Side accumulator I is in another stream than the ride's positions: in
    // a leaf its range is translated through the structure stream's symbols.
    template <int I>
    static constexpr bool translated = R.also[I].valid() && detail::Lowered<Ctx, R.also[I]>::stream != stream;

    static constexpr bool any_translated = translated<0> || translated<1> || translated<2> || translated<3>;

private:
    const Ctr& ctr_;
    // The start path is read in place; the ride's own path is a copy of it
    // made at the first node the ride sets (never for an uptree ride), in a
    // path given to the walker (run_at()'s, or an iterator's, whose storage
    // a pooled iterator keeps: no allocation a ride).
    const TreePathT& start_path_;
    TreePathT& path_;
    bool own_path_{};
    size_t start_pos_;
    const Target& target_;
    std::optional<Error> error_;
    mutable RideIndexes indexes_;

public:
    // The ride's path built in `into` (not the start path).
    CompiledWalker(const Ctr& ctr, const TreePathT& start_path, size_t start_pos, const Target& target,
                   TreePathT& into):
        ctr_(ctr), start_path_(start_path), path_(into), start_pos_(start_pos), target_(target)
    {}

    bool ok() const { return !error_; }
    std::optional<Error>& error() { return error_; }

    // The path to the final leaf; the start path when the ride set none.
    TreePathT& path()
    {
        if (!own_path_) {
            take_start_path();
        }
        return path_;
    }

    const RideIndexes& indexes() const { return indexes_; }

    // The final leaf, without a copy of the path.
    Node final_leaf() const { return own_path_ ? path_.leaf() : start_path_.leaf(); }

    Node root()
    {
        auto r = ctr_.ctr_get_root_node();
        if (!r) {
            error_ = std::move(r.error());
            return Node{};
        }
        return std::move(*r);
    }

    int level(const Node& n) const { return n->level(); }

    Node child(const Node& n, size_t idx)
    {
        const size_t l = static_cast<size_t>(n->level());
        if (l < max_ride_levels) {
            indexes_.set_chosen(l, idx);
        }
        auto r = ctr_.ctr_get_node_child(n, idx);
        if (!r) {
            error_ = std::move(r.error());
            return Node{};
        }
        return std::move(*r);
    }

    // The ride's path made the start path's copy. An empty start path (a
    // ride from the root) empties the path in place: its nodes are released,
    // its storage stays (a vector's assignment would destroy the elements and
    // the resize after it construct them again).
    void take_start_path()
    {
        if (start_path_.size() == 0) {
            path_.resize(0);
        }
        else {
            path_ = start_path_;
        }
        own_path_ = true;
    }

    void set_path(int level, const Node& n)
    {
        if (!own_path_) {
            take_start_path();
        }
        if (static_cast<size_t>(level) >= path_.size()) {
            path_.resize(static_cast<size_t>(level) + 1);
        }
        path_.set(static_cast<size_t>(level), n);
    }

    int height() const { return static_cast<int>(start_path_.size()); }
    Node path_node(int level) const { return start_path_[static_cast<size_t>(level)]; }

    size_t path_child_index(int level) const {
        const size_t l = static_cast<size_t>(level);
        if (l < max_ride_levels && indexes_.has_started(l)) {
            return indexes_.started[l];
        }
        const size_t idx = ctr_.ctr_get_child_idx(start_path_[l], start_path_[l - 1]->id());
        if (l < max_ride_levels) {
            indexes_.set_started(l, idx);
        }
        return idx;
    }

    size_t start_pos() const { return start_pos_; }

    struct ChildrenFn {
        template <typename NodeSO>
        size_t treeNode(const NodeSO& node) const { return node.size(); }
    };

    size_t children(const Node& n) const { return ctr_.branch_dispatcher().dispatch(n, ChildrenFn{}); }

    struct LeafSizeFn {
        template <typename NodeSO>
        size_t treeNode(const NodeSO& node) const { return node.template substream<SizePath>().size(); }
    };

    size_t leaf_size(const Node& n) const { return ctr_.leaf_dispatcher().dispatch(n, LeafSizeFn{}); }

    // The symbol and the class of a measure: the description's, or the run's
    // when the measure takes them (ClassTarget).
    template <Measure M>
    size_t symbol_of() const
    {
        if constexpr (M.arg_symbol) {
            static_assert(detail::is_class_target<Target>, "a ride with a symbol argument runs with a ClassTarget");
            return static_cast<size_t>(target_.symbol);
        }
        else {
            return static_cast<size_t>(M.column);
        }
    }

    template <Measure M>
    SeqOpType op_of() const
    {
        if constexpr (M.arg_op) {
            static_assert(detail::is_class_target<Target>, "a ride with a class argument runs with a ClassTarget");
            return target_.op;
        }
        else {
            return M.op;
        }
    }

    // The column of a measure in a leaf or a branch struct.
    template <typename Lw, Measure M, bool Leaf>
    size_t column_of() const
    {
        if constexpr (M.arg_symbol) {
            return (Leaf ? 0 : Lw::branch_offset) + symbol_of<M>();
        }
        else {
            return Leaf ? Lw::leaf_column : Lw::branch_column;
        }
    }

    template <int I, bool Leaf> size_t gcol() const { return column_of<G<I>, R.guide.m[I], Leaf>(); }
    template <int I, bool Leaf> size_t scol() const { return column_of<S<I>, R.also[I], Leaf>(); }

    // -----------------------------------------------------------------------
    // One node

    // The guide's search in a struct `ss` of a node with adaptor Q. The
    // direction is the description's, so a struct is asked only for what the
    // checker found it has.
    template <typename Q, typename SS>
    Step search(const SS& ss, size_t from, uint64_t& acc, size_t column) const
    {
        constexpr Measure m = R.guide.m[0];
        const size_t n = Q::size(ss);
        if constexpr (m.agg == Agg::max) {
            auto f = Q::max_search(ss, column, target_, R.guide.pred == Pred::gt);
            return f.idx < n ? Step{f.idx, true} : Step{no_position, false};
        }
        else if constexpr (m.agg == Agg::sum) {
            const uint64_t t = detail::raw(target_) - acc;
            pkd::Found<uint64_t> f;
            if constexpr (BW) f = Q::sum_search_bw(ss, column, from, t, R.guide.pred == Pred::gt);
            else f = Q::sum_search_fw(ss, column, from, t, R.guide.pred == Pred::gt);
            acc += f.passed;
            return found_of(f.idx, n);
        }
        else {
            const Rank t{detail::raw(target_) - acc};
            pkd::Found<Rank> f{0, Rank{0}};
            if constexpr (BW) f = Q::count_search_bw(ss, column, from, t, op_of<m>());
            else f = Q::count_search_fw(ss, column, from, t, op_of<m>());
            acc += f.passed.value();
            return found_of(f.idx, n);
        }
    }

    static Step found_of(size_t idx, size_t n) {
        if constexpr (BW) return idx != pkd::npos ? Step{idx, true} : Step{no_position, false};
        else return idx < n ? Step{idx, true} : Step{no_position, false};
    }

    // The measure of child (element) i of a struct, for a loop.
    template <typename Q, typename SS, Measure M, bool Leaf>
    uint64_t element(const SS& ss, size_t column, size_t i) const
    {
        if constexpr (M.agg == Agg::sum) {
            return Q::sum_element(ss, column, i);
        }
        else {
            return Q::count_element(ss, column, i, op_of<M>()).value();
        }
    }

    // The measure over [start, end) of a struct.
    template <typename Q, typename SS, Measure M>
    uint64_t prefix(const SS& ss, size_t column, size_t start, size_t end) const
    {
        if constexpr (M.agg == Agg::sum) {
            return Q::sum_prefix(ss, column, start, end);
        }
        else {
            return Q::count_prefix(ss, column, start, end, op_of<M>()).value();
        }
    }

    // The custom predicate: a loop over the positions from `from`.
    template <bool Leaf, typename NodeSO>
    Step loop(const NodeSO& node, size_t from, Accumulated& acc) const
    {
        auto s0 = G<0>::template get<Leaf>(node);
        using Q0 = pkd::Query<decltype(s0)>;
        const size_t col0 = gcol<0, Leaf>();
        const size_t n = Q0::size(s0);

        auto value1 = [&](size_t i) -> uint64_t {
            if constexpr (R.guide.m[1].valid()) {
                auto s1 = G<1>::template get<Leaf>(node);
                using Q1 = pkd::Query<decltype(s1)>;
                return element<Q1, decltype(s1), R.guide.m[1], Leaf>(s1, gcol<1, Leaf>(), i);
            }
            else {
                return 0;
            }
        };

        auto visit = [&](size_t i) {
            uint64_t v0 = element<Q0, decltype(s0), R.guide.m[0], Leaf>(s0, col0, i);
            uint64_t v1 = value1(i);
            if (RD.pred(acc.guide[0] + v0, acc.guide[1] + v1, target_)) {
                return true;
            }
            acc.guide[0] += v0;
            acc.guide[1] += v1;
            return false;
        };

        if constexpr (BW) {
            if (n == 0) return Step{no_position, false};
            for (size_t i = (from < n ? from : n - 1) + 1; i > 0; i--) {
                if (visit(i - 1)) return Step{i - 1, true};
            }
        }
        else {
            for (size_t i = from; i < n; i++) {
                if (visit(i)) return Step{i, true};
            }
        }
        return Step{no_position, false};
    }

    // The run: in a leaf the struct's run from `from`; in a branch the
    // children from `from` while each is all of the class (its count is the
    // units of its size; the checker admits a run on the allocation map
    // only, whose units of a level these are).
    template <bool Leaf, typename NodeSO>
    Step run_step(const NodeSO& node, size_t from, Accumulated& acc) const
    {
        auto s0 = G<0>::template get<Leaf>(node);
        using Q0 = pkd::Query<decltype(s0)>;
        const size_t n = Q0::size(s0);
        if constexpr (Leaf) {
            auto f = Q0::count_run_fw(s0, gcol<0, true>(), from);
            acc.guide[0] += f.passed.value();
            acc.guide[1] += (f.idx > from ? f.idx - from : 0);
            return found_of(f.idx, n);
        }
        else {
            auto s1 = G<1>::template get<false>(node);
            using Q1 = pkd::Query<decltype(s1)>;
            const Level level{static_cast<uint32_t>(symbol_of<R.guide.m[0]>())};
            for (size_t c = from; c < n; c++) {
                const uint64_t count = prefix<Q0, decltype(s0), R.guide.m[0]>(s0, gcol<0, false>(), c, c + 1);
                const uint64_t size = prefix<Q1, decltype(s1), R.guide.m[1]>(s1, gcol<1, false>(), c, c + 1);
                if (count != units_in(Count{static_cast<CoordValue>(size)}, level).value()) {
                    return Step{c, true};
                }
                acc.guide[0] += count;
                acc.guide[1] += size;
            }
            return Step{no_position, false};
        }
    }

    // The side accumulators over the positions passed: forward [from, to),
    // backward (to, from]. In a leaf, a side accumulator of another stream
    // gets the range `xs` instead: the passed range in structure positions.
    template <bool Leaf, int I, typename NodeSO>
    void side(const NodeSO& node, size_t start, size_t end, Accumulated& acc, const LeafRange* xs) const
    {
        if constexpr (R.also[I].valid()) {
            auto ss = S<I>::template get<Leaf>(node);
            using Q = pkd::Query<decltype(ss)>;
            size_t a = start, b = end;
            if constexpr (Leaf && translated<I>) {
                auto t = translate_range<S<I>::stream>(node, *xs);
                a = t.begin;
                b = t.end;
            }
            acc.also[I] += prefix<Q, decltype(ss), R.also[I]>(ss, scol<I, Leaf>(), a, b);
        }
    }

    template <bool Leaf, typename NodeSO>
    void sides(const NodeSO& node, size_t start, size_t end, Accumulated& acc, const LeafRange* xs = nullptr) const
    {
        if (start >= end && !(Leaf && any_translated)) return;
        side<Leaf, 0>(node, start, end, acc, xs);
        side<Leaf, 1>(node, start, end, acc, xs);
        side<Leaf, 2>(node, start, end, acc, xs);
        side<Leaf, 3>(node, start, end, acc, xs);
    }

    // -----------------------------------------------------------------------
    // Stream translation in a leaf (docs/btfl-rides-design.md, "The model":
    // stream translation). The structure stream's symbol sequence has one
    // symbol per element of every data stream, in their order. A position p
    // of data stream s is the structure position of its element number p
    // (select of symbol s; the leaf's structure size for p = the stream's
    // size). A structure position P gives the elements of data stream t
    // before it (rank of symbol t).
    //
    // The elements of stream t a ride passes in a leaf are those between its
    // start and its end in structure order: forward from just before the
    // start element to just before the element found, backward from just
    // after the element found to just after the start element. A ride that
    // comes into the leaf from its parent starts at the leaf's edge.

    static constexpr int structure_idx = factory::has_structure_stream(Ctx::layout::table)
        ? Ctx::layout::table.data_streams : -1;

    template <typename NodeSO>
    static auto structure_symbols(const NodeSO& node) {
        return node.template substream<IntList<structure_idx, 1>>();
    }

    // The structure position of position p of the ride's stream.
    template <typename NodeSO>
    static size_t to_structure(const NodeSO& node, size_t p)
    {
        auto seq = structure_symbols(node);
        using Q = pkd::Query<decltype(seq)>;
        if constexpr (stream == structure_idx) {
            const size_t n = Q::size(seq);
            return p < n ? p : n;
        }
        else {
            return Q::count_search_fw(seq, static_cast<size_t>(stream), 0, Rank{p}, SeqOpType::EQ).idx;
        }
    }

    // The passed range of a leaf step in structure positions.
    template <typename NodeSO>
    static LeafRange structure_range(const NodeSO& node, size_t from, size_t n, Step st, bool entered)
    {
        auto seq = structure_symbols(node);
        const size_t send = pkd::Query<decltype(seq)>::size(seq);
        LeafRange r;
        if constexpr (!BW) {
            r.begin = entered ? 0 : to_structure(node, from);
            r.end = st.found ? to_structure(node, st.chosen) : send;
        }
        else {
            r.begin = st.found ? to_structure(node, st.chosen) + 1 : 0;
            r.end = entered ? send : (n == 0 ? 0 : to_structure(node, from < n ? from : n - 1) + 1);
        }
        if (r.end < r.begin) r.end = r.begin;
        return r;
    }

    // A range of structure positions as positions of stream T.
    template <int T, typename NodeSO>
    static LeafRange translate_range(const NodeSO& node, LeafRange xs)
    {
        if constexpr (T == structure_idx) {
            return xs;
        }
        else {
            auto seq = structure_symbols(node);
            using Q = pkd::Query<decltype(seq)>;
            return LeafRange{
                Q::count_prefix(seq, static_cast<size_t>(T), 0, xs.begin, SeqOpType::EQ).value(),
                Q::count_prefix(seq, static_cast<size_t>(T), 0, xs.end, SeqOpType::EQ).value()
            };
        }
    }

    // The range the sides add after a step: forward [from, chosen or n),
    // backward (chosen, from] or [0, from].
    static std::pair<size_t, size_t> passed_range(size_t from, size_t n, Step st)
    {
        if (n == 0) return {0, 0};
        if constexpr (BW) {
            const size_t f = from < n ? from : n - 1;
            return st.found ? std::pair<size_t, size_t>{st.chosen + 1, f + 1} : std::pair<size_t, size_t>{0, f + 1};
        }
        if (from >= n) return {n, n};
        return {from, st.found ? st.chosen : n};
    }

    // The sides of a leaf step, with the structure range when a side
    // accumulator is in another stream.
    template <bool Leaf, typename NodeSO>
    void step_sides(const NodeSO& node, size_t a, size_t b, size_t from, size_t n, Step st, bool entered,
                    Accumulated& acc) const
    {
        if constexpr (Leaf && any_translated) {
            const LeafRange xs = structure_range(node, from, n, st, entered);
            sides<Leaf>(node, a, b, acc, &xs);
        }
        else {
            sides<Leaf>(node, a, b, acc);
        }
    }

    template <bool Leaf, typename NodeSO>
    Step node_step(const NodeSO& node, size_t from, bool entered, Accumulated& acc) const
    {
        Step st;
        size_t n;
        if constexpr (R.guide.pred == Pred::leftmost || R.guide.pred == Pred::rightmost) {
            if constexpr (Leaf) n = node.template substream<SizePath>().size();
            else n = node.size();
            // Rightmost ends a leaf at its end, after every element.
            st = Step{R.guide.pred == Pred::leftmost ? 0 : (Leaf ? n : n - 1), true};
            step_sides<Leaf>(node, 0, st.chosen, 0, n, st, true, acc);
            return st;
        }
        else if constexpr (custom) {
            auto s0 = G<0>::template get<Leaf>(node);
            n = pkd::Query<decltype(s0)>::size(s0);
            st = loop<Leaf>(node, from, acc);
        }
        else if constexpr (R.guide.pred == Pred::run) {
            auto s0 = G<0>::template get<Leaf>(node);
            using Q0 = pkd::Query<decltype(s0)>;
            n = Q0::size(s0);
            st = run_step<Leaf>(node, from, acc);
        }
        else {
            auto ss = G<0>::template get<Leaf>(node);
            using Q = pkd::Query<decltype(ss)>;
            n = Q::size(ss);
            st = search<Q>(ss, from, acc.guide[0], gcol<0, Leaf>());
        }
        auto [a, b] = passed_range(from, n, st);
        step_sides<Leaf>(node, a, b, from, n, st, entered, acc);
        return st;
    }

    struct BranchStepFn {
        template <typename NodeSO>
        Step treeNode(const NodeSO& node, const CompiledWalker& w, size_t from, Accumulated& acc) const {
            return w.template node_step<false>(node, from, false, acc);
        }
    };

    struct LeafStepFn {
        template <typename NodeSO>
        Step treeNode(const NodeSO& node, const CompiledWalker& w, size_t from, bool entered, Accumulated& acc) const {
            return w.template node_step<true>(node, from, entered, acc);
        }
    };

    Step branch_step(const Node& n, size_t from, bool, Accumulated& acc) const {
        return ctr_.branch_dispatcher().dispatch(n, BranchStepFn{}, *this, from, acc);
    }

    Step leaf_step(const Node& n, size_t from, bool, bool entered, Accumulated& acc) const {
        return ctr_.leaf_dispatcher().dispatch(n, LeafStepFn{}, *this, from, entered, acc);
    }

    // The clamp: the measures of child c are not passed after all.
    struct SubtractFn {
        template <typename NodeSO>
        void treeNode(const NodeSO& node, const CompiledWalker& w, size_t c, Accumulated& acc) const
        {
            if constexpr (R.guide.m[0].valid() && R.guide.m[0].agg != Agg::max) {
                auto ss = G<0>::branch(node);
                using Q = pkd::Query<decltype(ss)>;
                acc.guide[0] -= w.template prefix<Q, decltype(ss), R.guide.m[0]>(ss, w.template gcol<0, false>(), c, c + 1);
            }
            if constexpr (R.guide.m[1].valid()) {
                auto ss = G<1>::branch(node);
                using Q = pkd::Query<decltype(ss)>;
                acc.guide[1] -= w.template prefix<Q, decltype(ss), R.guide.m[1]>(ss, w.template gcol<1, false>(), c, c + 1);
            }
            Accumulated minus{};
            w.template sides<false>(node, c, c + 1, minus);
            for (int i = 0; i < max_side; i++) acc.also[i] -= minus.also[i];
        }
    };

    void subtract(const Node& n, size_t c, Accumulated& acc) const {
        ctr_.branch_dispatcher().dispatch(n, SubtractFn{}, *this, c, acc);
    }

    struct BranchPrefixFn {
        template <typename NodeSO>
        void treeNode(const NodeSO& node, const CompiledWalker& w, size_t end, Accumulated& acc) const {
            w.template sides<false>(node, 0, end, acc);
        }
    };

    struct LeafPrefixFn {
        template <typename NodeSO>
        void treeNode(const NodeSO& node, const CompiledWalker& w, size_t end, Accumulated& acc) const
        {
            if constexpr (any_translated) {
                const LeafRange xs{0, to_structure(node, end)};
                w.template sides<true>(node, 0, end, acc, &xs);
            }
            else {
                w.template sides<true>(node, 0, end, acc);
            }
        }
    };

    void branch_prefix(const Node& n, size_t end, Accumulated& acc) const {
        ctr_.branch_dispatcher().dispatch(n, BranchPrefixFn{}, *this, end, acc);
    }

    void leaf_prefix(const Node& n, size_t end, Accumulated& acc) const {
        ctr_.leaf_dispatcher().dispatch(n, LeafPrefixFn{}, *this, end, acc);
    }

    struct ExactFn {
        template <typename NodeSO>
        bool treeNode(const NodeSO& node, size_t pos, const Target& target) const
        {
            if constexpr (R.guide.m[0].agg == Agg::max) {
                auto ss = G<0>::leaf(node);
                using Q = pkd::Query<decltype(ss)>;
                return pos < Q::size(ss) && Q::max_element(ss, G<0>::leaf_column, pos) == target;
            }
            else {
                return false;
            }
        }
    };

    bool exact(const Node& n, size_t pos) const {
        return ctr_.leaf_dispatcher().dispatch(n, ExactFn{}, pos, target_);
    }
};

// A start for a ride from the root.
template <typename TreePathT>
RideStart<TreePathT> root_start() { return RideStart<TreePathT>{}; }

// Runs the ride RD (a Ride or a CustomRide, a constexpr object) on the
// container. The target is the guide's: a key for MAX, a number otherwise
// (ignored by leftmost, rightmost and uptree). The finish hook is called with
// the final leaf's node and the result. With `trace` the ride records every
// node it visits.
//
// run_at() is the same with the start path and position given apart, read in
// place: the ride copies the path only where it leaves it.
template <const auto& RD, typename Ctx, typename Target = uint64_t, typename Finish = NoFinish>
Expected<CompiledResult<typename Ctx::nodes::TreePathT>> run_at(
        const bt::ReadCtr<Ctx>& ctr,
        const typename Ctx::nodes::TreePathT& start_path,
        size_t start_pos,
        const Target& target = Target{},
        Trace* trace = nullptr,
        Finish&& finish = Finish{})
{
    static_assert(checked<typename Ctx::layout>(ride_of(RD)));

    using Walker = CompiledWalker<Ctx, RD, Target, std::remove_cvref_t<Finish>>;
    typename Ctx::nodes::TreePathT path;
    // [[indeterminate]]: the walker's ride indexes are written before they
    // are read (RideIndexes' bits); C++26 would zero them (360 bytes a ride).
    Walker w [[indeterminate]] (ctr, start_path, start_pos, target, path);
    Result res = walk(w, ride_of(RD), trace);
    if (!w.ok()) {
        return std::unexpected(std::move(*w.error()));
    }

    if constexpr (!std::is_same_v<std::remove_cvref_t<Finish>, NoFinish>) {
        ctr.leaf_dispatcher().dispatch(w.final_leaf(), detail::FinishFn{}, finish, res);
    }

    if constexpr (ride_of(RD).start != Start::uptree) {
        w.path();   // the start path, when the ride set no node of its own
    }
    // In place: an aggregate temporary would be zeroed whole first (C++26:
    // the ride indexes), then copied.
    using Out = CompiledResult<typename Ctx::nodes::TreePathT>;
    return Expected<Out>(std::in_place, res, std::move(path), w.indexes());
}

// run_into() is run_at() that builds the ride's path in `into` (an
// iterator's path, reused), not in the result. `into` is not the start path.
template <const auto& RD, typename Ctx, typename Target = uint64_t>
Expected<RideOutcome> run_into(
        const bt::ReadCtr<Ctx>& ctr,
        const typename Ctx::nodes::TreePathT& start_path,
        size_t start_pos,
        const Target& target,
        typename Ctx::nodes::TreePathT& into)
{
    static_assert(checked<typename Ctx::layout>(ride_of(RD)));
    static_assert(ride_of(RD).start != Start::uptree, "run_into: an uptree ride builds no path");

    using Walker = CompiledWalker<Ctx, RD, Target, NoFinish>;
    Walker w [[indeterminate]] (ctr, start_path, start_pos, target, into);   // as in run_at()
    Result res = walk(w, ride_of(RD), nullptr);
    if (!w.ok()) {
        return std::unexpected(std::move(*w.error()));
    }
    w.path();   // the start path, when the ride set no node of its own
    return Expected<RideOutcome>(std::in_place, res, w.indexes());   // as in run_at()
}

template <const auto& RD, typename Ctx, typename Target = uint64_t, typename Finish = NoFinish>
Expected<CompiledResult<typename Ctx::nodes::TreePathT>> run(
        const bt::ReadCtr<Ctx>& ctr,
        const RideStart<typename Ctx::nodes::TreePathT>& start,
        const Target& target = Target{},
        Trace* trace = nullptr,
        Finish&& finish = Finish{})
{
    return run_at<RD>(ctr, start.path, start.leaf_pos, target, trace, std::forward<Finish>(finish));
}

// ---------------------------------------------------------------------------
// Sequences of rides (sequence.hpp)

namespace detail {

// Position `pos` of stream `from` in the leaf as a position of stream `to`,
// through the structure stream's symbols (layout stream indexes).
template <int From, int To, typename Ctx>
struct TranslatePositionFn {
    static constexpr int S = Ctx::layout::StructureStreamIdx;

    template <typename LeafSO>
    size_t treeNode(const LeafSO& leaf, size_t pos) const
    {
        if constexpr (From == To) {
            return pos;
        }
        else {
            auto seq = leaf.template substream<IntList<S, 1>>();
            using Q = pkd::Query<decltype(seq)>;
            size_t sp;
            if constexpr (From == S) {
                const size_t n = Q::size(seq);
                sp = pos < n ? pos : n;
            }
            else {
                sp = Q::count_search_fw(seq, static_cast<size_t>(From), 0, Rank{pos}, SeqOpType::EQ).idx;
            }
            if constexpr (To == S) return sp;
            else return Q::count_prefix(seq, static_cast<size_t>(To), 0, sp, SeqOpType::EQ).value();
        }
    }
};

template <typename T>
uint64_t target_number(const T& v) { return static_cast<uint64_t>(v); }

}

template <typename TreePathT>
struct CompiledSequenceResult {
    SequenceResult result;
    TreePathT path;     // the final leaf's path of the last step
};

// Runs the sequence SQ (a constexpr RideSequence) on the container. `args` has
// one argument per step: the target of its guide, or what the step's target
// link adds to the result of the step before. `start` is the caller's
// position, for a step 0 that starts from one. With `trace`, it holds one
// trace per step.
template <const RideSequence& SQ, typename Ctx, typename... Args>
Expected<CompiledSequenceResult<typename Ctx::nodes::TreePathT>> run_sequence(
        const bt::ReadCtr<Ctx>& ctr,
        const RideStart<typename Ctx::nodes::TreePathT>& start,
        const std::tuple<Args...>& args,
        SequenceTrace* trace = nullptr)
{
    static_assert(checked<typename Ctx::layout>(SQ));
    static constexpr int N = SQ.size();
    static_assert(sizeof...(Args) == N, "run_sequence: one argument per step");

    using TreePathT = typename Ctx::nodes::TreePathT;
    CompiledSequenceResult<TreePathT> out;
    out.result.size = N;
    if (trace) trace->assign(static_cast<size_t>(N), Trace{});

    std::optional<Error> error;

    auto step = [&]<int I>() -> bool {
        static constexpr const Ride& R = *SQ.steps[I].ride;
        RideStart<TreePathT> st;
        if constexpr (step_start(SQ, I) == StepStart::caller) {
            st = start;
        }
        else if constexpr (step_start(SQ, I) == StepStart::previous) {
            static constexpr int From = ride_stream(Ctx::layout::table, *SQ.steps[I - 1].ride);
            static constexpr int To = ride_stream(Ctx::layout::table, R);
            st.path = out.path;
            st.leaf_pos = ctr.leaf_dispatcher().dispatch(out.path.leaf(), detail::TranslatePositionFn<From, To, Ctx>{},
                                                         out.result.steps[I - 1].leaf_pos);
        }

        Trace* t = trace ? &(*trace)[static_cast<size_t>(I)] : nullptr;
        const auto& arg = std::get<I>(args);
        Expected<CompiledResult<TreePathT>> r = [&]() {
            if constexpr (SQ.steps[I].target.from == TargetFrom::argument) {
                return run<R>(ctr, st, arg, t);
            }
            else {
                const Result* prev = &out.result.steps[I - 1];
                return run<R>(ctr, st, step_target(SQ, I, detail::target_number(arg), prev), t);
            }
        }();
        if (!r) {
            error = std::move(r.error());
            return false;
        }
        out.result.steps[I] = r->result;
        out.path = std::move(r->path);
        return true;
    };

    [&]<int... I>(std::integer_sequence<int, I...>) {
        (step.template operator()<I>() && ...);
    }(std::make_integer_sequence<int, N>{});

    if (error) {
        return std::unexpected(std::move(*error));
    }
    return out;
}

}
