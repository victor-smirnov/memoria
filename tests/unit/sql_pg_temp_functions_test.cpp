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

// X1 (docs/sql-fts-extensions-design.md 8): functions and procedures in the
// session's temporary schema, pg_temp.

#include <memoria/sql/database.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <optional>
#include <random>
#include <string>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

// The first row's first column, "no rows", or the error's SQL state.
std::string run(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) return "error " + sqlstate(st.error());
    auto more = st->step();
    if (!more) return "error " + sqlstate(more.error());
    if (!*more) return "no rows";
    return format(st->column(0)).value_or("NULL");
}

constexpr int Names = 4;
using Funcs = std::array<std::optional<int>, Names>;   // f0..f3: a function's value, or none

std::string shown(const std::optional<int>& v)
{
    return v ? std::to_string(*v) : std::string("error 42883");
}

}

TEST_CASE("sql pg_temp functions X1: a session's own, called qualified only, gone with it", "[sql][pg-temp][x1]")
{
    // The law: two sessions make, replace, rename and drop functions f0..f3 in
    // pg_temp and in public, in transactions committed and rolled back; after
    // each step pg_temp.fK() is the session's own model's, fK() (any search
    // path, pg_temp first too) public's, pg_proc shows a session its own
    // temporary functions and not the other's; a session closed leaves none,
    // a file's database reopened neither.
    for (auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        CAPTURE(int(kind));
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-x1-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        auto opened = kind == StoreKind::memory ? Database::open() : Database::open(path.string(), kind);
        REQUIRE(opened);
        std::optional<Database> ao(std::move(*opened));
        std::optional<Database> bo(ao->session());
        Database& a = *ao;
        Database& b = *bo;
        Database* sessions[2] = {&a, &b};
        // Each session's temporary schema made first (pg_temp names it).
        REQUIRE(run(a, "CREATE TEMP TABLE ta (x int)") == "no rows");
        REQUIRE(run(b, "CREATE TEMP TABLE tb (x int)") == "no rows");
        std::array<Funcs, 2> temp{};
        Funcs pub{};
        std::mt19937_64 g(1219 + unsigned(kind));
        auto rnd = [&](int n) { return int(std::uniform_int_distribution<int>(0, n - 1)(g)); };
        for (int step = 0; step < 150; step++) {
            CAPTURE(step);
            const int s = rnd(2);
            Database& db = *sessions[s];
            const int k = rnd(Names), v = rnd(1000);
            switch (rnd(7)) {
                case 0: {   // pg_temp's, plain SQL or PL/pgSQL (its body a RETURN)
                    const bool pl = rnd(2);
                    REQUIRE(run(db, std::format("CREATE OR REPLACE FUNCTION pg_temp.f{}() RETURNS int LANGUAGE {} AS $$ {} $$", k,
                                                pl ? "plpgsql" : "sql", pl ? std::format("BEGIN RETURN {}; END", v) : std::format("SELECT {}", v)))
                            == "no rows");
                    temp[s][k] = v;
                    break;
                }
                case 1:
                    REQUIRE(run(db, std::format("CREATE OR REPLACE FUNCTION public.f{}() RETURNS int LANGUAGE sql AS 'SELECT {}'", k, v)) == "no rows");
                    pub[k] = v;
                    break;
                case 2:
                    REQUIRE(run(db, std::format("DROP FUNCTION IF EXISTS pg_temp.f{}()", k)) == "no rows");
                    temp[s][k].reset();
                    break;
                case 3: {   // in a transaction: kept or rolled back
                    const bool commit = rnd(2);
                    REQUIRE(run(db, "BEGIN") == "no rows");
                    REQUIRE(run(db, std::format("CREATE OR REPLACE FUNCTION pg_temp.f{}() RETURNS int LANGUAGE sql AS 'SELECT {}'", k, v)) == "no rows");
                    CHECK(run(db, std::format("SELECT pg_temp.f{}()", k)) == std::to_string(v));
                    REQUIRE(run(db, commit ? "COMMIT" : "ROLLBACK") == "no rows");
                    if (commit) temp[s][k] = v;
                    break;
                }
                case 4: {   // a rename within pg_temp
                    const int to = rnd(Names);
                    const auto r = run(db, std::format("ALTER FUNCTION pg_temp.f{}() RENAME TO f{}", k, to));
                    if (!temp[s][k]) CHECK(r == "error 42883");
                    else if (temp[s][to]) CHECK(r == "error 42723");   // N-R9: its own name too (PostgreSQL's)
                    else {
                        CHECK(r == "no rows");
                        const auto x = temp[s][k];
                        temp[s][k].reset();
                        temp[s][to] = x;
                    }
                    break;
                }
                case 5:
                    REQUIRE(run(db, std::format("DROP FUNCTION IF EXISTS public.f{}()", k)) == "no rows");
                    pub[k].reset();
                    break;
                default:
                    REQUIRE(run(db, rnd(2) ? "SET search_path = pg_temp, public" : "RESET search_path") == "no rows");
                    break;
            }
            for (int t = 0; t < 2; t++) {
                Database& d = *sessions[t];
                for (int j = 0; j < Names; j++) {
                    CAPTURE(t, j);
                    CHECK(run(d, std::format("SELECT pg_temp.f{}()", j)) == shown(temp[t][j]));
                    CHECK(run(d, std::format("SELECT f{}()", j)) == shown(pub[j]));
                }
                int own = 0;
                for (const auto& x: temp[t]) own += x.has_value();
                CHECK(run(d, "SELECT count(*) FROM pg_proc p WHERE p.pronamespace = pg_my_temp_schema()") == std::to_string(own));
                CHECK(run(d, "SELECT count(*) FROM pg_proc p JOIN pg_namespace n ON n.oid = p.pronamespace WHERE n.nspname LIKE 'pg_temp%'")
                      == std::to_string(own));
                CHECK(run(d, "SELECT count(*) FROM pg_proc p WHERE p.pronamespace = pg_my_temp_schema() AND pg_function_is_visible(p.oid)") == "0");
            }
        }
        // A session closed: its functions gone, the other's kept.
        REQUIRE(b.close());
        int own = 0;
        for (const auto& x: temp[0]) own += x.has_value();
        CHECK(run(a, "SELECT count(*) FROM pg_proc p JOIN pg_namespace n ON n.oid = p.pronamespace WHERE n.nspname LIKE 'pg_temp%'")
              == std::to_string(own));
        std::optional<Database> co(a.session());
        Database& c = *co;
        CHECK(run(c, "SELECT count(*) FROM pg_proc p JOIN pg_namespace n ON n.oid = p.pronamespace WHERE n.nspname LIKE 'pg_temp%'") == "0");
        CHECK(run(c, "SELECT pg_temp.f0()") == "error 3F000");
        int pubs = 0;
        for (const auto& x: pub) pubs += x.has_value();
        CHECK(run(c, "SELECT count(*) FROM pg_proc WHERE proname IN ('f0', 'f1', 'f2', 'f3')") == std::to_string(pubs));
        REQUIRE(c.close());
        REQUIRE(a.close());
        co.reset();   // (the store's file free when its last session is gone)
        bo.reset();
        ao.reset();
        if (kind != StoreKind::memory) {
            auto again = Database::open(path.string(), kind);
            if (!again) FAIL(to_string(again.error()));
            CHECK(run(*again, "SELECT count(*) FROM pg_proc WHERE proname IN ('f0', 'f1', 'f2', 'f3')") == std::to_string(pubs));
            REQUIRE(again->close());
        }
        std::filesystem::remove(path, ec);
    }
}

TEST_CASE("sql pg_temp functions X1: procedures, views, the search path and errors", "[sql][pg-temp][x1]")
{
    auto db = Database::open();
    REQUIRE(db);
    Database& d = *db;
    // No temporary schema yet: pg_temp is no schema (PostgreSQL's).
    CHECK(run(d, "SELECT pg_temp.f()") == "error 3F000");
    CHECK(run(d, "DROP FUNCTION IF EXISTS pg_temp.f()") == "no rows");
    // CREATE FUNCTION pg_temp.f makes the schema.
    REQUIRE(run(d, "CREATE FUNCTION pg_temp.tf(a int) RETURNS int LANGUAGE sql AS $$ SELECT a + 1 $$") == "no rows");
    CHECK(run(d, "SELECT pg_temp.tf(1)") == "2");
    CHECK(run(d, "SELECT nspname LIKE 'pg_temp_%' FROM pg_namespace WHERE oid = pg_my_temp_schema()") == "t");
    CHECK(run(d, "SELECT tf(1)") == "error 42883");
    REQUIRE(run(d, "SET search_path = pg_temp, public") == "no rows");
    CHECK(run(d, "SELECT tf(1)") == "error 42883");   // never searched for functions
    REQUIRE(run(d, "RESET search_path") == "no rows");
    // Its own name qualifies it too.
    const auto schema = run(d, "SELECT nspname FROM pg_namespace WHERE oid = pg_my_temp_schema()");
    CHECK(run(d, std::format("SELECT {}.tf(2)", schema)) == "3");
    // Procedures, PL/pgSQL, CALL.
    REQUIRE(run(d, "CREATE PROCEDURE pg_temp.pr(INOUT a int) LANGUAGE plpgsql AS $$ BEGIN a := a + 10; END $$") == "no rows");
    CHECK(run(d, "CALL pg_temp.pr(1)") == "11");
    CHECK(run(d, "CALL pr(1)") == "error 42883");
    // A temporary table read by one.
    REQUIRE(d.exec("CREATE TEMP TABLE tt (x int); INSERT INTO tt VALUES (5), (6)"));
    REQUIRE(run(d, "CREATE FUNCTION pg_temp.rd() RETURNS bigint LANGUAGE sql AS $$ SELECT sum(x) FROM pg_temp.tt $$") == "no rows");
    CHECK(run(d, "SELECT pg_temp.rd()") == "11");
    // A view calling one is temporary (PostgreSQL's NOTICE); a temporary view too.
    REQUIRE(run(d, "CREATE VIEW vv AS SELECT pg_temp.tf(41) AS v") == "no rows");
    CHECK(run(d, "SELECT relpersistence FROM pg_class WHERE relname = 'vv'") == "t");
    CHECK(run(d, "SELECT v FROM vv") == "42");
    REQUIRE(run(d, "CREATE TEMP VIEW tv AS SELECT pg_temp.rd() AS v") == "no rows");
    CHECK(run(d, "SELECT v FROM tv") == "11");
    // COMMENT, RENAME, SET SCHEMA in and out (0A000: another store).
    CHECK(run(d, "COMMENT ON FUNCTION pg_temp.tf(int) IS 'x'") == "no rows");
    CHECK(run(d, "SELECT obj_description('pg_temp.tf(int)'::regprocedure, 'pg_proc')") == "x");
    CHECK(run(d, "ALTER FUNCTION pg_temp.rd() RENAME TO rd2") == "no rows");
    CHECK(run(d, "SELECT pg_temp.rd2()") == "11");
    CHECK(run(d, "ALTER FUNCTION pg_temp.rd2() SET SCHEMA public") == "error 0A000");
    REQUIRE(run(d, "CREATE FUNCTION public.pf() RETURNS int LANGUAGE sql AS 'SELECT 1'") == "no rows");
    CHECK(run(d, "ALTER FUNCTION public.pf() SET SCHEMA pg_temp") == "error 0A000");
    // DROP and the errors: PostgreSQL's, a qualified name's 42883 without a DETAIL.
    CHECK(run(d, "DROP FUNCTION pg_temp.tf(int)") == "error 2BP01");   // vv reads it
    CHECK(run(d, "DROP VIEW vv") == "no rows");
    CHECK(run(d, "DROP FUNCTION pg_temp.tf(int)") == "no rows");
    CHECK(run(d, "SELECT pg_temp.tf(1)") == "error 42883");
    CHECK(run(d, "DROP FUNCTION pg_temp.tf(int)") == "error 42883");
    CHECK(run(d, "DROP FUNCTION IF EXISTS pg_temp.tf(int)") == "no rows");
    // regprocedure and to_regproc of a pg_temp function, qualified.
    CHECK(run(d, "SELECT 'pg_temp.pr(int)'::regprocedure::oid = (SELECT oid FROM pg_proc WHERE proname = 'pr')") == "t");
    CHECK(run(d, "SELECT to_regproc('pr') IS NULL") == "t");
    // DISCARD TEMP drops them.
    REQUIRE(run(d, "DISCARD TEMP") == "no rows");
    CHECK(run(d, "SELECT count(*) FROM pg_proc WHERE proname IN ('pr', 'rd2')") == "0");
}

TEST_CASE("sql pg_temp functions X1: a function of a temporary row type is not another session's", "[sql][pg-temp][x1]")
{
    // An effectively temporary function (of a temporary table's row type) is
    // in the session's catalog only: the database's published catalog never
    // had it (before X1 another session saw it, and kept seeing it after the
    // session's end).
    auto a = Database::open();
    REQUIRE(a);
    Database b = a->session();
    REQUIRE(a->exec("CREATE TEMP TABLE tt (x int); INSERT INTO tt VALUES (1)"));
    REQUIRE(run(*a, "CREATE FUNCTION eh() RETURNS SETOF tt LANGUAGE sql AS 'SELECT * FROM tt'") == "no rows");
    CHECK(run(*a, "SELECT count(*) FROM eh()") == "1");
    CHECK(run(b, "SELECT count(*) FROM pg_proc WHERE proname = 'eh'") == "0");
    CHECK(run(b, "SELECT count(*) FROM eh()") == "error 42883");
    REQUIRE(a->close());
    CHECK(run(b, "SELECT count(*) FROM pg_proc WHERE proname = 'eh'") == "0");
}
