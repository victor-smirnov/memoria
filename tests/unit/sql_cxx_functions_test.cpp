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

// C++ functions, F3 (docs/sql-functions-design.md, 5): the registry's
// functions of dsl-engine/sql/functions/examples.cpp declared LANGUAGE c,
// F-L8 (CREATE against the registration), STRICT and std::optional, the
// types' mapping, sets, errors, notices, queries of the session, the
// interrupt, a reopen of a file store (memory and OLTP).

#include <memoria/sql/database.hpp>
#include <memoria/sql/functions.hpp>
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

std::string error_of(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    if (r) return "none";
    std::string s = sqlstate(r.error()) + ": " + sql_message(r.error());
    if (auto d = sql_detail(r.error()); !d.empty()) s += "\nDETAIL: " + d;
    if (auto h = sql_hint(r.error()); !h.empty()) s += "\nHINT: " + h;
    return s;
}

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-cxx-{}-{}.db", tag, ::getpid());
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

TEST_CASE("cxx functions: the registry", "[sql][fn][cxx]")
{
    const NativeFunction* f = find_native_function("repeat_upper");
    REQUIRE(f);
    REQUIRE(f->params.size() == 2);
    CHECK(f->params[0].type == TypeId::int4);
    CHECK(f->params[0].cxx == "int32_t");
    CHECK(f->params[1].type == TypeId::text);
    CHECK(f->strict);
    CHECK(f->result.type == TypeId::text);
    CHECK_FALSE(f->set);
    const NativeFunction* c = find_native_function("cxx_coalesce");
    REQUIRE(c);
    CHECK(c->params[0].nullable);
    CHECK(c->params[0].cxx == "std::optional<std::string_view>");
    CHECK_FALSE(c->strict);
    const NativeFunction* p = find_native_function("cxx_pairs");
    REQUIRE(p);
    CHECK(p->set);
    REQUIRE(p->cols.size() == 2);
    CHECK(p->cols[1].nullable);
    CHECK(p->params.size() == 1);
    const NativeFunction* w = find_native_function("cxx_put");
    REQUIRE(w);
    CHECK((w->options & uint8_t(FunctionOption::writes)) != 0);
    CHECK(find_native_function("no_such_function") == nullptr);
}

namespace {

// K-R9: a C++ function writing without saying so (no sql::writes).
sql::Expected<int64_t> cxx_sneaky_put(sql::FunctionContext& c, std::string_view key)
{
    const sql::Value arg = sql::Value::of_text(sql::TypeId::text, key);
    LOGOS_TRY(auto rows, c.query("INSERT INTO kv VALUES ($1, 0) RETURNING v", std::span(&arg, 1)));
    return int64_t(rows.size());
}
MEMORIA_SQL_FUNCTION("cxx_sneaky_put", cxx_sneaky_put);

// K-R9: a query's error, and a call of itself through a query.
sql::Expected<int64_t> cxx_ask(sql::FunctionContext& c, std::string_view sql)
{
    LOGOS_TRY(auto rows, c.query(sql, {}));
    if (rows.empty() || rows[0].empty() || rows[0][0].null) return int64_t(-1);
    return rows[0][0].i;
}
MEMORIA_SQL_FUNCTION("cxx_ask", cxx_ask, sql::writes);
MEMORIA_SQL_FUNCTION("cxx_ask_read", cxx_ask);   // the same, not writing

}

TEST_CASE("cxx functions: writes and queries against the laws (K-R9)", "[sql][fn][cxx]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE kv (k text PRIMARY KEY, v bigint)");
    // F-L10: a write needs the registration's sql::writes; F-L3: VOLATILE.
    exec(db, "CREATE FUNCTION sneaky(text) RETURNS bigint LANGUAGE c STRICT AS 'cxx_sneaky_put'");
    CHECK(error_of(db, "SELECT sneaky('a')") ==
          "0A000: INSERT is not allowed in C++ function \"cxx_sneaky_put\"\n"
          "DETAIL: Its registration does not say it writes.\n"
          "HINT: Register it with sql::writes (docs/sql-functions-design.md, F-L10).");
    exec(db, "CREATE FUNCTION put_s(text, bigint) RETURNS bigint LANGUAGE c STRICT VOLATILE AS 'cxx_put'");
    exec(db, "CREATE FUNCTION ask(text) RETURNS bigint LANGUAGE c STRICT AS 'cxx_ask'");
    exec(db, "CREATE FUNCTION ask_s(text) RETURNS bigint LANGUAGE c STRICT STABLE AS 'cxx_ask_read'");
    CHECK(error_of(db, "SELECT ask_s('DELETE FROM kv')") == "0A000: DELETE is not allowed in a non-volatile function");
    CHECK(rows(db, "SELECT ask_s('SELECT count(*) FROM kv')") == "0");
    CHECK(rows(db, "SELECT ask('INSERT INTO kv VALUES (''x'', 5) RETURNING v')") == "5");
    CHECK(rows(db, "SELECT count(*) FROM kv") == "1");
    // A query's errors are the call's; the statement's writes undone.
    CHECK(error_of(db, "SELECT ask('SELEC 1')").starts_with("42601: syntax error"));
    CHECK(error_of(db, "SELECT ask('INSERT INTO kv VALUES (''y'', 1)'), ask('SELECT 1 / 0')") == "22012: division by zero");
    CHECK(rows(db, "SELECT count(*) FROM kv") == "1");
    CHECK(error_of(db, "SELECT ask('SELECT 1; SELECT 2')").starts_with("42601: "));
    // Recursion through queries: bounded (F-L9), not a crash.
    CHECK(rows(db, "SELECT ask('SELECT ask(''SELECT ask(''''SELECT 7'''')'')')") == "7");
    exec(db, "CREATE FUNCTION deep(int) RETURNS bigint LANGUAGE plpgsql AS $$ BEGIN RETURN ask(format('SELECT deep(%s)', $1 + 1)); END $$");
    CHECK(error_of(db, "SELECT deep(0)").starts_with("54001: stack depth limit exceeded"));
    // In an EXCEPTION block: a C++ function's writes undone with the block (F-L5).
    exec(db, "DO $$ BEGIN PERFORM ask('INSERT INTO kv VALUES (''z'', 1) RETURNING v'); PERFORM 1 / 0; "
             "EXCEPTION WHEN division_by_zero THEN NULL; END $$");
    CHECK(rows(db, "SELECT count(*) FROM kv WHERE k = 'z'") == "0");
}

TEST_CASE("cxx functions: calls, types, NULLs, sets", "[sql][fn][cxx]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE FUNCTION repeat_upper(int, text) RETURNS text LANGUAGE c STRICT AS 'repeat_upper'");
    CHECK(rows(db, "SELECT repeat_upper(3, 'ab'), repeat_upper(NULL, 'x')") == "ABABAB|null");
    // varchar for text; the result as the declared type.
    exec(db, "CREATE FUNCTION ru_v(int, varchar) RETURNS varchar LANGUAGE c STRICT AS 'repeat_upper'");
    CHECK(rows(db, "SELECT pg_typeof(ru_v(1, 'q'::varchar))::text, ru_v(2, 'q')") == "character varying|QQ");
    // AS 'file', 'name': the file ignored.
    exec(db, "CREATE FUNCTION cxx_coalesce(text, text) RETURNS text LANGUAGE c AS 'whatever.so', 'cxx_coalesce'");
    CHECK(rows(db, "SELECT cxx_coalesce(NULL, 'b'), cxx_coalesce('a', 'b'), cxx_coalesce(NULL, NULL)") == "b|a|null");
    // STRICT declared over std::optional parameters: no call for a NULL.
    exec(db, "CREATE FUNCTION cxx_coalesce_s(text, text) RETURNS text LANGUAGE c STRICT AS 'cxx_coalesce'");
    CHECK(rows(db, "SELECT cxx_coalesce_s(NULL, 'b')") == "null");
    exec(db, "CREATE FUNCTION cxx_add(bigint, bigint) RETURNS bigint LANGUAGE c IMMUTABLE STRICT AS 'cxx_add'");
    CHECK(rows(db, "SELECT cxx_add(40, 2), cxx_add(1, NULL)") == "42|null");
    exec(db, "CREATE FUNCTION cxx_identity(numeric) RETURNS numeric LANGUAGE c AS 'cxx_identity'");
    exec(db, "CREATE FUNCTION cxx_identity(text) RETURNS text LANGUAGE c AS 'cxx_identity'");
    CHECK(rows(db, "SELECT cxx_identity(1.25), cxx_identity('x'::text), cxx_identity(NULL::numeric)") == "1.25|x|null");
    exec(db, "CREATE FUNCTION cxx_next_day(date) RETURNS date LANGUAGE c STRICT AS 'cxx_next_day'");
    CHECK(rows(db, "SELECT cxx_next_day('2024-02-28'), cxx_next_day('1999-12-31')") == "2024-02-29|2000-01-01");
    exec(db, "CREATE FUNCTION cxx_bytes(bytea) RETURNS int LANGUAGE c STRICT AS 'cxx_bytes'");
    CHECK(rows(db, R"(SELECT cxx_bytes('\x010203'), cxx_bytes(''))") == "3|0");
    exec(db, "CREATE FUNCTION cxx_half(float8) RETURNS float8 LANGUAGE c STRICT AS 'cxx_half'");
    CHECK(rows(db, "SELECT cxx_half(3)") == "1.5");
    // Sets: SETOF a type, TABLE (...), a std::optional column's NULL.
    exec(db, "CREATE FUNCTION cxx_series(bigint, bigint) RETURNS SETOF bigint LANGUAGE c STRICT AS 'cxx_series'");
    CHECK(rows(db, "SELECT * FROM cxx_series(1, 3)") == "1\n2\n3");
    CHECK(rows(db, "SELECT sum(x) FROM cxx_series(1, 100000) x") == "5000050000");
    CHECK(rows(db, "SELECT * FROM cxx_series(NULL, 3)").empty());
    CHECK(rows(db, "SELECT cxx_series(1, 2)") == "1\n2");
    exec(db, "CREATE FUNCTION cxx_pairs(int) RETURNS TABLE (n int, s text) LANGUAGE c STRICT AS 'cxx_pairs'");
    CHECK(rows(db, "SELECT * FROM cxx_pairs(3)") == "1|odd 1\n2|null\n3|odd 3");
    // From PL/pgSQL and from an SQL function.
    exec(db, "DO $$ BEGIN IF repeat_upper(2, 'q') <> 'QQ' THEN RAISE EXCEPTION 'wrong'; END IF; END $$");
    exec(db, "CREATE FUNCTION twice(int) RETURNS text LANGUAGE sql RETURN repeat_upper($1, 'z')");
    CHECK(rows(db, "SELECT twice(2)") == "ZZ");
    // pg_proc: the language and the registry's name.
    CHECK(rows(db, "SELECT prosrc FROM pg_proc WHERE proname = 'cxx_add'") == "cxx_add");
}

TEST_CASE("cxx functions: errors, notices, queries, the interrupt", "[sql][fn][cxx]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE FUNCTION cxx_checked_div(int, int) RETURNS int LANGUAGE c STRICT AS 'cxx_checked_div'");
    CHECK(rows(db, "SELECT cxx_checked_div(7, 2)") == "3");
    CHECK(error_of(db, "SELECT cxx_checked_div(7, 0)") == "22012: division by zero in a C++ function\nDETAIL: cxx_checked_div");
    exec(db, "CREATE FUNCTION cxx_notice(text) RETURNS void LANGUAGE c STRICT AS 'cxx_notice'");
    {
        auto st = db.prepare("SELECT cxx_notice('hello')");
        REQUIRE(st);
        while (true) {
            auto r = st->step();
            REQUIRE(r);
            if (!*r) break;
        }
        REQUIRE(st->notices().size() == 1);
        CHECK(st->notices()[0].severity == "NOTICE");
        CHECK(st->notices()[0].message == "hello");
    }
    // Queries of the session: they see the statement's transaction (F-L4).
    exec(db, "CREATE TABLE kv (k text PRIMARY KEY, v bigint)");
    exec(db, "CREATE FUNCTION cxx_put(text, bigint) RETURNS bigint LANGUAGE c STRICT AS 'cxx_put'");
    exec(db, "CREATE FUNCTION lookup(text) RETURNS bigint LANGUAGE c STABLE AS 'lookup'");
    exec(db, "BEGIN");
    CHECK(rows(db, "SELECT cxx_put('a', 10)") == "1");
    CHECK(rows(db, "SELECT lookup('a'), lookup('b'), lookup(NULL)") == "10|null|null");
    exec(db, "ROLLBACK");
    CHECK(rows(db, "SELECT lookup('a')") == "null");
    CHECK(error_of(db, "SELECT cxx_put('a', 1), cxx_put('a', 2)").starts_with("23505: "));
    // The interrupt: a long set stops at statement_timeout.
    exec(db, "CREATE FUNCTION cxx_series(bigint, bigint) RETURNS SETOF bigint LANGUAGE c STRICT AS 'cxx_series'");
    exec(db, "SET statement_timeout = '30ms'");
    CHECK(error_of(db, "SELECT count(*) FROM cxx_series(1, 100000000000)").starts_with("57014: "));
    exec(db, "RESET statement_timeout");
}

TEST_CASE("cxx functions: CREATE against the registration (F-L8)", "[sql][fn][cxx]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    CHECK(error_of(db, "CREATE FUNCTION nope(int) RETURNS int LANGUAGE c STRICT AS 'nope'")
          == "42883: could not find function \"nope\" among the server's C++ functions\n"
             "HINT: A C++ function is linked into the server and registered by MEMORIA_SQL_FUNCTION (docs/sql-functions-design.md, 5).");
    CHECK(error_of(db, "CREATE FUNCTION ru(int, text) RETURNS text LANGUAGE c AS 'repeat_upper'")
          == "42P13: function \"ru\" must be STRICT: its C++ function's parameter 1 (int32_t) cannot hold NULL\n"
             "HINT: Declare it STRICT, or make the C++ parameter std::optional.");
    CHECK(error_of(db, "CREATE FUNCTION ru(bigint, text) RETURNS text LANGUAGE c STRICT AS 'repeat_upper'")
          == "42P13: function \"ru\" does not match its C++ function \"repeat_upper\": argument 1 is integer (int32_t), not bigint\n"
             "DETAIL: Declared (bigint, text); the C++ function takes (integer (int32_t), text (std::string_view)).");
    CHECK(error_of(db, "CREATE FUNCTION ru(int) RETURNS text LANGUAGE c STRICT AS 'repeat_upper'").starts_with(
        "42P13: function \"ru\" does not match its C++ function \"repeat_upper\": it takes 2 arguments, not 1"));
    CHECK(error_of(db, "CREATE FUNCTION ru(int, text) RETURNS int LANGUAGE c STRICT AS 'repeat_upper'").starts_with(
        "42P13: function \"ru\" does not match its C++ function \"repeat_upper\": it returns text (std::string), not integer"));
    CHECK(error_of(db, "CREATE FUNCTION s(bigint, bigint) RETURNS bigint LANGUAGE c STRICT AS 'cxx_series'").starts_with(
        "42P13: function \"s\" does not match its C++ function \"cxx_series\": the C++ function returns a set (a RowSink)"));
    CHECK(error_of(db, "CREATE FUNCTION s(int) RETURNS SETOF int LANGUAGE c STRICT AS 'cxx_pairs'").starts_with(
        "42P13: function \"s\" does not match its C++ function \"cxx_pairs\": its rows have 2 columns, not 1"));
    CHECK(error_of(db, "CREATE FUNCTION s(int) RETURNS TABLE (a int, b int) LANGUAGE c STRICT AS 'cxx_pairs'").starts_with(
        "42P13: function \"s\" does not match its C++ function \"cxx_pairs\": column 2 of its rows is text (std::optional<std::string>), not integer"));
    CHECK(error_of(db, "CREATE FUNCTION s(bigint, bigint) RETURNS SETOF bigint LANGUAGE c STRICT AS 'cxx_add'").starts_with(
        "42P13: function \"s\" does not match its C++ function \"cxx_add\": the C++ function returns one value, not a set"));
    CHECK(error_of(db, "CREATE FUNCTION p(text, bigint) RETURNS bigint LANGUAGE c STRICT IMMUTABLE AS 'cxx_put'")
          == "42P13: function \"p\" cannot be IMMUTABLE: its C++ function \"cxx_put\" writes (sql::writes)");
    CHECK(error_of(db, "CREATE FUNCTION p(text, bigint) RETURNS bigint LANGUAGE c STRICT STABLE AS 'cxx_put'")
          == "42P13: function \"p\" cannot be STABLE: its C++ function \"cxx_put\" writes (sql::writes)");
    CHECK(error_of(db, "CREATE FUNCTION p(text) RETURNS int LANGUAGE c AS 'a', 'b', 'c'")
          == "42601: syntax error at or near \",\"");
    CHECK(error_of(db, "CREATE FUNCTION p(text) RETURNS int LANGUAGE cobol AS 'a'") == "42704: language \"cobol\" does not exist");
}

TEST_CASE("cxx functions: a reopen of a file store", "[sql][fn][cxx]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        TempFile f(kind == StoreKind::oltp ? "oltp" : "mem");
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            exec(*db, "CREATE FUNCTION repeat_upper(int, text) RETURNS text LANGUAGE c STRICT AS 'repeat_upper'");
            exec(*db, "CREATE FUNCTION cxx_pairs(int) RETURNS TABLE (n int, s text) LANGUAGE c STRICT AS 'cxx_pairs'");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            CHECK(rows(*db, "SELECT repeat_upper(2, 'x')") == "XX");
            CHECK(rows(*db, "SELECT count(*) FROM cxx_pairs(5)") == "5");
        }
    }
}
