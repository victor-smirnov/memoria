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

// G14 (docs/sql-pg-gaps-design.md): the laws of range and multirange types,
// int4range's against a model, the sets of the points they hold (a discrete
// range is its points; a bound beyond every finite one is the domain's edge).

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <cstdint>
#include <format>
#include <random>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

// The domain: -2..12; finite bounds are 0..10, an infinite one reaches the edge.
constexpr int Lo = -2, Hi = 12;
using Set = uint32_t;

Set bit(int x) { return Set(1) << (x - Lo); }

bool interval(Set s)   // empty, or one run of points
{
    if (!s) return true;
    const Set t = s >> std::countr_zero(s);
    return (t & (t + 1)) == 0;
}

int lowest(Set s) { return std::countr_zero(s) + Lo; }
int highest(Set s) { return 31 - std::countl_zero(s) + Lo; }

// A range's text in int4range's canonical form, the set its points are.
std::string text_of(Set s)
{
    if (!s) return "empty";
    const int l = lowest(s), h = highest(s);
    return std::format("{},{})", l == Lo ? std::string("(") : std::format("[{}", l), h == Hi ? std::string() : std::to_string(h + 1));
}

// A canonical int4range's or int4multirange's text back to its set.
Set parse_ranges(std::string_view t)
{
    Set s = 0;
    size_t i = 0;
    while (i < t.size()) {
        if (t.substr(i).starts_with("empty")) return s;
        if (t[i] != '[' && t[i] != '(') {
            i++;
            continue;
        }
        const size_t comma = t.find(',', i), close = t.find_first_of(")]", comma);
        const auto lo_s = t.substr(i + 1, comma - i - 1), hi_s = t.substr(comma + 1, close - comma - 1);
        const int lo = lo_s.empty() ? Lo : std::stoi(std::string(lo_s)) + (t[i] == '(' ? 1 : 0);
        const int hi = hi_s.empty() ? Hi : std::stoi(std::string(hi_s)) - (t[close] == ')' ? 1 : 0);
        for (int x = lo; x <= hi; x++) s |= bit(x);
        i = close + 1;
    }
    return s;
}

struct Gen {
    std::string text;   // as written (any bounds' kinds)
    Set set;
};

Gen random_range(std::mt19937& rng)
{
    std::uniform_int_distribution<int> v(0, 10), p(0, 99);
    if (p(rng) < 8) return {"empty", 0};
    int a = v(rng), b = v(rng);
    if (a > b) std::swap(a, b);
    const bool lo_inf = p(rng) < 15, hi_inf = p(rng) < 15;
    const bool lo_inc = p(rng) < 50, hi_inc = p(rng) < 50;
    Set s = 0;
    for (int x = Lo; x <= Hi; x++) {
        const bool above = lo_inf || (lo_inc ? x >= a : x > a);
        const bool below = hi_inf || (hi_inc ? x <= b : x < b);
        if (above && below) s |= bit(x);
    }
    // A finite range with no points is empty (as written too: '(3,3)', '[3,3)').
    std::string t = std::format("{}{},{}{}", lo_inc && !lo_inf ? '[' : '(', lo_inf ? std::string() : std::to_string(a),
                                hi_inf ? std::string() : std::to_string(b), hi_inc && !hi_inf ? ']' : ')');
    return {t, s};
}

Database open_db()
{
    auto db = Database::open();
    REQUIRE(db);
    return std::move(*db);
}

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
}

std::vector<std::vector<std::string>> rows(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(std::string(text) + ": " + to_string(st.error()));
    std::vector<std::vector<std::string>> r;
    while (true) {
        auto more = st->step();
        if (!more) FAIL(std::string(text) + ": " + to_string(more.error()));
        if (!*more) break;
        std::vector<std::string> line;
        for (size_t c = 0; c < st->column_count(); c++) line.push_back(format(st->column(c)).value_or("NULL"));
        r.push_back(std::move(line));
    }
    return r;
}

std::string state_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    return r ? std::string("none") : sqlstate(r.error());
}

std::vector<Gen> fill(Database& db, uint32_t seed, size_t n)
{
    std::mt19937 rng(seed);
    std::vector<Gen> gs;
    exec(db, "CREATE TABLE g (i int PRIMARY KEY, r int4range)");
    std::string ins = "INSERT INTO g VALUES ";
    for (size_t i = 0; i < n; i++) {
        gs.push_back(random_range(rng));
        ins += std::format("{}({}, '{}')", i ? ", " : "", i, gs.back().text);
    }
    exec(db, ins);
    return gs;
}

}

TEST_CASE("G14: a range is its canonical form; its text reads back to itself", "[sql][range]")
{
    auto db = open_db();
    const auto gs = fill(db, 1, 80);
    for (const auto& r: rows(db, "SELECT i, r::text, r::text::int4range = r, isempty(r) FROM g")) {
        const auto& g = gs[size_t(std::stoi(r[0]))];
        INFO(g.text);
        CHECK(r[1] == text_of(g.set));
        CHECK(r[2] == "t");
        CHECK(r[3] == (g.set ? "f" : "t"));
    }
}

TEST_CASE("G14: the predicates of two ranges are their point sets'", "[sql][range]")
{
    auto db = open_db();
    const auto gs = fill(db, 2, 60);
    const auto all = rows(db, "SELECT a.i, b.i, a.r @> b.r, a.r <@ b.r, a.r && b.r, a.r << b.r, a.r >> b.r, a.r &< b.r, a.r &> b.r, "
                              "a.r -|- b.r, (a.r * b.r)::text, a.r = b.r, "
                              "(a.r::int4multirange + b.r::int4multirange)::text, (a.r::int4multirange * b.r::int4multirange)::text, "
                              "(a.r::int4multirange - b.r::int4multirange)::text, range_merge(a.r, b.r)::text "
                              "FROM g a, g b");
    REQUIRE(all.size() == gs.size() * gs.size());
    for (const auto& r: all) {
        const Set a = gs[size_t(std::stoi(r[0]))].set, b = gs[size_t(std::stoi(r[1]))].set;
        INFO(gs[size_t(std::stoi(r[0]))].text << " " << gs[size_t(std::stoi(r[1]))].text);
        auto tf = [](bool x) { return std::string(x ? "t" : "f"); };
        const bool both = a && b;
        CHECK(r[2] == tf((a & b) == b));
        CHECK(r[3] == tf((a & b) == a));
        CHECK(r[4] == tf((a & b) != 0));
        CHECK(r[5] == tf(both && highest(a) < lowest(b)));
        CHECK(r[6] == tf(both && lowest(a) > highest(b)));
        CHECK(r[7] == tf(both && highest(a) <= highest(b)));
        CHECK(r[8] == tf(both && lowest(a) >= lowest(b)));
        CHECK(r[9] == tf(both && (highest(a) + 1 == lowest(b) || highest(b) + 1 == lowest(a))));
        CHECK(parse_ranges(r[10]) == (a & b));
        CHECK(r[11] == tf(a == b));
        CHECK(parse_ranges(r[12]) == (a | b));
        CHECK(parse_ranges(r[13]) == (a & b));
        CHECK(parse_ranges(r[14]) == (a & ~b));
        // range_merge: the smallest range that holds both.
        const Set u = a | b;
        Set merged = 0;
        if (u) {
            for (int x = lowest(u); x <= highest(u); x++) merged |= bit(x);
        }
        CHECK(parse_ranges(r[15]) == merged);
    }
}

TEST_CASE("G14: + and - of ranges are the sets' when the result is one range, else an error", "[sql][range]")
{
    auto db = open_db();
    const auto gs = fill(db, 3, 40);
    for (size_t i = 0; i < gs.size(); i++) {
        for (size_t j = 0; j < gs.size(); j += 3) {
            const Set a = gs[i].set, b = gs[j].set;
            INFO(gs[i].text << " " << gs[j].text);
            const auto plus = std::format("SELECT ('{}'::int4range + '{}'::int4range)::text", gs[i].text, gs[j].text);
            if (interval(a | b) && (!a || !b || (a & b) || highest(a) + 1 == lowest(b) || highest(b) + 1 == lowest(a))) {
                CHECK(parse_ranges(rows(db, plus)[0][0]) == (a | b));
            }
            else {
                CHECK(state_of(db, plus) == "22000");
            }
            const auto minus = std::format("SELECT ('{}'::int4range - '{}'::int4range)::text", gs[i].text, gs[j].text);
            if (interval(a & ~b)) CHECK(parse_ranges(rows(db, minus)[0][0]) == (a & ~b));
            else CHECK(state_of(db, minus) == "22000");
        }
    }
}

TEST_CASE("G14: an element is in a range when its point is", "[sql][range]")
{
    auto db = open_db();
    const auto gs = fill(db, 4, 50);
    for (const auto& r: rows(db, "SELECT g.i, x, r @> x, x <@ r::int4multirange FROM g, generate_series(-2, 12) x")) {
        const Set a = gs[size_t(std::stoi(r[0]))].set;
        const int x = std::stoi(r[1]);
        INFO(gs[size_t(std::stoi(r[0]))].text << " " << x);
        // The domain's edges stand for every point beyond the finite bounds.
        const bool in = (a & bit(x)) != 0;
        CHECK(r[2] == (in ? "t" : "f"));
        CHECK(r[3] == (in ? "t" : "f"));
    }
}

TEST_CASE("G14: ORDER BY, an index's order and range_cmp agree; equal ranges are one key", "[sql][range]")
{
    auto db = open_db();
    const auto gs = fill(db, 5, 120);
    // Lower bounds first (-inf the least, inclusive before exclusive), then upper; empty the least.
    const auto sorted = rows(db, "SELECT r::text AS t FROM g ORDER BY r, i");
    exec(db, "CREATE TABLE k (r int4range PRIMARY KEY)");
    exec(db, "INSERT INTO k SELECT DISTINCT r FROM g");
    const auto keyed = rows(db, "SELECT r::text AS t FROM k ORDER BY r");
    // Equal ranges (one canonical form) are one key.
    exec(db, "INSERT INTO k VALUES ('[100,200)')");
    CHECK(state_of(db, "INSERT INTO k VALUES ('(99,199]')") == "23505");
    CHECK(rows(db, "SELECT count(*) FROM k WHERE r = '[100,199]'")[0][0] == "1");
    exec(db, "DELETE FROM k WHERE r = '[100,200)'");
    std::vector<std::string> distinct;
    for (const auto& r: sorted) {
        if (distinct.empty() || distinct.back() != r[0]) distinct.push_back(r[0]);
    }
    REQUIRE(keyed.size() == distinct.size());
    for (size_t i = 0; i < keyed.size(); i++) CHECK(keyed[i][0] == distinct[i]);
    for (size_t i = 1; i < sorted.size(); i++) {
        const auto c = rows(db, std::format("SELECT range_cmp('{}'::int4range, '{}'::int4range)", sorted[i - 1][0], sorted[i][0]));
        CHECK(std::stoi(c[0][0]) <= 0);
        const Set p = parse_ranges(sorted[i - 1][0]), q = parse_ranges(sorted[i][0]);
        if (p && q) CHECK((lowest(p) < lowest(q) || (lowest(p) == lowest(q) && highest(p) <= highest(q))));
        if (!q) CHECK(!p);
    }
}

TEST_CASE("G14: range_agg is the union, range_intersect_agg the intersection", "[sql][range]")
{
    auto db = open_db();
    const auto gs = fill(db, 6, 30);
    for (size_t k = 1; k <= gs.size(); k += 7) {
        Set u = 0, x = ~Set(0) & ((Set(1) << (Hi - Lo + 1)) - 1);
        for (size_t i = 0; i < k; i++) {
            u |= gs[i].set;
            x &= gs[i].set;
        }
        const auto r = rows(db, std::format("SELECT range_agg(r)::text, range_intersect_agg(r)::text FROM g WHERE i < {}", k));
        CHECK(parse_ranges(r[0][0]) == u);
        CHECK(parse_ranges(r[0][1]) == x);
    }
}

TEST_CASE("G14: a user range type, its multirange; their misuses fail in PostgreSQL's words", "[sql][range]")
{
    auto db = open_db();
    exec(db, "CREATE TYPE float8range AS RANGE (subtype = float8, subtype_diff = float8mi)");
    CHECK(rows(db, "SELECT float8range(1, 2.5) @> 2::float8, float8multirange(float8range(1, 2), float8range(2, 3))::text")[0]
          == std::vector<std::string>{"t", "{[1,3)}"});
    CHECK(rows(db, "SELECT typtype FROM pg_type WHERE typname IN ('float8range', 'float8multirange') ORDER BY 1")
          == std::vector<std::vector<std::string>>{{"m"}, {"r"}});
    CHECK(state_of(db, "CREATE TYPE r2 AS RANGE (subtype = float8, subtype_diff = float4mi)") == "42883");
    CHECK(state_of(db, "CREATE TYPE r3 AS RANGE (subtype = int4, bogus = int4)") == "42601");
    CHECK(state_of(db, "CREATE TYPE r4 AS RANGE (collation = \"C\")") == "42601");
    CHECK(state_of(db, "DROP TYPE float8multirange") == "2BP01");
    CHECK(state_of(db, "ALTER TYPE float8multirange OWNER TO CURRENT_USER") == "42809");
    CHECK(state_of(db, "SELECT int4range(3, 1)") == "22000");
    CHECK(state_of(db, "SELECT int4range(1, 2, NULL)") == "22004");
    exec(db, "CREATE TABLE f (r float8range)");
    CHECK(state_of(db, "DROP TYPE float8range") == "2BP01");
    exec(db, "DROP TABLE f; DROP TYPE float8range");
    CHECK(state_of(db, "SELECT '[1,2)'::float8multirange") == "42704");
}

TEST_CASE("G14: polymorphic functions of anyrange, anymultirange and anycompatiblerange", "[sql][range]")
{
    auto db = open_db();
    exec(db, "CREATE FUNCTION bounds(anyrange) RETURNS anyelement LANGUAGE sql AS 'SELECT lower($1) + upper($1)'");
    CHECK(rows(db, "SELECT bounds(int4range(1, 17)), bounds(numrange(1.5, 2))")[0] == std::vector<std::string>{"18", "3.5"});
    exec(db, "CREATE FUNCTION mr(anymultirange) RETURNS anyrange LANGUAGE sql AS 'SELECT range_merge($1)'");
    CHECK(rows(db, "SELECT mr('{[1,2),[5,6)}'::int4multirange)::text")[0][0] == "[1,6)");
    exec(db, "CREATE FUNCTION c(anycompatiblearray, anycompatiblerange) RETURNS anycompatible LANGUAGE sql AS 'SELECT $1[1] + lower($2)'");
    CHECK(rows(db, "SELECT c(ARRAY[1, 2], numrange(10, 20))")[0][0] == "11");
    CHECK(state_of(db, "SELECT c(ARRAY[1.5, 2], int4range(10, 20))") == "42883");
    CHECK(state_of(db, "CREATE FUNCTION bad(anyelement) RETURNS anyrange LANGUAGE sql AS 'SELECT NULL'") == "42P13");
}
