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

// G3 (docs/sql-pg-gaps-design.md): user types survive a load. A type's
// definition is its SQL replayed, as a table's (T-h); the tests make, alter,
// reopen and read, over a memory store and an OLTP store. PostgreSQL's texts
// are tests/pgdiff/inputs/enum_g3.sql's.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
}

std::string state_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    return r ? "none" : sqlstate(r.error());
}

std::vector<std::string> rows(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(std::string(text) + ": " + to_string(st.error()));
    std::vector<std::string> r;
    while (true) {
        auto more = st->step();
        if (!more) FAIL(std::string(text) + ": " + to_string(more.error()));
        if (!*more) break;
        std::string line;
        for (size_t c = 0; c < st->column_count(); c++) {
            line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        }
        r.push_back(line);
    }
    return r;
}

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-types-{}-{}.db", tag, ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    ~TempFile()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

Database open_kind(const TempFile& f, StoreKind kind)
{
    auto db = Database::open(f.path.string(), kind);
    if (!db) FAIL(to_string(db.error()));
    return std::move(*db);
}

void each_kind(std::string_view tag, auto&& fn)
{
    for (StoreKind kind: {StoreKind::memory, StoreKind::oltp}) {
        TempFile f(std::format("{}-{}", tag, int(kind)));
        fn(f, kind);
    }
}

}

TEST_CASE("sql user types: enums replayed at a load", "[sql][types]")
{
    each_kind("g3a", [](const TempFile& f, StoreKind kind) {
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE TABLE t (id int PRIMARY KEY, v text)");
            exec(db, "INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c'), (4, 'd')");
            // A type made after the table, a column of it added (the load reads the types first).
            exec(db, "CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy')");
            exec(db, "CREATE SCHEMA s");
            exec(db, "CREATE TYPE s.color AS ENUM ('red', 'green')");
            exec(db, "ALTER TABLE t ADD m mood, ADD ms mood[], ADD c s.color");
            exec(db, "UPDATE t SET m = (ARRAY['happy', 'sad', 'ok', 'sad']::mood[])[id], c = 'green'");
            exec(db, "UPDATE t SET ms = ARRAY[m, 'ok'::mood]");
            exec(db, "CREATE INDEX t_m ON t (m)");
            exec(db, "ALTER TYPE mood ADD VALUE 'meh' BEFORE 'ok'");
            exec(db, "INSERT INTO t VALUES (5, 'e', 'meh', NULL, 'red')");
            exec(db, "ALTER TYPE mood RENAME VALUE 'sad' TO 'blue'");
            CHECK(state_of(db, "INSERT INTO t (id, m) VALUES (6, 'sad')") == "22P02");
            CHECK(state_of(db, "DROP TYPE mood") == "2BP01");
        }
        auto db = open_kind(f, kind);
        CHECK(rows(db, "SELECT id, m, ms, c FROM t ORDER BY m, id")
              == std::vector<std::string>{"2|blue|{blue,ok}|green", "4|blue|{blue,ok}|green", "5|meh|NULL|red", "3|ok|{ok,ok}|green",
                                          "1|happy|{happy,ok}|green"});
        CHECK(rows(db, "SELECT id FROM t WHERE m = 'blue' ORDER BY id") == std::vector<std::string>{"2", "4"});
        CHECK(rows(db, "SELECT id FROM t WHERE m > 'meh' ORDER BY id") == std::vector<std::string>{"1", "3"});
        CHECK(rows(db, "SELECT enum_range(NULL::mood)") == std::vector<std::string>{"{blue,meh,ok,happy}"});
        CHECK(rows(db, "SELECT enumlabel, enumsortorder FROM pg_enum WHERE enumtypid = 'mood'::regtype ORDER BY 2")
              == std::vector<std::string>{"blue|1", "meh|1.5", "ok|2", "happy|3"});
        CHECK(rows(db, "SELECT format_type(atttypid, atttypmod) FROM pg_attribute WHERE attrelid = 't'::regclass AND attnum > 2 "
                       "ORDER BY attnum")
              == std::vector<std::string>{"mood", "mood[]", "s.color"});
        exec(db, "ALTER TYPE mood ADD VALUE 'ecstatic'");
        exec(db, "INSERT INTO t (id, m) VALUES (6, 'ecstatic')");
        CHECK(rows(db, "SELECT max(m) FROM t") == std::vector<std::string>{"ecstatic"});
        CHECK(state_of(db, "SELECT 'red'::s.color = 'ok'::mood") == "42883");
        exec(db, "DROP TABLE t");
        exec(db, "DROP TYPE mood, s.color");
        CHECK(state_of(db, "SELECT 'ok'::mood") == "42704");
    });
}

TEST_CASE("sql user types: a mixed-case type's name quoted, a CREATE TABLE AS of it replayed at a load", "[sql][types]")
{
    // Prisma's enums ("StatusCategory"): CREATE TABLE AS kept its column's
    // type unquoted, and the load (a reopen, CREATE DATABASE ... TEMPLATE)
    // found no type "statuscategory": the database did not open.
    each_kind("mixed", [](const TempFile& f, StoreKind kind) {
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE TYPE \"StatusCategory\" AS ENUM ('A', 'B')");
            exec(db, "CREATE SCHEMA \"Sch\"");
            exec(db, "CREATE TYPE \"Sch\".\"Span\" AS RANGE (subtype = int4)");
            exec(db, "CREATE TYPE \"Pair\" AS (a int, b text)");
            exec(db, "CREATE TABLE t (id int, c \"StatusCategory\", r \"Sch\".\"Span\", p \"Pair\")");
            exec(db, "INSERT INTO t VALUES (1, 'B', '[1,3)', ROW(1, 'x'))");
            exec(db, "CREATE TABLE snap AS SELECT * FROM t");
        }
        auto db = open_kind(f, kind);
        CHECK(rows(db, "SELECT * FROM snap") == std::vector<std::string>{"1|B|[1,3)|(1,x)"});
        CHECK(rows(db, "SELECT format_type(atttypid, atttypmod) FROM pg_attribute WHERE attrelid = 'snap'::regclass AND attnum > 1 "
                       "ORDER BY attnum")
              == std::vector<std::string>{"\"StatusCategory\"", "\"Sch\".\"Span\"", "\"Pair\""});
        CHECK(rows(db, "SELECT typname FROM pg_type WHERE typname IN ('StatusCategory', 'Span', 'Pair') ORDER BY 1")
              == std::vector<std::string>{"Pair", "Span", "StatusCategory"});
        // The column name of a cast is the type's name unquoted (FigureColname).
        CHECK(rows(db, "SELECT x FROM (SELECT '[1,2)'::\"Sch\".\"Span\") s(x)") == std::vector<std::string>{"[1,2)"});
        CHECK(state_of(db, "SELECT 'C'::\"StatusCategory\"") == "22P02");
        auto r = db.exec("SELECT 'C'::\"StatusCategory\"");
        REQUIRE(!r);
        CHECK(sql_message(r.error()) == "invalid input value for enum \"StatusCategory\": \"C\"");
    });
}

TEST_CASE("sql user types: domains replayed at a load", "[sql][types]")
{
    each_kind("g3b", [](const TempFile& f, StoreKind kind) {
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE TABLE t (id int PRIMARY KEY)");
            exec(db, "INSERT INTO t VALUES (1), (2)");
            // Domains made after the table, a domain over a domain, over an enum.
            exec(db, "CREATE DOMAIN posint AS int CHECK (VALUE > 0)");
            exec(db, "CREATE DOMAIN small AS posint DEFAULT 5 CONSTRAINT lt100 CHECK (VALUE < 100)");
            exec(db, "CREATE TYPE mood AS ENUM ('sad', 'ok')");
            exec(db, "CREATE DOMAIN glad AS mood NOT NULL DEFAULT 'ok' CHECK (VALUE <> 'sad')");
            exec(db, "ALTER TABLE t ADD a posint, ADD b small, ADD g glad");
            exec(db, "ALTER DOMAIN posint ADD CONSTRAINT lt50 CHECK (VALUE < 50) NOT VALID");
            exec(db, "ALTER DOMAIN small SET DEFAULT 7");
            exec(db, "INSERT INTO t (id, a) VALUES (3, 3)");
            exec(db, "ALTER DOMAIN posint RENAME CONSTRAINT lt50 TO below50");
            CHECK(state_of(db, "DROP DOMAIN posint") == "2BP01");
        }
        auto db = open_kind(f, kind);
        CHECK(rows(db, "SELECT id, a, b, g FROM t ORDER BY id") == std::vector<std::string>{"1|NULL|5|ok", "2|NULL|5|ok", "3|3|7|ok"});
        CHECK(state_of(db, "INSERT INTO t (id, a) VALUES (4, 60)") == "23514");
        CHECK(state_of(db, "INSERT INTO t (id, b) VALUES (4, 0)") == "23514");
        CHECK(state_of(db, "INSERT INTO t (id, g) VALUES (4, 'sad')") == "23514");
        CHECK(state_of(db, "INSERT INTO t (id, g) VALUES (4, NULL)") == "23502");
        CHECK(state_of(db, "SELECT 200::small") == "23514");
        exec(db, "INSERT INTO t (id) VALUES (4)");
        CHECK(rows(db, "SELECT b FROM t WHERE id = 4") == std::vector<std::string>{"7"});
        CHECK(rows(db, "SELECT format_type(atttypid, atttypmod) FROM pg_attribute WHERE attrelid = 't'::regclass AND attnum > 1 "
                       "ORDER BY attnum")
              == std::vector<std::string>{"posint", "small", "glad"});
        exec(db, "ALTER DOMAIN posint DROP CONSTRAINT below50");
        exec(db, "INSERT INTO t (id, a) VALUES (5, 60)");
        exec(db, "DROP TABLE t");
        exec(db, "DROP DOMAIN small, glad");
        exec(db, "DROP DOMAIN posint");
        exec(db, "DROP TYPE mood");
        CHECK(state_of(db, "SELECT 1::posint") == "42704");
    });
}

TEST_CASE("sql user types: composites replayed at a load", "[sql][types]")
{
    each_kind("g3c", [](const TempFile& f, StoreKind kind) {
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE TABLE t (id int PRIMARY KEY)");
            exec(db, "INSERT INTO t VALUES (1), (2)");
            exec(db, "CREATE TYPE mood AS ENUM ('sad', 'ok')");
            exec(db, "CREATE DOMAIN posint AS int CHECK (VALUE > 0)");
            exec(db, "CREATE TYPE pt AS (x posint, y int)");
            exec(db, "CREATE SCHEMA s");
            exec(db, "CREATE TYPE s.item AS (name text, p pt, m mood, tags text[])");
            exec(db, "ALTER TABLE t ADD p pt, ADD ps pt[], ADD i s.item");
            exec(db, "UPDATE t SET p = ROW(id, id * 10), ps = ARRAY[ROW(id, 0)::pt], i = ROW('n' || id, ROW(1, 2), 'ok', '{a}')");
            exec(db, "UPDATE t SET p.y = 99 WHERE id = 2");
            CHECK(state_of(db, "DROP TYPE pt") == "2BP01");
            CHECK(state_of(db, "DROP TYPE mood") == "2BP01");
        }
        auto db = open_kind(f, kind);
        CHECK(rows(db, "SELECT id, p, ps, i FROM t ORDER BY id")
              == std::vector<std::string>{"1|(1,10)|{\"(1,0)\"}|(n1,\"(1,2)\",ok,{a})", "2|(2,99)|{\"(2,0)\"}|(n2,\"(1,2)\",ok,{a})"});
        CHECK(rows(db, "SELECT (p).x + (p).y, ((i).p).y, (i).m FROM t ORDER BY id") == std::vector<std::string>{"11|2|ok", "101|2|ok"});
        CHECK(rows(db, "SELECT pg_typeof(p)::text, pg_typeof(i)::text FROM t WHERE id = 1") == std::vector<std::string>{"pt|s.item"});
        CHECK(rows(db, "SELECT id FROM t WHERE p = '(2,99)'::pt") == std::vector<std::string>{"2"});
        CHECK(rows(db, "SELECT format_type(atttypid, atttypmod) FROM pg_attribute WHERE attrelid = 't'::regclass AND attnum > 1 "
                       "ORDER BY attnum")
              == std::vector<std::string>{"pt", "pt[]", "s.item"});
        CHECK(state_of(db, "SELECT '(1,2,3)'::pt") == "22P02");
        exec(db, "INSERT INTO t VALUES (3, '(5,6)', NULL, NULL)");
        CHECK(rows(db, "SELECT max(p) FROM t") == std::vector<std::string>{"(5,6)"});
        exec(db, "DROP TABLE t");
        exec(db, "DROP TYPE s.item");
        exec(db, "DROP TYPE pt, mood");
        exec(db, "DROP DOMAIN posint");
        CHECK(state_of(db, "SELECT '(1,2)'::pt") == "42704");
    });
}

TEST_CASE("sql user types: ALTER TYPE's attributes, an enum's values in a composite, a type of a later type at a load", "[sql][types]")
{
    // H-R3: a composite's ADD / DROP / RENAME / ALTER ATTRIBUTE replayed (one
    // of a type made after it: the load reads it after that one); the values in
    // the tables given the new attributes; an enum's renamed value inside a
    // composite and its array; DROP TYPE ... CASCADE of a composite's attribute.
    each_kind("hr3", [](const TempFile& f, StoreKind kind) {
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE TYPE mood AS ENUM ('sad', 'ok')");
            exec(db, "CREATE TYPE cm AS (m mood, n int)");
            exec(db, "CREATE TABLE t (id int PRIMARY KEY, c cm, cs cm[])");
            exec(db, "INSERT INTO t VALUES (1, '(sad,1)', '{\"(ok,2)\",\"(sad,3)\"}')");
            exec(db, "INSERT INTO t (id, c.m, c.n) VALUES (2, 'ok', 5)");
            exec(db, "ALTER TYPE mood RENAME VALUE 'sad' TO 'blue'");
            exec(db, "CREATE TYPE later AS (q text)");
            exec(db, "ALTER TYPE cm ADD ATTRIBUTE l later, ADD ATTRIBUTE k int");
            exec(db, "UPDATE t SET c.l.q = 'z', c.k = 9 WHERE id = 1");
            exec(db, "ALTER TYPE cm DROP ATTRIBUTE n");
            exec(db, "ALTER TYPE cm RENAME ATTRIBUTE k TO kk");
            CHECK(state_of(db, "ALTER TYPE cm RENAME ATTRIBUTE kk TO kk, RENAME ATTRIBUTE m TO x") == "42601");
            exec(db, "ALTER TYPE cm RENAME ATTRIBUTE kk TO kk2");
            CHECK(state_of(db, "ALTER TYPE cm ALTER ATTRIBUTE kk2 TYPE text") == "0A000");
            CHECK(state_of(db, "ALTER TYPE mood ADD ATTRIBUTE z int") == "42P01");
        }
        {
            auto db = open_kind(f, kind);
            CHECK(rows(db, "SELECT id, c, cs FROM t ORDER BY id")
                  == std::vector<std::string>{"1|(blue,\"(z)\",9)|{\"(ok,,)\",\"(blue,,)\"}", "2|(ok,,)|NULL"});
            CHECK(rows(db, "SELECT ((c).l).q, (c).kk2 FROM t ORDER BY id") == std::vector<std::string>{"z|9", "NULL|NULL"});
            exec(db, "DROP TYPE later CASCADE");
            CHECK(rows(db, "SELECT c FROM t ORDER BY id") == std::vector<std::string>{"(blue,9)", "(ok,)"});
        }
        auto db = open_kind(f, kind);
        CHECK(rows(db, "SELECT c, (c).kk2 FROM t ORDER BY id") == std::vector<std::string>{"(blue,9)|9", "(ok,)|NULL"});
        exec(db, "DROP TABLE t");
        exec(db, "DROP TYPE cm, mood");
    });
}

TEST_CASE("sql user types: functions of them replayed at a load", "[sql][types]")
{
    each_kind("g3f", [](const TempFile& f, StoreKind kind) {
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE SCHEMA s");
            exec(db, "CREATE TYPE s.mood AS ENUM ('sad', 'ok')");
            exec(db, "CREATE DOMAIN s.posint AS int CHECK (VALUE > 0)");
            exec(db, "CREATE TYPE s.pt AS (x int, y int)");
            exec(db, "CREATE FUNCTION s.f(m s.mood, p s.posint) RETURNS s.pt LANGUAGE sql AS $$ SELECT ROW(p, m::text::int)::s.pt $$");
            exec(db, "CREATE FUNCTION s.g(p s.pt) RETURNS s.posint LANGUAGE plpgsql AS $$ DECLARE d s.posint; BEGIN d := p.x - p.y; RETURN d; END $$");
        }
        auto db = open_kind(f, kind);
        CHECK(rows(db, "SELECT s.g(ROW(5, 2)::s.pt)") == std::vector<std::string>{"3"});
        CHECK(state_of(db, "SELECT s.g(ROW(2, 5)::s.pt)") == "23514");
        CHECK(state_of(db, "SELECT s.f('ok', -1)") == "23514");
        CHECK(state_of(db, "DROP TYPE s.pt") == "2BP01");
        CHECK(state_of(db, "DROP DOMAIN s.posint") == "2BP01");
        CHECK(rows(db, "SELECT pg_get_function_arguments('s.f'::regproc)") == std::vector<std::string>{"m s.mood, p s.posint"});
    });
}

// G4: generated columns survive a load (the table's SQL replayed: CREATE, ALTERs).
TEST_CASE("sql generated columns: replayed at a load", "[sql][types]")
{
    each_kind("g4", [](const TempFile& f, StoreKind kind) {
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE TABLE t (a int, b int, s int GENERATED ALWAYS AS (a + b) STORED)");
            exec(db, "INSERT INTO t (a, b) VALUES (1, 2), (3, 4)");
            exec(db, "ALTER TABLE t ADD d int GENERATED ALWAYS AS (a * 10) STORED");
            exec(db, "ALTER TABLE t ALTER s SET EXPRESSION AS (a * b)");
            exec(db, "ALTER TABLE t RENAME a TO aa");
        }
        auto db = open_kind(f, kind);
        CHECK(rows(db, "SELECT aa, b, s, d FROM t ORDER BY aa") == std::vector<std::string>{"1|2|2|10", "3|4|12|30"});
        exec(db, "INSERT INTO t (aa, b) VALUES (5, 6)");
        exec(db, "UPDATE t SET b = 0 WHERE aa = 1");
        CHECK(rows(db, "SELECT aa, b, s, d FROM t ORDER BY aa") == std::vector<std::string>{"1|0|0|10", "3|4|12|30", "5|6|30|50"});
        CHECK(state_of(db, "INSERT INTO t (aa, s) VALUES (1, 1)") == "428C9");
        CHECK(rows(db, "SELECT generation_expression FROM information_schema.columns WHERE table_name = 't' AND column_name = 's'")
              == std::vector<std::string>{"(aa * b)"});
    });
}

// G5: uuid values in keys and rows survive a load; the order is the bytes'.
TEST_CASE("sql uuid: keys and rows at a load", "[sql][types]")
{
    each_kind("g5", [](const TempFile& f, StoreKind kind) {
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE TABLE u (id uuid PRIMARY KEY, r uuid DEFAULT gen_random_uuid(), a uuid[])");
            exec(db, "INSERT INTO u (id, a) VALUES ('ffffffff-0000-4000-8000-000000000000', '{a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11}'), "
                     "('00000000-0000-4000-8000-000000000001', NULL), ('7fffffff-ffff-4fff-bfff-ffffffffffff', NULL)");
            exec(db, "CREATE INDEX u_r ON u (r)");
        }
        auto db = open_kind(f, kind);
        CHECK(rows(db, "SELECT id FROM u ORDER BY id") == std::vector<std::string>{
            "00000000-0000-4000-8000-000000000001", "7fffffff-ffff-4fff-bfff-ffffffffffff", "ffffffff-0000-4000-8000-000000000000"});
        CHECK(rows(db, "SELECT a[1] FROM u WHERE id = ('{FFFFFFFF00004000800000000000000' || '0}')::uuid") == std::vector<std::string>{
            "a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11"});
        CHECK(rows(db, "SELECT count(DISTINCT r), count(*) FILTER (WHERE uuid_extract_version(r) = 4) FROM u") == std::vector<std::string>{"3|3"});
        CHECK(state_of(db, "INSERT INTO u (id) VALUES ('00000000-0000-4000-8000-000000000001')") == "23505");
    });
}
