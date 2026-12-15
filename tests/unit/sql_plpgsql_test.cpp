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

// PL/pgSQL, F2 (docs/sql-functions-design.md, 4): control structures,
// variables and records, SQL statements with INTO, set-returning functions,
// RAISE and its notices, DO, CALL's OUT arguments, the checks at CREATE with
// their positions, PostgreSQL's CONTEXT lines, plpgsql.* settings, a reopen
// of a file store (memory and OLTP).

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

// A statement's notices: "SEVERITY: message", a line each (its context after '@').
std::string notices(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) FAIL(std::string(sql) + ": " + to_string(st.error()));
    while (true) {
        auto r = st->step();
        if (!r) FAIL(std::string(sql) + ": " + to_string(r.error()));
        if (!*r) break;
    }
    std::string out;
    for (const auto& n: st->notices()) {
        out += (out.empty() ? "" : "\n") + n.severity + ": " + n.message;
        if (!n.detail.empty()) out += " [" + n.detail + "]";
        if (!n.hint.empty()) out += " {" + n.hint + "}";
    }
    return out;
}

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

int position_of(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    return r ? -1 : sql_position(r.error());
}

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-pl-{}-{}.db", tag, ::getpid());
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

TEST_CASE("plpgsql: control structures and variables", "[sql][fn][plpgsql]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, R"(CREATE FUNCTION fib(n int) RETURNS int LANGUAGE plpgsql AS $$
        BEGIN
          IF n < 2 THEN RETURN n; END IF;
          RETURN fib(n - 1) + fib(n - 2);
        END $$)");
    CHECK(rows(db, "SELECT fib(15)") == "610");
    exec(db, R"(CREATE FUNCTION loops(n int) RETURNS text LANGUAGE plpgsql AS $$
        DECLARE s text := ''; i int := 0; a int[] := ARRAY[7, 8]; k int;
        BEGIN
          FOR k IN 1..n LOOP
            CONTINUE WHEN k = 2;
            s := s || k;
          END LOOP;
          FOR k IN REVERSE 10..1 BY 4 LOOP s := s || ',' || k; END LOOP;
          <<outer>> LOOP
            i := i + 1;
            WHILE true LOOP EXIT outer WHEN i > 2; EXIT; END LOOP;
          END LOOP;
          FOREACH k IN ARRAY a LOOP s := s || ';' || k; END LOOP;
          a[4] := 9;
          CASE i WHEN 1, 2 THEN s := s || ' small'; WHEN 3 THEN s := s || ' three'; END CASE;
          RETURN s || ' ' || array_to_string(a, ',', '-');
        END $$)");
    CHECK(rows(db, "SELECT loops(4)") == "134,10,6,2;7;8 three 7,8,-,9");
    // A CASE without its value's WHEN and no ELSE.
    exec(db, "CREATE FUNCTION nocase(x int) RETURNS int LANGUAGE plpgsql AS $$ BEGIN CASE x WHEN 1 THEN RETURN 1; END CASE; END $$");
    CHECK(error_of(db, "SELECT nocase(2)") ==
          "20000: case not found\nHINT: CASE statement is missing ELSE part.\n"
          "CONTEXT: PL/pgSQL function nocase(integer) line 1 at CASE");
    exec(db, "CREATE FUNCTION noret() RETURNS int LANGUAGE plpgsql AS $$ BEGIN END $$");
    CHECK(error_of(db, "SELECT noret()") ==
          "2F005: control reached end of function without RETURN\nCONTEXT: PL/pgSQL function noret()");
    CHECK(error_of(db, "DO $$ DECLARE x CONSTANT int := 1; y int NOT NULL := 1; BEGIN y := NULL; END $$") ==
          "22004: null value cannot be assigned to variable \"y\" declared NOT NULL\n"
          "CONTEXT: PL/pgSQL function inline_code_block line 1 at assignment");
}

TEST_CASE("plpgsql: SQL statements, INTO, records, sets", "[sql][fn][plpgsql]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE t (a int PRIMARY KEY, b text)");
    exec(db, "INSERT INTO t VALUES (1, 'x'), (2, 'y'), (3, 'z')");
    exec(db, R"(CREATE FUNCTION get(k int) RETURNS text LANGUAGE plpgsql AS $$
        DECLARE v text; r t%ROWTYPE; c t.b%TYPE;
        BEGIN
          SELECT b INTO STRICT v FROM t WHERE a = k;
          SELECT * INTO r FROM t WHERE a = k;
          c := r.b || '!';
          RETURN v || r.a || c;
        END $$)");
    CHECK(rows(db, "SELECT get(2)") == "y2y!");
    CHECK(error_of(db, "SELECT get(9)") ==
          "P0002: query returned no rows\nCONTEXT: PL/pgSQL function get(integer) line 4 at SQL statement");
    // print_strict_params: the statement's variables in the DETAIL.
    exec(db, "SET plpgsql.print_strict_params = on");
    exec(db, "CREATE OR REPLACE FUNCTION get(k int) RETURNS text LANGUAGE plpgsql AS $$ DECLARE v text; BEGIN SELECT b INTO STRICT v FROM t WHERE a > k; RETURN v; END $$");
    CHECK(error_of(db, "SELECT get(0)") ==
          "P0003: query returned more than one row\nDETAIL: parameters: k = '0'\n"
          "HINT: Make sure the query returns a single row, or use LIMIT 1.\n"
          "CONTEXT: PL/pgSQL function get(integer) line 1 at SQL statement");
    exec(db, "RESET plpgsql.print_strict_params");
    // Writes, FOUND, ROW_COUNT, a SELECT without INTO.
    exec(db, R"(CREATE FUNCTION w() RETURNS text LANGUAGE plpgsql AS $$
        DECLARE n int; f1 boolean; f2 boolean;
        BEGIN
          UPDATE t SET b = upper(b) WHERE a < 3;
          GET DIAGNOSTICS n = ROW_COUNT;
          f1 := FOUND;
          DELETE FROM t WHERE a = 99;
          f2 := FOUND;
          RETURN n || ' ' || f1 || ' ' || f2;
        END $$)");
    CHECK(rows(db, "SELECT w()") == "2 true false");
    CHECK(rows(db, "SELECT string_agg(b, ',' ORDER BY a) FROM t") == "X,Y,z");
    CHECK(error_of(db, "DO $$ BEGIN SELECT 1; END $$") ==
          "42601: query has no destination for result data\n"
          "HINT: If you want to discard the results of a SELECT, use PERFORM instead.\n"
          "CONTEXT: PL/pgSQL function inline_code_block line 1 at SQL statement");
    // SETOF: RETURN NEXT and RETURN QUERY; TABLE columns are variables.
    exec(db, R"(CREATE FUNCTION s(n int) RETURNS TABLE (k int, v text) LANGUAGE plpgsql AS $$
        BEGIN
          FOR i IN 1..n LOOP k := i; v := 'n' || i; RETURN NEXT; END LOOP;
          RETURN QUERY SELECT a, b FROM t WHERE a = 3;
        END $$)");
    CHECK(rows(db, "SELECT * FROM s(2)") == "1|n1\n2|n2\n3|z");
    // FOR over a query's rows, a record's fields; EXECUTE with USING and format().
    exec(db, R"(CREATE FUNCTION dyn(tab text) RETURNS bigint LANGUAGE plpgsql AS $$
        DECLARE r record; n bigint := 0; m int;
        BEGIN
          FOR r IN EXECUTE format('SELECT * FROM %I WHERE a >= $1', tab) USING 2 LOOP n := n + r.a; END LOOP;
          EXECUTE 'SELECT max(a) FROM ' || quote_ident(tab) INTO m;
          RETURN n * 10 + m;
        END $$)");
    CHECK(rows(db, "SELECT dyn('t')") == "53");
    CHECK(rows(db, "SELECT format('%s|%I|%L|%L|%-4s|%2$s', 'a', 'B c', 'it''s', NULL, 'x')") == "a|\"B c\"|'it''s'|NULL|x   |B c");
}

TEST_CASE("plpgsql: RAISE, DO, CALL's OUT arguments", "[sql][fn][plpgsql]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    CHECK(notices(db, "DO $$ BEGIN RAISE NOTICE 'a % b %%', 1; RAISE WARNING 'w' USING DETAIL = 'd', HINT = 'h'; END $$") ==
          "NOTICE: a 1 b %\nWARNING: w [d] {h}");
    CHECK(error_of(db, "DO $$ BEGIN RAISE division_by_zero; END $$") ==
          "22012: division_by_zero\nCONTEXT: PL/pgSQL function inline_code_block line 1 at RAISE");
    CHECK(error_of(db, "DO $$ BEGIN RAISE EXCEPTION 'bad %', 42 USING ERRCODE = 'P0042'; END $$") ==
          "P0042: bad 42\nCONTEXT: PL/pgSQL function inline_code_block line 1 at RAISE");
    CHECK(error_of(db, "DO $$ BEGIN ASSERT 1 = 2, 'no'; END $$") ==
          "P0004: no\nCONTEXT: PL/pgSQL function inline_code_block line 1 at ASSERT");
    exec(db, "CREATE PROCEDURE inc(a int, INOUT b int, INOUT c int) LANGUAGE plpgsql AS $$ BEGIN b := b + a; c := c * a; END $$");
    CHECK(rows(db, "CALL inc(2, 3, 4)") == "5|8");
    CHECK(notices(db, "DO $$ DECLARE x int := 1; y int := 1; BEGIN CALL inc(3, x, y); CALL inc(1, c => y, b => x); RAISE NOTICE '% %', x, y; END $$") ==
          "NOTICE: 5 3");
    CHECK(error_of(db, "DO $$ DECLARE x int := 1; BEGIN CALL inc(3, x + 1, x); END $$") ==
          "42601: procedure parameter \"b\" is an output parameter but corresponding argument is not writable\n"
          "CONTEXT: PL/pgSQL function inline_code_block line 1 at CALL");
    // An expression's error: PostgreSQL's CONTEXT of its plan.
    CHECK(error_of(db, "DO $$ DECLARE x int := 1/0; BEGIN END $$") ==
          "22012: division by zero\nCONTEXT: PL/pgSQL expression \"1/0\"\n"
          "PL/pgSQL function inline_code_block line 1 during statement block local variable initialization");
}

TEST_CASE("plpgsql: the checks at CREATE", "[sql][fn][plpgsql]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    const std::string bad_syntax = "CREATE FUNCTION f() RETURNS int LANGUAGE plpgsql AS $$\nBEGIN\n  foo bar;\nEND $$";
    CHECK(error_of(db, bad_syntax) == "42601: syntax error at or near \"foo\"");
    CHECK(position_of(db, bad_syntax) == int(bad_syntax.find("foo")) + 1);
    CHECK(error_of(db, "CREATE PROCEDURE p() LANGUAGE plpgsql AS $$ BEGIN RETURN 5; END $$") ==
          "42804: RETURN cannot have a parameter in a procedure");
    CHECK(error_of(db, "CREATE FUNCTION f() RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN; END $$") ==
          "42601: missing expression at or near \";\"");
    CHECK(error_of(db, "CREATE FUNCTION f() RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN NEXT 1; END $$") ==
          "42804: cannot use RETURN NEXT in a non-SETOF function");
    CHECK(error_of(db, "CREATE FUNCTION f() RETURNS void LANGUAGE plpgsql AS $$ BEGIN EXIT; END $$") ==
          "42601: EXIT cannot be used outside a loop, unless it has a label");
    CHECK(error_of(db, "CREATE FUNCTION f() RETURNS void LANGUAGE plpgsql AS $$ <<b>> BEGIN LOOP CONTINUE b; END LOOP; END $$") ==
          "42601: block label \"b\" cannot be used in CONTINUE");
    CHECK(error_of(db, "CREATE FUNCTION f() RETURNS void LANGUAGE plpgsql AS $$ DECLARE x CONSTANT int := 1; BEGIN x := 2; END $$") ==
          "22005: variable \"x\" is declared CONSTANT");
    CHECK(error_of(db, "CREATE FUNCTION f() RETURNS void LANGUAGE plpgsql AS $$ BEGIN RAISE NOTICE '% %', 1; END $$") ==
          "42601: too few parameters specified for RAISE\nCONTEXT: compilation of PL/pgSQL function \"f\" near line 1");
    CHECK(error_of(db, "CREATE FUNCTION f() RETURNS void LANGUAGE plpgsql AS $$ BEGIN PERFORM 1 +; END $$") ==
          "42601: syntax error at end of input");
    // extra_errors: a variable shadowing a parameter.
    exec(db, "SET plpgsql.extra_errors = 'shadowed_variables'");
    CHECK(error_of(db, "CREATE FUNCTION f(a int) RETURNS void LANGUAGE plpgsql AS $$ DECLARE a int; BEGIN END $$") ==
          "42712: variable \"a\" shadows a previously defined variable");
    exec(db, "SET plpgsql.extra_errors = 'strict_multi_assignment'");
    CHECK(error_of(db, "DO $$ DECLARE x int; y int; BEGIN SELECT 1 INTO x, y; END $$") ==
          "42804: number of source and target fields in assignment does not match\n"
          "DETAIL: strict_multi_assignment check of extra_errors is active.\n"
          "HINT: Make sure the query returns the exact list of columns.\n"
          "CONTEXT: PL/pgSQL function inline_code_block line 1 at SQL statement");
    exec(db, "RESET plpgsql.extra_errors");
    // An unknown exception condition: at CREATE (pl_comp.c's).
    CHECK(error_of(db, "CREATE FUNCTION ex() RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN 1; EXCEPTION WHEN no_such_thing THEN RETURN 2; END $$")
          ==
          "42704: unrecognized exception condition \"no_such_thing\"\n"
          "CONTEXT: compilation of PL/pgSQL function \"ex\" near line 1");
    // variable_conflict: a name both a column and a variable.
    exec(db, "CREATE TABLE c (a int)");
    exec(db, "INSERT INTO c VALUES (5)");
    exec(db, "CREATE FUNCTION conf(a int) RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN (SELECT a FROM c); END $$");
    CHECK(error_of(db, "SELECT conf(1)") ==
          "42702: column reference \"a\" is ambiguous\n"
          "DETAIL: It could refer to either a PL/pgSQL variable or a table column.\n"
          "CONTEXT: PL/pgSQL function conf(integer) line 1 at RETURN");
    // Its place: in the expression's text, PostgreSQL's internal query.
    {
        auto r = db.exec("SELECT conf(1)");
        REQUIRE(!r);
        CHECK(sql_internal_query(r.error()) == "(SELECT a FROM c)");
        CHECK(sql_internal_position(r.error()) == 9);
        CHECK(sql_position(r.error()) == 0);
    }
    exec(db, "CREATE OR REPLACE FUNCTION conf(a int) RETURNS int LANGUAGE plpgsql AS $$ #variable_conflict use_column\nBEGIN RETURN (SELECT a FROM c); END $$");
    CHECK(rows(db, "SELECT conf(1)") == "5");
}

TEST_CASE("plpgsql: a reopen of a file store", "[sql][fn][plpgsql]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        TempFile f(kind == StoreKind::oltp ? "oltp" : "mem");
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            exec(*db, "CREATE TABLE log (x int)");
            exec(*db, R"(CREATE FUNCTION put(n int) RETURNS int LANGUAGE plpgsql AS $$
                BEGIN
                  FOR i IN 1..n LOOP INSERT INTO log VALUES (i); END LOOP;
                  RETURN (SELECT count(*) FROM log);
                END $$)");
            CHECK(rows(*db, "SELECT put(3)") == "3");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            CHECK(rows(*db, "SELECT put(2)") == "5");
            CHECK(rows(*db, "SELECT count(*) FROM pg_proc WHERE proname = 'put'") == "1");
        }
    }
}

// F4: EXCEPTION blocks are subtransactions, on both stores (OLTP's an undo log).
TEST_CASE("plpgsql: EXCEPTION blocks", "[sql][fn][plpgsql][exception]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        TempFile f(kind == StoreKind::oltp ? "exc-oltp" : "exc-mem");
        auto dbx = Database::open(f.path.string(), kind);
        REQUIRE(dbx);
        auto& db = *dbx;
        exec(db, "CREATE TABLE t (id int PRIMARY KEY, v text)");
        exec(db, "CREATE INDEX t_v ON t (v)");
        exec(db, "INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c')");
        // The block's writes undone, the variables kept, SQLSTATE, SQLERRM and
        // GET STACKED DIAGNOSTICS in the handler.
        exec(db, R"(CREATE FUNCTION f(n int) RETURNS text LANGUAGE plpgsql AS $$
            DECLARE r text; d text; k int := 0;
            BEGIN
              BEGIN
                k := 7;
                UPDATE t SET v = v || '!' WHERE id <= n;
                DELETE FROM t WHERE id = 2;
                INSERT INTO t VALUES (4, 'd');
                RAISE EXCEPTION 'boom %', n USING ERRCODE = 'division_by_zero', DETAIL = 'det', HINT = 'hi';
              EXCEPTION WHEN division_by_zero THEN
                GET STACKED DIAGNOSTICS r = MESSAGE_TEXT, d = PG_EXCEPTION_DETAIL;
                RETURN SQLSTATE || ' ' || SQLERRM || ' ' || r || ' ' || d || ' ' || k;
              END;
              RETURN 'none';
            END $$)");
        CHECK(rows(db, "SELECT f(3)") == "22012 boom 3 boom 3 det 7");
        CHECK(rows(db, "SELECT id, v FROM t ORDER BY id") == "1|a\n2|b\n3|c");
        // The indexes undone with the rows.
        CHECK(rows(db, "SELECT id FROM t WHERE v = 'b'") == "2");
        CHECK(rows(db, "SELECT count(*) FROM t WHERE v = 'a!'") == "0");
        CHECK(rows(db, "SELECT id FROM t WHERE id = 4").empty());
        // Conditions: a category, OTHERS, SQLSTATE, the first handler that matches;
        // RAISE; again; one that does not match goes on, the block undone.
        exec(db, R"(CREATE FUNCTION g(x int) RETURNS text LANGUAGE plpgsql AS $$
            BEGIN
              BEGIN
                INSERT INTO t VALUES (10 + x, 'g');
                IF x = 1 THEN PERFORM 1 / 0; END IF;
                IF x = 2 THEN INSERT INTO t VALUES (1, 'dup'); END IF;
                IF x = 3 THEN RAISE EXCEPTION 'custom' USING ERRCODE = 'P0099'; END IF;
                IF x = 4 THEN RAISE EXCEPTION 'plain'; END IF;
                RETURN 'ok';
              EXCEPTION
                WHEN data_exception THEN RETURN 'data ' || SQLSTATE;
                WHEN SQLSTATE '23505' OR SQLSTATE 'P0099' THEN RETURN 'state ' || SQLSTATE;
                WHEN raise_exception THEN RAISE;
              END;
            END $$)");
        CHECK(rows(db, "SELECT g(1)") == "data 22012");
        CHECK(rows(db, "SELECT g(2)") == "state 23505");
        CHECK(rows(db, "SELECT g(3)") == "state P0099");
        CHECK(error_of(db, "SELECT g(4)").starts_with("P0001: plain"));
        CHECK(rows(db, "SELECT g(5)") == "ok");
        CHECK(rows(db, "SELECT id FROM t WHERE v = 'g'") == "15");
        // Nested blocks: the inner one's undone, the outer's kept.
        exec(db, R"(DO $$ BEGIN
              INSERT INTO t VALUES (20, 'outer');
              BEGIN
                INSERT INTO t VALUES (21, 'inner');
                BEGIN
                  INSERT INTO t VALUES (22, 'innermost');
                  PERFORM 1 / 0;
                EXCEPTION WHEN others THEN INSERT INTO t VALUES (23, 'handler');
                END;
                UPDATE t SET v = 'gone' WHERE id = 20;
                RAISE EXCEPTION 'undo inner';
              EXCEPTION WHEN others THEN NULL;
              END;
            END $$)");
        CHECK(rows(db, "SELECT id, v FROM t WHERE id >= 20 ORDER BY id") == "20|outer");
        // In a transaction block, a ROLLBACK TO across: both stores alike.
        exec(db, "BEGIN");
        exec(db, "SAVEPOINT s");
        exec(db, "DELETE FROM t");
        CHECK(rows(db, "SELECT g(6)") == "ok");
        exec(db, "ROLLBACK TO s");
        exec(db, "UPDATE t SET v = v || '+' WHERE id = 1");
        exec(db, "COMMIT");
        CHECK(rows(db, "SELECT v FROM t WHERE id = 1") == "a+");
        CHECK(rows(db, "SELECT count(*) FROM t") == "5");
        // Settings set inside: back at the rollback.
        exec(db, R"(DO $$ BEGIN
              BEGIN PERFORM set_config('work_mem', '1234kB', false); PERFORM 1/0;
              EXCEPTION WHEN others THEN NULL; END;
            END $$)");
        CHECK(rows(db, "SHOW work_mem") != "1234kB");
        // Without a handler that matches: the error, the block's work undone.
        CHECK(error_of(db, "DO $$ BEGIN BEGIN INSERT INTO t VALUES (30, 'x'); PERFORM 1/0; EXCEPTION WHEN unique_violation THEN NULL; END; END $$")
                  .starts_with("22012: division by zero"));
        CHECK(rows(db, "SELECT count(*) FROM t WHERE id = 30") == "0");
        // RAISE; and GET STACKED DIAGNOSTICS outside a handler.
        CHECK(error_of(db, "DO $$ BEGIN RAISE; END $$").starts_with("0Z002: RAISE without parameters cannot be used outside an exception handler"));
        CHECK(error_of(db, "DO $$ DECLARE x text; BEGIN GET STACKED DIAGNOSTICS x = MESSAGE_TEXT; END $$")
                  .starts_with("0Z002: GET STACKED DIAGNOSTICS cannot be used outside an exception handler"));
        // OTHERS does not catch query_canceled.
        exec(db, "SET statement_timeout = '50ms'");
        CHECK(error_of(db, "DO $$ BEGIN BEGIN PERFORM pg_sleep(1); EXCEPTION WHEN others THEN NULL; END; END $$").starts_with("57014: "));
        exec(db, "RESET statement_timeout");
        REQUIRE(db.close());
    }
}

// F4 on OLTP: SAVEPOINT and ROLLBACK TO by the undo log; DDL after a savepoint.
TEST_CASE("oltp: savepoints by the undo log", "[sql][fn][exception]")
{
    TempFile f("sp-oltp");
    auto dbx = Database::open(f.path.string(), StoreKind::oltp);
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE h (k int, v text)");
    exec(db, "CREATE TABLE c (k int PRIMARY KEY, v text)");
    exec(db, "CREATE INDEX h_v ON h (v)");
    exec(db, "INSERT INTO h SELECT i, 'v' || i FROM generate_series(1, 100) i");
    exec(db, "INSERT INTO c SELECT i, 'c' || i FROM generate_series(1, 100) i");
    exec(db, "BEGIN");
    exec(db, "SAVEPOINT a");
    exec(db, "UPDATE h SET v = 'u' WHERE k % 3 = 0");
    exec(db, "DELETE FROM h WHERE k % 2 = 0");
    exec(db, "UPDATE c SET k = k + 1000 WHERE k % 5 = 0");
    exec(db, "DELETE FROM c WHERE k < 10");
    exec(db, "INSERT INTO h SELECT i, 'new' FROM generate_series(1, 50) i");
    exec(db, "SAVEPOINT b");
    exec(db, "UPDATE h SET v = 'again'");
    exec(db, "ROLLBACK TO b");
    CHECK(rows(db, "SELECT count(*) FROM h WHERE v = 'new'") == "50");
    exec(db, "ROLLBACK TO a");
    exec(db, "COMMIT");
    CHECK(rows(db, "SELECT count(*), sum(k), count(DISTINCT v) FROM h") == "100|5050|100");
    CHECK(rows(db, "SELECT count(*) FROM h WHERE v = 'v42'") == "1");
    CHECK(rows(db, "SELECT count(*) FROM h WHERE v IN ('u', 'new', 'again')") == "0");
    CHECK(rows(db, "SELECT count(*), sum(k) FROM c") == "100|5050");
    CHECK(rows(db, "SELECT v FROM c WHERE k = 5") == "c5");
    // RELEASE keeps the work for the enclosing savepoint.
    exec(db, "BEGIN");
    exec(db, "SAVEPOINT a");
    exec(db, "SAVEPOINT b");
    exec(db, "DELETE FROM c WHERE k = 1");
    exec(db, "RELEASE b");
    exec(db, "ROLLBACK TO a");
    exec(db, "COMMIT");
    CHECK(rows(db, "SELECT count(*) FROM c WHERE k = 1") == "1");
    // DDL after a savepoint: its ROLLBACK TO refused, the transaction aborted.
    exec(db, "BEGIN");
    exec(db, "SAVEPOINT a");
    exec(db, "CREATE TABLE z (x int)");
    CHECK(error_of(db, "ROLLBACK TO a").starts_with("0A000: rolling back DDL to a savepoint is not supported by this database's store (OLTP)"));
    exec(db, "ROLLBACK");
    CHECK(error_of(db, "SELECT * FROM z").starts_with("42P01"));
    REQUIRE(db.close());
}
