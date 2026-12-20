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

// docs/sql-pgboss-design.md: what pg-boss needs of msqld, stage by stage.

#include <memoria/sql/database.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

Database open_db()
{
    auto db = Database::open();
    REQUIRE(db);
    return std::move(*db);
}

std::string rows_of(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) {
        FAIL(std::string(text) + ": " + to_string(st.error()));
    }
    std::string out;
    for (;;) {
        auto more = st->step();
        if (!more) {
            FAIL(std::string(text) + ": " + to_string(more.error()));
        }
        if (!*more) break;
        if (!out.empty()) out += ";";
        for (size_t c = 0; c < st->column_count(); c++) {
            out += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        }
    }
    return out;
}

std::string error_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (r) return "none";
    return sqlstate(r.error());
}

// A column type of the law and a random literal of it.
struct ColType {
    const char* name;
    std::string (*lit)(std::mt19937_64&);
};

std::string pick(std::mt19937_64& g, std::initializer_list<const char*> xs)
{
    return *(xs.begin() + std::uniform_int_distribution<size_t>(0, xs.size() - 1)(g));
}

std::string text_lit(std::mt19937_64& g)
{
    return pick(g, {"'plain'", "'with \"quotes\"'", "'back\\slash'", "''", "'ünïcødé ✓'", "'tab\there'", "'{1,2}'", "'(a,b)'",
                    "'null'", "'[1, 2]'"});
}

const ColType types[] = {
    {"int", [](std::mt19937_64& g) { return std::to_string(int(g() % 2001) - 1000); }},
    {"bigint", [](std::mt19937_64& g) { return std::to_string(int64_t(g()) / 3); }},
    {"numeric", [](std::mt19937_64& g) { return pick(g, {"1.50", "-0.001", "123456789012345678901234.5", "0", "1e10"}); }},
    {"double precision", [](std::mt19937_64& g) { return pick(g, {"1.5", "-2.25e-7", "0.1", "1e300", "'NaN'", "'-Infinity'"}); }},
    {"text", text_lit},
    {"boolean", [](std::mt19937_64& g) { return std::string(g() % 2 ? "true" : "false"); }},
    {"date", [](std::mt19937_64& g) { return pick(g, {"'2026-12-19'", "'1999-01-01'", "'0001-01-01'", "'infinity'"}); }},
    {"timestamptz", [](std::mt19937_64& g) { return pick(g, {"'2026-12-19 10:11:12.5+00'", "'2000-02-29 00:00:00+03'"}); }},
    {"interval", [](std::mt19937_64& g) { return pick(g, {"'1 day 2 hours'", "'-3 months'", "'00:00:01.25'"}); }},
    {"uuid", [](std::mt19937_64& g) { return pick(g, {"'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'", "'00000000-0000-0000-0000-000000000000'"}); }},
    // (A JSON null is an SQL NULL through them, PostgreSQL's too; json's text
    // is kept through json's functions, made canonical through jsonb's: the
    // values are canonical.)
    {"jsonb", [](std::mt19937_64& g) { return pick(g, {"'{\"k\": [1, \"x\", null]}'", "'\"s\"'", "'12.5'", "'[]'"}); }},
    {"json", [](std::mt19937_64& g) { return pick(g, {"'{\"k\": [1, \"x\"]}'", "'\"s\"'", "'true'", "'[]'"}); }},
    {"int[]", [](std::mt19937_64& g) { return pick(g, {"'{1,2,3}'", "'{}'", "'{{1,2},{3,4}}'", "'{NULL,5}'"}); }},
    {"text[]", [](std::mt19937_64& g) { return pick(g, {"'{a,\"b c\",\"\"}'", "'{{x,y}}'", "'{NULL}'"}); }},
    {"pb_ct", [](std::mt19937_64& g) { return pick(g, {"ROW(1, 'z')::pb_ct", "ROW(NULL, 'q r')::pb_ct", "ROW(-5, NULL)::pb_ct"}); }},
};

}

TEST_CASE("sql pgboss: PB1 json_populate_record, json_to_record of to_json's rows are the rows", "[sql][pgboss][pb1]")
{
    // The law (docs/sql-pgboss-design.md, PB1): a row of any column types
    // through to_json / to_jsonb, then json[b]_populate_record[set] (the
    // table's row type) or json[b]_to_record[set] (a column definition list of
    // its types), is the row; a function RETURNS SETOF record of the rows (SQL,
    // PL/pgSQL) read through a column definition list of their types is the
    // rows, one of another column count or type an error of PostgreSQL's.
    auto db = open_db();
    REQUIRE(db.exec("CREATE TYPE pb_ct AS (p int, q text)"));
    std::mt19937_64 g(20261219);
    size_t checked_rows = 0;
    for (int round = 0; round < 60; round++) {
        const size_t ncols = 1 + g() % 6;
        std::vector<const ColType*> cols;
        for (size_t c = 0; c < ncols; c++) cols.push_back(&types[g() % std::size(types)]);
        const std::string t = std::format("pb{}", round);
        std::string def, coldefs, names, xnames;
        for (size_t c = 0; c < ncols; c++) {
            def += std::format("{}c{} {}", c ? ", " : "", c, cols[c]->name);
            coldefs += std::format("{}c{} {}", c ? ", " : "", c, cols[c]->name);
            names += std::format("{}c{}", c ? ", " : "", c);
            xnames += std::format("{}x.c{}", c ? ", " : "", c);
        }
        REQUIRE(db.exec(std::format("CREATE TABLE {} ({})", t, def)));
        const size_t nrows = 1 + g() % 5;
        for (size_t r = 0; r < nrows; r++) {
            std::string vals;
            for (size_t c = 0; c < ncols; c++) vals += (c ? ", " : "") + (g() % 6 == 0 ? std::string("NULL") : cols[c]->lit(g));
            REQUIRE(db.exec(std::format("INSERT INTO {} VALUES ({})", t, vals)));
        }
        checked_rows += nrows;
        const std::string want = rows_of(db, std::format("SELECT string_agg(t::text, ';' ORDER BY t::text) FROM {} t", t));
        INFO(t << " (" << def << "): " << want);
        for (const char* j: {"json", "jsonb"}) {
            const std::string to = std::string("to_") + j;
            CHECK(rows_of(db, std::format("SELECT string_agg(x::text, ';' ORDER BY x::text) FROM "
                                          "(SELECT {}_populate_record(NULL::{}, {}(t)) x FROM {} t) s", j, t, to, t)) == want);
            CHECK(rows_of(db, std::format("SELECT string_agg(ROW({})::text, ';' ORDER BY ROW({})::text) FROM {} t, "
                                          "{}_populate_record(NULL::{}, {}(t)) x", xnames, xnames, t, j, t, to)) == want);
            CHECK(rows_of(db, std::format("SELECT string_agg(ROW({})::text, ';' ORDER BY ROW({})::text) FROM "
                                          "{}_populate_recordset(NULL::{}, (SELECT {}_agg(t) FROM {} t)) x", names, names, j, t, j, t)) == want);
            CHECK(rows_of(db, std::format("SELECT string_agg(ROW({})::text, ';' ORDER BY ROW({})::text) FROM "
                                          "{}_to_recordset((SELECT {}_agg(t) FROM {} t)) AS x ({})", names, names, j, j, t, coldefs)) == want);
            CHECK(rows_of(db, std::format("SELECT string_agg(ROW({})::text, ';' ORDER BY ROW({})::text) FROM {} t, "
                                          "LATERAL {}_to_record({}(t)) AS x ({})", xnames, xnames, t, j, to, coldefs)) == want);
        }
        // A function returning SETOF record: its rows through the list.
        REQUIRE(db.exec(std::format("CREATE FUNCTION {0}_s() RETURNS SETOF record LANGUAGE sql AS 'SELECT * FROM {0}'", t)));
        REQUIRE(db.exec(std::format("CREATE FUNCTION {0}_p() RETURNS SETOF record LANGUAGE plpgsql AS "
                                    "$$ BEGIN RETURN QUERY SELECT * FROM {0}; END $$",
                                    t)));
        // An SQL function's one column of a composite type is its row
        // (check_sql_stmt_retval): its fields against the list, 42804.
        const bool one_row = ncols == 1 && std::string_view(cols[0]->name) == "pb_ct";
        for (const char* f: {"_s", "_p"}) {
            const bool sql = f[1] == 's';
            if (sql && one_row) {
                CHECK(error_of(db, std::format("SELECT * FROM {}{}() AS x ({})", t, f, coldefs)) == "42804");
                CHECK(rows_of(db, std::format("SELECT string_agg(ROW(p, q)::text, ';' ORDER BY ROW(p, q)::text) FROM {}{}() AS x (p int, q text)",
                                              t, f)) == rows_of(db, std::format("SELECT string_agg(c0::text, ';' ORDER BY c0::text) FROM {}", t)));
            }
            else {
                CHECK(rows_of(db, std::format("SELECT string_agg(ROW({})::text, ';' ORDER BY ROW({})::text) FROM {}{}() AS x ({})", names, names,
                                              t, f, coldefs)) == want);
            }
            // A column too many: PostgreSQL's check_sql_fn_retval (42P13), a
            // whole row's tupledesc_match and RETURN QUERY's
            // convert_tuples_by_position (42804).
            CHECK(error_of(db, std::format("SELECT * FROM {}{}() AS x ({}, extra int)", t, f, coldefs)) == (sql && !one_row ? "42P13" : "42804"));
            // No list: 42601.
            CHECK(error_of(db, std::format("SELECT * FROM {}{}()", t, f)) == "42601");
        }
    }
    CHECK(checked_rows > 100);
}

TEST_CASE("sql pgboss: PB1 a column definition list's errors", "[sql][pgboss][pb1]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE FUNCTION fo(OUT x int, OUT y text) RETURNS SETOF record LANGUAGE sql AS $$ SELECT 1, 'a' $$"));
    REQUIRE(db.exec("CREATE FUNCTION fr() RETURNS record LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
                    "SELECT 1, 'x'::text INTO r; RETURN r; END $$"));
    CHECK(error_of(db, "SELECT * FROM fo() AS t(a int, b text)") == "42601");                 // redundant
    CHECK(error_of(db, "SELECT * FROM generate_series(1, 2) AS t(a int)") == "42601");        // only for record
    CHECK(error_of(db, "SELECT * FROM json_to_record('{}')") == "42601");                     // required
    CHECK(error_of(db, "SELECT * FROM (SELECT 1) AS t(a int)") == "42601");                   // a subquery's: names
    CHECK(error_of(db, "SELECT * FROM fr() AS t(a int, b varchar)") == "42804");              // RETURN's exact types
    CHECK(rows_of(db, "SELECT * FROM fr() AS t(a int, b text)") == "1|x");
    CHECK(rows_of(db, "SELECT fr()") == "(1,x)");
    CHECK(error_of(db, "SELECT json_to_record('{}')") == "0A000");
    CHECK(error_of(db, "SELECT json_populate_record(NULL::record, '{}')") == "0A000");
    CHECK(error_of(db, "SELECT * FROM json_populate_recordset(ROW(0::int, 0::int), '[{}]') q (a text, b text)") == "42804");
    CHECK(rows_of(db, "SELECT * FROM json_populate_recordset(NULL::record, '[{\"b\":\"2\"},{\"a\":\"3\"}]') q (a text, b text)") ==
          "NULL|2;3|NULL");
    CHECK(rows_of(db, "SELECT * FROM json_to_record('{\"a\":[[1,2],[3,4]]}') AS x(a int[])") == "{{1,2},{3,4}}");
    CHECK(error_of(db, "SELECT * FROM json_to_record('{\"a\":[[1,2],[3]]}') AS x(a int[])") == "22P02");
    CHECK(error_of(db, "SELECT * FROM json_to_record('{\"a\":1}') AS x(a int[])") == "22P02");
    CHECK(error_of(db, "SELECT * FROM json_to_recordset('{\"a\":1}') AS x(a int)") == "22023");
    REQUIRE(db.exec("CREATE TABLE jv (a int, b date)"));
    CHECK(rows_of(db, "SELECT jsonb_populate_record_valid(NULL::jv, '{\"a\": \"x\"}')") == "f");
    CHECK(rows_of(db, "SELECT jsonb_populate_record_valid(NULL::jv, '{\"a\": 1, \"b\": \"2026-12-19\"}')") == "t");
    CHECK(rows_of(db, "SELECT jsonb_populate_record_valid(NULL::jv, '[1]')") == "f");
}

TEST_CASE("sql pgboss: PB2 sha224, sha384, sha512", "[sql][pgboss][pb2]")
{
    // PostgreSQL's cryptohashfuncs.c: bytea -> bytea, strict; an unknown
    // literal is bytea's input (the digests: FIPS 180-4's of "abc").
    auto db = open_db();
    CHECK(rows_of(db, "SELECT encode(sha224('abc'), 'hex')") == "23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da7");
    CHECK(rows_of(db, "SELECT encode(sha384('abc'), 'hex')") ==
          "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7");
    CHECK(rows_of(db, "SELECT encode(sha512('abc'), 'hex')") ==
          "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    CHECK(rows_of(db, "SELECT sha224(NULL), sha384(NULL) IS NULL, length(sha512(''::bytea))") == "NULL|t|64");
    // pg-boss's queue table name ('j' || sha224 of the queue's name).
    CHECK(rows_of(db, "SELECT 'j' || encode(sha224('abc'::text::bytea), 'hex')") == "j23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da7");
    CHECK(error_of(db, "SELECT sha224(1)") == "42883");
    CHECK(error_of(db, "SELECT sha512('abc'::text)") == "42883");
}

namespace {

// PB3's model of a bit string: its digits.
using Bits = std::string;

Bits random_bits(std::mt19937_64& g, size_t max_len)
{
    Bits b(std::uniform_int_distribution<size_t>(0, max_len)(g), '0');
    for (auto& c: b) c = (g() & 1) ? '1' : '0';
    return b;
}

// bitcmp's order: the bytes (the last one's unused bits 0) as unsigned, then the length.
int bit_cmp(const Bits& a, const Bits& b)
{
    const size_t na = (a.size() + 7) / 8, nb = (b.size() + 7) / 8;
    for (size_t i = 0; i < std::min(na, nb) * 8; i++) {
        const char x = i < a.size() ? a[i] : '0', y = i < b.size() ? b[i] : '0';
        if (x != y) return x < y ? -1 : 1;
    }
    return a.size() < b.size() ? -1 : a.size() > b.size() ? 1 : 0;
}

Bits bit_op(const Bits& a, const Bits& b, char op)
{
    Bits r = a;
    for (size_t i = 0; i < a.size(); i++) {
        const bool x = a[i] == '1', y = b[i] == '1';
        r[i] = (op == '&' ? (x && y) : op == '|' ? (x || y) : (x != y)) ? '1' : '0';
    }
    return r;
}

Bits shifted(const Bits& a, int n)   // << n (n > 0), >> -n: zeros in, the length kept
{
    Bits r(a.size(), '0');
    for (size_t i = 0; i < a.size(); i++) {
        const int64_t from = int64_t(i) + n;
        if (from >= 0 && from < int64_t(a.size())) r[i] = a[size_t(from)];
    }
    return r;
}

std::string lit(const Bits& b) { return "B'" + b + "'"; }

}

TEST_CASE("sql pgboss: PB3 bit strings' operators, functions, order and aggregates are the model's", "[sql][pgboss][pb3]")
{
    auto db = open_db();
    std::mt19937_64 g(20261219);
    REQUIRE(db.exec("CREATE TABLE k (b varbit PRIMARY KEY, n int)"));
    REQUIRE(db.exec("CREATE INDEX k_n ON k (n)"));
    std::vector<Bits> keys;
    for (int i = 0; i < 300; i++) {
        Bits b = random_bits(g, i % 3 ? 20 : 70);
        if (std::ranges::find(keys, b) != keys.end()) continue;
        keys.push_back(b);
        REQUIRE(db.exec(std::format("INSERT INTO k VALUES ({}, {})", lit(b), keys.size())));
    }
    std::vector<Bits> sorted = keys;
    std::ranges::sort(sorted, [](const Bits& a, const Bits& b) { return bit_cmp(a, b) < 0; });
    {
        std::string want;
        for (const auto& b: sorted) want += (want.empty() ? "" : ";") + b;
        CHECK(rows_of(db, "SELECT b FROM k ORDER BY b") == want);
        // The index's order is bitcmp's: a range through the key.
        const Bits& lo = sorted[sorted.size() / 4];
        const Bits& hi = sorted[sorted.size() * 3 / 4];
        std::string range;
        for (const auto& b: sorted) {
            if (bit_cmp(b, lo) >= 0 && bit_cmp(b, hi) < 0) range += (range.empty() ? "" : ";") + b;
        }
        CHECK(rows_of(db, std::format("SELECT b FROM k WHERE b >= {} AND b < {} ORDER BY b", lit(lo), lit(hi))) == range);
        CHECK(rows_of(db, std::format("SELECT n FROM k WHERE b = {}", lit(keys[7]))) == "8");
    }
    for (int i = 0; i < 200; i++) {
        const Bits a = random_bits(g, 40);
        Bits b = random_bits(g, 40);
        Bits c = a;   // a's length
        for (auto& x: c) x = (g() & 1) ? '1' : '0';
        INFO(a << " " << b << " " << c);
        const int cmp = bit_cmp(a, b);
        CHECK(rows_of(db, std::format("SELECT {0} = {1}, {0} < {1}, {0} > {1}, {0}::varbit = {1}, sign(bitcmp({0}, {1}))", lit(a), lit(b)))
              == std::format("{}|{}|{}|{}|{}", cmp == 0 ? "t" : "f", cmp < 0 ? "t" : "f", cmp > 0 ? "t" : "f", cmp == 0 ? "t" : "f", cmp));
        CHECK(rows_of(db, std::format("SELECT {0} & {1}, {0} | {1}, {0} # {1}, ~{0}", lit(a), lit(c)))
              == std::format("{}|{}|{}|{}", bit_op(a, c, '&'), bit_op(a, c, '|'), bit_op(a, c, '#'), bit_op(a, Bits(a.size(), '1'), '#')));
        const int n = std::uniform_int_distribution<int>(-45, 45)(g);
        CHECK(rows_of(db, std::format("SELECT {0} << {1}, {0} >> {1}", lit(a), n)) == std::format("{}|{}", shifted(a, n), shifted(a, -n)));
        CHECK(rows_of(db, std::format("SELECT {0} || {1}, length({0}), octet_length({0}), bit_count({0})", lit(a), lit(b)))
              == std::format("{}|{}|{}|{}", a + b, a.size(), (a.size() + 7) / 8, std::ranges::count(a, '1')));
        const int from = std::uniform_int_distribution<int>(-3, 45)(g), len = std::uniform_int_distribution<int>(0, 45)(g);
        {
            // substring(s FROM f FOR l): the bits from max(f, 1) to f + l - 1.
            const int64_t s = std::max(from, 1), e = std::min<int64_t>(int64_t(from) + len, int64_t(a.size()) + 1);
            const Bits want = e > s ? a.substr(size_t(s - 1), size_t(e - s)) : Bits();
            CHECK(rows_of(db, std::format("SELECT substring({} FROM {} FOR {})", lit(a), from, len)) == want);
        }
        if (!b.empty() && b.size() <= a.size()) {
            const auto at = a.find(b);
            CHECK(rows_of(db, std::format("SELECT position({} IN {})", lit(b), lit(a))) == std::to_string(at == Bits::npos ? 0 : at + 1));
        }
        if (!a.empty()) {
            const int k = std::uniform_int_distribution<int>(0, int(a.size()) - 1)(g);
            Bits set = a;
            set[size_t(k)] = '1';
            CHECK(rows_of(db, std::format("SELECT get_bit({0}, {1}), set_bit({0}, {1}, 1)", lit(a), k)) == std::format("{}|{}", a[size_t(k)], set));
        }
        if (a.size() <= 32) {
            // bittoint4: the bits as an integer, the first the highest; bitfromint4 back.
            uint32_t v = 0;
            for (char x: a) v = (v << 1) | uint32_t(x == '1');
            CHECK(rows_of(db, std::format("SELECT {}::int4", lit(a))) == std::to_string(int32_t(v)));
            if (!a.empty()) CHECK(rows_of(db, std::format("SELECT ({})::bit({})", int32_t(v), a.size())) == a);
        }
        // The hex input's digits and a padding cast ('...'::bit(n) pads or truncates).
        CHECK(rows_of(db, std::format("SELECT '{}'::bit({})", a, a.size() + 3)) == a + "000");
        if (a.size() > 1) CHECK(rows_of(db, std::format("SELECT {}::bit({})", lit(a), a.size() - 1)) == a.substr(0, a.size() - 1));
    }
    {
        // bit_and, bit_or, bit_xor of integers and of bit strings, as folds.
        std::vector<Bits> xs;
        for (int i = 0; i < 20; i++) xs.push_back(random_bits(g, 0) + Bits(16, '0'));
        for (auto& x: xs) for (auto& c: x) c = (g() & 1) ? '1' : '0';
        REQUIRE(db.exec("CREATE TABLE a (b bit(16), i int2)"));
        Bits fa(16, '1'), fo(16, '0'), fx(16, '0');
        int16_t ia = -1, io = 0, ix = 0;
        for (const auto& x: xs) {
            uint16_t v = 0;
            for (char c: x) v = uint16_t((v << 1) | (c == '1'));
            REQUIRE(db.exec(std::format("INSERT INTO a VALUES ({}, {})", lit(x), int16_t(v))));
            fa = bit_op(fa, x, '&'), fo = bit_op(fo, x, '|'), fx = bit_op(fx, x, '#');
            ia = int16_t(ia & int16_t(v)), io = int16_t(io | int16_t(v)), ix = int16_t(ix ^ int16_t(v));
        }
        CHECK(rows_of(db, "SELECT bit_and(b), bit_or(b), bit_xor(b), bit_and(i), bit_or(i), bit_xor(i), pg_typeof(bit_or(i)) FROM a")
              == std::format("{}|{}|{}|{}|{}|{}|smallint", fa, fo, fx, ia, io, ix));
        CHECK(rows_of(db, "SELECT bit_and(b), bit_or(i::int8) FROM a WHERE false") == "NULL|NULL");
    }
}

TEST_CASE("sql pgboss: PB3 bit strings' types, casts and errors", "[sql][pgboss][pb3]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE t (a bit(4), b bit varying(6), c bit, d varbit[])"));
    CHECK(rows_of(db, "SELECT format_type(atttypid, atttypmod) FROM pg_attribute WHERE attrelid = 't'::regclass AND attnum > 0 ORDER BY attnum")
          == "bit(4);bit varying(6);bit(1);bit varying[]");
    CHECK(rows_of(db, "SELECT pg_typeof(B'1'), pg_typeof(X'F' || B'1'), X'A5', x'', B''") == "bit|bit varying|10100101||");
    REQUIRE(db.exec("INSERT INTO t VALUES (B'1010', B'101', B'1', ARRAY[B'1', B'']), ('0101', '1', '0', '{1,01}')"));
    CHECK(rows_of(db, "SELECT * FROM t ORDER BY a") == "0101|1|0|{1,01};1010|101|1|{1,\"\"}");
    CHECK(error_of(db, "INSERT INTO t (a) VALUES (B'101')") == "22026");      // bit(4) of 3 bits
    CHECK(error_of(db, "INSERT INTO t (b) VALUES (B'1010101')") == "22001");  // varbit(6) of 7: too long
    CHECK(error_of(db, "SELECT B'10' & B'1'") == "22026");
    CHECK(error_of(db, "SELECT '12'::bit(2)") == "22P02");
    CHECK(error_of(db, "SELECT X'G'") == "22P02");
    CHECK(error_of(db, "SELECT min(a) FROM t") == "42883");
    CHECK(error_of(db, "SELECT 1::int2::bit(3)") == "42846");
    CHECK(error_of(db, "SELECT bit_and('1')") == "42725");
    CHECK(error_of(db, "CREATE TABLE z (x bit(0))") == "22023");
    CHECK(rows_of(db, "SELECT CASE WHEN true THEN B'1' ELSE B'10'::varbit END, pg_typeof(coalesce(B'1', B'1'::varbit))") == "1|bit varying");
    CHECK(rows_of(db, "SELECT B'1' UNION SELECT B'01'::varbit ORDER BY 1") == "01;1");
    // A reopen-free round trip through the text of a view.
    REQUIRE(db.exec("CREATE VIEW v AS SELECT a, b || B'1' AS b1 FROM t WHERE a > B'0110'"));
    CHECK(rows_of(db, "SELECT * FROM v") == "1010|1011");
}

// PB4: INCLUDE columns. The law: a table of a primary key, a UNIQUE
// constraint and a unique index with INCLUDE columns, and an index with them;
// random INSERTs, UPDATEs of any column and DELETEs: each statement's SQLSTATE
// is a model's (23502 a key column's NULL, 23505 two rows of one key, the
// INCLUDE columns in no key), the rows and the index lookups the model's;
// pg_index (indnatts, indnkeyatts, indkey), pg_get_indexdef and
// pg_get_constraintdef PostgreSQL's, after reopens; a RENAME COLUMN renames an
// included column, a DROP COLUMN of one drops its keys and indexes.
namespace {

struct IncRow {
    int id;
    std::optional<int> a, b;
    std::optional<std::string> c;
    std::optional<int> d;
    std::optional<std::string> e;
};

std::string inc_lit(const std::optional<int>& v)
{
    return v ? std::to_string(*v) : "NULL";
}

std::string inc_lit(const std::optional<std::string>& v)
{
    return v ? "'" + *v + "'" : "NULL";
}

std::string inc_show(const std::optional<int>& v)
{
    return v ? std::to_string(*v) : "NULL";
}

std::string inc_show(const std::optional<std::string>& v)
{
    return v ? *v : "NULL";
}

// A row's key of the columns `cols` (a..e), none when one of them is NULL.
std::optional<std::string> inc_key(const IncRow& r, std::string_view cols)
{
    std::string k;
    for (char c: cols) {
        std::optional<std::string> v;
        switch (c) {
        case 'a': if (r.a) v = std::to_string(*r.a); break;
        case 'b': if (r.b) v = std::to_string(*r.b); break;
        case 'c': v = r.c; break;
        case 'd': if (r.d) v = std::to_string(*r.d); break;
        case 'e': v = r.e; break;
        }
        if (!v) return std::nullopt;
        k += *v + "\x1f";
    }
    return k;
}

int inc_attnum(char c)
{
    return c - 'a' + 2;   // (id is 1)
}

std::string inc_names(std::string_view cols)
{
    std::string r;
    for (char c: cols) r += std::string(r.empty() ? "" : ", ") + c;
    return r;
}

}

TEST_CASE("sql pgboss: PB4 INCLUDE columns are in no key, the catalog PostgreSQL's", "[sql][pgboss][pb4]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-pgboss-pb4-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::mt19937_64 g(20261219 + unsigned(kind));
        auto rnd = [&](int n) { return int(std::uniform_int_distribution<int>(0, n - 1)(g)); };
        std::optional<Database> db;
        auto open = [&] {
            db.reset();
            auto o = Database::open(path.string(), kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        };
        open();
        // The keys: the primary key's columns a or a, b and INCLUDE some of c, d, e.
        const std::string pk = rnd(2) ? "ab" : "a";
        std::string pk_inc;
        for (char c: std::string("cde")) {
            if (rnd(2)) pk_inc += c;
        }
        if (pk_inc.empty()) pk_inc = "e";
        if (rnd(2)) std::ranges::reverse(pk_inc);
        struct Key {
            std::string name, cols, inc;
            bool unique, primary;
        };
        const std::vector<Key> keys{{"t_pkey", pk, pk_inc, true, true},
                                    {"t_c_d_a_key", "c", "da", true, false},
                                    {"u2", "de", "b", true, false},
                                    {"i3", "e", "cd", false, false}};
        REQUIRE(db->exec(std::format("CREATE TABLE t (id int, a int, b int, c text, d int, e text, PRIMARY KEY ({}) INCLUDE ({}), "
                                     "UNIQUE (c) INCLUDE (d, a))",
                                     inc_names(pk), inc_names(pk_inc))));
        REQUIRE(db->exec("CREATE UNIQUE INDEX u2 ON t (d, e) INCLUDE (b)"));
        REQUIRE(db->exec("CREATE INDEX i3 ON t (e) INCLUDE (c, d)"));

        auto check_catalog = [&] {
            std::string want_ix, want_con;
            std::vector<Key> sorted = keys;
            std::ranges::sort(sorted, {}, &Key::name);
            for (const auto& k: sorted) {
                std::string indkey;
                for (char c: k.cols + k.inc) indkey += std::string(indkey.empty() ? "" : " ") + std::to_string(inc_attnum(c));   // int2vector's text
                want_ix += std::format("{}{}|CREATE {}INDEX {} ON public.t USING btree ({}) INCLUDE ({})|{}|{}|{}", want_ix.empty() ? "" : ";",
                                       k.name, k.unique ? "UNIQUE " : "", k.name, inc_names(k.cols), inc_names(k.inc), k.cols.size() + k.inc.size(),
                                       k.cols.size(), indkey);
                if (k.name.ends_with("_key") || k.primary) {
                    std::string conkey;
                    for (char c: k.cols) conkey += std::string(conkey.empty() ? "" : ",") + std::to_string(inc_attnum(c));
                    want_con += std::format("{}{}|{} ({}) INCLUDE ({})|{{{}}}", want_con.empty() ? "" : ";", k.name, k.primary ? "PRIMARY KEY" : "UNIQUE",
                                            inc_names(k.cols), inc_names(k.inc), conkey);
                }
            }
            CHECK(rows_of(*db, "SELECT indexrelid::regclass, pg_get_indexdef(indexrelid), indnatts, indnkeyatts, indkey FROM pg_index "
                               "WHERE indrelid = 't'::regclass ORDER BY indexrelid::regclass::text")
                  == want_ix);
            CHECK(rows_of(*db, "SELECT conname, pg_get_constraintdef(oid), conkey FROM pg_constraint WHERE conrelid = 't'::regclass "
                               "AND contype IN ('p', 'u') ORDER BY 1")
                  == want_con);
            // An index's columns: the keys', then the included ones'.
            std::string want_att;
            for (char c: keys[0].cols + keys[0].inc) want_att += std::string(want_att.empty() ? "" : ";") + c;
            CHECK(rows_of(*db, "SELECT attname FROM pg_attribute WHERE attrelid = 't_pkey'::regclass ORDER BY attnum") == want_att);
        };
        check_catalog();

        std::map<int, IncRow> model;
        int next_id = 1;
        auto violates = [&](const IncRow& r) -> std::string {
            for (char c: pk) {
                if (!inc_key(r, std::string(1, c))) return "23502";
            }
            for (const auto& k: keys) {
                if (!k.unique) continue;
                const auto mine = inc_key(r, k.cols);
                if (!mine) continue;
                for (const auto& [id, x]: model) {
                    if (id != r.id && inc_key(x, k.cols) == mine) return "23505";
                }
            }
            return "ok";
        };
        auto random_int = [&](int n, bool nulls) -> std::optional<int> {
            if (nulls && rnd(10) == 0) return std::nullopt;
            return rnd(n);
        };
        auto random_text = [&](std::initializer_list<const char*> xs) -> std::optional<std::string> {
            if (rnd(8) == 0) return std::nullopt;
            return std::string(pick(g, xs));
        };
        auto check_rows = [&] {
            std::string want;
            for (const auto& [id, r]: model) {
                want += std::format("{}{}|{}|{}|{}|{}|{}", want.empty() ? "" : ";", id, inc_show(r.a), inc_show(r.b), inc_show(r.c), inc_show(r.d),
                                    inc_show(r.e));
            }
            CHECK(rows_of(*db, "SELECT id, a, b, c, d, e FROM t ORDER BY id") == want);
            // Lookups through each index's keys.
            const std::string e = std::string(pick(g, {"p", "q", "r"}));
            const int d = rnd(6);
            const std::string c = std::string(pick(g, {"w", "x", "y", "z"}));
            const int a = rnd(7);
            std::string by_e, by_de, by_c, by_a;
            for (const auto& [id, r]: model) {
                const auto s = std::to_string(id);
                if (r.e == e) by_e += (by_e.empty() ? "" : ";") + s;
                if (r.d == d && r.e == e) by_de += (by_de.empty() ? "" : ";") + std::format("{}|{}", s, inc_show(r.b));
                if (r.c == c) by_c += (by_c.empty() ? "" : ";") + std::format("{}|{}|{}", s, inc_show(r.d), inc_show(r.a));
                if (r.a == a) by_a += (by_a.empty() ? "" : ";") + s;
            }
            CHECK(rows_of(*db, std::format("SELECT id FROM t WHERE e = '{}' ORDER BY id", e)) == by_e);
            CHECK(rows_of(*db, std::format("SELECT id, b FROM t WHERE d = {} AND e = '{}' ORDER BY id", d, e)) == by_de);
            CHECK(rows_of(*db, std::format("SELECT id, d, a FROM t WHERE c = '{}' ORDER BY id", c)) == by_c);
            CHECK(rows_of(*db, std::format("SELECT id FROM t WHERE a = {} ORDER BY id", a)) == by_a);
        };

        for (int step = 0; step < 600; step++) {
            const int op = model.empty() ? 0 : rnd(10);
            if (op < 5) {
                IncRow r{next_id++, random_int(7, true), random_int(4, true), random_text({"w", "x", "y", "z", "v", "u", "s", "t"}),
                         random_int(6, true), random_text({"p", "q", "r"})};
                const auto want = violates(r);
                const auto got = db->exec(std::format("INSERT INTO t VALUES ({}, {}, {}, {}, {}, {})", r.id, inc_lit(r.a), inc_lit(r.b), inc_lit(r.c),
                                                      inc_lit(r.d), inc_lit(r.e)));
                CHECK((got ? std::string("ok") : sqlstate(got.error())) == want);
                if (want == "ok") model.emplace(r.id, r);
            }
            else if (op < 9) {
                auto it = model.begin();
                std::advance(it, rnd(int(model.size())));
                IncRow r = it->second;
                const char col = "abcde"[rnd(5)];
                std::string v;
                switch (col) {
                case 'a': r.a = random_int(7, true); v = inc_lit(r.a); break;
                case 'b': r.b = random_int(4, true); v = inc_lit(r.b); break;
                case 'c': r.c = random_text({"w", "x", "y", "z", "v", "u"}); v = inc_lit(r.c); break;
                case 'd': r.d = random_int(6, true); v = inc_lit(r.d); break;
                case 'e': r.e = random_text({"p", "q", "r"}); v = inc_lit(r.e); break;
                }
                const auto want = violates(r);
                const auto got = db->exec(std::format("UPDATE t SET {} = {} WHERE id = {}", col, v, r.id));
                CHECK((got ? std::string("ok") : sqlstate(got.error())) == want);
                if (want == "ok") it->second = r;
            }
            else {
                auto it = model.begin();
                std::advance(it, rnd(int(model.size())));
                REQUIRE(db->exec(std::format("DELETE FROM t WHERE id = {}", it->first)));
                model.erase(it);
            }
            if (step % 60 == 59) check_rows();
            if (kind != StoreKind::memory && step % 200 == 199) {
                open();
                check_catalog();
                check_rows();
            }
        }
        // A rename renames an included column; a dropped one drops its keys and indexes.
        REQUIRE(db->exec("ALTER TABLE t RENAME COLUMN d TO dd"));
        CHECK(rows_of(*db, "SELECT pg_get_indexdef('i3'::regclass), pg_get_constraintdef(oid) FROM pg_constraint WHERE conname = 't_c_d_a_key'")
              == "CREATE INDEX i3 ON public.t USING btree (e) INCLUDE (c, dd)|UNIQUE (c) INCLUDE (dd, a)");
        REQUIRE(db->exec("ALTER TABLE t DROP COLUMN c"));
        std::string left = "u2";
        if (pk_inc.find('c') == std::string::npos) left = "t_pkey;u2";
        CHECK(rows_of(*db, "SELECT indexrelid::regclass FROM pg_index WHERE indrelid = 't'::regclass ORDER BY indexrelid::regclass::text") == left);
        if (kind != StoreKind::memory) {
            open();
            CHECK(rows_of(*db, "SELECT indexrelid::regclass FROM pg_index WHERE indrelid = 't'::regclass ORDER BY indexrelid::regclass::text") == left);
            CHECK(rows_of(*db, "SELECT pg_get_indexdef('u2'::regclass)") == "CREATE UNIQUE INDEX u2 ON public.t USING btree (dd, e) INCLUDE (b)");
        }
        db.reset();
        std::filesystem::remove(path, ec);
    }
}

// PB4: partitions' keys and indexes with INCLUDE columns, LIKE, the errors.
TEST_CASE("sql pgboss: PB4 INCLUDE in partitions, LIKE and errors", "[sql][pgboss][pb4]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE p (a int, b int, c text, d int, PRIMARY KEY (a) INCLUDE (c)) PARTITION BY RANGE (a)"));
    REQUIRE(db.exec("CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10)"));
    // A partition's own key of the parent's definition is attached; of other
    // INCLUDE columns, or a UNIQUE for a PRIMARY KEY, another one is made.
    REQUIRE(db.exec("CREATE TABLE p2 (a int NOT NULL, b int, c text, d int, CONSTRAINT p2_own PRIMARY KEY (a) INCLUDE (c))"));
    REQUIRE(db.exec("ALTER TABLE p ATTACH PARTITION p2 FOR VALUES FROM (10) TO (20)"));
    REQUIRE(db.exec("CREATE TABLE p4 (a int NOT NULL, b int, c text, d int, CONSTRAINT p4_own UNIQUE (a) INCLUDE (c))"));
    REQUIRE(db.exec("ALTER TABLE p ATTACH PARTITION p4 FOR VALUES FROM (30) TO (40)"));
    REQUIRE(db.exec("CREATE TABLE p3 (a int NOT NULL, b int, c text, d int, CONSTRAINT p3_own PRIMARY KEY (a) INCLUDE (d))"));
    CHECK(error_of(db, "ALTER TABLE p ATTACH PARTITION p3 FOR VALUES FROM (20) TO (30)") == "42P16");   // (a second primary key)
    REQUIRE(db.exec("CREATE INDEX ON p (b) INCLUDE (d)"));
    REQUIRE(db.exec("CREATE UNIQUE INDEX pu ON p (a, b) INCLUDE (c, d)"));
    CHECK(rows_of(db, "SELECT conrelid::regclass, conname, pg_get_constraintdef(oid) FROM pg_constraint WHERE contype IN ('p', 'u') ORDER BY conrelid::regclass::text, 2")
          == "p|p_pkey|PRIMARY KEY (a) INCLUDE (c);p1|p1_pkey|PRIMARY KEY (a) INCLUDE (c);p2|p2_own|PRIMARY KEY (a) INCLUDE (c);"
             "p3|p3_own|PRIMARY KEY (a) INCLUDE (d);p4|p4_own|UNIQUE (a) INCLUDE (c);p4|p4_pkey|PRIMARY KEY (a) INCLUDE (c)");
    CHECK(rows_of(db, "SELECT pg_get_indexdef(indexrelid) FROM pg_index WHERE indrelid = 'p1'::regclass ORDER BY 1")
          == "CREATE INDEX p1_b_d_idx ON public.p1 USING btree (b) INCLUDE (d);"
             "CREATE UNIQUE INDEX p1_a_b_c_d_idx ON public.p1 USING btree (a, b) INCLUDE (c, d);"
             "CREATE UNIQUE INDEX p1_pkey ON public.p1 USING btree (a) INCLUDE (c)");
    REQUIRE(db.exec("INSERT INTO p VALUES (1, 1, 'x', 1), (11, 1, 'x', 1)"));
    CHECK(error_of(db, "INSERT INTO p VALUES (1, 2, 'y', 2)") == "23505");
    REQUIRE(db.exec("ALTER TABLE p DETACH PARTITION p1"));
    CHECK(rows_of(db, "SELECT conname, pg_get_constraintdef(oid) FROM pg_constraint WHERE conrelid = 'p1'::regclass AND contype = 'p'")
          == "p1_pkey|PRIMARY KEY (a) INCLUDE (c)");
    REQUIRE(db.exec("CREATE TABLE l (LIKE p2 INCLUDING INDEXES)"));
    CHECK(rows_of(db, "SELECT pg_get_indexdef(indexrelid) FROM pg_index WHERE indrelid = 'l'::regclass ORDER BY 1")
          == "CREATE INDEX l_b_d_idx ON public.l USING btree (b) INCLUDE (d);"
             "CREATE UNIQUE INDEX l_a_b_c_d_idx ON public.l USING btree (a, b) INCLUDE (c, d);"
             "CREATE UNIQUE INDEX l_pkey ON public.l USING btree (a) INCLUDE (c)");
    // Keys of one column list and other INCLUDE lists are several keys.
    REQUIRE(db.exec("CREATE TABLE q (a int, b int, UNIQUE (a) INCLUDE (b), UNIQUE (a), UNIQUE (a) INCLUDE (b))"));
    CHECK(rows_of(db, "SELECT conname, pg_get_constraintdef(oid) FROM pg_constraint WHERE conrelid = 'q'::regclass ORDER BY 1")
          == "q_a_b_key|UNIQUE (a) INCLUDE (b);q_a_key|UNIQUE (a)");
    // A column named twice: in the name once a number (ChooseIndexColumnNames').
    REQUIRE(db.exec("CREATE TABLE q2 (a int, b int, UNIQUE (a) INCLUDE (a, b))"));
    REQUIRE(db.exec("CREATE INDEX ON q2 (b) INCLUDE (b, b)"));
    CHECK(rows_of(db, "SELECT indexrelid::regclass, indnatts, indnkeyatts FROM pg_index WHERE indrelid = 'q2'::regclass ORDER BY 1")
          == "q2_a_a1_b_key|3|1;q2_b_b1_b2_idx|3|1");
    // The errors, as ComputeIndexAttrs' and DefineIndex's.
    REQUIRE(db.exec("CREATE TABLE r (a int, b text, g int GENERATED ALWAYS AS (a * 2) VIRTUAL)"));
    CHECK(error_of(db, "CREATE INDEX ON r (a) INCLUDE ((a + 1))") == "0A000");
    CHECK(error_of(db, "CREATE INDEX ON r (a) INCLUDE (b COLLATE \"C\")") == "42P17");
    CHECK(error_of(db, "CREATE INDEX ON r (a) INCLUDE (b text_pattern_ops)") == "42P17");
    CHECK(error_of(db, "CREATE INDEX ON r (a) INCLUDE (b DESC)") == "42P17");
    CHECK(error_of(db, "CREATE INDEX ON r (a) INCLUDE (b NULLS FIRST)") == "42P17");
    CHECK(error_of(db, "CREATE INDEX ON r (a) INCLUDE (nope)") == "42703");
    CHECK(error_of(db, "CREATE INDEX ON r (a) INCLUDE (g)") == "0A000");
    CHECK(error_of(db, "CREATE TABLE r2 (a int, b int, UNIQUE (a) INCLUDE (nope))") == "42703");
    CHECK(error_of(db, "CREATE INDEX ON r USING hash (a) INCLUDE (b)") == "0A000");
    CHECK(error_of(db, "CREATE INDEX ON r USING gin (b) INCLUDE (a)") == "0A000");
    std::string many = "CREATE TABLE w (k int";
    for (int i = 0; i < 32; i++) many += std::format(", c{} int", i);
    REQUIRE(db.exec(many + ")"));
    std::string inc;
    for (int i = 0; i < 32; i++) inc += std::format("{}c{}", i ? ", " : "", i);
    CHECK(error_of(db, "CREATE INDEX ON w (k) INCLUDE (" + inc + ")") == "54011");
    CHECK(error_of(db, "ALTER TABLE w ADD UNIQUE (k) INCLUDE (" + inc + ")") == "54011");
}

namespace {

// PB5's model of pg_options_to_table: an item split at its first '='.
std::string options_model(const std::vector<std::optional<std::string>>& items)
{
    std::string out;
    for (const auto& it: items) {
        if (!it) continue;
        if (!out.empty()) out += ";";
        const auto eq = it->find('=');
        out += eq == std::string::npos ? *it + "|NULL" : it->substr(0, eq) + "|" + it->substr(eq + 1);
    }
    return out;
}

std::string array_lit(const std::vector<std::optional<std::string>>& items)
{
    std::string a = "ARRAY[";
    for (size_t i = 0; i < items.size(); i++) {
        a += i ? ", " : "";
        a += items[i] ? "'" + *items[i] + "'" : std::string("NULL");
    }
    return a + "]::text[]";
}

}

TEST_CASE("sql pgboss: PB5 the statistics views are the tables' and indexes' rows", "[sql][pgboss][pb5]")
{
    // The law: after random DDL and DML, pg_stat_user_tables has a row a table
    // (n_live_tup its count(*); a partitioned one's 0), pg_stat_user_indexes a
    // row an index of pg_index (a key's too), their counters 0, their times
    // NULL; the sys_ views none, the all_ views the user_ ones'. Reopened.
    for (auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-pgboss-pb5-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::mt19937_64 g(20261220 + unsigned(kind));
        auto rnd = [&](int n) { return int(std::uniform_int_distribution<int>(0, n - 1)(g)); };
        std::optional<Database> db;
        auto open = [&] {
            db.reset();
            auto o = Database::open(path.string(), kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        };
        open();
        REQUIRE(db->exec("CREATE TABLE pt (a int, b text) PARTITION BY RANGE (a)"));
        REQUIRE(db->exec("CREATE TABLE pt1 PARTITION OF pt FOR VALUES FROM (0) TO (50)"));
        REQUIRE(db->exec("CREATE TABLE pt2 PARTITION OF pt FOR VALUES FROM (50) TO (100)"));
        REQUIRE(db->exec("CREATE INDEX pt_a ON pt (a)"));
        std::map<std::string, int64_t> rows{{"pt1", 0}, {"pt2", 0}};
        int made = 0;
        for (int step = 0; step < 60; step++) {
            const int op = rnd(6);
            if (op == 0 || rows.size() < 3) {
                const std::string t = std::format("t{}", made++);
                REQUIRE(db->exec(std::format("CREATE TABLE {} (a int{}, b text{})", t, rnd(2) ? " PRIMARY KEY" : "", rnd(2) ? " UNIQUE" : "")));
                if (rnd(2)) REQUIRE(db->exec(std::format("CREATE INDEX ON {} (b) INCLUDE (a)", t)));
                rows[t] = 0;
            }
            else if (op == 1 && rows.size() > 4) {
                auto it = std::next(rows.begin(), rnd(int(rows.size())));
                if (it->first.starts_with("pt")) continue;
                REQUIRE(db->exec("DROP TABLE " + it->first));
                rows.erase(it);
            }
            else if (op == 2) {
                const int a = rnd(100);
                REQUIRE(db->exec(std::format("INSERT INTO pt VALUES ({}, 'x')", a)));
                rows[a < 50 ? "pt1" : "pt2"]++;
            }
            else if (op == 3) {
                auto it = std::next(rows.begin(), rnd(int(rows.size())));
                if (it->first.starts_with("pt")) continue;
                const int n = 1 + rnd(5);
                REQUIRE(db->exec(std::format("INSERT INTO {} SELECT {} + g, NULL FROM generate_series(1, {}) g", it->first, it->second * 10 + 1000 * rnd(9), n)));
                it->second += n;
            }
            else if (op == 4) {
                auto it = std::next(rows.begin(), rnd(int(rows.size())));
                const auto q = std::format("FROM {} WHERE a = (SELECT min(a) FROM {})", it->first, it->first);
                it->second -= std::stoll(rows_of(*db, "SELECT count(*) " + q));
                REQUIRE(db->exec("DELETE " + q));
            }
            else if (rnd(3) == 0) {
                open();
            }
            std::map<std::string, int64_t> all = rows;   // (by name: COLLATE "C"'s order)
            all["pt"] = 0;
            std::string sorted;
            for (const auto& [t, n]: all) sorted += std::format("{}{}|{}", sorted.empty() ? "" : ";", t, n);
            CHECK(rows_of(*db, "SELECT relname, n_live_tup FROM pg_stat_user_tables ORDER BY relname COLLATE \"C\"") == sorted);
            CHECK(rows_of(*db, "SELECT count(*) FROM pg_stat_user_tables t JOIN pg_class c ON c.oid = t.relid AND c.relname = t.relname "
                               "JOIN pg_namespace n ON n.oid = c.relnamespace AND n.nspname = t.schemaname") == std::to_string(rows.size() + 1));
            CHECK(rows_of(*db, "SELECT count(*) FROM pg_stat_user_tables WHERE seq_scan + seq_tup_read + idx_scan + idx_tup_fetch + n_tup_ins "
                               "+ n_tup_upd + n_tup_del + n_tup_hot_upd + n_tup_newpage_upd + n_dead_tup + n_mod_since_analyze "
                               "+ n_ins_since_vacuum + vacuum_count + autovacuum_count + analyze_count + autoanalyze_count <> 0 "
                               "OR total_vacuum_time + total_autovacuum_time + total_analyze_time + total_autoanalyze_time <> 0 "
                               "OR COALESCE(last_seq_scan, last_idx_scan, last_vacuum, last_autovacuum, last_analyze, "
                               "last_autoanalyze, stats_reset) IS NOT NULL") == "0");
            CHECK(rows_of(*db, "SELECT (SELECT count(*) FROM pg_stat_all_tables) = (SELECT count(*) FROM pg_stat_user_tables), "
                               "(SELECT count(*) FROM pg_stat_sys_tables), (SELECT count(*) FROM pg_stat_sys_indexes)") == "t|0|0");
            // An index's row: pg_index's, its table's and names pg_class's.
            CHECK(rows_of(*db, "SELECT string_agg(i.indexrelid::regclass::text || '/' || i.indrelid::regclass::text, ',' ORDER BY 1) "
                               "FROM pg_index i JOIN pg_class c ON c.oid = i.indrelid JOIN pg_namespace n ON n.oid = c.relnamespace "
                               "WHERE n.nspname = 'public'")
                  == rows_of(*db, "SELECT string_agg(indexrelid::regclass::text || '/' || relid::regclass::text, ',' ORDER BY 1) "
                                  "FROM pg_stat_user_indexes WHERE relname = relid::regclass::text "
                                  "AND indexrelname = indexrelid::regclass::text AND schemaname = 'public' "
                                  "AND idx_scan = 0 AND idx_tup_read = 0 AND idx_tup_fetch = 0 AND last_idx_scan IS NULL AND stats_reset IS NULL"));
            CHECK(rows_of(*db, "SELECT (SELECT count(*) FROM pg_stat_all_indexes) = (SELECT count(*) FROM pg_stat_user_indexes)") == "t");
        }
        db.reset();
        std::filesystem::remove(path, ec);
    }
}

TEST_CASE("sql pgboss: PB5 pg_options_to_table is the options split at their first '='", "[sql][pgboss][pb5]")
{
    auto db = open_db();
    std::mt19937_64 g(5);
    for (int i = 0; i < 200; i++) {
        std::vector<std::optional<std::string>> items(g() % 5);
        for (auto& it: items) {
            if (g() % 7 == 0) continue;
            it = pick(g, {"fillfactor", "autovacuum_enabled", "x", "", "a b"});
            if (g() % 4) *it += "=" + pick(g, {"70", "false", "", "=", "a=b"});
        }
        const std::string a = array_lit(items);
        const auto want = options_model(items);
        CHECK(rows_of(db, "SELECT * FROM pg_options_to_table(" + a + ")") == want);
        CHECK(rows_of(db, "SELECT o.option_name, o.option_value FROM pg_options_to_table(" + a + ") o") == want);
        CHECK(rows_of(db, "SELECT (pg_options_to_table(" + a + ")).*") == want);
    }
    CHECK(rows_of(db, "SELECT count(*) FROM pg_options_to_table(NULL)") == "0");
    // pg-boss's: a table's reloptions.
    REQUIRE(db.exec("CREATE TABLE r (a int) WITH (fillfactor = 70, autovacuum_enabled = false)"));
    CHECK(rows_of(db, "SELECT o.* FROM pg_class c, pg_options_to_table(c.reloptions) o WHERE c.relname = 'r' ORDER BY 1")
          == "autovacuum_enabled|false;fillfactor|70");
    CHECK(error_of(db, "SELECT * FROM pg_options_to_table(1)") == "42883");
}

TEST_CASE("sql pgboss: PB5 xid, the autovacuum parameters, a text's bit(n)", "[sql][pgboss][pb5]")
{
    auto db = open_db();
    // xid: xidin's (strtoul's, its low 32 bits), =, <>, age (no transaction
    // numbered: a normal one's 0, a permanent one's INT_MAX).
    CHECK(rows_of(db, "SELECT '42'::xid, '0x10'::xid, '-1'::xid, '4294967297'::xid, pg_typeof('1'::xid)") == "42|16|4294967295|1|xid");
    CHECK(rows_of(db, "SELECT '5'::xid = '5'::xid, '5'::xid <> '6'::xid, '5'::xid = '6'::xid, age('100'::xid), age('2'::xid)")
          == "t|t|f|0|2147483647");
    CHECK(rows_of(db, "SELECT ARRAY['1','2']::xid[], pg_typeof(ARRAY['1']::xid[])") == "{1,2}|xid[]");
    CHECK(rows_of(db, "SELECT typname, typcategory, typlen, typarray FROM pg_type WHERE oid = 28") == "xid|U|4|1011");
    CHECK(error_of(db, "SELECT 'abc'::xid") == "22P02");
    CHECK(error_of(db, "SELECT ''::xid") == "22P02");
    CHECK(rows_of(db, "SELECT max(age(backend_xmin)) IS NULL, pg_typeof(min(backend_xid)) FROM pg_stat_activity") == "t|xid");
    CHECK(rows_of(db, "SELECT (SELECT count(*) FROM pg_stat_replication), (SELECT count(*) FROM pg_replication_slots), "
                      "(SELECT count(*) FROM pg_prepared_xacts), (SELECT count(*) FROM pg_stats), "
                      "(SELECT count(*) FROM pg_stat_progress_create_index)") == "0|0|0|0|0");
    // The autovacuum parameters: PostgreSQL 19's defaults, the server's (55P02).
    CHECK(rows_of(db, "SELECT current_setting('autovacuum'), current_setting('autovacuum_naptime'), "
                      "current_setting('autovacuum_vacuum_threshold'), current_setting('autovacuum_vacuum_scale_factor'), "
                      "current_setting('autovacuum_vacuum_insert_threshold'), current_setting('autovacuum_analyze_scale_factor')")
          == "on|1min|50|0.2|1000|0.1");
    CHECK(rows_of(db, "SELECT setting, unit, context FROM pg_settings WHERE name = 'autovacuum_naptime'") == "60|s|sighup");
    CHECK(rows_of(db, "SELECT EXTRACT(EPOCH FROM current_setting('autovacuum_naptime')::interval)::float8") == "60");
    CHECK(error_of(db, "SET autovacuum_vacuum_threshold = 10") == "55P02");
    CHECK(error_of(db, "SET autovacuum TO off") == "55P02");
    CHECK(error_of(db, "RESET autovacuum_naptime") == "55P02");
    CHECK(error_of(db, "SELECT set_config('autovacuum_naptime', '2min', false)") == "55P02");
    // pg-boss's advisory lock key: a text's bit(64) (its first 64 bits).
    CHECK(rows_of(db, "SELECT ('x' || encode(sha224('abc'), 'hex'))::bit(64)::bigint") == "2524686651973031970");
    CHECK(rows_of(db, "SELECT ('x' || repeat('f', 20))::bit(64)::bigint, '1010'::bit(2), '10'::bit(4)") == "-1|10|1000");
    CHECK(error_of(db, "CREATE TABLE bt (b bit(2)); INSERT INTO bt VALUES ('101')") == "22026");
    // pg_settings: an integer of a unit in its base unit, PostgreSQL's.
    REQUIRE(db.exec("SET statement_timeout = '2s'"));
    CHECK(rows_of(db, "SELECT setting, unit FROM pg_settings WHERE name = 'statement_timeout'") == "2000|ms");
    CHECK(rows_of(db, "SELECT current_setting('statement_timeout')") == "2s");
}

TEST_CASE("sql pgboss: PB5 REINDEX checks, rebuilds nothing", "[sql][pgboss][pb5]")
{
    auto db = open_db();
    const auto dbname = rows_of(db, "SELECT current_database()");
    REQUIRE(db.exec("CREATE TABLE ri (a int PRIMARY KEY, b text UNIQUE); CREATE INDEX ri_b ON ri (b); CREATE TABLE rn (a int)"));
    REQUIRE(db.exec("INSERT INTO ri VALUES (1, 'x'), (2, 'y')"));
    for (const char* ok: {"REINDEX INDEX ri_b", "REINDEX INDEX CONCURRENTLY ri_b", "REINDEX INDEX CONCURRENTLY public.ri_pkey",
                          "REINDEX INDEX ri_b_key", "REINDEX TABLE CONCURRENTLY ri", "REINDEX (CONCURRENTLY) TABLE ri",
                          "REINDEX (CONCURRENTLY false, VERBOSE) INDEX ri_b", "REINDEX (CONCURRENTLY on) INDEX ri_b",
                          "REINDEX TABLE rn", "REINDEX SCHEMA public", "REINDEX SCHEMA CONCURRENTLY public",
                          "REINDEX SCHEMA CONCURRENTLY pg_catalog", "REINDEX DATABASE", "REINDEX DATABASE CONCURRENTLY",
                          "REINDEX SYSTEM", "REINDEX TABLE pg_class"}) {
        INFO(ok);
        CHECK(db.exec(ok));
    }
    CHECK(db.exec("REINDEX DATABASE " + dbname));
    CHECK(rows_of(db, "SELECT * FROM ri ORDER BY a") == "1|x;2|y");
    CHECK(rows_of(db, "SELECT b FROM ri WHERE b = 'y'") == "y");
    CHECK(error_of(db, "REINDEX (FOO) INDEX ri_b") == "42601");
    CHECK(error_of(db, "REINDEX (CONCURRENTLY maybe) INDEX ri_b") == "42601");
    CHECK(error_of(db, "REINDEX INDEX CONCURRENTLY nosuch") == "42P01");
    CHECK(error_of(db, "REINDEX TABLE CONCURRENTLY pg_class") == "0A000");
    CHECK(error_of(db, "REINDEX SYSTEM CONCURRENTLY") == "0A000");
    CHECK(error_of(db, "REINDEX DATABASE nosuch") == "0A000");
    CHECK(error_of(db, "REINDEX SYSTEM nosuch") == "0A000");
    CHECK(error_of(db, "REINDEX SCHEMA nosuch") == "3F000");
    CHECK(error_of(db, "REINDEX TABLE") == "42601");
    // PreventInTransactionBlock's: CONCURRENTLY's, SCHEMA's, DATABASE's, SYSTEM's.
    for (const char* in_block: {"REINDEX INDEX CONCURRENTLY ri_b", "REINDEX (CONCURRENTLY) TABLE ri", "REINDEX SCHEMA public",
                                "REINDEX DATABASE", "REINDEX SYSTEM"}) {
        INFO(in_block);
        REQUIRE(db.exec("BEGIN"));
        CHECK(error_of(db, in_block) == "25001");
        REQUIRE(db.exec("ROLLBACK"));
    }
    REQUIRE(db.exec("BEGIN"));
    CHECK(db.exec("REINDEX INDEX ri_b"));
    CHECK(db.exec("REINDEX TABLE ri"));
    REQUIRE(db.exec("COMMIT"));
    REQUIRE(db.exec("CREATE FUNCTION rf() RETURNS void LANGUAGE plpgsql AS $$ BEGIN REINDEX INDEX CONCURRENTLY ri_b; END $$"));
    CHECK(error_of(db, "SELECT rf()") == "25001");
    REQUIRE(db.exec("CREATE FUNCTION rg() RETURNS void LANGUAGE plpgsql AS $$ BEGIN REINDEX INDEX ri_b; ANALYZE ri; END $$"));
    CHECK(error_of(db, "SELECT rg()") == "none");
}

TEST_CASE("sql pgboss: PB5 a WITH query whose LATERAL item reads its own row is read in a subquery", "[sql][pgboss][pb5]")
{
    // pg-boss's queue statistics: the LATERAL body's correlation is its own
    // item's, not an outer query's.
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE qq (name text, c int); INSERT INTO qq VALUES ('a', 1), ('b', 2)"));
    CHECK(rows_of(db, "WITH stats AS (SELECT n.name, s.x FROM unnest(ARRAY['a','b']) AS n(name) LEFT JOIN LATERAL "
                      "(SELECT (SELECT count(*) FROM qq j WHERE j.name = q.name) + q.c AS x FROM qq q WHERE q.name = n.name) s ON true) "
                      "SELECT (SELECT sum(x) FROM stats), (SELECT max(name) FROM stats)") == "5|b");
    CHECK(rows_of(db, "SELECT o.name, (WITH c AS (SELECT n.v, s.y FROM unnest(ARRAY[10,20]) n(v) LEFT JOIN LATERAL "
                      "(SELECT n.v + o.c AS y) s ON true) SELECT sum(y) FROM c) FROM qq o ORDER BY 1") == "a|32;b|34");
    // One that reads an outer query's row, in a subquery: still 0A000.
    CHECK(error_of(db, "SELECT o.name, (WITH c AS (SELECT n.v, s.y FROM unnest(ARRAY[10,20]) n(v) LEFT JOIN LATERAL "
                       "(SELECT n.v + o.c AS y) s ON true) SELECT (SELECT sum(y) FROM c)) FROM qq o") == "0A000");
}
