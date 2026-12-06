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

// The Datalog core of the SQL engine (docs/sql-engine-design.md, 5.2): the front
// end's diagnostics, the analysis, and the semi-naive evaluation on the core (5.5).
// Soufflé's corpus runs as CTest tests, label datalog (tests/datalog).

#include <memoria/ee/batch.hpp>
#include <memoria/sql/datalog_engine.hpp>
#include <memoria/sql/datalog.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <string>
#include <vector>

using namespace memoria;
using Catch::Matchers::ContainsSubstring;

namespace {

// The error of the first stage that fails: parse, analysis or run.
std::string error_of(std::string_view source)
{
    auto p = sql::parse_datalog(source, "t.dl");
    if (!p) {
        return to_string(p.error());
    }
    auto a = ee::analyse(std::move(*p));
    if (!a) {
        return to_string(a.error());
    }
    sql::DatalogEngine in(std::move(*a));
    if (auto r = in.run(); !r) {
        return to_string(r.error());
    }
    return {};
}

sql::DatalogEngine run(std::string_view source)
{
    auto p = sql::parse_datalog(source, "t.dl");
    REQUIRE(p);
    auto a = ee::analyse(std::move(*p));
    if (!a) {
        FAIL(to_string(a.error()));
    }
    sql::DatalogEngine in(std::move(*a));
    auto r = in.run();
    REQUIRE(r);
    return in;
}

using Lines = std::vector<std::string>;

}

TEST_CASE("datalog: syntax errors name the place", "[datalog]")
{
    CHECK_THAT(error_of(".decl a(x: number)\na(1) :- .\n"), ContainsSubstring("t.dl:2:"));
    CHECK_THAT(error_of(".decl a(x: number)\na(1) :- .\n"), ContainsSubstring("syntax error"));
    CHECK_THAT(error_of(".decl a(x: number) eqrel\n"), ContainsSubstring("relation qualifier 'eqrel' is not supported"));
    CHECK_THAT(error_of(".type t = a | b\n"), ContainsSubstring("type 'a' is not declared"));
}

TEST_CASE("datalog: semantic errors", "[datalog]")
{
    CHECK_THAT(error_of(".decl a(x: number)\na(x) :- b(x).\n"), ContainsSubstring("relation 'b' is not declared"));
    CHECK_THAT(error_of(".decl a(x: number)\na(1, 2).\n"), ContainsSubstring("relation 'a' has 1 attributes, not 2"));
    CHECK_THAT(error_of(".decl a(x: number)\n.decl b(s: symbol)\na(x) :- b(x).\n"), ContainsSubstring("variable x"));
    CHECK_THAT(error_of(".decl a(x: number)\n.decl b(x: number)\na(y) :- b(x).\n"),
               ContainsSubstring("variable y in the head is not grounded"));
    CHECK_THAT(error_of(".decl a(x: number)\n.decl b(x: number)\na(x) :- b(x), !c(y).\n.decl c(x: number)\n"),
               ContainsSubstring("is not grounded"));
    CHECK_THAT(error_of(".decl a(x: number)\na(x) :- x = foo(1).\n"), ContainsSubstring("functor 'foo' is not known"));
    CHECK_THAT(error_of(".decl a(x: number)\n.decl b(x: number)\na(x) :- b(x), !a(x).\nb(x) :- a(x).\n"),
               ContainsSubstring("through a negation or an aggregate in a recursion"));
    CHECK_THAT(error_of(".decl a(x: number)\n.decl b(x: number)\na(x) :- b(x), x + range(1, 2) > 0.\n"),
               ContainsSubstring("only as `X = range(...)`"));
}

TEST_CASE("datalog: transitive closure, semi-naive", "[datalog]")
{
    std::string src = ".decl e(x: number, y: number)\n.decl tc(x: number, y: number)\n"
                      "tc(x, y) :- e(x, y).\ntc(x, z) :- tc(x, y), e(y, z).\n";
    const int n = 64;
    for (int i = 0; i < n; i++) {
        src += std::format("e({}, {}).\n", i, i + 1);
    }
    auto in = run(src);
    CHECK(in.size("tc") == size_t(n * (n + 1) / 2));
    // A chain of n edges: paths of length 2..n, one round each, and the last finds
    // none; the facts count as derived.
    CHECK(in.stats().iterations == uint64_t(n));
    CHECK(in.stats().derived == uint64_t(n + n * (n + 1) / 2));
}

TEST_CASE("datalog: tuples from the API", "[datalog]")
{
    auto p = sql::parse_datalog(".decl e(x: number, y: number)\n.decl r(x: number)\nr(y) :- e(1, y).\nr(y) :- r(x), e(x, y).\n");
    REQUIRE(p);
    auto a = ee::analyse(std::move(*p));
    REQUIRE(a);
    sql::DatalogEngine in(std::move(*a));
    for (auto [x, y]: std::vector<std::pair<int64_t, int64_t>>{{1, 2}, {2, 3}, {3, 1}, {5, 6}}) {
        const sql::Value t[] = {sql::Value::of_int(sql::TypeId::int8, x), sql::Value::of_int(sql::TypeId::int8, y)};
        REQUIRE(in.add_tuple("e", t));
    }
    const sql::Value bad[] = {sql::Value::of_int(sql::TypeId::int8, 1)};
    const sql::Value text[] = {sql::Value::of_text(sql::TypeId::text, "a"), sql::Value::of_int(sql::TypeId::int8, 1)};
    CHECK_FALSE(in.add_tuple("e", text));
    CHECK_FALSE(in.add_tuple("e", bad));
    CHECK_FALSE(in.add_tuple("nope", bad));
    REQUIRE(in.run());
    CHECK(in.lines("r") == Lines{"1", "2", "3"});
}

TEST_CASE("datalog: stratified negation", "[datalog]")
{
    auto in = run(".decl node(x: symbol)\n.decl e(x: symbol, y: symbol)\n.decl reach(x: symbol)\n.decl unreach(x: symbol)\n"
                  "node(\"a\"). node(\"b\"). node(\"c\"). node(\"d\").\n"
                  "e(\"a\", \"b\"). e(\"b\", \"c\").\n"
                  "reach(\"a\").\nreach(y) :- reach(x), e(x, y).\n"
                  "unreach(x) :- node(x), !reach(x).\n");
    CHECK(in.lines("reach") == Lines{"a", "b", "c"});
    CHECK(in.lines("unreach") == Lines{"d"});
}

TEST_CASE("datalog: aggregates", "[datalog]")
{
    auto in = run(".decl v(g: symbol, x: number)\n.decl g(g: symbol)\n"
                  ".decl s(g: symbol, c: number, s: number, lo: number, hi: number)\n"
                  ".decl m(g: symbol, m: float)\n.decl none(x: number)\n.decl cnt0(x: number)\n"
                  ".decl w(g: symbol, x: number)\n"
                  "v(\"a\", 1). v(\"a\", 5). v(\"a\", 3). v(\"b\", -2).\ng(\"a\"). g(\"b\"). g(\"c\").\n"
                  "s(k, c, t, lo, hi) :- g(k), c = count : { v(k, _) }, t = sum x : { v(k, x) },\n"
                  "    lo = min x : { v(k, x) }, hi = max x : { v(k, x) }.\n"
                  "m(k, y) :- g(k), y = mean x : { v(k, x) }.\n"
                  "none(y) :- y = min x : { v(\"zzz\", x) }.\n"
                  "cnt0(c) :- c = count : { v(\"zzz\", _) }.\n"
                  // a witness: the group that holds the maximum
                  "w(k, y) :- y = max x : { v(k, x) }.\n");
    // min and max of nothing give nothing; count and sum give zero.
    CHECK(in.lines("s") == Lines{"a\t3\t9\t1\t5", "b\t1\t-2\t-2\t-2"});
    CHECK(in.lines("m") == Lines{"a\t3", "b\t-2"});
    CHECK(in.lines("none").empty());
    CHECK(in.lines("cnt0") == Lines{"0"});
    CHECK(in.lines("w") == Lines{"a\t5"});
}

TEST_CASE("datalog: functors", "[datalog]")
{
    auto in = run(".decl r(s: symbol, n: number, f: float, u: unsigned)\n"
                  "r(cat(\"ab\", to_string(12)), strlen(\"hello\") + 2 * 3, to_float(7) / 2, 2u ^ 10u).\n"
                  ".decl q(x: number)\nq(x) :- x = range(0, 10), x % 3 = 0, x != 6.\n"
                  ".decl d(x: number)\nd(x) :- x = 1 / 0.\n"
                  ".decl t(s: symbol)\nt(substr(\"datalog\", 4, 3)). t(substr(\"x\", 5, 1)).\n");
    CHECK(in.lines("r") == Lines{"ab12\t11\t3.5\t1024"});
    CHECK(in.lines("q") == Lines{"0", "3", "9"});
    // A division by zero fails the tuple, not the program.
    CHECK(in.lines("d").empty());
    CHECK(in.lines("t") == Lines{"", "log"});
}

TEST_CASE("batches: consolidation, merge, compactify, both formats", "[datalog][batch]")
{
    using namespace memoria::ee;
    const BatchLayout layout({Phys::i64, Phys::var});
    for (Format f: {Format::rows, Format::columns}) {
        BatchBuilder ab(layout, f), bb(layout, f);
        auto add = [&](BatchBuilder& x, int64_t k, std::string_view s, int64_t w) {
            const uint64_t c[2] = {uint64_t(k), x.intern(s)};
            x.append(c, w);
        };
        add(ab, 2, "b", 1); add(ab, 1, "z", 1); add(ab, 2, "b", 2); add(ab, 3, "c", 1); add(ab, 3, "c", -1);
        add(bb, 1, "z", -1); add(bb, 4, "d", 1); add(bb, 2, "a", 1);
        auto a = ab.seal();
        auto b = bb.seal();
        REQUIRE(a);
        REQUIRE(b);
        // Equal tuples' weights summed, zero weights dropped, sorted.
        REQUIRE(a->size() == 2);
        CHECK(a->slot(0, 0) == 1);
        CHECK(a->slot(1, 0) == 2);
        CHECK(a->weight(1) == 3);
        auto m = merge(*a, *b);
        REQUIRE(m);
        auto c = m->compacted();
        REQUIRE(c);
        std::vector<std::string> got;
        for (size_t i = 0; i < c->size(); i++) {
            got.push_back(std::format("{} {} {}", int64_t(c->slot(i, 0)), c->text(var_of(c->slot(i, 1)).index), c->weight(i)));
        }
        CHECK(got == std::vector<std::string>{"2 a 1", "2 b 3", "4 d 1"});
        CHECK(c->values() <= 3);
        CHECK(Batch::var_equal(*c, c->slot(1, 1), *a, a->slot(1, 1)));
        CHECK_FALSE(Batch::var_equal(*c, c->slot(0, 1), *a, a->slot(1, 1)));
    }
}

TEST_CASE("datalog: incremental steps (8.2)", "[datalog]")
{
    auto in = run(".decl e(x: number, y: number)\n.decl tc(x: number, y: number)\n.decl n(x: number)\n"
                  ".decl blocked(x: number)\n.decl ok(x: number)\n.decl cnt(c: number)\n"
                  "tc(x, y) :- e(x, y).\ntc(x, z) :- tc(x, y), e(y, z).\n"
                  "ok(x) :- n(x), !blocked(x).\ncnt(c) :- c = count : { e(_, _) }.\n");
    auto num = [](int64_t v) { return sql::Value::of_int(sql::TypeId::int8, v); };
    std::vector<std::string> seen;
    in.subscribe("tc", [&](const sql::DatalogDelta& d) {
        seen.push_back(std::format("{}{}-{}", d.weight > 0 ? '+' : '-', d.tuple[0].i, d.tuple[1].i));
    });
    using C = sql::DatalogChange;

    // Insertions into a recursion: continued semi-naively.
    auto d = in.step(std::vector<C>{{"e", {num(1), num(2)}, 1}, {"e", {num(2), num(3)}, 1}, {"n", {num(7)}, 1}});
    REQUIRE(d);
    CHECK(in.lines("tc") == Lines{"1\t2", "1\t3", "2\t3"});
    CHECK(in.lines("ok") == Lines{"7"});
    CHECK(in.lines("cnt") == Lines{"2"});
    CHECK(seen.size() == 3);
    CHECK(in.stats().continued == 1);

    // A deletion: the recursion recomputed, the counted negation's change.
    seen.clear();
    d = in.step(std::vector<C>{{"e", {num(1), num(2)}, -1}, {"blocked", {num(7)}, 1}});
    REQUIRE(d);
    CHECK(in.lines("tc") == Lines{"2\t3"});
    CHECK(in.lines("ok").empty());
    CHECK(in.lines("cnt") == Lines{"1"});
    std::sort(seen.begin(), seen.end());
    CHECK(seen == Lines{"-1-2", "-1-3"});

    // Again: the dead tuple revived; a change of nothing is none.
    d = in.step(std::vector<C>{{"e", {num(1), num(2)}, 1}, {"blocked", {num(7)}, -1}, {"n", {num(9)}, -1}});
    REQUIRE(d);
    CHECK(in.lines("tc") == Lines{"1\t2", "1\t3", "2\t3"});
    CHECK(in.lines("ok") == Lines{"7"});
    CHECK(in.size("tc") == 3);

    CHECK_FALSE(in.step(std::vector<C>{{"e", {num(5), num(6)}, 1}, {"nope", {num(1)}, 1}}));
    CHECK_FALSE(in.step(std::vector<C>{{"e", {num(1)}, 1}}));
    // A failed step changed nothing.
    CHECK(in.lines("tc") == Lines{"1\t2", "1\t3", "2\t3"});
    REQUIRE(in.step(std::vector<C>{{"e", {num(3), num(4)}, 1}}));
    CHECK(in.size("tc") == 6);
}
