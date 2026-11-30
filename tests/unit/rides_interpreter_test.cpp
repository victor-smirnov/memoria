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

// The interpreter (bt/rides/interpreter.hpp) on a small hand-made tree:
// results and traces of rides from the root, from a position backward, an
// uptree prefix, and EQ_NLT both as the model defines it (a custom
// predicate) and as the packed structs do.

#include <memoria/prototypes/bt/rides/interpreter.hpp>
#include <memoria/prototypes/bt/rides/pkd_query.hpp>
#include <memoria/prototypes/bt/rides/standard.hpp>

#include <catch2/catch_test_macros.hpp>

#include <vector>

using namespace memoria;
using namespace memoria::bt::rides;

namespace {

namespace rs = memoria::bt::rides::standard;

// ---------------------------------------------------------------------------
// The interpreter on a hand-made tree

// A sequence of 10 symbols in three leaves under two branches:
//   root -> { b0 -> { [0, 4), [4, 7) }, b1 -> { [7, 10) } }
ModelTree small_tree()
{
    ModelTree t;
    t.streams = 1;
    t.data_streams = 1;
    auto leaf = [&](uint64_t a, uint64_t b) {
        t.nodes.push_back(ModelNode{0, {}, {a}, {b}});
        return static_cast<int>(t.nodes.size() - 1);
    };
    int l0 = leaf(0, 4), l1 = leaf(4, 7), l2 = leaf(7, 10);
    t.nodes.push_back(ModelNode{1, {l0, l1}, {0}, {7}});
    int b0 = static_cast<int>(t.nodes.size() - 1);
    t.nodes.push_back(ModelNode{1, {l2}, {7}, {10}});
    int b1 = static_cast<int>(t.nodes.size() - 1);
    t.nodes.push_back(ModelNode{2, {b0, b1}, {0}, {10}});
    t.root = static_cast<int>(t.nodes.size() - 1);
    return t;
}

const std::vector<uint8_t> small_symbols = {0, 1, 2, 1, 3, 1, 0, 2, 1, 1};

Content small_content()
{
    return Content{
        [](const Measure& m, int, uint64_t i) -> uint64_t {
            if (m.size) return 1;
            return pkd::symbol_matches(small_symbols[i], static_cast<uint64_t>(m.column), m.op) ? 1 : 0;
        },
        [](const Measure&, uint64_t i) -> int64_t { return static_cast<int64_t>(i); }
    };
}

TEST_CASE("rides: the interpreter on a small tree", "[rides]")
{
    ModelTree t = small_tree();
    Content c = small_content();

    // The symbol 1 number 3 (from 0) is at 8, with 8 elements before it.
    Trace trace;
    auto r = interpret(t, c, rs::select<1, SeqOpType::EQ>, ModelStart{}, 3, 0, &trace);
    CHECK(r.result.found);
    CHECK(r.result.leaf_pos == 1);
    CHECK(r.result.leaf_size == 3);
    CHECK(r.result.acc.guide[0] == 3);
    CHECK(r.result.acc.also[0] == 8);
    CHECK(trace_text(trace, rs::select<1, SeqOpType::EQ>) ==
          "  branch level 2: [0, 2) -> 1 found; guide 0, also 0 => guide 3, also 7\n"
          "  branch level 1: [0, 1) -> 0 found; guide 3, also 7 => guide 3, also 7\n"
          "  leaf: [0, 3) -> 1 found; guide 3, also 7 => guide 3, also 8\n");

    // Not found: after the end, everything accumulated.
    auto nf = interpret(t, c, rs::select<1, SeqOpType::EQ>, ModelStart{}, 5);
    CHECK(!nf.result.found);
    CHECK(nf.result.after_end);
    CHECK(nf.result.leaf_pos == 3);
    CHECK(nf.result.acc.guide[0] == 5);
    CHECK(nf.result.acc.also[0] == 10);

    // A backward skip from position 1 of the third leaf (element 8) by 5
    // lands on element 3: the second leaf has 3, the first one the rest.
    ModelStart s = model_start(t, {1, 0}, 1);
    Trace bt;
    auto b = interpret(t, c, rs::skip_bw, s, 5, 0, &bt);
    CHECK(b.result.found);
    CHECK(b.result.leaf_pos == 3);
    CHECK(b.result.acc.guide[0] == 5);
    CHECK(trace_text(bt, rs::skip_bw) ==
          "  leaf (up): [1, 0) -> none not found; guide 0 => guide 2\n"
          "  branch level 2 (up): [0, 0) -> 0 found; guide 2 => guide 2\n"
          "  branch level 1: [1, 0) -> 0 found; guide 2 => guide 5\n"
          "  leaf: [3, 0) -> 3 found; guide 5 => guide 5\n");

    // The uptree prefix: the symbols 1 before element 8.
    auto u = interpret(t, c, rs::rank_uptree<1, SeqOpType::EQ>, s, 0);
    CHECK(u.result.acc.also[0] == 3);
    CHECK(u.result.acc.also[1] == 8);

    // EQ_NLT, the model's definition (custom) and the packed structs' (rank 0
    // agree): symbol 2 from the root stops at the first 0 or 1, element 0.
    auto nlt = interpret(t, c, rs::select_eq_nlt<2>, ModelStart{}, 0);
    CHECK(nlt.result.acc.also[0] == 0);
    auto nlt2 = interpret(t, c, rs::select<2, SeqOpType::EQ_NLT>, ModelStart{}, 0);
    CHECK(nlt2.result.acc.also[0] == 0);
    // Symbol 1 number 0 under EQ_NLT stops at the 0 at element 0.
    auto nlt3 = interpret(t, c, rs::select_eq_nlt<1>, ModelStart{}, 1);
    CHECK(nlt3.result.acc.also[0] == 0);
}

// ---------------------------------------------------------------------------
// Stream translation on a hand-made Multimap: keys (stream 0), values
// (stream 1), the structure stream (2), in two leaves under the root:
//
//   leaf A: structure 0 1 1 0 0 1   keys k0 k1 k2   values v0 v1 v2
//   leaf B: structure 1 1 0 1 0     keys k3 k4      values v3 v4 v5
//
// k0 has v0 v1, k1 none, k2 has v2 v3 v4, k3 has v5, k4 none.

const std::vector<uint8_t> mm_structure = {0, 1, 1, 0, 0, 1, 1, 1, 0, 1, 0};

ModelTree mm_tree()
{
    ModelTree t;
    t.streams = 3;
    t.data_streams = 2;
    t.nodes.push_back(ModelNode{0, {}, {0, 0, 0}, {3, 3, 6}});
    t.nodes.push_back(ModelNode{0, {}, {3, 3, 6}, {5, 6, 11}});
    t.nodes.push_back(ModelNode{1, {0, 1}, {0, 0, 0}, {5, 6, 11}});
    t.root = 2;
    return t;
}

Content mm_content()
{
    return Content{
        [](const Measure& m, int stream, uint64_t i) -> uint64_t {
            if (m.size) return 1;
            if (stream == 2) return pkd::symbol_matches(mm_structure[i], static_cast<uint64_t>(m.column), m.op) ? 1 : 0;
            return 0;
        },
        [](const Measure&, uint64_t i) -> int64_t { return static_cast<int64_t>(i); }
    };
}

constexpr Ride prev_key_values = ride({
    .name  = "prev_key_values",
    .start = from_position(backward),
    .guide = reaches(count(structure, symbol(0))),
    .also  = {size(stream(1)), size(structure)},
});

TEST_CASE("rides: stream translation in the interpreter", "[rides]")
{
    ModelTree t = mm_tree();
    Content c = mm_content();

    // The leaf operations: key 2 of leaf A is structure position 4, value 0
    // of leaf B is 0; structure position 4 of leaf A has 2 values before it.
    CHECK(model_to_structure(t, c, 0, 0, 2) == 4);
    CHECK(model_to_structure(t, c, 1, 1, 0) == 0);
    CHECK(model_to_structure(t, c, 1, 0, 2) == 5);   // past the last key: the leaf's end
    CHECK(model_structure_rank(t, c, 0, 1, 4) == 2);
    CHECK(model_structure_rank(t, c, 1, 0, 5) == 2);

    // Key 2 from the root: in leaf A, two values and four structure
    // positions before it (stream 0 to streams 1 and 2).
    auto k2 = interpret(t, c, rs::seek_key, ModelStart{}, 2);
    CHECK(k2.result.found);
    CHECK(k2.result.leaf_pos == 2);
    CHECK(k2.result.acc.also[0] == 2);
    CHECK(k2.result.acc.also[1] == 4);

    // Key 3: leaf B, the values of k2 in leaf B count before it.
    Trace kt;
    auto k3 = interpret(t, c, rs::seek_key, ModelStart{}, 3, 0, &kt);
    CHECK(k3.result.leaf_pos == 0);
    CHECK(k3.result.acc.also[0] == 5);
    CHECK(k3.result.acc.also[1] == 8);
    CHECK(trace_text(kt, rs::seek_key) ==
          "  branch level 1: [0, 2) -> 1 found; guide 0, also 0 0 => guide 3, also 3 6\n"
          "  leaf: [0, 2) -> 0 found; guide 3, also 3 6 => guide 3, also 5 8\n");

    // From after k2 (structure position 5) to the next key: the values of
    // k2, as structure symbols and in stream 1 (structure to stream 1).
    auto nk = interpret(t, c, rs::next_key_with_values, model_start(t, {0}, 5), 0);
    CHECK(nk.result.found);
    CHECK(nk.result.leaf_pos == 2);
    CHECK(nk.result.acc.also[0] == 3);
    CHECK(nk.result.acc.also[1] == 3);
    CHECK(nk.result.acc.also[2] == 3);

    // Backward from k3 (leaf B, position 2) to k2: the values of k2 and
    // the structure positions (4, 8].
    auto pk = interpret(t, c, prev_key_values, model_start(t, {1}, 2), 1);
    CHECK(pk.result.found);
    CHECK(pk.result.leaf_pos == 4);
    CHECK(pk.result.acc.also[0] == 3);
    CHECK(pk.result.acc.also[1] == 4);
}

TEST_CASE("rides: a sequence in the interpreter", "[rides]")
{
    ModelTree t = mm_tree();
    Content c = mm_content();

    // The values window of k2: the key from the root (two values before it,
    // structure position 4), then from its structure position, translated
    // from stream 0 in leaf A, to the next key: three values.
    SequenceTrace trace;
    auto r = interpret(t, c, rs::values_window, ModelStart{}, {2, 1}, &trace);
    REQUIRE(r.result.size == 2);
    CHECK(r.result.steps[0].acc.also[0] == 2);
    CHECK(r.result.steps[0].acc.also[1] == 4);
    CHECK(r.result.steps[1].found);
    CHECK(r.result.steps[1].leaf_pos == 2);
    CHECK(r.result.steps[1].acc.guide[0] == 1);
    CHECK(r.result.steps[1].acc.also[0] == 3);
    CHECK(r.result.steps[1].acc.also[1] == 3);
    CHECK(sequence_trace_text(trace, rs::values_window) ==
          "step 0:\n"
          "  branch level 1: [0, 2) -> 0 found; guide 0, also 0 0 => guide 0, also 0 0\n"
          "  leaf: [0, 3) -> 2 found; guide 0, also 0 0 => guide 2, also 2 4\n"
          "step 1:\n"
          "  leaf (up): [4, 6) -> none not found; guide 0, also 0 0 => guide 1, also 1 1\n"
          "  branch level 1 (up): [1, 2) -> 1 found; guide 1, also 1 1 => guide 1, also 1 1\n"
          "  leaf: [0, 5) -> 2 found; guide 1, also 1 1 => guide 1, also 3 3\n");
    CHECK(sequence_trace_diff(trace, trace, rs::values_window).empty());

    // The last key: no next key, after the end with everything after k4.
    auto last = interpret(t, c, rs::values_window, ModelStart{}, {4, 1});
    CHECK(!last.result.steps[1].found);
    CHECK(last.result.steps[1].after_end);
    CHECK(last.result.steps[1].acc.also[0] == 0);
}

}
