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

// SQL's arrays (docs/sql-pg-compat-design.md, P1): the laws of the encoding
// (include/memoria/sql/array.hpp) and the SQL over them, PostgreSQL's answers.

#include <memoria/sql/array.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <random>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

Database open_db()
{
    auto db = Database::open();
    REQUIRE(db);
    return std::move(*db);
}

// The first row of a query, its values' texts joined with '|' ("NULL" for a null).
std::string one(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) {
        FAIL(std::string(text) + ": " + to_string(st.error()));
    }
    auto more = st->step();
    if (!more) {
        FAIL(std::string(text) + ": " + to_string(more.error()));
    }
    REQUIRE(*more);
    std::string line;
    for (size_t c = 0; c < st->column_count(); c++) {
        line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
    }
    return line;
}

std::vector<std::string> all(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) {
        FAIL(std::string(text) + ": " + to_string(st.error()));
    }
    std::vector<std::string> r;
    while (true) {
        auto more = st->step();
        if (!more) {
            FAIL(to_string(more.error()));
        }
        if (!*more) break;
        r.push_back(format(st->column(0)).value_or("NULL"));
    }
    return r;
}

std::string state_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    return r ? std::string("none") : sqlstate(r.error());
}

// Random arrays of `elem` from texts that stress array_out's quoting.
std::vector<Value> random_arrays(TypeId elem, TextPool& pool, uint32_t seed)
{
    static const char* words[] = {"", "a", "a b", "NULL", "null", "x\"y", "back\\slash", "{}", "c,d", " lead", "ünï"};
    std::mt19937 rnd(seed);
    std::vector<Value> out;
    for (int k = 0; k < 60; k++) {
        ArrayBuilder b(elem);
        const int n = int(rnd() % 5);
        for (int i = 0; i < n; i++) {
            if (rnd() % 6 == 0) {
                b.push(Value::null_of(elem));
                continue;
            }
            switch (elem) {
                case TypeId::int4: b.push(Value::of_int(elem, int64_t(rnd() % 7) - 3)); break;
                case TypeId::float8: b.push(Value::of_float(elem, double(int(rnd() % 9) - 4) / 4)); break;
                case TypeId::boolean: b.push(Value::of_bool(rnd() % 2)); break;
                default: b.push(Value::of_text(elem, words[rnd() % std::size(words)])); break;
            }
        }
        out.push_back(std::move(b).value(pool));
    }
    return out;
}

}

TEST_CASE("sql arrays: built then read gives the elements", "[sql][array]")
{
    TextPool pool;
    ArrayBuilder b(TypeId::text);
    b.push(Value::of_text(TypeId::text, "a"));
    b.push(Value::null_of(TypeId::text));
    b.push(Value::of_text(TypeId::text, ""));
    const Value a = std::move(b).value(pool);
    auto v = ArrayView::of(a.s);
    REQUIRE(v);
    CHECK(v->elem() == TypeId::text);
    REQUIRE(v->size() == 3);
    CHECK((*v)[0].s == "a");
    CHECK((*v)[1].null);
    CHECK((*v)[2].s == "");
    size_t n = 0;
    for (Value x: *v) {
        CHECK(x.null == (n == 1));
        n++;
    }
    CHECK(n == 3);
    CHECK(ArrayView::of("x") == std::nullopt);
}

TEST_CASE("sql arrays: array_in(array_out(a)) = a", "[sql][array]")
{
    TextPool pool;
    for (TypeId elem: {TypeId::int4, TypeId::float8, TypeId::boolean, TypeId::text}) {
        for (const Value& a: random_arrays(elem, pool, uint32_t(elem) * 7 + 1)) {
            const auto text = format(a);
            REQUIRE(text);
            auto back = parse_value(*text, SqlType::array_of(SqlType{elem}), pool);
            REQUIRE(back);
            CHECK(compare(*back, a) == 0);
            CHECK(format(*back) == text);
        }
    }
}

TEST_CASE("sql arrays: compare is a total order and equal arrays hash equal", "[sql][array]")
{
    TextPool pool;
    for (TypeId elem: {TypeId::int4, TypeId::text}) {
        const auto as = random_arrays(elem, pool, 11 + uint32_t(elem));
        for (const auto& x: as) {
            CHECK(compare(x, x) == 0);
            for (const auto& y: as) {
                const int c = compare(x, y);
                CHECK(c == -compare(y, x));   // antisymmetric
                if (c == 0) CHECK(hash(x) == hash(y));
                for (const auto& z: as) {
                    if (c <= 0 && compare(y, z) <= 0) CHECK(compare(x, z) <= 0);   // transitive
                }
            }
        }
    }
}

// G12 (docs/sql-pg-gaps-design.md): random shapes of the random arrays: a
// split of the count into up to three dimensions, random lower bounds.
static std::vector<Value> random_shaped(TypeId elem, TextPool& pool, uint32_t seed)
{
    std::mt19937 rnd(seed);
    std::vector<Value> out;
    for (const Value& a: random_arrays(elem, pool, seed)) {
        const auto n = uint32_t(ArrayView::of(a.s)->size());
        for (int k = 0; k < 3; k++) {
            if (n == 0) {
                out.push_back(a);
                break;
            }
            ArrayShape sh;
            uint32_t left = n;
            const int want = 1 + int(rnd() % 3);
            while (sh.ndim < want - 1) {
                uint32_t d = 1;
                for (uint32_t f = 2; f <= left; f++) {
                    if (left % f == 0 && rnd() % 2) {
                        d = f;
                        break;
                    }
                }
                sh.dims[sh.ndim++] = d;
                left /= d;
            }
            sh.dims[sh.ndim++] = left;
            for (int d = 0; d < sh.ndim; d++) sh.lbs[d] = int32_t(rnd() % 5) - 2;
            out.push_back(Value::of_text(TypeId::array, pool.keep(reshape_array(a.s, sh))));
        }
    }
    return out;
}

TEST_CASE("G12: shaped arrays: array_in(array_out(a)) = a, the shape kept", "[sql][array]")
{
    TextPool pool;
    for (TypeId elem: {TypeId::int4, TypeId::text}) {
        for (const Value& a: random_shaped(elem, pool, uint32_t(elem) * 13 + 5)) {
            const auto text = format(a);
            REQUIRE(text);
            auto back = parse_value(*text, SqlType::array_of(SqlType{elem}), pool);
            REQUIRE(back);
            CHECK(compare(*back, a) == 0);
            CHECK(ArrayView::of(back->s)->shape() == ArrayView::of(a.s)->shape());
            CHECK(format(*back) == text);
        }
    }
}

TEST_CASE("G12: shaped arrays: compare is a total order, equal iff elements and shape, hash agrees", "[sql][array]")
{
    TextPool pool;
    const auto as = random_shaped(TypeId::int4, pool, 77);
    for (const auto& x: as) {
        CHECK(compare(x, x) == 0);
        for (const auto& y: as) {
            const int c = compare(x, y);
            CHECK(c == -compare(y, x));
            if (c == 0) {
                CHECK(hash(x) == hash(y));
                CHECK(ArrayView::of(x.s)->shape() == ArrayView::of(y.s)->shape());
            }
            for (const auto& z: as) {
                if (c <= 0 && compare(y, z) <= 0) CHECK(compare(x, z) <= 0);
            }
        }
    }
}

TEST_CASE("G12: shaped arrays: SQL laws", "[sql][array]")
{
    auto db = open_db();
    // A whole slice is the array with lower bounds 1; a[i][j] is the slice's element.
    CHECK(one(db, "SELECT a[0:1][5:6] = '{{1,2},{3,4}}', a[1][6], (a[1:1][6:6])[1][1] FROM (SELECT '[0:1][5:6]={{1,2},{3,4}}'::int[] a) s")
          == "t|4|4");
    // Assignment then read gives the value; the array grows in one dimension only.
    CHECK(db.exec("DO $$ DECLARE a int[] := '[3:4]={1,2}'; BEGIN a[1] := 9; ASSERT a[1] = 9 AND array_dims(a) = '[1:4]' AND a[2] IS NULL; END $$"));
    CHECK(state_of(db, "DO $$ DECLARE a int[] := '{{1,2}}'; BEGIN a[2][1] := 9; END $$") == "2202E");
    // ARRAY[...] of arrays stacks them; array_agg of arrays too; unnest flattens.
    CHECK(one(db, "SELECT ARRAY[ARRAY[1,2],ARRAY[3,4]] = '{{1,2},{3,4}}', array_agg(a) FROM (VALUES (ARRAY[1,2]), (ARRAY[3,4])) v(a)")
          == "t|{{1,2},{3,4}}");
    CHECK(all(db, "SELECT unnest('[0:1][0:1]={{1,2},{3,4}}'::int[])") == std::vector<std::string>{"1", "2", "3", "4"});
    CHECK(state_of(db, "SELECT array_agg(a) FROM (VALUES (ARRAY[1,2]), (ARRAY[3])) v(a)") == "2202E");
    // A table's column keeps the shape; INSERT of a slice places it.
    CHECK(db.exec("CREATE TABLE sh(a int[])"));
    CHECK(db.exec("INSERT INTO sh(a[2:3]) VALUES ('{7,8}')"));
    CHECK(one(db, "SELECT a, array_lower(a, 1), to_json(a) FROM sh") == "[2:3]={7,8}|2|[7,8]");
}

TEST_CASE("sql arrays: literals, output, casts", "[sql][array]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT ARRAY[1,2,3], ARRAY['a b', NULL, '', 'x\"y', 'null'], '{1, 2 ,NULL}'::int[]")
          == "{1,2,3}|{\"a b\",NULL,\"\",\"x\\\"y\",\"null\"}|{1,2,NULL}");
    CHECK(one(db, "SELECT ARRAY[1.5, 2]::numeric[], ARRAY[1,2]::text[], '{}'::int[], ARRAY[true,false]") == "{1.5,2}|{1,2}|{}|{t,f}");
    CHECK(one(db, "SELECT ARRAY[DATE '2026-12-05'], ARRAY['\\x0102'::bytea]") == "{2026-12-05}|{\"\\\\x0102\"}");
    CHECK(one(db, "SELECT '{1}'::_int8 || 2::int8, ARRAY['a'::varchar(3)] || 'b'::varchar") == "{1,2}|{a,b}");
    CHECK(one(db, "SELECT '{{1,2},{3,4}}'::int[], '[0:1]={a,b}'::text[], '[2:2][-1:0]={{1,2}}'::int[]")
          == "{{1,2},{3,4}}|[0:1]={a,b}|[2:2][-1:0]={{1,2}}");
    CHECK(state_of(db, "SELECT '{{1,2},{3}}'::int[]") == "22P02");
    CHECK(state_of(db, "SELECT '{1,2'::int[]") == "22P02");
    CHECK(state_of(db, "SELECT '{a}'::int[]") == "22P02");
    CHECK(state_of(db, "CREATE TABLE z(a int[], b text[], r record)") == "42P16");   // a record is a pseudo-type (Q-R28), no column's
}

// F10: a table's column of an array type, kept as its bytes; not a key's nor an index's.
TEST_CASE("sql arrays: columns of tables", "[sql][array]")
{
    auto db = open_db();
    CHECK(db.exec("CREATE TABLE a(id int PRIMARY KEY, tags text[], ns int[] DEFAULT '{1,2}')"));
    CHECK(db.exec("INSERT INTO a(id, tags) VALUES (1, '{x,y}'), (2, ARRAY['z']), (3, NULL), (4, '{x}')"));
    CHECK(db.exec("UPDATE a SET tags = tags || 'w'::text WHERE id = 1"));
    CHECK(one(db, "SELECT string_agg(id || ':' || coalesce(tags::text, '-'), ' ' ORDER BY tags NULLS FIRST) FROM a")
          == "3:- 4:{x} 1:{x,y,w} 2:{z}");
    CHECK(one(db, "SELECT id, ns[2], pg_typeof(tags) FROM a WHERE 'w' = ANY(tags)") == "1|2|text[]");
    CHECK(db.exec("CREATE TABLE c AS SELECT * FROM a"));
    CHECK(one(db, "SELECT count(*), max(tags) FROM c") == "4|{z}");
    // Arrays key indexes and keys (docs/sql-gin-design.md, G1): array_cmp's order.
    CHECK(db.exec("CREATE INDEX ON a(tags)"));
    CHECK(one(db, "SELECT id FROM a WHERE tags = '{x}'") == "4");
    CHECK(db.exec("CREATE TABLE k(t text[] PRIMARY KEY)"));
    CHECK(db.exec("INSERT INTO k VALUES ('{a,b}'), ('{a}'), ('{a,NULL}')"));
    CHECK(state_of(db, "INSERT INTO k VALUES ('{a}')") == "23505");
}

TEST_CASE("sql arrays: subscripts and slices", "[sql][array]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT (ARRAY[10,20,30])[2], (ARRAY[10,20,30])[5], (ARRAY[10,20,30])[0]") == "20|NULL|NULL");
    CHECK(one(db, "SELECT (ARRAY[10,20,30])[2:3], (ARRAY[10,20,30])[:2], (ARRAY[10,20,30])[2:], (ARRAY[10,20,30])[3:1]")
          == "{20,30}|{10,20}|{20,30}|{}");
    CHECK(one(db, "SELECT (ARRAY[10,20,30])[NULL::int]") == "NULL");
}

TEST_CASE("sql arrays: ANY and ALL are three-valued", "[sql][array]")
{
    auto db = open_db();
    // PostgreSQL's: true when an element gives true; NULL when none does and
    // an element is NULL; ALL the dual; the empty array false (ANY), true (ALL).
    CHECK(one(db, "SELECT 2 = ANY(ARRAY[1,2]), 5 = ANY('{1,2}'), 1 = ANY(ARRAY[NULL::int, 2]), 2 = ANY(ARRAY[NULL::int, 2])")
          == "t|f|NULL|t");
    CHECK(one(db, "SELECT 3 > ALL(ARRAY[1,2]), 3 > ALL(ARRAY[1,NULL]), 0 > ALL(ARRAY[1,NULL]), 1 = ALL('{}'::int[])") == "t|NULL|f|t");
    CHECK(one(db, "SELECT 1 = ANY('{}'::int[]), NULL::int = ANY(ARRAY[1]), 1 = ANY(NULL::int[])") == "f|NULL|NULL");
    CHECK(one(db, "SELECT 'b' <> ALL(ARRAY['a','c']), 2 >= SOME(ARRAY[3,2])") == "t|t");
}

TEST_CASE("sql arrays: x op ANY(a) is the OR of x op e, ALL the AND", "[sql][array]")
{
    auto db = open_db();
    const std::vector<std::vector<std::string>> arrays = {{}, {"1"}, {"NULL"}, {"1", "NULL"}, {"2", "NULL"}, {"1", "2"}, {"2", "3"}};
    for (const char* x: {"1", "2", "NULL"}) {
        for (const char* op: {"=", "<>", "<", ">="}) {
            for (const auto& a: arrays) {
                std::string lit = "ARRAY[", any_or = "false", all_and = "true";
                for (size_t i = 0; i < a.size(); i++) {
                    lit += (i ? "," : "") + a[i] + "::int";
                    const auto term = std::string("(") + x + "::int " + op + " " + a[i] + "::int)";
                    any_or += " OR " + term;
                    all_and += " AND " + term;
                }
                lit += "]::int[]";
                const auto q = std::string("SELECT ") + x + "::int " + op + " ANY(" + lit + "), " + any_or + ", "
                    + x + "::int " + op + " ALL(" + lit + "), " + all_and;
                const auto r = one(db, q);
                const auto p = r.find('|'), p2 = r.find('|', p + 1), p3 = r.find('|', p2 + 1);
                INFO(q);
                CHECK(r.substr(0, p) == r.substr(p + 1, p2 - p - 1));
                CHECK(r.substr(p2 + 1, p3 - p2 - 1) == r.substr(p3 + 1));
            }
        }
    }
}

TEST_CASE("sql arrays: operators and functions", "[sql][array]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT ARRAY[1,2] || ARRAY[3], ARRAY[1,2] || 3, 0 || ARRAY[1], NULL::int[] || ARRAY[1]") == "{1,2,3}|{1,2,3}|{0,1}|{1}");
    CHECK(one(db, "SELECT ARRAY[1,2] @> ARRAY[2], ARRAY[1] <@ ARRAY[2,3], ARRAY[1] && ARRAY[2,3], ARRAY[1,3] && ARRAY[2,3]") == "t|f|f|t");
    CHECK(one(db, "SELECT ARRAY[1,2] = ARRAY[1,2], ARRAY[1,2] < ARRAY[1,2,0], ARRAY[2] > ARRAY[1,9]") == "t|t|t");
    CHECK(one(db, "SELECT array_length(ARRAY[1,2,3], 1), array_length('{}'::int[], 1), cardinality('{}'::int[]), array_ndims(ARRAY[1])")
          == "3|NULL|0|1");
    CHECK(one(db, "SELECT array_lower(ARRAY[5,6], 1), array_upper(ARRAY[5,6], 1), array_upper(ARRAY[5,6], 2)") == "1|2|NULL");
    CHECK(one(db, "SELECT array_position(ARRAY['a','b'], 'b'), array_position(ARRAY['a'], 'z'), array_append(ARRAY[1], 2), array_prepend(0, ARRAY[1])")
          == "2|NULL|{1,2}|{0,1}");
    CHECK(one(db, "SELECT array_cat(ARRAY[1], ARRAY[2,3]), array_to_string(ARRAY[1,NULL,3], ','), array_to_string(ARRAY[1,NULL,3], ',', '*')")
          == "{1,2,3}|1,3|1,*,3");
    CHECK(one(db, "SELECT string_to_array('a,b,,c', ','), string_to_array('a,b,,c', ',', ''), string_to_array('abc', NULL), string_to_array('', ',')")
          == "{a,b,\"\",c}|{a,b,NULL,c}|{a,b,c}|{}");
}

TEST_CASE("sql arrays: array_agg, ARRAY(query), unnest", "[sql][array]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT array_agg(x ORDER BY x DESC) FROM (VALUES (3),(1),(NULL),(2)) t(x)") == "{NULL,3,2,1}");
    CHECK(one(db, "SELECT array_agg(x) FROM (VALUES (1)) t(x) WHERE x > 1") == "NULL");
    CHECK(one(db, "SELECT ARRAY(SELECT g FROM generate_series(1,4) g WHERE g % 2 = 0), ARRAY(SELECT 1 WHERE false)") == "{2,4}|{}");
    CHECK(all(db, "SELECT x FROM unnest(ARRAY['b', NULL, 'a']) x") == std::vector<std::string>{"b", "NULL", "a"});
    CHECK(one(db, "SELECT sum(u) FROM unnest('{1,2,3}'::int8[]) u") == "6");
    REQUIRE(db.exec("CREATE TABLE t(id int PRIMARY KEY, g text)"));
    REQUIRE(db.exec("INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'a')"));
    CHECK(all(db, "SELECT g || ':' || array_agg(id ORDER BY id)::text FROM t GROUP BY g ORDER BY g") == std::vector<std::string>{"a:{1,3}", "b:{2}"});
    CHECK(all(db, "SELECT id FROM t WHERE id = ANY(ARRAY(SELECT id FROM t WHERE g = 'a')) ORDER BY id") == std::vector<std::string>{"1", "3"});
    // The unnest of a FROM's earlier item (LATERAL).
    CHECK(all(db, "SELECT x FROM (VALUES (ARRAY[1,2]), (ARRAY[3])) v(a), unnest(v.a) x ORDER BY x") == std::vector<std::string>{"1", "2", "3"});
}

TEST_CASE("sql arrays: parameters", "[sql][array]")
{
    auto db = open_db();
    auto st = db.prepare("SELECT 2 = ANY($1::int[]), cardinality($1::int[])");
    REQUIRE(st);
    REQUIRE(st->bind(1, Value::of_text(TypeId::unknown, "{1,2,3}")));
    REQUIRE(*st->step());
    CHECK(format(st->column(0)) == "t");
    CHECK(format(st->column(1)) == "3");
}

// M-R18 (docs/memoria-review.md): an array cell read from a store was used
// as it was: its element count and lengths were trusted, and ArrayView read
// past the cell.
TEST_CASE("M-R18: array bytes from a store are checked", "[sql-array][memoria-review]")
{
    ArrayBuilder b(TypeId::text);
    b.push(Value::of_text(TypeId::text, "ab"));
    b.push(Value::null_of(TypeId::text));
    b.push(Value::of_text(TypeId::text, ""));
    const std::string good = std::move(b).finish();
    CHECK(valid_array(good));

    CHECK_FALSE(valid_array(std::string_view("\x17\xff\xff\xff\xff", 5)));   // 2^32-1 elements, none there
    CHECK_FALSE(valid_array(std::string_view()));
    CHECK_FALSE(valid_array(good.substr(0, good.size() - 1)));               // the last element cut
    CHECK_FALSE(valid_array(good + "x"));                                    // bytes after the last
    std::string long_len = good;
    long_len[6] = '\xff';                                                    // the first length past the end
    CHECK_FALSE(valid_array(long_len));
    std::string bad_elem = good;
    bad_elem[0] = char(uint8_t(TypeId::array));
    CHECK_FALSE(valid_array(bad_elem));
}
