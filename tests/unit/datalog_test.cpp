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

#include <unistd.h>

#include <filesystem>
#include <format>
#include <fstream>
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
    CHECK_THAT(error_of(".decl a(x: number) frobnicate\n"), ContainsSubstring("relation qualifier 'frobnicate' is not supported"));
    CHECK_THAT(error_of(".decl a(x: number) eqrel\n"), ContainsSubstring("an eqrel relation has two attributes of one type"));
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


// ---------------------------------------------------------------- M-R13 (docs/memoria-review.md)

TEST_CASE("M-R13: an aggregate in a rule's head is an error", "[datalog][memoria-review]")
{
    // It was not resolved: the type check read relation -1 (a segfault).
    CHECK_THAT(error_of(".decl a(x: number)\n.decl e(x: number)\ne(1).\na(count : { e(_) }).\n"),
               ContainsSubstring("an aggregate in the head"));
}

TEST_CASE("M-R13: deep nesting and huge bodies are errors, not crashes", "[datalog][memoria-review]")
{
    const std::string head = ".decl r(x: number)\n";
    CHECK_THAT(error_of(head + "r(" + std::string(20000, '(') + "1" + std::string(20000, ')') + ").\n"),
               ContainsSubstring("nests deeper"));
    CHECK_THAT(error_of(head + "r(" + std::string(20000, '-') + "1).\n"), ContainsSubstring("nests deeper"));
    std::string sum = "1";
    for (int i = 0; i < 200000; i++) sum += "+1";
    CHECK_THAT(error_of(head + "r(x) :- x = " + sum + ".\n"), ContainsSubstring("operators"));
    std::string body;
    for (int i = 0; i < 26; i++) body += std::string(i ? ", " : "") + "(x = 0 ; x = 0)";
    CHECK_THAT(error_of(head + "r(x) :- x = range(0, 1), " + body + ".\n"), ContainsSubstring("alternatives"));
    // Within the bounds: fine.
    CHECK(error_of(head + "r(x) :- x = ((((1)))) + -(-2).\n").empty());
}

TEST_CASE("M-R13: '_' in an expression is an error", "[datalog][memoria-review]")
{
    // It was taken for 0 or "".
    const std::string decl = ".decl e(x: number)\n.decl r(x: number)\ne(1).\n";
    CHECK_THAT(error_of(decl + "r(x) :- e(x), x != _.\n"), ContainsSubstring("'_' in an expression"));
    CHECK_THAT(error_of(decl + "r(y) :- e(x), y = _ + 5.\n"), ContainsSubstring("'_' in an expression"));
    // As an argument, and for an aggregate's witnesses: fine.
    CHECK(error_of(decl + "r(x) :- e(x), e(_).\n").empty());
    CHECK(error_of(decl + "r(c) :- c = count : { e(_) }.\n").empty());
}

TEST_CASE("M-R13: ranges at the edges of their types", "[datalog][memoria-review]")
{
    auto in = run(".decl r(x: number)\nr(x) :- x = range(-9223372036854775807, 9223372036854775807, 9223372036854775807).\n"
                  ".decl s(x: number)\ns(x) :- x = range(3, -9223372036854775807, -9223372036854775807).\n");
    CHECK(in.lines("r") == Lines{"-9223372036854775807", "0"});
    CHECK(in.lines("s") == Lines{"-9223372036854775804", "3"});
    // A float step that does not change the value: an error, not a hang.
    CHECK_THAT(error_of(".decl f(x: float)\nf(x) :- x = range(1.0e16, 1.0e16 + 10.0, 1.0).\n"),
               ContainsSubstring("does not change"));
}

TEST_CASE("M-R13: integers out of range and conversions", "[datalog][memoria-review]")
{
    // A literal out of its type's range is an error (it wrapped).
    CHECK_FALSE(error_of(".decl r(x: number)\nr(9223372036854775808).\n").empty());
    CHECK_FALSE(error_of(".decl r(x: unsigned)\nr(-1).\n").empty());
    auto in = run(".decl r(x: number)\nr(-9223372036854775808).\nr(0xFFFFFFFFFFFFFFFF).\n"
                  ".decl p(x: number)\np(3 ^ 4). p(2 ^ 62). p(2 ^ -1). p((-1) ^ 3).\n"
                  ".decl c(x: number)\nc(to_number(1.0e300)). c(to_number(-1.0 / 0.0)). c(to_number(2.5)).\n"
                  ".decl u(x: unsigned)\nu(to_unsigned(-2.0)). u(to_unsigned(7.9)).\n");
    CHECK(in.lines("r") == Lines{"-9223372036854775808", "-1"});
    CHECK(in.lines("p") == Lines{"-1", "0", "81", "4611686018427387904"});
    // Out of range: the tuple fails, as a division by zero.
    CHECK(in.lines("c") == Lines{"2"});
    CHECK(in.lines("u") == Lines{"7"});
}

TEST_CASE("M-R13: an empty .input delimiter is an error", "[datalog][memoria-review]")
{
    // It was found at 0 for ever: a loop until memory ran out.
    const auto dir = std::filesystem::temp_directory_path() / std::format("mr13-dl-{}", ::getpid());
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "e.facts");
        f << "1\n";
    }
    auto p = sql::parse_datalog(".decl e(x: number)\n.input e(delimiter=\"\")\n", "t.dl");
    REQUIRE(p);
    auto a = ee::analyse(std::move(*p));
    REQUIRE(a);
    sql::DatalogEngine in(std::move(*a));
    auto r = in.load_inputs(dir.string());
    REQUIRE_FALSE(r);
    CHECK_THAT(to_string(r.error()), ContainsSubstring("empty .input delimiter"));
    std::filesystem::remove(dir / "e.facts");
    std::filesystem::remove(dir);
}

// docs/sql-engine-design.md, 5.2.1, V7.1: components and the preprocessor's #define.
TEST_CASE("datalog: components", "[datalog][components]")
{
    // Names resolve from the innermost instance out; a nested instance's
    // relations are its parent's under its name; type arguments replace parameters.
    auto in = run(".decl g(x: number)\ng(7).\n"
                  ".comp Pair<T> { .decl p(a: T, b: T)\n p(x, x) :- g(x). }\n"
                  ".comp Outer { .decl o(a: number)\n .init in = Pair<number>\n o(x) :- in.p(x, _). }\n"
                  ".init w = Outer\n");
    CHECK(in.lines("w.in.p") == Lines{"7\t7"});
    CHECK(in.lines("w.o") == Lines{"7"});
    // .override drops the inherited clauses of its relation, only those.
    auto ov = run(".comp A { .decl r(x: number) overridable\n r(1).\n .comp N { r(0). }\n .init n = N }\n"
                  ".comp B : A { .override r\n r(2). }\n.init a = A\n.init b = B\n");
    CHECK(ov.lines("a.r") == Lines{"0", "1"});
    CHECK(ov.lines("b.r") == Lines{"0", "2"});
    // The errors name the place.
    CHECK_THAT(error_of(".init x = Nope\n"), ContainsSubstring("t.dl:1:11: component 'Nope' is not defined"));
    CHECK_THAT(error_of(".comp C<T> { }\n.init x = C\n"), ContainsSubstring("component 'C' takes 1 type arguments, given 0"));
    CHECK_THAT(error_of(".comp C { .init y = C }\n.init x = C\n"), ContainsSubstring("deeper than 64"));
    CHECK_THAT(error_of(".comp C : C { }\n.init x = C\n"), ContainsSubstring("deeper than 64"));
    CHECK_THAT(error_of(".comp C { }\n.comp C { }\n"), ContainsSubstring("component 'C' is defined twice"));
}

TEST_CASE("datalog: the preprocessor's #define", "[datalog][components]")
{
    auto in = run("#define ONE 1\n#define PAIR ONE, 2\n.decl a(x: number, y: number)\na(PAIR).\n"
                  ".decl s(t: symbol)\ns(\"ONE stays\").\n");
    CHECK(in.lines("a") == Lines{"1\t2"});
    CHECK(in.lines("s") == Lines{"ONE stays"});
    CHECK_THAT(error_of("#include \"x.dl\"\n"), ContainsSubstring("t.dl:1:1: the preprocessor's directive is not supported"));
    CHECK_THAT(error_of("#define F(x) x\n"), ContainsSubstring("only an object-like #define"));
}

// docs/sql-engine-design.md, 5.2.1, V7.2: records, as references interned by their fields.
TEST_CASE("datalog: records", "[datalog][records]")
{
    // A list built in heads and read in bodies; nil; a record bound by
    // `v = [...]` read the other way when v is bound.
    auto in = run(".type L = [h: number, t: L]\n.decl l(x: L)\n.decl n(x: number)\nn(1). n(2).\n"
                  "l(nil).\nl([x, r]) :- n(x), l(r), r = nil.\n"
                  ".decl heads(x: number)\nheads(h) :- l(r), r = [h, _].\n"
                  ".decl same(x: number)\nsame(1) :- [1, nil] = v, l(v).\n");
    CHECK(in.lines("l") == Lines{"nil", "[1, nil]", "[2, nil]"});
    CHECK(in.lines("heads") == Lines{"1", "2"});
    CHECK(in.lines("same") == Lines{"1"});

    // The records' text read back (facts) in this engine's table.
    std::vector<std::string_view> f{"[5, [6, nil]]"};
    auto t = in.parse_tuple("l", f);
    REQUIRE(t);
    CHECK(in.field_text("l", 0, (*t)[0]) == "[5, [6, nil]]");
    std::vector<std::string_view> bad{"[5]"};
    CHECK_FALSE(in.parse_tuple("l", bad));

    CHECK_THAT(error_of(".type R = [a: number]\n.decl r(x: R)\nr([1, 2]).\n"),
               ContainsSubstring("t.dl:3:3: record type 'R' has 1 fields, not 2"));
    CHECK_THAT(error_of(".decl r(x: number)\n.decl s(x: number)\ns(1) :- r([x]).\n"),
               ContainsSubstring("attribute 1 of 'r' is not a record"));
    CHECK_THAT(error_of(".type R = [a: number]\n.decl r(x: R)\nr([_]).\n"),
               ContainsSubstring("'_' in a record that is made"));
}

// docs/sql-engine-design.md, 5.2.1, V7.3: ADTs, as records of their branch's tag and fields.
TEST_CASE("datalog: algebraic data types", "[datalog][records]")
{
    auto in = run(".type E = Leaf {v: number} | Node {l: E, r: E}\n.decl t(x: E)\n"
                  "t($Node($Leaf(1), $Leaf(2))).\n.decl leaf(x: number)\n"
                  "leaf(v) :- t($Node(l, _)), l = $Leaf(v).\n"
                  ".type C = Red {} | Green {}\n.decl c(x: C)\nc($Red). c($Green()).\n"
                  ".decl first(x: C)\nfirst(x) :- c(x), c(y), x < y.\n");
    CHECK(in.lines("t") == Lines{"$Node($Leaf(1), $Leaf(2))"});
    CHECK(in.lines("leaf") == Lines{"1"});
    // An enumeration's order is its branches' names' (Soufflé's).
    CHECK(in.lines("first") == Lines{"$Green"});
    std::vector<std::string_view> f{"$Node($Leaf(3), $Leaf(4))"};
    auto t = in.parse_tuple("t", f);
    REQUIRE(t);
    CHECK(in.field_text("t", 0, (*t)[0]) == "$Node($Leaf(3), $Leaf(4))");

    CHECK_THAT(error_of(".type E = A {x: number}\n.decl t(x: E)\nt($B(1)).\n"),
               ContainsSubstring("t.dl:3:3: constructor '$B' is not declared"));
    CHECK_THAT(error_of(".type E = A {x: number}\n.decl t(x: E)\nt($A(1, 2)).\n"),
               ContainsSubstring("branch '$A' has 1 fields, given 2"));
    CHECK_THAT(error_of(".type E = A {x: number}\n.type F = B {x: number}\n.decl t(x: E)\nt($B(1)).\n"),
               ContainsSubstring("'$B' is a branch of 'F', not of 'E'"));
    CHECK_THAT(error_of(".type E = A {x: number}\n.type F = A {x: number}\n"),
               ContainsSubstring("branch 'A' is declared twice"));
}

// docs/sql-engine-design.md, 5.2.1, V7.4: eqrel, the closure of its pairs.
TEST_CASE("datalog: equivalence relations", "[datalog]")
{
    auto in = run(".decl e(x: symbol, y: symbol) eqrel\ne(\"a\", \"b\"). e(\"c\", \"b\"). e(\"d\", \"d\").\n"
                  ".decl n(x: symbol)\nn(x) :- e(x, \"a\").\n");
    CHECK(in.size("e") == 10);   // {a, b, c}²: 9, (d, d)
    CHECK(in.lines("n") == Lines{"a", "b", "c"});
}

// docs/sql-engine-design.md, 5.2.1, V7.5: choice-domain, the first tuple of a key stays.
TEST_CASE("datalog: choice-domain", "[datalog]")
{
    auto in = run(".decl s(x: number, y: number)\ns(1, 1). s(1, 2). s(2, 1). s(3, 3).\n"
                  ".decl one(x: number, y: number) choice-domain x\none(x, y) :- s(x, y).\n"
                  ".decl both(x: number, y: number) choice-domain x, y\nboth(x, y) :- s(x, y).\n");
    CHECK(in.size("one") == 3);
    CHECK(in.size("both") == 2);   // (1, ?) takes a y, then (2, 1) or the other is out, (3, 3)
    auto e = sql::DatalogEngine(*ee::analyse(*sql::parse_datalog(".decl a(x: number, y: number) choice-domain x\n", "t.dl")));
    REQUIRE(e.run());
    CHECK_THAT(to_string(e.step({}).error()), ContainsSubstring("relation 'a' is choice-domain: it is not incremental"));
    CHECK_THAT(error_of(".decl a(x: number, y: number) choice-domain z\n"),
               ContainsSubstring("choice-domain: relation 'a' has no attribute z"));
}

// docs/sql-engine-design.md, 5.2.1, V7: a sum of floats is exact (correctly
// rounded), the same in any order of the rows, as the incremental mode needs.
TEST_CASE("datalog: float sums do not depend on the order", "[datalog]")
{
    auto in = run(".decl f(x: float)\nf(0.1). f(3.0). f(0.2). f(-1.5).\n"
                  ".decl s(x: float)\ns(x) :- x = sum y : { f(y) }.\n"
                  ".decl m(x: float)\nm(x) :- x = mean y : { f(y) }.\n"
                  ".decl g(x: float)\ng(1.0e308). g(0.9e308). g(-1.0e308).\n"
                  ".decl gs(x: float)\ngs(x) :- x = sum y : { g(y) }.\n");
    // Naively, in this order: 1.8000000000000003, 0.45000000000000007.
    CHECK(in.lines("s") == Lines{"1.8"});
    CHECK(in.lines("m") == Lines{"0.45000000000000001"});
    // An overflow on the way is no overflow of the sum (Q-R28: it was inf, the
    // naive sum's); the mean of a sum beyond the doubles' range is a double.
    CHECK(in.lines("gs") == Lines{"9.0000000000000005e+307"});
    auto big = run(".decl g(x: float)\ng(1.0e308). g(1.7e308).\n"
                   ".decl s(x: float)\ns(x) :- x = sum y : { g(y) }.\n"
                   ".decl m(x: float)\nm(x) :- x = mean y : { g(y) }.\n"
                   ".decl z(x: float)\nz(1.0e308). z(1.7e308). z(-1.7e308). z(-1.0e308).\n"
                   ".decl zs(x: float)\nzs(x) :- x = sum y : { z(y) }.\n");
    CHECK(big.lines("s") == Lines{"inf"});
    CHECK(big.lines("m") == Lines{"1.35e+308"});
    CHECK(big.lines("zs") == Lines{"0"});
}

// Q-R28 (docs/sql-ctr-review.md): records' corners.
TEST_CASE("datalog: records, review Q-R28", "[datalog][records]")
{
    // `_` in a pattern for a bound variable reads it (it was "'_' in a record
    // that is made").
    auto in = run(".type P = [a: number, b: number]\n.decl p(x: P)\np([1, 2]). p([3, 1]).\n"
                  ".decl w(x: P)\nw(x) :- p(x), x = [_, 1].\n"
                  ".decl v(x: P)\nv(x) :- p(x), [_, 2] = x.\n");
    CHECK(in.lines("w") == Lines{"[3, 1]"});
    CHECK(in.lines("v") == Lines{"[1, 2]"});

    // Symbols in records: written as Soufflé writes them, read back quoted
    // with backslash escapes; field_text quotes them, so parse_tuple reads
    // them back (the DBSP check's `$S(x,y)` was "not a T").
    auto sy = run(R"(.type P = [a: symbol, b: number]
.type T = S {s: symbol} | N {n: number}
.decl p(x: P)
p(["a,b", 1]).
.decl t(x: T)
t($S("x)y")).
)");
    CHECK(sy.lines("p") == Lines{"[a,b, 1]"});
    CHECK(sy.lines("t") == Lines{"$S(x)y)"});
    for (auto [rel, text]: {std::pair{"p", R"x(["q\"r\\", 5])x"}, std::pair{"p", R"x(["a,b]", 6])x"}, std::pair{"t", R"x($S("x,y)"))x"}}) {
        std::vector<std::string_view> f{text};
        auto t = sy.parse_tuple(rel, f);
        REQUIRE(t);
        const std::string again_text = sy.field_text(rel, 0, (*t)[0]);
        std::vector<std::string_view> again{again_text};
        auto t2 = sy.parse_tuple(rel, again);
        REQUIRE(t2);
        CHECK((*t2)[0].i == (*t)[0].i);   // the same interned record
    }
    std::vector<std::string_view> f{R"(["q\"r", 5])"};
    auto q = sy.parse_tuple("p", f);
    REQUIRE(q);
    CHECK(sy.field_text("p", 0, (*q)[0]) == R"(["q\"r", 5])");

    // A list 20000 long, written and read: format_field and parse_record
    // recursed once a level and overflowed the stack.
    auto deep = run(".type L = [h: number, t: L]\n.decl l(x: L, n: number)\nl(nil, 0).\n"
                    "l([n, x], n + 1) :- l(x, n), n < 20000.\n.decl last(x: L)\nlast(x) :- l(x, 20000).\n");
    const auto lines = deep.lines("last");
    REQUIRE(lines.size() == 1);
    CHECK(lines[0].starts_with("[19999, [19998, "));
    CHECK(lines[0].ends_with(", nil" + std::string(20000, ']')));
    std::vector<std::string_view> back{lines[0]};
    auto t = deep.parse_tuple("last", back);
    REQUIRE(t);
    CHECK(deep.field_text("last", 0, (*t)[0]) == lines[0]);
    std::string adt;
    for (int i = 0; i < 20000; i++) adt += "$Node(";
    adt += "$Leaf";
    adt += std::string(20000, ')');
    auto tree = run(".type T = Leaf {} | Node {l: T}\n.decl t(x: T)\n");
    std::vector<std::string_view> at{adt};
    auto ta = tree.parse_tuple("t", at);
    REQUIRE(ta);
    CHECK(tree.field_text("t", 0, (*ta)[0]) == adt);
}
