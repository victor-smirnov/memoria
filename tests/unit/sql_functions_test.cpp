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

// SQL functions and procedures, F1 (docs/sql-functions-design.md): calls and
// their resolution, set-returning functions, SQL-standard bodies and their
// dependencies, CALL, the DDL's errors with PostgreSQL's texts and codes, a
// reopen of a file store (memory and OLTP).

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <string>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
}

// The rows of a query, a line each, columns by '|' (NULL as "null").
std::string rows(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) FAIL(std::string(sql) + ": " + to_string(st.error()));
    std::string out;
    while (true) {
        auto r = st->step();
        if (!r) FAIL(std::string(sql) + ": " + to_string(r.error()));
        if (!*r) break;
        std::string line;
        for (size_t i = 0; i < st->column_count(); i++) {
            auto t = format(st->column(i));
            line += (i ? "|" : "") + (t ? std::string(*t) : std::string("null"));
        }
        out += (out.empty() ? "" : "\n") + line;
    }
    return out;
}

// The error of a statement: "SQLSTATE: message" and its detail, hint and
// context, each on a line when there.
std::string error_of(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    if (r) return "none";
    std::string s = sqlstate(r.error()) + ": " + sql_message(r.error());
    if (auto d = sql_detail(r.error()); !d.empty()) s += "\nDETAIL: " + d;
    if (auto h = sql_hint(r.error()); !h.empty()) s += "\nHINT: " + h;
    if (auto c = sql_context(r.error()); !c.empty()) s += "\nCONTEXT: " + c;
    return s;
}

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-fn-{}-{}.db", tag, ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    ~TempFile()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

}

TEST_CASE("sql functions: calls, defaults, named arguments, STRICT", "[sql][fn]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE FUNCTION add(a int, b int DEFAULT 10) RETURNS int LANGUAGE sql AS 'SELECT a + b'");
    exec(db, "CREATE FUNCTION add(a text, b text) RETURNS text LANGUAGE sql AS $$ SELECT a || b $$");
    exec(db, "CREATE FUNCTION nul(a int) RETURNS int LANGUAGE sql STRICT AS 'SELECT 1'");
    CHECK(rows(db, "SELECT add(1, 2), add(1), add(b => 5, a => 1), add('x', 'y'), nul(NULL), nul(3)") == "3|11|6|xy|null|1");
    // Over a table's rows: the function per row.
    exec(db, "CREATE TABLE t (x int)");
    exec(db, "INSERT INTO t VALUES (1), (2), (3)");
    CHECK(rows(db, "SELECT sum(add(x)) FROM t") == "36");
    CHECK(error_of(db, "SELECT add(1, 2, 3)") ==
          "42883: function add(integer, integer, integer) does not exist\n"
          "DETAIL: No function of that name accepts the given number of arguments.");
    CHECK(error_of(db, "SELECT add(true)") ==
          "42883: function add(boolean) does not exist\n"
          "DETAIL: No function of that name accepts the given argument types.\n"
          "HINT: You might need to add explicit type casts.");
    // The same signature again; a procedure called by SELECT.
    CHECK(error_of(db, "CREATE FUNCTION add(x int, y int) RETURNS int LANGUAGE sql AS 'SELECT 1'") ==
          "42723: function \"add\" already exists with same argument types");
    exec(db, "CREATE PROCEDURE pr() LANGUAGE sql AS 'SELECT 1'");
    CHECK(error_of(db, "SELECT pr()") ==
          "42809: pr() is a procedure\n"
          "HINT: To call a procedure, use CALL.");
}

TEST_CASE("sql functions: set-returning and composite results", "[sql][fn]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE t (a int, b text)");
    exec(db, "INSERT INTO t VALUES (1, 'x'), (2, 'y')");
    exec(db, "CREATE FUNCTION rows_of() RETURNS SETOF t LANGUAGE sql AS 'SELECT * FROM t ORDER BY a'");
    exec(db, "CREATE FUNCTION pairs(n int) RETURNS TABLE (i int, sq int) LANGUAGE sql AS "
             "'SELECT g, g * g FROM generate_series(1, n) g'");
    exec(db, "CREATE FUNCTION two(OUT p int, OUT q text) LANGUAGE sql AS $$ SELECT 7, 'z' $$");
    CHECK(rows(db, "SELECT * FROM rows_of()") == "1|x\n2|y");
    CHECK(rows(db, "SELECT i, sq FROM pairs(3)") == "1|1\n2|4\n3|9");
    CHECK(rows(db, "SELECT pairs(2)") == "(1,1)\n(2,4)");
    CHECK(rows(db, "SELECT * FROM two()") == "7|z");
    CHECK(rows(db, "SELECT (two()).q") == "z");
}

TEST_CASE("sql functions: SQL-standard bodies and their dependencies", "[sql][fn]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE t (a int)");
    exec(db, "INSERT INTO t VALUES (1), (2)");
    exec(db, "CREATE FUNCTION cnt() RETURNS bigint RETURN (SELECT count(*) FROM t)");
    exec(db, "CREATE FUNCTION ins(x int) RETURNS void BEGIN ATOMIC INSERT INTO t VALUES (x); END");
    exec(db, "SELECT ins(5)");
    CHECK(rows(db, "SELECT cnt()") == "3");
    CHECK(rows(db, "SELECT pg_get_functiondef('cnt'::regproc)") ==
          "CREATE OR REPLACE FUNCTION public.cnt()\n RETURNS bigint\n LANGUAGE sql\nRETURN (SELECT count(*) FROM t)\n");
    CHECK(error_of(db, "DROP TABLE t") ==
          "2BP01: cannot drop table t because other objects depend on it\n"
          "DETAIL: function cnt() depends on table t\nfunction ins(integer) depends on table t\n"
          "HINT: Use DROP ... CASCADE to drop the dependent objects too.");
    exec(db, "DROP TABLE t CASCADE");
    CHECK(rows(db, "SELECT count(*) FROM pg_proc WHERE proname IN ('cnt', 'ins')") == "0");
    // Statements of no query in an SQL-standard body.
    CHECK(error_of(db, "CREATE FUNCTION f() RETURNS void BEGIN ATOMIC CREATE TABLE x (a int); END") ==
          "0A000: CREATE TABLE is not yet supported in unquoted SQL function body");
    // A function of a temporary sequence: temporary itself, gone with DISCARD TEMP.
    exec(db, "CREATE TEMP SEQUENCE s");
    exec(db, "CREATE FUNCTION nx() RETURNS bigint RETURN nextval('s')");
    CHECK(rows(db, "SELECT nx(), nx()") == "1|2");
    exec(db, "DISCARD TEMP");
    CHECK(rows(db, "SELECT count(*) FROM pg_proc WHERE proname = 'nx'") == "0");
}

TEST_CASE("sql functions: the body's checks at CREATE", "[sql][fn]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    CHECK(error_of(db, "CREATE FUNCTION f(int) RETURNS int LANGUAGE sql AS 'SELECT ''x'''") ==
          "42P13: return type mismatch in function declared to return integer\n"
          "DETAIL: Actual return type is text.\n"
          "CONTEXT: SQL function \"f\"");
    // The statement's error undid the function stored before the check.
    CHECK(rows(db, "SELECT count(*) FROM pg_proc WHERE proname = 'f'") == "0");
    CHECK(error_of(db, "CREATE FUNCTION f(int) RETURNS int LANGUAGE sql AS 'SELECT $2'") ==
          "42P02: there is no parameter $2");
    CHECK(error_of(db, "CREATE FUNCTION f(a int, a int) RETURNS int LANGUAGE sql AS 'SELECT 1'") ==
          "42P13: parameter name \"a\" used more than once");
    CHECK(error_of(db, "CREATE FUNCTION f(a int DEFAULT 1, b int) RETURNS int LANGUAGE sql AS 'SELECT 1'") ==
          "42P13: input parameters after one with a default value must also have defaults");
    // K-R5: a function a CHECK and a default call: DROP refused, CASCADE drops them.
    exec(db, "CREATE FUNCTION pos(x int) RETURNS boolean LANGUAGE sql AS 'SELECT x > 0'");
    exec(db, "CREATE TABLE ck (a int CHECK (pos(a)), b int DEFAULT abs(-1))");
    CHECK(error_of(db, "DROP FUNCTION pos(int)") ==
          "2BP01: cannot drop function pos(integer) because other objects depend on it\n"
          "DETAIL: constraint ck_a_check on table ck depends on function pos(integer)\n"
          "HINT: Use DROP ... CASCADE to drop the dependent objects too.");
    exec(db, "DROP FUNCTION pos(int) CASCADE");
    exec(db, "INSERT INTO ck VALUES (-1)");
    // A write in a non-volatile function: refused at the call (K-R5, init_execution_state's).
    exec(db, "CREATE TABLE vx (a int)");
    exec(db, "CREATE FUNCTION fv() RETURNS int LANGUAGE sql IMMUTABLE AS 'DELETE FROM vx; SELECT 1'");
    CHECK(error_of(db, "SELECT fv()") ==
          "0A000: DELETE is not allowed in a non-volatile function\n"
          "CONTEXT: SQL function \"fv\" statement 1");
    // Transaction control: refused at the call too (K-R8).
    exec(db, "CREATE PROCEDURE pc() LANGUAGE sql AS 'SELECT 1; COMMIT'");
    CHECK(error_of(db, "CALL pc()") ==
          "0A000: COMMIT is not allowed in an SQL function\n"
          "CONTEXT: SQL function \"pc\" statement 2");
    // F7: polymorphic arguments taken; types without a model here refused.
    CHECK(error_of(db, "CREATE FUNCTION f(x anyenum) RETURNS int LANGUAGE sql AS 'SELECT 1'").starts_with(
          "0A000: type anyenum is not supported: the engine has no enums and no ranges"));
    CHECK(error_of(db, "CREATE PROCEDURE p() LANGUAGE sql STRICT AS 'SELECT 1'") ==
          "42P13: invalid attribute in procedure definition");
    // Recursion: bounded by the depth of calls.
    exec(db, "CREATE FUNCTION r(n int) RETURNS int LANGUAGE sql AS 'SELECT r(n + 1)'");
    CHECK(error_of(db, "SELECT r(0)").starts_with("54001: "));
}

TEST_CASE("sql functions: procedures and CALL", "[sql][fn]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE t (a int)");
    exec(db, "CREATE PROCEDURE put(x int) LANGUAGE sql AS 'INSERT INTO t VALUES (x)'");
    exec(db, "CALL put(1)");
    exec(db, "CALL put(x => 2)");
    CHECK(rows(db, "SELECT a FROM t ORDER BY a") == "1\n2");
    // OUT arguments: matched, not evaluated; the result's row.
    exec(db, "CREATE PROCEDURE diff(OUT d int, IN b int, IN c int) LANGUAGE sql AS 'SELECT b - c'");
    CHECK(rows(db, "CALL diff(1/0, 7, 4)") == "3");
    CHECK(error_of(db, "CALL random()") ==
          "42809: random() is not a procedure\n"
          "HINT: To call a function, use SELECT.");
    CHECK(error_of(db, "CALL nothere()") ==
          "42883: procedure nothere() does not exist\n"
          "DETAIL: There is no procedure of that name.");
    // Two procedures of the same inputs' types by all their arguments.
    exec(db, "CREATE PROCEDURE diff(IN a int, IN b int, IN c int) LANGUAGE sql AS 'SELECT 1'");
    CHECK(error_of(db, "DROP PROCEDURE diff(int, int, int)") == "42725: procedure name \"diff\" is not unique");
    exec(db, "DROP PROCEDURE diff(OUT int, int, int)");
    exec(db, "DROP PROCEDURE diff(int, int, int)");
    // A read-only transaction: the function's writes refused.
    exec(db, "CREATE FUNCTION w() RETURNS int LANGUAGE sql AS 'INSERT INTO t VALUES (9); SELECT 1'");
    exec(db, "BEGIN READ ONLY");
    CHECK(error_of(db, "SELECT w()").starts_with("25006: cannot execute INSERT in a read-only transaction"));
    exec(db, "ROLLBACK");
}

// G17 (docs/sql-pg-gaps-design.md): regprocedure's laws. Its text read back is
// the same function; the text is qualified only when the search path would not
// find the function by it; a procedure's OUT arguments are not in it.
TEST_CASE("sql functions: regprocedure, to_regprocedure", "[sql][fn]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE SCHEMA s");
    exec(db, "CREATE SCHEMA t2");
    exec(db, "CREATE DOMAIN posint AS int CHECK (VALUE > 0)");
    exec(db, "CREATE FUNCTION s.f(a int) RETURNS int LANGUAGE sql AS 'SELECT a'");
    exec(db, "CREATE FUNCTION s.f(a int, b text[]) RETURNS int LANGUAGE sql AS 'SELECT a'");
    exec(db, "CREATE FUNCTION t2.f(a int) RETURNS int LANGUAGE sql AS 'SELECT a'");
    exec(db, "CREATE FUNCTION \"Up\"(p posint, x anyelement) RETURNS int LANGUAGE sql AS 'SELECT 1'");
    exec(db, "CREATE FUNCTION v(VARIADIC xs numeric[]) RETURNS int LANGUAGE sql AS 'SELECT 1'");
    exec(db, "CREATE PROCEDURE pr(a int, OUT b int, INOUT c text) LANGUAGE sql AS 'SELECT 1, ''x'''");
    CHECK(rows(db, "SELECT 's.f(int)'::regprocedure, 's.f(integer, text[])'::regprocedure, '\"Up\"(posint, anyelement)'::regprocedure")
          == "s.f(integer)|s.f(integer,text[])|\"Up\"(posint,anyelement)");
    CHECK(rows(db, "SELECT 'v(numeric[])'::regprocedure, 'pr(int, text)'::regprocedure, to_regprocedure('pr(int, int, text)')")
          == "v(numeric[])|pr(integer,text)|null");
    // Every function's text read back is the function.
    CHECK(rows(db, "SELECT count(*), count(*) FILTER (WHERE to_regprocedure(oid::regprocedure::text) = oid) FROM pg_proc "
                   "WHERE pronamespace <> 'pg_catalog'::regnamespace") == "6|6");
    // Visible by the path: unqualified; the second of two of one signature: qualified.
    exec(db, "SET search_path = s, t2, public");
    CHECK(rows(db, "SELECT 'f(int)'::regprocedure, 't2.f(int)'::regprocedure, 'f(int, text[])'::regprocedure")
          == "f(integer)|t2.f(integer)|f(integer,text[])");
    CHECK(rows(db, "SELECT 'f(int)'::regprocedure = 's.f(int)'::regprocedure, 'f(int)'::regprocedure = 't2.f(int)'::regprocedure") == "t|f");
    exec(db, "RESET search_path");
    // Built-in input functions take a cstring.
    CHECK(rows(db, "SELECT 'int4in(cstring)'::regprocedure, 'int4in(cstring)'::regprocedure::oid, to_regprocedure('int4in(int)')")
          == "int4in(cstring)|42|null");
    // NULL for no function and for a text that is not a signature; an error for a name too long.
    CHECK(rows(db, "SELECT to_regprocedure('s.f(bigint)'), to_regprocedure('s.f'), to_regprocedure('s.f(int'), "
                   "to_regprocedure('s.f(nosuch)'), to_regprocedure('nosuch.f()')") == "null|null|null|null|null");
    CHECK(error_of(db, "SELECT to_regprocedure('a.b.c.f()')") == "42601: improper qualified name (too many dotted names): a.b.c.f");
    CHECK(error_of(db, "SELECT 's.f(bigint)'::regprocedure") == "42883: function \"s.f(bigint)\" does not exist");
    CHECK(error_of(db, "SELECT 's.f'::regprocedure") == "22P02: expected a left parenthesis");
    CHECK(error_of(db, "SELECT 's.f(int'::regprocedure") == "22P02: expected a right parenthesis");
    CHECK(error_of(db, "SELECT 's.f(nosuch)'::regprocedure") == "42704: type \"nosuch\" does not exist");
    // A dropped function's OID: the number.
    const std::string o = rows(db, "SELECT 's.f(int)'::regprocedure::oid");
    exec(db, "DROP FUNCTION s.f(int)");
    CHECK(rows(db, std::format("SELECT {}::regprocedure::text = '{}', to_regprocedure('s.f(int)')", o, o)) == "t|null");
    CHECK(rows(db, "SELECT pg_typeof(to_regprocedure('v(numeric[])')), 0::regprocedure, ARRAY['v(numeric[])'::regprocedure]")
          == "regprocedure|-|{v(numeric[])}");
}

TEST_CASE("sql functions: a reopen of a file store", "[sql][fn]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        TempFile f(kind == StoreKind::oltp ? "oltp" : "mem");
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            exec(*db, "CREATE TABLE t (a int)");
            exec(*db, "INSERT INTO t VALUES (4)");
            exec(*db, "CREATE SCHEMA s");
            exec(*db, "CREATE FUNCTION s.twice(x int DEFAULT 2) RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT x * 2'");
            exec(*db, "CREATE FUNCTION total() RETURNS bigint RETURN (SELECT sum(a) FROM t)");
            exec(*db, "CREATE FUNCTION row_of(r t) RETURNS int LANGUAGE sql AS 'SELECT r.a'");
            exec(*db, "CREATE OR REPLACE FUNCTION s.twice(x int DEFAULT 3) RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT x * 2'");
            exec(*db, "ALTER FUNCTION total() RENAME TO sum_of");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            CHECK(rows(*db, "SELECT s.twice(), s.twice(5), sum_of(), row_of(t) FROM t") == "6|10|4|4");
            CHECK(rows(*db, "SELECT provolatile, pronargs, pronargdefaults FROM pg_proc WHERE proname = 'twice'") == "i|1|1");
            CHECK(error_of(*db, "DROP TABLE t").starts_with("2BP01: cannot drop table t because other objects depend on it"));
            exec(*db, "DROP SCHEMA s CASCADE");
            CHECK(rows(*db, "SELECT count(*) FROM pg_proc WHERE proname = 'twice'") == "0");
        }
    }
}
