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

// PL/pgSQL's cursors and transaction control, F6 (docs/sql-functions-design.md
// 8.6): a procedure's COMMIT is durable (a reopen of a memory and an OLTP file
// store sees it) when the procedure fails after it; its ROLLBACK drops only its
// transaction; EXCEPTION blocks' undo with COMMITs between them; a function's
// cursor outlives it in a transaction block, not after the block or the
// statement; the errors' messages. PostgreSQL's behaviour of the rest:
// tests/pgdiff/inputs/plpgsql_cursors.sql, plpgsql_commit.sql, plpgsql_transaction.sql.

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
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-plcur-{}-{}.db", tag, ::getpid());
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


namespace {

const char* const Setup[] = {
    "CREATE TABLE t (a int PRIMARY KEY)",
    R"(CREATE PROCEDURE fill(n int) LANGUAGE plpgsql AS $$
        BEGIN
          FOR i IN 1..n LOOP
            INSERT INTO t VALUES (i);
            IF i % 2 = 0 THEN COMMIT; ELSE ROLLBACK; END IF;
          END LOOP;
          INSERT INTO t VALUES (1000);
          COMMIT;
          INSERT INTO t VALUES (1001);
          RAISE EXCEPTION 'stop';
        END $$)",
    R"(CREATE FUNCTION opened(lo int) RETURNS refcursor LANGUAGE plpgsql AS $$
        DECLARE c refcursor := 'mine';
        BEGIN
          OPEN c SCROLL FOR SELECT a FROM t WHERE a >= lo ORDER BY a;
          RETURN c;
        END $$)",
};

}

TEST_CASE("plpgsql cursors: a procedure's COMMIT is durable", "[sql][fn][cursor]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        TempFile f(kind == StoreKind::oltp ? "oltp" : "mem");
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            for (const char* s: Setup) exec(*db, s);
            // The rows committed before the error stay; the last one goes with it.
            CHECK(error_of(*db, "CALL fill(6)") == "P0001: stop\nCONTEXT: PL/pgSQL function fill(integer) line 10 at RAISE");
            CHECK(rows(*db, "SELECT string_agg(a::text, ',' ORDER BY a) FROM t") == "2,4,6,1000");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            CHECK(rows(*db, "SELECT string_agg(a::text, ',' ORDER BY a) FROM t") == "2,4,6,1000");
            // EXCEPTION blocks between COMMITs: each block's writes undone alone.
            exec(*db, R"(DO $$
                BEGIN
                  FOR i IN 1..3 LOOP
                    BEGIN
                      INSERT INTO t VALUES (100 + i);
                      IF i = 2 THEN INSERT INTO t VALUES (2); END IF;
                    EXCEPTION WHEN unique_violation THEN
                      INSERT INTO t VALUES (200 + i);
                    END;
                    COMMIT;
                  END LOOP;
                END $$)");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            CHECK(rows(*db, "SELECT string_agg(a::text, ',' ORDER BY a) FROM t WHERE a > 100") == "101,103,202,1000");
            // A function's cursor in a transaction block: SQL's FETCH reads it, the block's end closes it.
            exec(*db, "BEGIN");
            CHECK(rows(*db, "SELECT opened(100)") == "mine");
            CHECK(rows(*db, "FETCH LAST FROM mine") == "1000");
            CHECK(rows(*db, "FETCH BACKWARD 2 FROM mine") == "202\n103");
            CHECK(rows(*db, "SELECT name, is_scrollable FROM pg_cursors") == "mine|t");
            exec(*db, "COMMIT");
            CHECK(error_of(*db, "FETCH NEXT FROM mine") == "34000: cursor \"mine\" does not exist");
            // Outside a block: closed at the statement's end.
            CHECK(rows(*db, "SELECT opened(0)") == "mine");
            CHECK(rows(*db, "SELECT count(*) FROM pg_cursors") == "0");
        }
    }
}

TEST_CASE("plpgsql cursors: the errors' messages", "[sql][fn][cursor]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    for (const char* s: Setup) exec(db, s);
    // COMMIT where it may not be: a function, a transaction block, an EXCEPTION block,
    // a procedure with SET, a FOR loop over an UPDATE's rows, EXECUTE's CALL.
    exec(db, "CREATE FUNCTION f() RETURNS int LANGUAGE plpgsql AS $$ BEGIN COMMIT; RETURN 1; END $$");
    CHECK(error_of(db, "SELECT f()") == "2D000: invalid transaction termination\nCONTEXT: PL/pgSQL function f() line 1 at COMMIT");
    exec(db, "CREATE PROCEDURE p() LANGUAGE plpgsql AS $$ BEGIN ROLLBACK; END $$");
    exec(db, "BEGIN");
    CHECK(error_of(db, "CALL p()") == "2D000: invalid transaction termination\nCONTEXT: PL/pgSQL function p() line 1 at ROLLBACK");
    exec(db, "ROLLBACK");
    CHECK(error_of(db, "DO $$ BEGIN BEGIN COMMIT; EXCEPTION WHEN division_by_zero THEN NULL; END; END $$")
          == "2D000: cannot commit while a subtransaction is active\nCONTEXT: PL/pgSQL function inline_code_block line 1 at COMMIT");
    exec(db, "CREATE PROCEDURE ps() LANGUAGE plpgsql SET work_mem = '8MB' AS $$ BEGIN COMMIT; END $$");
    CHECK(error_of(db, "CALL ps()").starts_with("2D000: invalid transaction termination"));
    exec(db, "INSERT INTO t VALUES (1)");
    CHECK(error_of(db, "DO $$ DECLARE r record; BEGIN FOR r IN UPDATE t SET a = a RETURNING a LOOP COMMIT; END LOOP; END $$")
          .starts_with("2D000: cannot perform transaction commands inside a cursor loop that is not read-only"));
    CHECK(error_of(db, "DO $$ BEGIN EXECUTE 'CALL p()'; END $$").starts_with("2D000: invalid transaction termination"));
    CHECK(error_of(db, "DO $$ BEGIN EXECUTE 'COMMIT'; END $$").starts_with("0A000: EXECUTE of transaction commands is not implemented"));
    CHECK(error_of(db, "DO $$ BEGIN SAVEPOINT s; END $$").starts_with("0A000: unsupported transaction command in PL/pgSQL"));
    // Cursors.
    CHECK(error_of(db, "DO $$ DECLARE c CURSOR FOR SELECT 1; BEGIN OPEN c; OPEN c; END $$")
          .starts_with("42P03: cursor \"<unnamed portal"));
    CHECK(error_of(db, "DO $$ DECLARE c refcursor; x int; BEGIN FETCH c INTO x; END $$")
          == "22004: cursor variable \"c\" is null\nCONTEXT: PL/pgSQL function inline_code_block line 1 at FETCH");
    CHECK(error_of(db, "DO $$ DECLARE c refcursor := 'nope'; BEGIN CLOSE c; END $$")
          == "34000: cursor \"nope\" does not exist\nCONTEXT: PL/pgSQL function inline_code_block line 1 at CLOSE");
    CHECK(error_of(db, "DO $$ DECLARE c refcursor; BEGIN OPEN c FOR INSERT INTO t VALUES (-1); END $$")
          .starts_with("42P11: cannot open INSERT query as cursor"));
    CHECK(error_of(db, "DO $$ DECLARE c NO SCROLL CURSOR FOR SELECT 1; x int; BEGIN OPEN c; FETCH c INTO x; FETCH PRIOR FROM c INTO x; END $$")
          .starts_with("55000: cursor can only scan forward\nHINT: Declare it with SCROLL option to enable backward scan."));
    // Parse-time: the arguments of a bound cursor, a FETCH of several rows, a FOR over an unbound one.
    CHECK(error_of(db, "CREATE FUNCTION g() RETURNS void LANGUAGE plpgsql AS $$ DECLARE c CURSOR (a int) FOR SELECT a; BEGIN OPEN c; END $$")
          .starts_with("42601: cursor \"c\" has arguments"));
    CHECK(error_of(db, "CREATE FUNCTION g() RETURNS void LANGUAGE plpgsql AS $$ DECLARE c CURSOR FOR SELECT 1; BEGIN OPEN c(1); END $$")
          .starts_with("42601: cursor \"c\" has no arguments"));
    CHECK(error_of(db, "CREATE FUNCTION g() RETURNS void LANGUAGE plpgsql AS $$ DECLARE c CURSOR (a int, b int) FOR SELECT a; BEGIN OPEN c(a := 1, a := 2); END $$")
          .starts_with("42601: value for parameter \"a\" of cursor \"c\" specified more than once"));
    CHECK(error_of(db, "CREATE FUNCTION g() RETURNS void LANGUAGE plpgsql AS $$ DECLARE c CURSOR (a int, b int) FOR SELECT a; BEGIN OPEN c(1, 2, 3); END $$")
          .starts_with("42601: too many arguments for cursor \"c\""));
    CHECK(error_of(db, "CREATE FUNCTION g() RETURNS void LANGUAGE plpgsql AS $$ DECLARE c CURSOR (a int, b int) FOR SELECT a; BEGIN OPEN c(b := 1); END $$")
          .starts_with("42601: not enough arguments for cursor \"c\""));
    CHECK(error_of(db, "CREATE FUNCTION g() RETURNS void LANGUAGE plpgsql AS $$ DECLARE c CURSOR (a int) FOR SELECT a; BEGIN OPEN c(z := 1); END $$")
          .starts_with("42601: cursor \"c\" has no argument named \"z\""));
    CHECK(error_of(db, "CREATE FUNCTION g() RETURNS void LANGUAGE plpgsql AS $$ DECLARE c refcursor; x int; BEGIN FETCH FORWARD 2 FROM c INTO x; END $$")
          .starts_with("42601: FETCH statement cannot return multiple rows"));
    CHECK(error_of(db, "CREATE FUNCTION g() RETURNS void LANGUAGE plpgsql AS $$ DECLARE c refcursor; BEGIN FOR r IN c LOOP END LOOP; END $$")
          .starts_with("42601: cursor FOR loop must use a bound cursor variable"));
}
