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

// Rides on real trees (docs/btfl-rides-design.md, "Item 2: done"): random
// rides of the standard descriptions (find, skip, select, rank, side
// accumulators, the allocation map's select, Multimap's next key) on Map,
// Sequence, Multimap and AllocationMap trees of three levels or more, in the
// memory and the SWMR store. Every ride runs compiled (on the nodes) and
// interpreted (on the item 1 model with the tree's shape); the results must
// be equal field by field, the traces step by step, and both must agree
// with the item 1 reference queries.

#include "tree_aim.hpp"

#include <memoria/api/allocation_map/allocation_map_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/sequence/sequence_api.hpp>

#include <memoria/prototypes/bt/rides/driver.hpp>
#include <memoria/prototypes/bt/rides/shape.hpp>
#include <memoria/prototypes/bt/rides/standard.hpp>
#include <memoria/prototypes/bt/rides/translate.hpp>

#include <catch2/catch_test_macros.hpp>

namespace memoria::tests::model {
namespace {

namespace rs = memoria::bt::rides::standard;

// What a model test of rides keeps: the tree's shape, the content, and
// where the nodes begin in each stream (for positions at boundaries).
struct RideEnv {
    Trace& trace;
    rd::ModelTree shape;
    rd::Content content;
    size_t rides{};
    std::vector<Boundaries> b;

    RideEnv(Trace& t, rd::ModelTree s, rd::Content c): trace(t), shape(std::move(s)), content(std::move(c))
    {
        for (int st = 0; st < shape.streams; st++) {
            b.push_back(boundaries_of(shape, st));
        }
    }
};

// The rank of a symbol class whose select lands at a boundary: the class
// count of [from, p) for an aimed p, one less or one more; past the total
// now and then.
template <typename Seq>
size_t aimed_rank(Rng& rng, const Boundaries& b, const Seq& m, size_t from, size_t sym, SeqOpType op)
{
    size_t total = rm::rank(m, from, m.size(), sym, op);
    if (rng.coin(0.1)) {
        return total + rng(3);
    }
    size_t p = std::max(from, aimed_pos(rng, b));
    size_t r = rm::rank(m, from, p, sym, op);
    switch (rng(4)) {
        case 0:  return r ? r - 1 : 0;
        case 1:  return r + 1;
        default: return r;
    }
}

// The same backward from `from` (inclusive).
template <typename Seq>
size_t aimed_rank_bw(Rng& rng, const Boundaries& b, const Seq& m, size_t from, size_t sym, SeqOpType op)
{
    size_t total = rm::rank(m, 0, std::min(from + 1, m.size()), sym, op);
    if (rng.coin(0.1)) {
        return total + rng(3);
    }
    size_t p = std::min(from + 1, aimed_pos(rng, b));
    size_t r = rm::rank(m, p, std::min(from + 1, m.size()), sym, op);
    switch (rng(4)) {
        case 0:  return r ? r - 1 : 0;
        case 1:  return r + 1;
        default: return r;
    }
}

template <typename Impl>
rd::ModelTree shape_of(const Trace& trace, const Impl& impl)
{
    auto shape = rd::tree_shape(impl);
    trace.expect(static_cast<bool>(shape), "tree_shape() failed");
    trace.expect(shape->nodes[static_cast<size_t>(shape->root)].level >= 2,
                 "the tree has " + std::to_string(shape->nodes[static_cast<size_t>(shape->root)].level + 1) +
                 " levels, the test needs 3 or more");
    return std::move(*shape);
}

// Runs the ride compiled and interpreted, compares the two, returns the
// compiled result with its path.
template <const auto& RD, typename Ctx, typename Target>
auto ride(RideEnv& e, const bt::ReadCtr<Ctx>& impl, const rd::RideStart<typename Ctx::nodes::TreePathT>& start,
          const Target& target, const std::string& what)
{
    constexpr const rd::Ride& R = rd::ride_of(RD);
    e.rides++;

    rd::Trace ct, it;
    auto cr = rd::run<RD>(impl, start, target, &ct);
    e.trace.expect(static_cast<bool>(cr), what + ": the compiled ride failed");

    rd::ModelStart ms;
    if (R.start != rd::Start::root) {
        ms = rd::model_start(e.shape, rd::child_indexes(impl, start.path), start.leaf_pos);
    }

    rd::InterpretedResult ir;
    if constexpr (std::is_same_v<Target, rd::ClassTarget>) {
        // The interpreter runs the description with the run's class bound.
        ir = rd::interpret(e.shape, e.content, rd::bind(R, target.symbol, target.op), ms, target.value, 0, &it);
    }
    else if constexpr (R.guide.pred == rd::Pred::custom) {
        ir = rd::interpret(e.shape, e.content, RD, ms, static_cast<uint64_t>(target), &it);
    }
    else if constexpr (R.guide.m[0].agg == rd::Agg::max) {
        ir = rd::interpret(e.shape, e.content, R, ms, 0, static_cast<int64_t>(target), &it);
    }
    else {
        ir = rd::interpret(e.shape, e.content, R, ms, static_cast<uint64_t>(target), 0, &it);
    }

    if (!(cr->result == ir.result)) {
        e.trace.fail(what + ": compiled " + rd::result_text(cr->result, R) + "; interpreted " + rd::result_text(ir.result, R) +
                     "\ncompiled trace:\n" + rd::trace_text(ct, R) + "interpreted trace:\n" + rd::trace_text(it, R));
    }
    std::string diff = rd::trace_diff(ct, it, R);
    if (!diff.empty()) {
        e.trace.fail(what + ": the traces differ: " + diff + "\ncompiled trace:\n" + rd::trace_text(ct, R) +
                     "interpreted trace:\n" + rd::trace_text(it, R));
    }
    return std::move(*cr);
}

// Runs the sequence compiled and interpreted, compares the two step by
// step, returns the compiled result.
template <const rd::RideSequence& SQ, typename Ctx, typename... Args>
auto sequence(RideEnv& e, const bt::ReadCtr<Ctx>& impl, const rd::RideStart<typename Ctx::nodes::TreePathT>& start,
              const std::tuple<Args...>& args, const std::string& what)
{
    e.rides += static_cast<size_t>(SQ.size());

    rd::SequenceTrace ct, it;
    auto cr = rd::run_sequence<SQ>(impl, start, args, &ct);
    e.trace.expect(static_cast<bool>(cr), what + ": the compiled sequence failed");

    rd::ModelStart ms;
    if (rd::step_start(SQ, 0) == rd::StepStart::caller) {
        ms = rd::model_start(e.shape, rd::child_indexes(impl, start.path), start.leaf_pos);
    }
    std::vector<uint64_t> margs;
    std::apply([&](const auto&... a) { (margs.push_back(static_cast<uint64_t>(a)), ...); }, args);
    auto ir = rd::interpret(e.shape, e.content, SQ, ms, margs, &it);

    if (!(cr->result == ir.result)) {
        e.trace.fail(what + ": compiled\n" + rd::sequence_result_text(cr->result, SQ) + "interpreted\n" +
                     rd::sequence_result_text(ir.result, SQ) + "compiled trace:\n" + rd::sequence_trace_text(ct, SQ) +
                     "interpreted trace:\n" + rd::sequence_trace_text(it, SQ));
    }
    std::string diff = rd::sequence_trace_diff(ct, it, SQ);
    if (!diff.empty()) {
        e.trace.fail(what + ": the traces differ: " + diff);
    }
    return std::move(*cr);
}

// The start of a ride at global position `pos` of stream S: a seek from the
// root (itself checked).
template <typename Ctx>
rd::RideStart<typename Ctx::nodes::TreePathT> start_at(RideEnv& e, const bt::ReadCtr<Ctx>& impl, size_t pos)
{
    auto s = ride<rs::seek>(e, impl, {}, static_cast<uint64_t>(pos), "seek(" + std::to_string(pos) + ")");
    e.trace.expect(s.result.found, "seek(" + std::to_string(pos) + ") found nothing");
    return rd::RideStart<typename Ctx::nodes::TreePathT>{std::move(s.path), s.result.leaf_pos};
}

std::string num(size_t v) { return std::to_string(v); }

// ---------------------------------------------------------------------------
// Map<BigInt, BigInt>: find (MAX), find and seek (SUM), skips, the end.

using MapT = Map<BigInt, BigInt>;

void map_rides(StoreKind kind, const std::string& test, uint64_t seed0)
{
    run_seeds(test, seed0, [&](Trace& trace, Rng& rng) {
        Env env(kind, test);
        auto ctr = env.create<MapT>(ctr_id(11));
        std::vector<int64_t> keys;

        // Sorted keys with gaps; values do not matter here.
        auto append = [&](size_t n) {
            int64_t k = keys.empty() ? 0 : keys.back();
            std::vector<int64_t> ks;
            for (size_t c = 0; c < n; c++) {
                k += 1 + static_cast<int64_t>(rng(8));
                ks.push_back(k);
            }
            size_t done = 0;
            ctr->append([&](auto& buf) {
                size_t batch = std::min<size_t>(n - done, 1000);
                for (size_t c = 0; c < batch; c++) {
                    buf.keys().append(ks[done + c]);
                    buf.values().append(ks[done + c] * 3);
                }
                done += batch;
                return done >= n;
            });
            keys.insert(keys.end(), ks.begin(), ks.end());
        };

        trace.begin(0, "append");
        // The smallest tree of three levels, a little more: many boundaries
        // for its size.
        while (ctr->tree_height() < 3) append(2000);
        append(scaled(2000));

        rd::Content content{
            [&](const rd::Measure&, int, uint64_t) -> uint64_t { return 1; },
            [&](const rd::Measure&, uint64_t i) -> int64_t { return keys[i]; }
        };

        size_t rounds = scaled(12);
        for (size_t round = 0; round < rounds; round++)
        {
            trace.begin(round + 1, "round " + num(round) + ": rides on " + num(keys.size()) + " keys");
            content.clear();
            with_impl<MapT>(trace, kind, ctr, [&](const auto& impl) {
                RideEnv e{trace, shape_of(trace, impl), content};
                const size_t size = keys.size();
                const Boundaries& bd = e.b[0];

                for (size_t q = 0; q < scaled(100); q++)
                {
                    // find (MAX GE and GT): the first key not less than k,
                    // k a key at a boundary or next to one.
                    size_t kp = aimed_pos(rng, bd);
                    int64_t k = kp < size ? keys[kp] + static_cast<int64_t>(rng(3)) - 1 : keys.back() + 1 + static_cast<int64_t>(rng(3));
                    auto f = ride<rs::find_ge>(e, impl, {}, k, "find_ge(" + std::to_string(k) + ")");
                    auto ref = rm::find_ge(keys, k);
                    trace.expect_eq(f.result.acc.also[0], ref.pos, "find_ge(" + std::to_string(k) + "): position");
                    trace.expect_eq(f.result.found, ref.pos < size, "find_ge: found");
                    trace.expect_eq(f.result.exact, ref.found, "find_ge: exact");

                    // The per-container finish hook: the key at the position,
                    // read from the final leaf.
                    int64_t hooked = -1;
                    auto fh = rd::run<rs::find_ge>(impl, {}, k, nullptr, [&](const auto& leaf, const rd::Result& res) {
                        if (res.found) hooked = leaf.template substream<IntList<0, 1>>().access(0, res.leaf_pos);
                    });
                    trace.expect(static_cast<bool>(fh), "find_ge with a finish hook failed");
                    if (ref.pos < size) trace.expect_eq(hooked, keys[ref.pos], "find_ge: the key the finish hook read");

                    auto g = ride<rs::find_gt>(e, impl, {}, k, "find_gt(" + std::to_string(k) + ")");
                    trace.expect_eq(g.result.acc.also[0], rm::find_ge(keys, k + 1).pos, "find_gt: position");

                    // find (SUM GE) and seek (SUM GT) on the size.
                    size_t t = aimed_pos(rng, bd) + rng(2);
                    auto s = ride<rs::find_sum_ge>(e, impl, {}, static_cast<uint64_t>(t), "find_sum_ge(" + num(t) + ")");
                    size_t want = t ? t - 1 : 0;
                    trace.expect_eq(s.result.found, want < size, "find_sum_ge: found");
                    trace.expect_eq(s.result.acc.guide[0], want < size ? want : size, "find_sum_ge: position");

                    auto sk = ride<rs::seek>(e, impl, {}, static_cast<uint64_t>(t), "seek(" + num(t) + ")");
                    trace.expect_eq(sk.result.acc.guide[0], t < size ? t : size, "seek: position");
                    trace.expect_eq(sk.result.after_end, t >= size, "seek: after the end");

                    // Skips from a position, forward and backward.
                    size_t p = aimed_pos(rng, bd, false);
                    auto st = start_at(e, impl, p);
                    size_t n = aimed_fw_distance(rng, bd, p);
                    auto fw = ride<rs::skip_fw>(e, impl, st, static_cast<uint64_t>(n), "skip_fw(" + num(p) + ", " + num(n) + ")");
                    auto rf = rm::skip_fw(size, p, n);
                    trace.expect_eq(fw.result.after_end, rf.after_end, "skip_fw: after the end");
                    trace.expect_eq(p + fw.result.acc.guide[0], rf.pos, "skip_fw: position");

                    n = aimed_bw_distance(rng, bd, p);
                    auto bw = ride<rs::skip_bw>(e, impl, st, static_cast<uint64_t>(n), "skip_bw(" + num(p) + ", " + num(n) + ")");
                    auto rb = rm::skip_bw(size, p, n);
                    trace.expect_eq(bw.result.before_start, rb.before_start, "skip_bw: before the start");
                    if (!rb.before_start) {
                        trace.expect_eq(p - bw.result.acc.guide[0], rb.pos, "skip_bw: position");
                    }
                    else {
                        trace.expect_eq(bw.result.acc.guide[0], p + 1, "skip_bw: passed before the start");
                    }
                }

                // Stream translation with one data stream: the identity, no
                // ride (a ride would stop at the size).
                {
                    using Ctx = typename std::remove_cvref_t<decltype(impl)>::Context;
                    static_assert(std::is_same_v<rd::StructurePos<Ctx>, rd::StreamPos<0>>);
                    auto sel = rd::select<0>(impl, rd::StreamPos<0>{size + 100});
                    trace.expect(static_cast<bool>(sel) && sel->value() == size + 100, "select<0> with one stream: the identity");
                    auto rnk = rd::rank<0>(impl, rd::StructurePos<Ctx>{size + 7});
                    trace.expect(static_cast<bool>(rnk) && rnk->value() == size + 7, "rank<0> with one stream: the identity");
                }

                // The iterator's prefixes (bt_iterator.hpp): a read equal to
                // an uptree ride; with asserts on, a wrong stored prefix
                // fails the check at the next read; an invalidated one is
                // computed again.
                {
                    using Ctx = typename std::remove_cvref_t<decltype(impl)>::Context;
                    size_t p = aimed_pos(rng, bd, false);
                    auto ch = ctr->seek_entry(p);
                    auto* st = dynamic_cast<bt::BlockIterState<Ctx>*>(ch.get());
                    trace.expect(st != nullptr, "a Map chunk is a BlockIterState");
                    trace.expect(st->iter_prefix_valid(), "seek_entry() stores the prefixes");
                    const auto fresh = st->iter_uptree_prefix();
                    trace.expect_eq(static_cast<size_t>(ch->chunk_offset()), static_cast<size_t>(fresh[0]), "chunk_offset() is the uptree prefix");
                    trace.expect_eq(static_cast<size_t>(st->iter_global_position(0)), p, "iter_global_position()");
#ifndef NDEBUG
                    auto wrong = st->iter_leaf_prefix();
                    wrong[0] += 1;
                    st->iter_set_leaf_prefix(wrong);
                    std::string message;
                    {
                        AssertionScope scope;
                        try {
                            (void)ch->chunk_offset();
                        }
                        catch (const AssertionFailure& f) {
                            message = f.message();
                        }
                    }
                    trace.expect(message.find("the iterator's prefixes, set by seek, are [" +
                                              std::to_string(fresh[0] + 1) + "], an uptree ride gives [" +
                                              std::to_string(fresh[0]) + "]") != std::string::npos,
                                 "a wrong prefix fails the check: '" + message + "'");
#endif
                    st->iter_invalidate_prefix();
                    trace.expect_eq(static_cast<size_t>(ch->chunk_offset()), static_cast<size_t>(fresh[0]), "an invalidated prefix is computed again");
                }

                // Leaf scans (ctr_scan_leaves): from a position, steps on to
                // the next leaf, skips in the leaf, to later leaves and from
                // the end, and a stop; every call at the position the steps
                // say, with the prefixes the path gives (iter_check_prefix()
                // at each read, with asserts on).
                {
                    size_t p = aimed_pos(rng, bd, false);
                    auto ch = value_or_throw(impl.ctr_seek_entry(p));
                    size_t expected = p;
                    size_t calls = 0;
                    const size_t max_calls = 3 + rng(20);
                    bool stopped = false;
                    auto scan = impl.template ctr_scan_leaves<0>(ch.get(), [&](const auto& chunk) {
                        const size_t prefix = static_cast<size_t>(chunk.iter_leaf_prefix(0));
                        const size_t pos = static_cast<size_t>(chunk.iter_leaf_position(0));
                        const size_t leaf_size = static_cast<size_t>(chunk.chunk_size());
                        trace.expect_eq(prefix + pos, expected, "ctr_scan_leaves: the position of call " + num(calls));
                        trace.expect_eq(static_cast<size_t>(chunk.iter_uptree_prefix()[0]), prefix, "ctr_scan_leaves: the prefix");
                        if (++calls >= max_calls) {
                            stopped = true;
                            return bt::LeafScanStep::stop();
                        }
                        switch (rng(3)) {
                            case 0:
                                expected = prefix + leaf_size;
                                return bt::LeafScanStep::go_on();
                            default: {
                                const size_t d = rng(3 * std::max<size_t>(leaf_size, 1));
                                expected = prefix + pos + d;
                                return bt::LeafScanStep::skip_to(static_cast<uint64_t>(expected));
                            }
                        }
                    });
                    trace.expect(static_cast<bool>(scan), "ctr_scan_leaves failed");
                    trace.expect_eq(*scan, stopped, "ctr_scan_leaves: stopped");
                    if (!stopped) {
                        trace.expect(expected >= size, "ctr_scan_leaves ended before the end, at " + num(expected));
                    }

                    // From the end: one call there, a skip past it ends the scan.
                    auto at_end = value_or_throw(impl.ctr_seek_entry(size));
                    size_t end_calls = 0;
                    auto from_end = impl.template ctr_scan_leaves<0>(at_end.get(), [&](const auto& chunk) {
                        trace.expect_eq(static_cast<size_t>(chunk.iter_leaf_prefix(0) + chunk.iter_leaf_position(0)), size,
                                        "ctr_scan_leaves from the end: the position");
                        end_calls++;
                        return bt::LeafScanStep::skip_to(static_cast<uint64_t>(size));
                    });
                    trace.expect(static_cast<bool>(from_end) && !*from_end && end_calls == 1, "ctr_scan_leaves from the end");
                }

                auto end = ride<rs::end>(e, impl, {}, uint64_t{0}, "end");
                trace.expect_eq(end.result.acc.also[0], size, "end: the size");
                trace.expect_eq(end.result.leaf_pos, end.result.leaf_size, "end: the position");
                std::cout << test << ": round " << round << ": " << e.rides << " rides" << std::endl;
            });

            // Change the tree at its boundaries: more keys, keys at leaf
            // and node boundaries removed (merges), a run of leaves removed.
            // MEMORIA_MODEL_CHECK_STEPS=1: the tree check after each change
            // of the round; MEMORIA_MODEL_CHECK_ROUND=r: after each removal
            // of round r as well (r + 1, 0 is off).
            const bool check_steps = env_u64("MEMORIA_MODEL_CHECK_STEPS", 0) != 0;
            const bool check_ops = env_u64("MEMORIA_MODEL_CHECK_ROUND", 0) == round + 1;
            auto check = [&](bool on, const std::string& what) {
                if (on) {
                    std::string errors;
                    ctr->check([&](CheckSeverity sev, const U8String& msg) {
                        if (sev == CheckSeverity::ERROR) errors += msg.to_std_string() + "; ";
                    });
                    trace.expect(errors.empty(), "round " + num(round) + ", " + what + ": the tree check failed: " + errors);
                }
            };
            append(scaled(1000));
            check(check_steps, "the tree after the append, " + num(keys.size()) + " keys");
            Boundaries bd = boundaries_of(shape_of(trace, kind, ctr), 0);
            for (size_t c = 0; c < scaled(150) && keys.size() > 10; c++) {
                size_t i = std::min(aimed_pos(rng, bd, false), keys.size() - 1);
                ctr->remove_key(keys[i]);
                keys.erase(keys.begin() + static_cast<ptrdiff_t>(i));
                check(check_ops, "remove_key #" + num(c) + " at " + num(i) + " of " + num(keys.size() + 1));
            }
            check(check_steps, "the tree after the removals, " + num(keys.size()) + " keys");
            if (keys.size() > 2000) {
                bd = boundaries_of(shape_of(trace, kind, ctr), 0);
                auto [from, to] = bd.node_at(0, rng(keys.size()));
                to = std::min(keys.size(), to + bd.node_at(0, std::min(to, keys.size() - 1)).second - to);
                ctr->remove(from, to);
                keys.erase(keys.begin() + static_cast<ptrdiff_t>(from), keys.begin() + static_cast<ptrdiff_t>(to));
                check(check_steps, "the tree after remove(" + num(from) + ", " + num(to) + ")");
            }
            if (rng.coin(0.5)) {
                env.cycle();
                ctr = env.find<MapT>(ctr_id(11));
                check(check_steps, "the tree after the cycle");
            }
        }
    });
}

// ---------------------------------------------------------------------------
// Sequence<4>: select from the root and from positions, rank, side
// accumulators, EQ_NLT both ways.

using SequenceT = Sequence<4>;
using RunT = typename ICtrApi<SequenceT, Profile>::RunT;
constexpr size_t Alphabet = 4;

template <int Sym, SeqOpType Op, typename Ctx>
void sequence_class_rides(RideEnv& e, Rng& rng, const bt::ReadCtr<Ctx>& impl, const std::vector<uint8_t>& m)
{
    const Trace& trace = e.trace;
    const size_t size = m.size();
    const size_t total = rm::rank(m, size, Sym, Op == SeqOpType::EQ_NLT ? SeqOpType::EQ : Op);
    const std::string cls = std::string(rm::op_name(Op)) + " " + num(Sym);
    const Boundaries& bd = e.b[0];
    (void)total;

    // From the root, with the position; ranks that land at boundaries.
    size_t r = Op == SeqOpType::EQ_NLT ? 0 : aimed_rank(rng, bd, m, 0, Sym, Op);
    auto s = ride<rs::select<Sym, Op>>(e, impl, {}, static_cast<uint64_t>(r), "select(" + cls + ", " + num(r) + ")");
    auto ref = rm::select_fw(m, 0, r, Sym, Op);
    trace.expect_eq(s.result.found, ref.has_value(), "select(" + cls + "): found");
    if (ref) trace.expect_eq(s.result.acc.also[0], *ref, "select(" + cls + ", " + num(r) + "): position");

    // The same with the class as the run's argument (the containers' ride).
    auto sc = ride<rs::select_class>(e, impl, {}, rd::ClassTarget{r, Sym, Op}, "select_class(" + cls + ", " + num(r) + ")");
    trace.expect_eq(sc.result.found, s.result.found, "select_class(" + cls + "): found");
    trace.expect_eq(sc.result.leaf_pos, s.result.leaf_pos, "select_class(" + cls + "): the leaf position");

    // From a position, forward and backward.
    size_t p = aimed_pos(rng, bd, false);
    auto st = start_at(e, impl, p);
    size_t rr = Op == SeqOpType::EQ_NLT ? rng(1) : aimed_rank(rng, bd, m, p, Sym, Op);
    auto fw = ride<rs::select_fw<Sym, Op>>(e, impl, st, static_cast<uint64_t>(rr), "select_fw(" + cls + ", " + num(p) + ", " + num(rr) + ")");
    if (Op != SeqOpType::EQ_NLT || rr == 0) {
        auto rf = rm::select_fw(m, p, rr, Sym, Op);
        trace.expect_eq(fw.result.found, rf.has_value(), "select_fw(" + cls + "): found");
        if (rf) trace.expect_eq(p + fw.result.acc.also[0], *rf, "select_fw(" + cls + "): position");
    }
    auto fc = ride<rs::select_class_fw>(e, impl, st, rd::ClassTarget{rr, Sym, Op}, "select_class_fw(" + cls + ", " + num(p) + ", " + num(rr) + ")");
    trace.expect_eq(fc.result.found, fw.result.found, "select_class_fw(" + cls + "): found");
    trace.expect_eq(fc.result.leaf_pos, fw.result.leaf_pos, "select_class_fw(" + cls + "): the leaf position");

    if constexpr (Op != SeqOpType::EQ_NLT) {
        rr = aimed_rank_bw(rng, bd, m, p, Sym, Op);
    }
    auto bw = ride<rs::select_bw<Sym, Op>>(e, impl, st, static_cast<uint64_t>(rr), "select_bw(" + cls + ", " + num(p) + ", " + num(rr) + ")");
    if (Op != SeqOpType::EQ_NLT) {
        auto rb = rm::select_bw(m, p, rr, Sym, Op);
        trace.expect_eq(bw.result.found, rb.has_value(), "select_bw(" + cls + "): found");
        if (rb) trace.expect_eq(p - bw.result.acc.also[0], *rb, "select_bw(" + cls + "): position");
    }
    auto bc = ride<rs::select_class_bw>(e, impl, st, rd::ClassTarget{rr, Sym, Op}, "select_class_bw(" + cls + ", " + num(p) + ", " + num(rr) + ")");
    trace.expect_eq(bc.result.found, bw.result.found, "select_class_bw(" + cls + "): found");
    trace.expect_eq(bc.result.leaf_pos, bw.result.leaf_pos, "select_class_bw(" + cls + "): the leaf position");

    if constexpr (Op != SeqOpType::EQ_NLT) {
        // Rank: the uptree prefix at the start's path, and as one descent.
        auto u = ride<rs::rank_uptree<Sym, Op>>(e, impl, st, uint64_t{0}, "rank_uptree(" + cls + ", " + num(p) + ")");
        trace.expect_eq(u.result.acc.also[0], rm::rank(m, p, Sym, Op), "rank_uptree(" + cls + ", " + num(p) + ")");
        trace.expect_eq(u.result.acc.also[1], p, "rank_uptree: the position");
        auto uc = ride<rs::rank_class>(e, impl, st, rd::ClassTarget{0, Sym, Op}, "rank_class(" + cls + ", " + num(p) + ")");
        trace.expect_eq(uc.result.acc.also[0], rm::rank(m, p, Sym, Op), "rank_class(" + cls + ", " + num(p) + ")");

        auto d = ride<rs::seek_rank<Sym, Op>>(e, impl, {}, static_cast<uint64_t>(p), "seek_rank(" + cls + ", " + num(p) + ")");
        trace.expect_eq(d.result.acc.also[0], rm::rank(m, p, Sym, Op), "seek_rank(" + cls + ", " + num(p) + ")");
        trace.expect_eq(d.result.acc.also[1], rm::rank(m, p, Sym, SeqOpType::NEQ), "seek_rank: NEQ");

        // A skip with the count of the class on the way.
        size_t n = aimed_fw_distance(rng, bd, p);
        auto k = ride<rs::skip_fw_count<Sym, Op>>(e, impl, st, static_cast<uint64_t>(n), "skip_fw_count(" + cls + ", " + num(p) + ", " + num(n) + ")");
        trace.expect_eq(k.result.acc.also[0], rm::rank(m, p, std::min(p + n, size), Sym, Op), "skip_fw_count(" + cls + ")");
    }
}

void sequence_rides(StoreKind kind, const std::string& test, uint64_t seed0)
{
    run_seeds(test, seed0, [&](Trace& trace, Rng& rng) {
        Env env(kind, test);
        auto ctr = env.create<SequenceT>(ctr_id(14), 2048);
        std::vector<uint8_t> m;

        auto insert = [&](size_t at, size_t n, bool runs) {
            std::vector<RunT> rv;
            std::vector<uint8_t> syms;
            while (syms.size() < n) {
                size_t len = std::min<size_t>(n - syms.size(), runs ? rng.in(1, 50) : 1);
                size_t s = rng(Alphabet);
                rv.emplace_back(1, s, len);
                syms.insert(syms.end(), len, static_cast<uint8_t>(s));
            }
            ctr->insert(at, Span<const RunT>(rv.data(), rv.size()));
            m.insert(m.begin() + static_cast<ptrdiff_t>(at), syms.begin(), syms.end());
        };

        trace.begin(0, "insert");
        while (ctr->tree_height() < 3) insert(m.size(), 50000, false);
        insert(m.size(), scaled(50000), false);

        rd::Content content{
            [&](const rd::Measure& meas, int, uint64_t i) -> uint64_t {
                if (meas.size) return 1;
                return rd::pkd::symbol_matches(m[i], static_cast<uint64_t>(meas.column), meas.op) ? 1 : 0;
            },
            [&](const rd::Measure&, uint64_t) -> int64_t { return 0; }
        };

        size_t rounds = scaled(8);
        for (size_t round = 0; round < rounds; round++)
        {
            trace.begin(round + 1, "round " + num(round) + ": rides on " + num(m.size()) + " symbols");
            content.clear();
            with_impl<SequenceT>(trace, kind, ctr, [&](const auto& impl) {
                RideEnv e{trace, shape_of(trace, impl), content};
                for (size_t q = 0; q < scaled(15); q++)
                {
                    sequence_class_rides<0, SeqOpType::EQ>(e, rng, impl, m);

                    // Sequence::rank(start, end) as a sequence of two rides.
                    auto rank_range = [&]<int Sym, SeqOpType Op>() {
                        size_t a = aimed_pos(rng, e.b[0]);
                        size_t b = std::max(a, aimed_pos(rng, e.b[0]) + rng(2));
                        auto r = sequence<rs::rank_range<Sym, Op>>(e, impl, {}, std::tuple{uint64_t{a}, uint64_t{b}},
                                                                   "rank_range(" + num(a) + ", " + num(b) + ")");
                        trace.expect_eq(r.result.steps[0].acc.also[0], rm::rank(m, a, Sym, Op), "rank_range: rank(start)");
                        trace.expect_eq(r.result.steps[1].acc.also[0], rm::rank(m, a, std::min(b, m.size()), Sym, Op),
                                        "rank_range(" + num(a) + ", " + num(b) + ")");

                        // The same two rides with the class as the run's
                        // argument (Sequence::rank(start, end)).
                        const std::string cls = std::string(rm::op_name(Op)) + " " + num(Sym);
                        auto sc = ride<rs::seek_rank_class>(e, impl, {}, rd::ClassTarget{a, Sym, Op},
                                                            "seek_rank_class(" + cls + ", " + num(a) + ")");
                        trace.expect_eq(sc.result.acc.also[0], rm::rank(m, a, Sym, Op), "seek_rank_class: rank(start)");
                        if (a < m.size()) {
                            auto st = start_at(e, impl, a);
                            auto kc = ride<rs::skip_fw_count_class>(e, impl, st, rd::ClassTarget{b - a, Sym, Op},
                                                                    "skip_fw_count_class(" + cls + ", " + num(a) + ", " + num(b - a) + ")");
                            trace.expect_eq(kc.result.acc.also[0], rm::rank(m, a, std::min(b, m.size()), Sym, Op),
                                            "skip_fw_count_class(" + cls + ", " + num(a) + ", " + num(b) + ")");
                        }
                    };
                    rank_range.template operator()<1, SeqOpType::EQ>();
                    rank_range.template operator()<2, SeqOpType::LT>();
                    rank_range.template operator()<0, SeqOpType::NEQ>();
                    sequence_class_rides<2, SeqOpType::EQ>(e, rng, impl, m);
                    sequence_class_rides<1, SeqOpType::NEQ>(e, rng, impl, m);
                    sequence_class_rides<2, SeqOpType::LT>(e, rng, impl, m);
                    sequence_class_rides<1, SeqOpType::LE>(e, rng, impl, m);
                    sequence_class_rides<1, SeqOpType::GT>(e, rng, impl, m);
                    sequence_class_rides<3, SeqOpType::GE>(e, rng, impl, m);
                    sequence_class_rides<2, SeqOpType::EQ_NLT>(e, rng, impl, m);
                    sequence_class_rides<0, SeqOpType::EQ_NLT>(e, rng, impl, m);

                    // The model's EQ_NLT at any rank, as a custom predicate.
                    size_t r = rng(30);
                    auto n2 = ride<rs::select_eq_nlt<2>>(e, impl, {}, static_cast<uint64_t>(r), "select_eq_nlt(2, " + num(r) + ")");
                    auto ref = rm::select_fw(m, 0, r, 2, SeqOpType::EQ_NLT);
                    trace.expect_eq(n2.result.found, ref.has_value(), "select_eq_nlt: found");
                    if (ref) trace.expect_eq(n2.result.acc.also[0], *ref, "select_eq_nlt(2, " + num(r) + "): position");
                }
                std::cout << test << ": round " << round << ": " << e.rides << " rides" << std::endl;
            });

            // Inserts at boundaries (splits), a run of leaves removed
            // (merges).
            {
                Boundaries bd = boundaries_of(shape_of(trace, kind, ctr), 0);
                for (size_t c = 0; c < 10; c++) {
                    insert(std::min(aimed_pos(rng, bd), m.size()), rng.in(1, scaled(2000)), rng.coin());
                }
                bd = boundaries_of(shape_of(trace, kind, ctr), 0);
                auto [from, to] = bd.node_at(0, rng(m.size()));
                if (to < m.size()) to = bd.node_at(0, to).second;
                ctr->remove(from, to);
                m.erase(m.begin() + static_cast<ptrdiff_t>(from), m.begin() + static_cast<ptrdiff_t>(to));
            }
            if (rng.coin(0.5)) {
                env.cycle();
                ctr = env.find<SequenceT>(ctr_id(14));
            }
        }
    });
}

// ---------------------------------------------------------------------------
// AllocationMap: the free unit number r of a level, the free units before a
// position (typed in the adaptor; see coords.hpp).

void alcmap_rides(StoreKind kind, const std::string& test, uint64_t seed0)
{
    run_seeds(test, seed0, [&](Trace& trace, Rng& rng) {
        Env env(kind, test);
        auto ctr = env.create<AllocationMap>(ctr_id(16), 1024);
        rm::AllocationMapModel m;
        constexpr size_t LEVELS = rm::AllocationMapModel::LEVELS;

        size_t initial = 512 * scaled(kind == StoreKind::memory ? 1000 : 2000);
        trace.begin(0, "expand(" + num(initial) + ")");
        ctr->expand(initial);
        m.expand(initial);

        auto mark = [&]() {
            size_t level = rng(LEVELS);
            size_t units = m.units(level);
            size_t unit = rng(units);
            size_t count = std::min(units - unit, rng.in(1, rng.coin(0.8) ? 30 : 3000));
            bool set = rng.coin(0.6);
            if (set) ctr->mark_allocated(unit << level, static_cast<int32_t>(level), count);
            else ctr->mark_unallocated(unit << level, static_cast<int32_t>(level), count);
            m.setup(level, unit, count, set);
        };
        for (size_t c = 0; c < 60; c++) mark();

        // A unit of level L counts at its first level-0 bit.
        rd::Content content{
            [&](const rd::Measure& meas, int, uint64_t i) -> uint64_t {
                if (meas.size) return 1;
                const size_t level = static_cast<size_t>(meas.column);
                return (i & ((size_t{1} << level) - 1)) == 0 && !m.levels[level][i >> level] ? 1 : 0;
            },
            [&](const rd::Measure&, uint64_t) -> int64_t { return 0; },
            // A run's units: 1 at the first level-0 bit of a unit.
            [&](const rd::Measure& meas, int, uint64_t i) -> uint64_t {
                const size_t level = static_cast<size_t>(meas.column);
                return (i & ((size_t{1} << level) - 1)) == 0 ? 1 : 0;
            }
        };

        size_t rounds = scaled(10);
        for (size_t round = 0; round < rounds; round++)
        {
            trace.begin(round + 1, "round " + num(round));
            content.clear();
            with_impl<AllocationMap>(trace, kind, ctr, [&](const auto& impl) {
                RideEnv e{trace, shape_of(trace, impl), content};
                auto level_rides = [&]<int L>() {
                    // The free units before an aimed position: the select
                    // lands at a leaf or node boundary, or next to it.
                    size_t free = m.free_units(L);
                    size_t r = rng.coin(0.1) ? free + rng(2) : m.rank(L, aimed_pos(rng, e.b[0]) >> L) + rng(3) - 1;
                    if (r > free + 1) r = 0;
                    auto s = ride<rs::select0<L>>(e, impl, {}, static_cast<uint64_t>(r), "select0(" + num(L) + ", " + num(r) + ")");
                    auto ref = m.select0(L, 0, r);
                    trace.expect_eq(s.result.found, ref.has_value(), "select0: found");
                    if (ref) trace.expect_eq(s.result.acc.also[0], *ref << L, "select0(" + num(L) + ", " + num(r) + "): position");

                    size_t p = aimed_pos(rng, e.b[0], false);
                    auto u = ride<rs::seek_free_units<L>>(e, impl, {}, static_cast<uint64_t>(p), "seek_free_units(" + num(L) + ", " + num(p) + ")");
                    size_t units_before = (p + (size_t{1} << L) - 1) >> L;
                    trace.expect_eq(u.result.acc.also[0], m.rank(L, units_before), "seek_free_units(" + num(L) + ", " + num(p) + ")");

                    // The containers' rides, with the level as the run's argument.
                    auto sf = ride<rs::select_free>(e, impl, {}, rd::ClassTarget{r, L, SeqOpType::EQ}, "select_free(" + num(L) + ", " + num(r) + ")");
                    trace.expect_eq(sf.result.found, s.result.found, "select_free: found");
                    trace.expect_eq(sf.result.leaf_pos, s.result.leaf_pos, "select_free: the leaf position");

                    auto st = start_at(e, impl, p);
                    auto rf = ride<rs::rank_free>(e, impl, st, rd::ClassTarget{0, L, SeqOpType::EQ}, "rank_free(" + num(L) + ", " + num(p) + ")");
                    trace.expect_eq(rf.result.acc.also[0], m.rank(L, units_before), "rank_free(" + num(L) + ", " + num(p) + ")");

                    // The run of free units from an aligned position.
                    size_t q0 = (aimed_pos(rng, e.b[0], false) >> L) << L;
                    if (q0 < m.size()) {
                        auto sq = start_at(e, impl, q0);
                        auto cf = ride<rs::count_free_run>(e, impl, sq, rd::ClassTarget{0, L, SeqOpType::EQ}, "count_free_run(" + num(L) + ", " + num(q0) + ")");
                        const size_t run = m.count_free(L, q0 >> L);
                        trace.expect_eq(cf.result.acc.guide[0], run, "count_free_run(" + num(L) + ", " + num(q0) + "): the run");
                        trace.expect_eq(cf.result.found, ((q0 >> L) + run) < m.units(L), "count_free_run: found");
                    }
                };
                for (size_t q = 0; q < scaled(20); q++) {
                    level_rides.template operator()<0>();
                    level_rides.template operator()<1>();
                    level_rides.template operator()<3>();
                    level_rides.template operator()<5>();
                    level_rides.template operator()<8>();
                }
                std::cout << test << ": round " << round << ": " << e.rides << " rides" << std::endl;
            });

            for (size_t c = 0; c < 30; c++) mark();
            // Bits at leaf boundaries: the unit just before and just after one.
            {
                Boundaries bd = boundaries_of(shape_of(trace, kind, ctr), 0);
                for (size_t c = 0; c < 20; c++) {
                    size_t level = rng(LEVELS);
                    size_t pos = aimed_pos(rng, bd, false) >> level;
                    size_t count = std::min(m.units(level) - pos, rng.in(1, 3));
                    bool set = rng.coin(0.5);
                    if (set) ctr->mark_allocated(pos << level, static_cast<int32_t>(level), count);
                    else ctr->mark_unallocated(pos << level, static_cast<int32_t>(level), count);
                    m.setup(level, pos, count, set);
                }
            }
            if (rng.coin(0.5)) {
                env.cycle();
                ctr = env.find<AllocationMap>(ctr_id(16));
            }
        }
    });
}

// ---------------------------------------------------------------------------
// Multimap<UBigInt, UBigInt>: from a key's structure position, the next key
// with its values counted on the way.

using MultimapT = Multimap<UBigInt, UBigInt>;

// Stream translation across the tree and in a leaf (translate.hpp): the
// structure position of a key and of a value, and back; compiled, typed,
// against the interpreter and the model.
template <typename Ctx>
void translate_rides(RideEnv& e, Rng& rng, const bt::ReadCtr<Ctx>& impl, const rm::MultimapModel<uint64_t, uint64_t>& m)
{
    const Trace& trace = e.trace;
    using SPos = rd::StructurePos<Ctx>;
    static_assert(std::is_same_v<SPos, rd::StreamPos<2>>);
    static_assert(!std::is_convertible_v<rd::StreamPos<0>, SPos>);
    static_assert(!std::is_convertible_v<SPos, rd::StreamPos<1>>);

    auto structure_of = [&](size_t symbol, size_t k) -> size_t {
        auto p = rm::select_fw(m.structure, 0, k, symbol, SeqOpType::EQ);
        return p ? *p : m.structure.size();
    };

    // select: key k and value v (k and v may be past the end).
    size_t k = aimed_pos(rng, e.b[0]) + rng(2);
    auto sk = rd::select<0>(impl, rd::StreamPos<0>{k});
    trace.expect(static_cast<bool>(sk), "select<0> failed");
    trace.expect_eq(sk->value(), structure_of(0, k), "select<0>(" + num(k) + ")");
    ride<rs::select_in<0>>(e, impl, {}, static_cast<uint64_t>(k), "select_in<0>(" + num(k) + ")");

    size_t v = aimed_pos(rng, e.b[1]) + rng(2);
    auto sv = rd::select<1>(impl, rd::StreamPos<1>{v});
    trace.expect(static_cast<bool>(sv), "select<1> failed");
    trace.expect_eq(sv->value(), structure_of(1, v), "select<1>(" + num(v) + ")");
    ride<rs::select_in<1>>(e, impl, {}, static_cast<uint64_t>(v), "select_in<1>(" + num(v) + ")");

    // rank: the keys and the values before a structure position.
    size_t p = aimed_pos(rng, e.b[2]) + rng(2);
    auto r0 = rd::rank<0>(impl, SPos{p});
    auto r1 = rd::rank<1>(impl, SPos{p});
    trace.expect(r0 && r1, "rank failed");
    const size_t pp = std::min(p, m.structure.size());
    trace.expect_eq(r0->value(), rm::rank(m.structure, pp, 0, SeqOpType::EQ), "rank<0>(" + num(p) + ")");
    trace.expect_eq(r1->value(), rm::rank(m.structure, pp, 1, SeqOpType::EQ), "rank<1>(" + num(p) + ")");
    ride<rs::rank_in<0>>(e, impl, {}, static_cast<uint64_t>(p), "rank_in<0>(" + num(p) + ")");
    ride<rs::rank_in<1>>(e, impl, {}, static_cast<uint64_t>(p), "rank_in<1>(" + num(p) + ")");

    // select then rank is the identity on the stream.
    if (k < m.size()) {
        auto back = rd::rank<0>(impl, *sk);
        trace.expect(back && back->value() == k, "rank<0>(select<0>(" + num(k) + "))");
    }

    // In a leaf: key k's leaf, from a seek; leaf_select and leaf_rank agree
    // with the leaf's share of the model.
    if (k < m.size()) {
        auto seek = ride<rs::seek_key>(e, impl, {}, static_cast<uint64_t>(k), "seek_key(" + num(k) + ")");
        size_t leaf_struct = 0, leaf_values = 0;
        size_t lp = seek.result.leaf_pos;
        auto f = rd::run<rs::seek_key>(impl, {}, static_cast<uint64_t>(k), nullptr, [&](const auto& leaf, const rd::Result& res) {
            leaf_struct = rd::leaf_select<Ctx>(leaf, rd::StreamPos<0>{res.leaf_pos}).value();
            leaf_values = rd::leaf_rank<Ctx, 1>(leaf, SPos{leaf_struct}).value();
        });
        trace.expect(static_cast<bool>(f), "seek_key with a finish hook failed");
        // The leaf's first structure position and first value, from the
        // global positions the side accumulators gave.
        const size_t first_struct = seek.result.acc.also[1] - leaf_struct;
        trace.expect_eq(rm::rank(m.structure, first_struct + leaf_struct, 0, SeqOpType::EQ) -
                        rm::rank(m.structure, first_struct, 0, SeqOpType::EQ), lp, "leaf_select<0>: the keys before it in the leaf");
        trace.expect_eq(rm::rank(m.structure, first_struct + leaf_struct, 1, SeqOpType::EQ) -
                        rm::rank(m.structure, first_struct, 1, SeqOpType::EQ), leaf_values, "leaf_rank<1>");
        trace.expect_eq(m.structure[first_struct + leaf_struct], uint8_t{0}, "leaf_select<0>: a key");
    }
}

inline constexpr rd::Ride seek_structure = rd::ride({
    .name  = "seek_structure",
    .start = rd::from_root,
    .guide = rd::gt(rd::size(rd::structure)),
});

// Backward from a key's structure position to the key `target` keys before
// it, with the values passed in stream 1 and the structure positions.
inline constexpr rd::Ride prev_key_values = rd::ride({
    .name  = "prev_key_values",
    .start = rd::from_position(rd::backward),
    .guide = rd::reaches(rd::count(rd::structure, rd::symbol(0))),
    .also  = {rd::size(rd::stream(1)), rd::size(rd::structure)},
});

// Value number `target` from the root.
inline constexpr rd::Ride seek_value = rd::ride({
    .name  = "seek_value",
    .start = rd::from_root,
    .guide = rd::gt(rd::size(rd::stream(1))),
});

// A skip in stream 1 with the keys and the structure positions passed.
inline constexpr rd::Ride skip_values_count_keys = rd::ride({
    .name  = "skip_values_count_keys",
    .start = rd::from_position(rd::forward),
    .guide = rd::gt(rd::size(rd::stream(1))),
    .also  = {rd::count(rd::structure, rd::symbol(0)), rd::size(rd::structure)},
});

void multimap_rides(StoreKind kind, const std::string& test, uint64_t seed0)
{
    run_seeds(test, seed0, [&](Trace& trace, Rng& rng) {
        Env env(kind, test);
        auto ctr = env.create<MultimapT>(ctr_id(15), 2048);
        rm::MultimapModel<uint64_t, uint64_t> m;
        uint64_t max_key = 0;

        auto append = [&](size_t n) {
            std::vector<std::pair<uint64_t, std::vector<uint64_t>>> entries;
            for (size_t c = 0; c < n; c++) {
                max_key += 1 + rng(8);
                std::vector<uint64_t> v(rng.coin(0.1) ? 0 : rng.in(1, rng.coin(0.9) ? 20 : 600));
                for (auto& x: v) x = rng(1000000000);
                entries.emplace_back(max_key, std::move(v));
            }
            size_t done = 0;
            ctr->append_entries([&](auto& buf) {
                size_t batch = std::min<size_t>(n - done, 500);
                for (size_t c = 0; c < batch; c++) {
                    auto& en = entries[done + c];
                    buf.symbols().append_run(0, 1);
                    buf.keys().append(en.first);
                    if (en.second.size()) {
                        buf.symbols().append_run(1, en.second.size());
                        buf.values().append(en.second);
                    }
                }
                done += batch;
                return done >= n;
            });
            for (auto& en: entries) m.insert_at(m.size(), en.first, en.second);
        };

        trace.begin(0, "append");
        while (ctr->tree_height() < 3) append(1000);
        append(scaled(1000));

        rd::Content content{
            [&](const rd::Measure& meas, int stream, uint64_t i) -> uint64_t {
                if (meas.size) return 1;
                if (stream == 2) return rd::pkd::symbol_matches(m.structure[i], static_cast<uint64_t>(meas.column), meas.op) ? 1 : 0;
                return 0;
            },
            [&](const rd::Measure&, uint64_t i) -> int64_t { return static_cast<int64_t>(m.keys[i]); }
        };

        size_t rounds = scaled(8);
        for (size_t round = 0; round < rounds; round++)
        {
            trace.begin(round + 1, "round " + num(round) + ": rides on " + num(m.size()) + " keys");
            content.clear();
            with_impl<MultimapT>(trace, kind, ctr, [&](const auto& impl) {
                RideEnv e{trace, shape_of(trace, impl), content};
                for (size_t q = 0; q < scaled(100); q++)
                {
                    // A key at a boundary of the keys, of the values (the
                    // key whose values cross it) or of the structure.
                    size_t k;
                    switch (rng(3)) {
                        case 0: k = aimed_pos(rng, e.b[0], false); break;
                        case 1: {
                            size_t vpos = aimed_pos(rng, e.b[1], false);
                            size_t spos = m.values.empty() ? 0 : *rm::select_fw(m.structure, 0, vpos, 1, SeqOpType::EQ);
                            k = rm::rank(m.structure, spos, 0, SeqOpType::EQ);
                            k = k ? k - 1 : 0;
                            break;
                        }
                        default: {
                            size_t spos = aimed_pos(rng, e.b[2], false);
                            k = rm::rank(m.structure, spos + 1, 0, SeqOpType::EQ);
                            k = k ? k - 1 : 0;
                        }
                    }
                    k = std::min(k, m.size() - 1);
                    size_t kp = m.key_structure_pos(k);
                    if (kp + 1 >= m.structure.size()) continue;

                    auto s = ride<seek_structure>(e, impl, {}, static_cast<uint64_t>(kp + 1), "seek_structure(" + num(kp + 1) + ")");
                    rd::RideStart<std::remove_cvref_t<decltype(s.path)>> st{s.path, s.result.leaf_pos};
                    auto nk = ride<rs::next_key_with_values>(e, impl, st, uint64_t{0}, "next_key_with_values(" + num(k) + ")");
                    auto w = m.values_window(k);
                    trace.expect_eq(nk.result.found, k + 1 < m.size(), "next_key_with_values(" + num(k) + "): found");
                    trace.expect_eq(nk.result.acc.also[0], w.size, "next_key_with_values(" + num(k) + "): values");
                    trace.expect_eq(kp + 1 + nk.result.acc.also[1], m.key_structure_pos(k + 1),
                                    "next_key_with_values(" + num(k) + "): the next key's position");
                    // A side accumulator of stream 1, translated in the leaves.
                    trace.expect_eq(nk.result.acc.also[2], w.size, "next_key_with_values(" + num(k) + "): values in stream 1");

                    // Key number k from the root, with the values before it
                    // and its structure position: both sides translated from
                    // stream 0.
                    auto sk = ride<rs::seek_key>(e, impl, {}, static_cast<uint64_t>(k), "seek_key(" + num(k) + ")");
                    trace.expect(sk.result.found, "seek_key(" + num(k) + "): found");
                    trace.expect_eq(sk.result.acc.also[0], w.offset, "seek_key(" + num(k) + "): the first value's ordinal");
                    trace.expect_eq(sk.result.acc.also[1], kp, "seek_key(" + num(k) + "): the key's structure position");

                    // Backward from the next key's structure position to key
                    // k: the values passed, in stream 1.
                    if (k + 1 < m.size()) {
                        size_t nkp = m.key_structure_pos(k + 1);
                        auto s2 = ride<seek_structure>(e, impl, {}, static_cast<uint64_t>(nkp), "seek_structure(" + num(nkp) + ")");
                        rd::RideStart<std::remove_cvref_t<decltype(s2.path)>> st2{s2.path, s2.result.leaf_pos};
                        auto pk = ride<prev_key_values>(e, impl, st2, uint64_t{1}, "prev_key_values(" + num(k + 1) + ")");
                        trace.expect(pk.result.found, "prev_key_values: found");
                        trace.expect_eq(pk.result.acc.also[0], w.size, "prev_key_values(" + num(k + 1) + "): values in stream 1");
                        trace.expect_eq(pk.result.acc.also[1], w.size + 1, "prev_key_values(" + num(k + 1) + "): structure passed");
                    }

                    // A skip in stream 1 that counts the keys it passes
                    // (stream 1 to the structure stream): from the first
                    // value of key k, n values on.
                    if (w.size > 0) {
                        auto vs = ride<seek_value>(e, impl, {}, static_cast<uint64_t>(w.offset), "seek_value(" + num(w.offset) + ")");
                        rd::RideStart<std::remove_cvref_t<decltype(vs.path)>> st3{vs.path, vs.result.leaf_pos};
                        size_t n = aimed_fw_distance(rng, e.b[1], w.offset);
                        auto sv = ride<skip_values_count_keys>(e, impl, st3, static_cast<uint64_t>(n), "skip_values_count_keys(" + num(w.offset) + ", " + num(n) + ")");
                        size_t end = std::min(w.offset + n, m.values.size());
                        // The keys between value w.offset and value end: the
                        // keys whose structure position lies in between.
                        auto value_pos = [&](size_t v) { return *rm::select_fw(m.structure, 0, v, 1, SeqOpType::EQ); };
                        size_t a = value_pos(w.offset);
                        size_t b = end < m.values.size() ? value_pos(end) : m.structure.size();
                        trace.expect_eq(sv.result.acc.also[0], rm::rank(m.structure, b, 0, SeqOpType::EQ) - rm::rank(m.structure, a, 0, SeqOpType::EQ),
                                        "skip_values_count_keys: keys passed");
                        trace.expect_eq(sv.result.acc.also[1], b - a, "skip_values_count_keys: structure passed");
                    }

                    translate_rides(e, rng, impl, m);

                    // The values window of key k as a sequence of two rides:
                    // the key from the root, then the next key from its
                    // structure position.
                    {
                        auto vw = sequence<rs::values_window>(e, impl, {}, std::tuple{uint64_t{k}, uint64_t{1}},
                                                              "values_window(" + num(k) + ")");
                        trace.expect_eq(vw.result.steps[0].acc.also[0], w.offset, "values_window(" + num(k) + "): offset");
                        trace.expect_eq(vw.result.steps[0].acc.also[1], kp, "values_window(" + num(k) + "): key position");
                        trace.expect_eq(vw.result.steps[1].acc.also[0], w.size, "values_window(" + num(k) + "): size");
                        trace.expect_eq(vw.result.steps[1].acc.also[1], w.size, "values_window(" + num(k) + "): size in stream 1");
                        trace.expect_eq(vw.result.steps[1].found, k + 1 < m.size(), "values_window(" + num(k) + "): the next key");
                    }

                    // The keys' own find, MAX on stream 0.
                    size_t kpos = aimed_pos(rng, e.b[0]);
                    uint64_t key = kpos < m.size() ? m.keys[kpos] + rng(3) - 1 : max_key + 1 + rng(3);
                    auto f = ride<rs::find_ge>(e, impl, {}, key, "find_ge(" + std::to_string(key) + ")");
                    auto ref = m.find(key);
                    trace.expect_eq(f.result.acc.also[0], ref.pos, "find_ge: position");
                    trace.expect_eq(f.result.exact, ref.found, "find_ge: exact");
                }
                std::cout << test << ": round " << round << ": " << e.rides << " rides" << std::endl;
            });

            append(scaled(300));
            // Keys at boundaries of the three streams removed (merges, and
            // leaves of values only), some with many values added.
            {
                auto shape = shape_of(trace, kind, ctr);
                Boundaries kb = boundaries_of(shape, 0), sb = boundaries_of(shape, 2);
                for (size_t c = 0; c < 40 && m.size() > 10; c++) {
                    size_t k = rng.coin() ? aimed_pos(rng, kb, false)
                                          : rm::rank(m.structure, aimed_pos(rng, sb, false) + 1, 0, SeqOpType::EQ);
                    k = std::min(k ? k - (rng.coin() ? 1 : 0) : 0, m.size() - 1);
                    uint64_t key = m.keys[k];
                    if (rng.coin(0.7)) {
                        ctr->remove(key);
                        m.remove(key);
                    }
                    else {
                        std::vector<uint64_t> v(rng.in(1, 700));
                        for (auto& x: v) x = rng(1000000000);
                        std::vector<DTTViewType<UBigInt>> views(v.begin(), v.end());
                        ctr->upsert(key, Span<const DTTViewType<UBigInt>>(views.data(), views.size()));
                        m.upsert(key, v);
                    }
                }
            }
            if (rng.coin(0.5)) {
                env.cycle();
                ctr = env.find<MultimapT>(ctr_id(15));
            }
        }
    });
}

}

TEST_CASE("model.rides.map.memory") { map_rides(StoreKind::memory, "model.rides.map.memory", 7001); }
TEST_CASE("model.rides.map.swmr") { map_rides(StoreKind::swmr, "model.rides.map.swmr", 7002); }
TEST_CASE("model.rides.sequence.memory") { sequence_rides(StoreKind::memory, "model.rides.sequence.memory", 7011); }
TEST_CASE("model.rides.sequence.swmr") { sequence_rides(StoreKind::swmr, "model.rides.sequence.swmr", 7012); }
TEST_CASE("model.rides.alcmap.memory") { alcmap_rides(StoreKind::memory, "model.rides.alcmap.memory", 7021); }
TEST_CASE("model.rides.alcmap.swmr") { alcmap_rides(StoreKind::swmr, "model.rides.alcmap.swmr", 7022); }
TEST_CASE("model.rides.multimap.memory") { multimap_rides(StoreKind::memory, "model.rides.multimap.memory", 7031); }
TEST_CASE("model.rides.multimap.swmr") { multimap_rides(StoreKind::swmr, "model.rides.multimap.swmr", 7032); }
TEST_CASE("model.rides.map.cow") { map_rides(StoreKind::cow, "model.rides.map.cow", 7003); }
TEST_CASE("model.rides.sequence.cow") { sequence_rides(StoreKind::cow, "model.rides.sequence.cow", 7013); }
TEST_CASE("model.rides.alcmap.cow") { alcmap_rides(StoreKind::cow, "model.rides.alcmap.cow", 7023); }
TEST_CASE("model.rides.multimap.cow") { multimap_rides(StoreKind::cow, "model.rides.multimap.cow", 7033); }
TEST_CASE("model.rides.map.lmdb") { map_rides(StoreKind::lmdb, "model.rides.map.lmdb", 7004); }
TEST_CASE("model.rides.multimap.lmdb") { multimap_rides(StoreKind::lmdb, "model.rides.multimap.lmdb", 7034); }

}
