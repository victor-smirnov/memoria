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

// Sequence<4> against a stream of symbols: rank and select for every
// SeqOpType, from the root and from a position, and reading runs.

#include "model_driver.hpp"
#include "tree_aim.hpp"

#include <memoria/api/sequence/sequence_api.hpp>

#include <catch2/catch_test_macros.hpp>

namespace memoria::tests::model {
namespace {

constexpr size_t Alphabet = 4;
using SequenceT = Sequence<Alphabet>;
using RunT = typename ICtrApi<SequenceT, Profile>::RunT;

constexpr SeqOpType class_ops[] = {
    SeqOpType::EQ, SeqOpType::NEQ, SeqOpType::LT, SeqOpType::LE, SeqOpType::GT, SeqOpType::GE
};

std::vector<uint8_t> decode(const std::vector<RunT>& runs)
{
    std::vector<uint8_t> out;
    for (const auto& r: runs) {
        for (size_t c = 0; c < r.full_run_length(); c++) {
            out.push_back(static_cast<uint8_t>(r.symbol(c)));
        }
    }
    return out;
}

// Random runs of one symbol, and sometimes of a pattern of two or three.
// With `max_run` 1, random symbols, which compress least. With `max_run` 0,
// patterns of two or three repeated up to 60 times: a run split inside its
// pattern becomes two runs on each side.
std::vector<RunT> random_runs(Rng& rng, size_t symbols, size_t max_run)
{
    std::vector<RunT> runs;
    size_t total = 0;
    while (total < symbols)
    {
        size_t remainder = symbols - total;
        if (max_run == 0) {
            size_t plen = rng.in(2, 3);
            uint64_t pattern = 0;
            for (size_t c = 0; c < plen; c++) {
                pattern |= rng(Alphabet) << (c * 2);
            }
            size_t reps = std::min<size_t>(remainder / plen, rng.in(1, 60));
            if (reps == 0) {
                runs.emplace_back(1, rng(Alphabet), remainder);
                total += remainder;
            }
            else {
                runs.emplace_back(plen, pattern, reps);
                total += reps * plen;
            }
        }
        else if (max_run <= 1 || rng.coin(0.8)) {
            size_t len = std::min<size_t>(remainder, rng.in(1, std::max<size_t>(1, std::min<size_t>(max_run, rng.coin(0.8) ? 3 : 100))));
            runs.emplace_back(1, rng(Alphabet), len);
            total += len;
        }
        else {
            size_t plen = rng.in(2, 3);
            uint64_t pattern = 0;
            for (size_t c = 0; c < plen; c++) {
                pattern |= rng(Alphabet) << (c * 2);
            }
            size_t reps = std::max<size_t>(1, std::min<size_t>(remainder / plen, rng.in(1, 30)));
            if (reps * plen > remainder) {
                runs.emplace_back(1, rng(Alphabet), remainder);
                total += remainder;
            }
            else {
                runs.emplace_back(plen, pattern, reps);
                total += reps * plen;
            }
        }
    }
    return runs;
}

// Operations:
//   ins(pos, n, seed, max_run)   insert n symbols at pos (max_run 0: patterns)
//   rm(from, to)                 remove(from, to)
//   cyc                          commit and reopen
class SequenceHarness: public CtrHarness<SequenceT> {
    std::vector<uint8_t> m;

public:
    SequenceHarness(Trace& t, StoreKind k, const std::string& test, int32_t block):
        CtrHarness<SequenceT>(t, k, test, 4, block)
    {
        refresh(0);
    }

    size_t size() override { return m.size(); }

    int count_arg(const std::string& kind) const override {
        return kind == "ins" ? 1 : -1;
    }

    auto at_fn() {
        return [this](const auto& chunk, size_t pos) -> std::string {
            size_t s = chunk->current_symbol();
            return s == m[pos] ? std::string() : "symbol " + std::to_string(pos) + " is " + std::to_string(s) +
                   ", the model has " + std::to_string(m[pos]);
        };
    }

    auto content_fn() {
        return [this](const auto& chunk, size_t offset) -> std::string {
            const auto& runs = chunk->runs();
            std::vector<uint8_t> syms = decode(std::vector<RunT>(runs.begin(), runs.end()));
            if (syms.size() != chunk->chunk_size()) {
                return "the leaf's runs have " + std::to_string(syms.size()) + " symbols, chunk_size() is " +
                       std::to_string(chunk->chunk_size());
            }
            if (offset + syms.size() > m.size()) {
                return "the leaf at " + std::to_string(offset) + " goes past the end";
            }
            for (size_t c = 0; c < syms.size(); c++) {
                if (syms[c] != m[offset + c]) {
                    return "symbol " + std::to_string(offset + c) + " differs";
                }
            }
            return {};
        };
    }

    Op generate(Rng& rng, Phase phase) override
    {
        uint64_t ds = rng(1 << 16);
        uint64_t r = rng(100);
        // Random symbols mostly: they compress least, so leaves are full of
        // short runs.
        uint64_t max_run = rng.coin(0.7) ? 1 : 100;
        // Patterns for half of the rest (from `ds`, the RNG's stream stays).
        if (max_run == 100 && (ds & 1)) {
            max_run = 0;
        }
        size_t size = m.size();
        switch (phase) {
            case Phase::grow:
                if (r < 40) return Op("ins", {size, grow_batch(rng), ds, max_run});
                if (r < 90) return Op("ins", {aimed_pos(rng, b), grow_batch(rng), ds, max_run});
                if (r < 96) {
                    auto [from, to] = aimed_range(rng, 30);
                    return Op("rm", {from, to});
                }
                return Op("cyc");
            case Phase::churn:
            case Phase::tail:
                if (r < 45) return Op("ins", {aimed_pos(rng, b), small_batch(rng), ds, max_run});
                if (r < 75) {
                    auto [from, to] = aimed_range(rng, 30);
                    return Op("rm", {from, to});
                }
                if (r < 95) return Op("ins", {size, small_batch(rng), ds, max_run});
                return Op("cyc");
            case Phase::drain:
                if (r < 85) {
                    auto [from, to] = drain_range(rng);
                    return Op("rm", {from, to});
                }
                if (r < 95) return Op("ins", {aimed_pos(rng, b), rng.in(1, 20), ds, max_run});
                return Op("cyc");
            case Phase::clear:
                return Op("rm", {0, size});
        }
        return Op("cyc");
    }

    void apply(const Op& op) override
    {
        size_t size = m.size();
        std::vector<size_t> touched;
        if (op.kind == "ins") {
            size_t at_pos = std::min<size_t>(op.arg(0), size);
            Rng data(op.arg(2));
            auto runs = random_runs(data, op.arg(1), op.arg(3));
            auto chunk = ctr->insert(at_pos, Span<const RunT>(runs.data(), runs.size()));
            auto syms = decode(runs);
            m.insert(m.begin() + static_cast<ptrdiff_t>(at_pos), syms.begin(), syms.end());

            // The chunk an insert returns is after the inserted symbols, with
            // the leaf's size after the insert.
            const size_t end = at_pos + syms.size();
            if (end < m.size()) {
                check_at(trace, chunk, end, at_fn(), "the chunk insert() returns");
            }
            else {
                check_after_end(trace, chunk, m.size(), "the chunk insert() returns");
            }
            impl([&](const auto& impl) {
                check_chunk_state(trace, impl, chunk, "the chunk insert() returns");
            });
            touched = {at_pos ? at_pos - 1 : 0, at_pos, end};
        }
        else if (op.kind == "rm") {
            size_t from = std::min<size_t>(op.arg(0), size);
            size_t to = std::min<size_t>(std::max<size_t>(op.arg(1), from), size);
            ctr->remove(from, to);
            m.erase(m.begin() + static_cast<ptrdiff_t>(from), m.begin() + static_cast<ptrdiff_t>(to));
            touched = {from ? from - 1 : 0, from};
        }
        else if (op.kind == "cyc") {
            cycle();
        }
        else {
            trace.fail("unknown operation " + op.kind);
        }

        trace.expect_eq(static_cast<size_t>(ctr->size()), m.size(), "size()");
        refresh(m.size());
        impl([&](const auto& impl) {
            check_local(trace, impl, m.size(), touched, [&](size_t p) { return ctr->seek_entry(p); }, content_fn(), at_fn());
        });
    }

    // A select result: after the end (forward) or before the start
    // (backward) when the model finds nothing.
    void check_select(const auto& chunk, std::optional<size_t> expected, bool forward, const std::string& w)
    {
        if (expected) {
            check_at(trace, chunk, *expected, at_fn(), w);
        }
        else if (forward) {
            check_after_end(trace, chunk, m.size(), w);
        }
        else {
            trace.expect(static_cast<bool>(chunk), w + ": no chunk");
            trace.expect(chunk->is_before_start(), w + ": the chunk is not before the start");
        }
    }

    // A rank whose select lands on a boundary: the rank of the class before
    // an aimed position, one less, one more; past the total now and then.
    size_t aimed_rank(Rng& rng, size_t from, size_t sym, SeqOpType op, bool forward)
    {
        size_t size = m.size();
        if (rng.coin(0.15)) {
            size_t total = forward ? rm::rank(m, from, size, sym, op) : rm::rank(m, 0, std::min(from + 1, size), sym, op);
            return total + rng(3);
        }
        size_t p = aimed_pos(rng, b);
        size_t r = forward ? rm::rank(m, from, std::max(p, from), sym, op)
                           : rm::rank(m, std::min(p, from + 1), std::min(from + 1, size), sym, op);
        switch (rng(4)) {
            case 0:  return r ? r - 1 : 0;
            case 1:  return r + 1;
            default: return r;
        }
    }

    void queries(Rng& rng, size_t n) override
    {
        size_t size = m.size();
        trace.expect_eq(static_cast<size_t>(ctr->size()), size, "size()");
        for (size_t q = 0; q < n; q++)
        {
            size_t pos = aimed_pos(rng, b);
            size_t sym = rng(Alphabet);
            SeqOpType op = class_ops[rng(6)];
            std::string ops = std::string(rm::op_name(op)) + ", symbol " + std::to_string(sym);

            // Ranks from the root, to boundaries.
            trace.expect_eq(static_cast<size_t>(ctr->rank(pos, sym, op)), rm::rank(m, pos, sym, op),
                            "rank(" + std::to_string(pos) + ", " + ops + ")");
            size_t pos2 = aimed_pos(rng, b);
            size_t from = std::min(pos, pos2), to = std::max(pos, pos2);
            trace.expect_eq(static_cast<size_t>(ctr->rank(from, to, sym, op)), rm::rank(m, from, to, sym, op),
                            "rank(" + std::to_string(from) + ", " + std::to_string(to) + ", " + ops + ")");

            // Select from the root.
            size_t r = aimed_rank(rng, 0, sym, op, true);
            check_select(ctr->select(sym, r, op), rm::select_fw(m, 0, r, sym, op), true,
                         "select(" + ops + ", rank " + std::to_string(r) + ")");

            // EQ_NLT: rank 0, where the shuttles and the model agree (the
            // packed structs take the rank-th smaller symbol, the model the
            // first one).
            auto nlt = rm::select_fw(m, 0, 0, sym, SeqOpType::EQ_NLT);
            check_select(ctr->select(sym, 0, SeqOpType::EQ_NLT), nlt, true,
                         "select(EQ_NLT, symbol " + std::to_string(sym) + ", rank 0)");

            // EQ_NLT that finds nothing: symbol 0, which no symbol is less
            // than, past its last one.
            size_t zeros = rm::rank(m, size, 0, SeqOpType::EQ);
            size_t past = zeros + rng(3);
            check_select(ctr->select(0, past, SeqOpType::EQ_NLT), rm::select_fw(m, 0, past, 0, SeqOpType::EQ_NLT), true,
                         "select(EQ_NLT, symbol 0, rank " + std::to_string(past) + ")");

            auto jj = ctr->seek_entry(pos);
            std::string w = "seek_entry(" + std::to_string(pos) + ")";
            if (pos < size)
            {
                check_at(trace, jj, pos, at_fn(), w);
                trace.expect_eq(static_cast<size_t>(jj->rank(sym, op)), rm::rank(m, pos, sym, op),
                                w + "->rank(" + ops + ")");

                // Select from the position, forward (from pos, inclusive)
                // and backward (from pos, inclusive), landing on boundaries.
                r = aimed_rank(rng, pos, sym, op, true);
                check_select(jj->select_fw(sym, r, op), rm::select_fw(m, pos, r, sym, op), true,
                             w + "->select_fw(" + ops + ", rank " + std::to_string(r) + ")");

                r = aimed_rank(rng, pos, sym, op, false);
                check_select(jj->select_bw(sym, r, op), rm::select_bw(m, pos, r, sym, op), false,
                             w + "->select_bw(" + ops + ", rank " + std::to_string(r) + ")");

                size_t d = aimed_fw_distance(rng, b, pos);
                check_skip(trace, jj->next(d), rm::skip_fw(size, pos, d), size, at_fn(),
                           w + "->next(" + std::to_string(d) + ")");

                d = aimed_bw_distance(rng, b, pos);
                check_skip(trace, jj->prev(d), rm::skip_bw(size, pos, d), size, at_fn(),
                           w + "->prev(" + std::to_string(d) + ")");

                // read(start, len), to a boundary mostly.
                size_t len = aimed_len(rng, b, pos, 500);
                auto syms = decode(ctr->read(pos, len));
                size_t expected = std::min(len, size - pos);
                trace.expect_eq(syms.size(), expected, "read(" + std::to_string(pos) + ", " + std::to_string(len) + "): size");
                trace.expect(std::equal(syms.begin(), syms.end(), m.begin() + static_cast<ptrdiff_t>(pos)),
                             "read(" + std::to_string(pos) + ", " + std::to_string(len) + "): the symbols differ");
            }
            else {
                check_after_end(trace, jj, size, w);
            }
        }
    }

    void full() override
    {
        check_leaves(trace, ctr->first_entry(), m.size(), content_fn(), "leaf walk");
        check_tree(trace, ctr);
    }
};

void sequence_test(StoreKind kind, const std::string& test, uint64_t seed0)
{
    Plan plan;
    plan.height = 3;
    // The symbol model is slower per step (ranks over the stream).
    plan.churn = 500;
    plan.cycles = 2;
    plan.tail = 150;
    model_test(test, seed0, plan, [=](Trace& trace) {
        return std::make_unique<SequenceHarness>(trace, kind, test, 2048);
    });
}

}

TEST_CASE("model.sequence.memory") {
    sequence_test(StoreKind::memory, "model.sequence.memory", 4002);
}

TEST_CASE("model.sequence.swmr") {
    sequence_test(StoreKind::swmr, "model.sequence.swmr", 4003);
}

TEST_CASE("model.sequence.cow") {
    sequence_test(StoreKind::cow, "model.sequence.cow", 4005);
}

// Removals from leaves full of runs of patterns (`max_run` 0), as an insert
// of many symbols fills them: a removal with an end inside a run's pattern
// can need more room than the leaf has, in one leaf, across leaves (the
// start leaf's suffix, the stop leaf's prefix), from the start and to the
// end. The leaf is then split at the boundaries of the runs the range
// touches (ctr_remove_leaf_range()).
TEST_CASE("model.sequence.pattern_removals") {
    run_seeds("model.sequence.pattern_removals", 4004, [&](Trace& trace, Rng& rng) {
        std::vector<Op> ops;
        uint64_t size = 1000000;
        ops.emplace_back("ins", std::vector<uint64_t>{0, size, rng(1 << 16), 0});

        const size_t steps = scaled(3000);
        for (size_t c = 0; c < steps; c++)
        {
            const uint64_t r = rng(100);
            if (r < 5) {
                uint64_t n = rng.in(20, 2000);
                ops.emplace_back("ins", std::vector<uint64_t>{rng(size + 1), n, rng(1 << 16), 0});
                size += n;
                continue;
            }

            uint64_t from = 0, to = 0;
            if (r < 80) {
                from = rng(size);
                to = from + rng.in(1, 4);
            }
            else if (r < 90) {
                from = rng(size);
                to = from + rng.in(100, 3000);
            }
            else if (r < 95) {
                to = rng.in(1, 200);
            }
            else {
                from = size - std::min<uint64_t>(size, rng.in(1, 200));
                to = size;
            }
            to = std::min(to, size);
            ops.emplace_back("rm", std::vector<uint64_t>{from, to});
            size -= to - from;
        }

        Plan plan;
        plan.queries = 1;
        SequenceHarness h(trace, StoreKind::memory, "model.sequence.pattern_removals", 2048);
        Runner runner(trace, h, trace.seed(), plan);
        runner.replay(ops);
        h.cleanup();
    });
}

// An insert that filled a leaf split it at the end of the inserted symbols,
// inside the leaf's last run: the left half had two runs where there was
// one, more than the leaf holds (PANIC "packed allocator is out of space"
// in PkdSSRLESeq::split_to). The split now goes to the run's start
// (ctr_leaf_split_point()). Found by model.sequence.memory at
// MEMORIA_MODEL_SCALE=10 (seed 27803); this is the reduction of a run at
// scale 3 (seed 10937).
TEST_CASE("model.regress.ssrle_split") {
    run_seeds("model.regress.ssrle_split", 10937, [&](Trace& trace, Rng&) {
        Plan plan;
        plan.height = 3;
        SequenceHarness h(trace, StoreKind::memory, "model.regress.ssrle_split", 2048);
        Runner r(trace, h, trace.seed(), plan);
        r.replay(parse_ops(
            "ins(0,14,6321,1);ins(14,16,55707,100);ins(1,27,7815,100);ins(57,161,11482,100);"
            "ins(0,25,26957,100);ins(243,215,50699,1);ins(238,899,45058,1);ins(1357,886,29425,1);"
            "ins(1,1140,9521,1);ins(3383,4478,29857,1);ins(7861,15277,33292,1);ins(23138,11509,18070,100);"
            "rm(0,20149);ins(7303,1,6889,1)"));
        h.cleanup();
    });
}

// A removal that ends right after the first symbol of a run: the end of
// the run that holds that symbol (ctr_leaf_run_end()) was the run's start,
// as locate_run() put a run's first symbol at the end of the run before.
// The leaf of the runs the range touches was split before its end, and
// the removal went past it (ASSERT "end <= meta->size()" in
// PackedSSRLESeqSO::prepare_remove()). Found by
// model.sequence.pattern_removals (seed 31003, scale 3).
TEST_CASE("model.regress.ssrle_run_end") {
    run_seeds("model.regress.ssrle_run_end", 31003, [&](Trace& trace, Rng&) {
        Plan plan;
        SequenceHarness h(trace, StoreKind::memory, "model.regress.ssrle_run_end", 2048);
        Runner r(trace, h, trace.seed(), plan);
        r.replay(parse_ops(
            "ins(0,1000000,41532,0);rm(176552,176554);rm(0,71);rm(0,148);rm(73639,74233);"
            "rm(67349,67352);rm(8807,8810);rm(62312,62316);rm(52756,52759);rm(183882,183884);"
            "rm(131069,131070);rm(9331,10073);rm(173396,173397);rm(212228,212229);rm(187041,187045);"
            "rm(92821,92822);rm(103422,103426);rm(46126,46127);rm(182939,183722);rm(29886,32561);"
            "rm(21986,21987);rm(57609,57613);rm(0,49);rm(73307,73311);rm(173232,173236);"
            "rm(69467,69468);ins(41805,695,9008,0);rm(200035,200038);rm(88808,88811);rm(130083,130084);"
            "rm(0,39);ins(158521,204,39854,0);rm(71808,71809);rm(35166,35168);rm(99291,99292);rm(0,92);"
            "rm(178030,178032);rm(212724,212725)"));
        h.cleanup();
    });
}

// Small nodes (512 bytes) must work: a node size from set_new_block_size()
// is the leaves' size, at least the smallest nodes of the container's
// schema (ctr_node_size_limits(): a branch holds MinBranchChildren
// children, a leaf an entry of each stream).
// A 512-byte Sequence branch has no room for a child: a batch insertion
// built empty branches level over level until the stack overflowed
// (SIGSEGV).
TEST_CASE("model.regress.small_nodes_sequence") {
    run_seeds("model.regress.small_nodes_sequence", 4001, [&](Trace& trace, Rng&) {
        Plan plan;
        SequenceHarness h(trace, StoreKind::memory, "model.regress.small_nodes_sequence", 512);
        Runner r(trace, h, trace.seed(), plan);
        r.replay(parse_ops("ins(0,400000,6321,1)"));
        h.cleanup();
    });
}

}
