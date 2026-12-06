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

// The C API's laws (docs/sql-capi-design.md, F1), through libmsql.so.

#include <memoria/sql/capi.h>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include <unistd.h>

namespace {

struct Db {
    msql_db* db{};
    explicit Db(const char* path = nullptr) { REQUIRE(msql_open(path, &db) == MSQL_OK); }
    ~Db() { msql_close(db); }
};

struct Stmt {
    msql_stmt* st{};
    Stmt(msql_db* db, const std::string& sql)
    {
        const int rc = msql_prepare(db, sql.c_str(), sql.size(), &st, nullptr);
        INFO(sql << ": " << msql_errmsg(db));
        REQUIRE(rc == MSQL_OK);
        REQUIRE(st);
    }
    ~Stmt() { msql_finalize(st); }
};

std::string text_of(msql_stmt* st, int c)
{
    size_t n = 0;
    const char* p = msql_column_text(st, c, &n);
    return p ? std::string(p, n) : std::string("NULL");
}

}

TEST_CASE("capi: a value's text round-trips through its type", "[capi]")
{
    Db db;
    // PostgreSQL's output texts, one per type of the engine's catalog: each
    // bound as text to $1::T comes back the same, of the type's OID.
    struct Case {
        const char* type;
        const char* text;
        uint32_t oid;
    };
    for (const auto& c: {Case{"int2", "-12", 21}, Case{"int4", "2147483647", 23}, Case{"int8", "-9000000000", 20},
                         Case{"float4", "1.5", 700}, Case{"float8", "1e+300", 701}, Case{"numeric", "123.4500", 1700},
                         Case{"boolean", "t", 16}, Case{"text", "héllo, мир", 25}, Case{"varchar(5)", "abc", 1043},
                         Case{"char(3)", "ab ", 1042}, Case{"name", "nm", 19}, Case{"bytea", "\\x00ff10", 17},
                         Case{"date", "2026-12-06", 1082}, Case{"time", "10:11:12.5", 1083},
                         Case{"timestamp", "2026-12-06 10:11:12.123456", 1114}, Case{"timestamptz", "2026-12-06 10:11:12+00", 1184},
                         Case{"interval", "1 year 2 mons 3 days 04:05:06.5", 1186}, Case{"oid", "42", 26},
                         Case{"int4[]", "{1,NULL,3}", 1007}, Case{"text[]", "{\"a b\",c,NULL}", 1009}}) {
        INFO(c.type << " " << c.text);
        Stmt s(db.db, std::string("SELECT $1::") + c.type);
        REQUIRE(msql_param_count(s.st) == 1);
        REQUIRE(msql_bind_text(s.st, 1, c.text, size_t(-1)) == MSQL_OK);
        REQUIRE(msql_step(s.st) == MSQL_ROW);
        CHECK(msql_column_type(s.st, 0) == c.oid);
        CHECK(text_of(s.st, 0) == c.text);
        CHECK(msql_step(s.st) == MSQL_DONE);
        CHECK(msql_step(s.st) == MSQL_DONE);   // again until reset
    }
}

TEST_CASE("capi: the typed getters agree with the text", "[capi]")
{
    Db db;
    Stmt s(db.db, "SELECT 7::int2, -9000000000::int8, 2.5::float8, 1.25::numeric, true, false, 3::oid, 'x', NULL::int4, '\\x0aff'::bytea");
    REQUIRE(msql_step(s.st) == MSQL_ROW);
    CHECK(msql_column_count(s.st) == 10);
    CHECK(msql_column_int64(s.st, 0) == 7);
    CHECK(msql_column_int64(s.st, 1) == -9000000000);
    CHECK(msql_column_double(s.st, 1) == -9000000000.0);
    CHECK(msql_column_double(s.st, 2) == 2.5);
    CHECK(msql_column_double(s.st, 3) == 1.25);
    CHECK(msql_column_bool(s.st, 4) == 1);
    CHECK(msql_column_int64(s.st, 4) == 1);
    CHECK(msql_column_bool(s.st, 5) == 0);
    CHECK(text_of(s.st, 5) == "f");
    CHECK(msql_column_int64(s.st, 6) == 3);
    CHECK(msql_column_int64(s.st, 7) == 0);   // text: none
    CHECK(msql_column_null(s.st, 8) == 1);
    CHECK(msql_column_text(s.st, 8, nullptr) == nullptr);
    CHECK(msql_column_int64(s.st, 8) == 0);
    size_t n = 0;
    const auto* b = static_cast<const unsigned char*>(msql_column_blob(s.st, 9, &n));
    REQUIRE(n == 2);
    CHECK((b[0] == 0x0a && b[1] == 0xff));
    CHECK(text_of(s.st, 9) == "\\x0aff");
    // Out of range: nothing.
    CHECK(msql_column_name(s.st, 10) == nullptr);
    CHECK(msql_column_type(s.st, -1) == 0);
    CHECK(msql_column_null(s.st, 10) == 1);
}

TEST_CASE("capi: typed parameters", "[capi]")
{
    Db db;
    REQUIRE(msql_exec(db.db, "CREATE TABLE t(i int4, b bigint, f float8, ok boolean, s text, d bytea, n numeric)") == MSQL_OK);
    Stmt ins(db.db, "INSERT INTO t VALUES (?, $2, $3, $4, $5, $6, $7)");
    REQUIRE(msql_param_count(ins.st) == 7);
    CHECK(msql_param_type(ins.st, 1) == 23);
    CHECK(msql_param_type(ins.st, 6) == 17);
    CHECK(msql_param_type(ins.st, 8) == 0);
    const unsigned char bytes[] = {0, 1, 2};
    REQUIRE(msql_bind_int64(ins.st, 1, 5) == MSQL_OK);
    REQUIRE(msql_bind_int64(ins.st, 2, INT64_MIN) == MSQL_OK);
    REQUIRE(msql_bind_double(ins.st, 3, -0.25) == MSQL_OK);
    REQUIRE(msql_bind_bool(ins.st, 4, 1) == MSQL_OK);
    REQUIRE(msql_bind_text(ins.st, 5, "a\0b", 3) == MSQL_ERROR);   // PostgreSQL's text: no NUL, valid UTF-8
    CHECK(std::string(msql_stmt_sqlstate(ins.st)) == "22021");
    CHECK(std::string(msql_stmt_errmsg(ins.st)) == "invalid byte sequence for encoding \"UTF8\": 0x00");
    REQUIRE(msql_bind_text(ins.st, 5, "\xc3(", 2) == MSQL_ERROR);
    CHECK(std::string(msql_stmt_errmsg(ins.st)) == "invalid byte sequence for encoding \"UTF8\": 0xc3");
    REQUIRE(msql_bind_text(ins.st, 5, "abc", 2) == MSQL_OK);
    REQUIRE(msql_bind_blob(ins.st, 6, bytes, 3) == MSQL_OK);
    REQUIRE(msql_bind_text(ins.st, 7, "1e3", size_t(-1)) == MSQL_OK);
    CHECK(msql_bind_null(ins.st, 0) == MSQL_RANGE);
    CHECK(msql_bind_null(ins.st, 8) == MSQL_RANGE);
    REQUIRE(msql_step(ins.st) == MSQL_DONE);
    CHECK(msql_changes(ins.st) == 1);
    CHECK(std::string(msql_tag(ins.st)) == "INSERT 0 1");
    // Again with other values: the bindings stay until replaced.
    REQUIRE(msql_reset(ins.st) == MSQL_OK);
    REQUIRE(msql_bind_int64(ins.st, 1, 6) == MSQL_OK);
    REQUIRE(msql_bind_null(ins.st, 5) == MSQL_OK);
    REQUIRE(msql_step(ins.st) == MSQL_DONE);
    Stmt sel(db.db, "SELECT i, b, f, ok, s, d, n FROM t ORDER BY i");
    REQUIRE(msql_step(sel.st) == MSQL_ROW);
    CHECK(text_of(sel.st, 0) == "5");
    CHECK(msql_column_int64(sel.st, 1) == INT64_MIN);
    CHECK(text_of(sel.st, 2) == "-0.25");
    CHECK(text_of(sel.st, 3) == "t");
    CHECK(text_of(sel.st, 4) == "ab");
    CHECK(text_of(sel.st, 5) == "\\x000102");
    CHECK(text_of(sel.st, 6) == "1000");
    REQUIRE(msql_step(sel.st) == MSQL_ROW);
    CHECK(text_of(sel.st, 0) == "6");
    CHECK(msql_column_null(sel.st, 4) == 1);
    CHECK(msql_step(sel.st) == MSQL_DONE);
}

TEST_CASE("capi: declared parameter types", "[capi]")
{
    // msql_prepare_typed's types are a protocol's Parse's (pgjdbc declares a
    // String varchar, psycopg an int by its size): a parameter is of its type,
    // and a value assigned to a column is converted as any expression of it.
    Db db;
    REQUIRE(msql_exec(db.db, "CREATE TABLE c(x char(3), y varchar(4))") == MSQL_OK);
    const uint32_t vc[] = {1043, 1043};
    msql_stmt* ins = nullptr;
    const std::string isql = "INSERT INTO c VALUES ($1, $2)";
    REQUIRE(msql_prepare_typed(db.db, isql.c_str(), isql.size(), 2, vc, &ins, nullptr) == MSQL_OK);
    CHECK(msql_param_type(ins, 1) == 1043);
    REQUIRE(msql_bind_text(ins, 1, "ab", size_t(-1)) == MSQL_OK);
    REQUIRE(msql_bind_text(ins, 2, "abcd", size_t(-1)) == MSQL_OK);
    REQUIRE(msql_step(ins) == MSQL_DONE);
    REQUIRE(msql_reset(ins) == MSQL_OK);
    REQUIRE(msql_bind_text(ins, 2, "abcde", size_t(-1)) == MSQL_OK);
    CHECK(msql_step(ins) == MSQL_ERROR);
    CHECK(std::string(msql_stmt_sqlstate(ins)) == "22001");
    msql_finalize(ins);
    {
        Stmt sel(db.db, "SELECT x FROM c");
        REQUIRE(msql_step(sel.st) == MSQL_ROW);
        CHECK(text_of(sel.st, 0) == "ab ");
    }

    // An untyped $1 AS n is of its declared type; 0 and a type the engine
    // does not have are inferred.
    const uint32_t types[] = {20, 0, 99999};
    msql_stmt* st = nullptr;
    const std::string sql = "SELECT $1 AS n, $2::int4 AS m, $3::text AS s";
    REQUIRE(msql_prepare_typed(db.db, sql.c_str(), sql.size(), 3, types, &st, nullptr) == MSQL_OK);
    CHECK(msql_param_type(st, 1) == 20);
    CHECK(msql_param_type(st, 2) == 23);
    CHECK(msql_param_type(st, 3) == 25);
    REQUIRE(msql_bind_int64(st, 1, 1LL << 40) == MSQL_OK);
    REQUIRE(msql_bind_int64(st, 2, 7) == MSQL_OK);
    REQUIRE(msql_bind_text(st, 3, "x", 1) == MSQL_OK);
    REQUIRE(msql_step(st) == MSQL_ROW);
    CHECK(msql_column_type(st, 0) == 20);
    CHECK(text_of(st, 0) == "1099511627776");
    msql_finalize(st);
    CHECK(msql_prepare_typed(db.db, sql.c_str(), sql.size(), 1, nullptr, &st, nullptr) == MSQL_MISUSE);
    CHECK(msql_prepare_typed(db.db, sql.c_str(), sql.size(), -1, types, &st, nullptr) == MSQL_MISUSE);
}

TEST_CASE("capi: errors belong to their handles", "[capi]")
{
    Db db;
    msql_stmt* st = nullptr;
    const char* tail = nullptr;
    const std::string sql = "SELECT 1; SELECT nope FROM";
    // The first statement prepares; the error of the second is at its token, in the whole text.
    REQUIRE(msql_prepare(db.db, sql.c_str(), sql.size(), &st, &tail) == MSQL_OK);
    CHECK(tail == sql.c_str() + 9);   // past its ';'
    msql_finalize(st);
    CHECK(msql_prepare(db.db, tail, size_t(-1), &st, &tail) == MSQL_ERROR);
    CHECK(st == nullptr);
    CHECK(std::string(msql_sqlstate(db.db)) == "42601");
    CHECK(std::string(msql_errmsg(db.db)) == "syntax error at end of input");
    CHECK(msql_error_position(db.db) == 18);   // in the text given: " SELECT nope FROM"
    // A step's error is the statement's; the database's stays as it was.
    Stmt div(db.db, "SELECT 1 / (2 - $1)");
    REQUIRE(msql_bind_int64(div.st, 1, 2) == MSQL_OK);
    CHECK(msql_step(div.st) == MSQL_ERROR);
    CHECK(std::string(msql_stmt_sqlstate(div.st)) == "22012");
    CHECK(std::string(msql_stmt_errmsg(div.st)) == "division by zero");
    CHECK(std::string(msql_sqlstate(db.db)).empty());   // the prepare's success; not the step's error
    CHECK(std::string(msql_stmt_errdetail(div.st)).empty());
    // PostgreSQL's DETAIL, of the handle that failed (F15 of docs/sql-testing-plan.md).
    REQUIRE(msql_exec(db.db, "CREATE TABLE u(k int PRIMARY KEY); INSERT INTO u VALUES (1)") == MSQL_OK);
    CHECK(std::string(msql_errdetail(db.db)).empty());
    CHECK(msql_exec(db.db, "INSERT INTO u VALUES (1)") == MSQL_ERROR);
    CHECK(std::string(msql_sqlstate(db.db)) == "23505");
    CHECK(std::string(msql_errdetail(db.db)) == "Key (k)=(1) already exists.");
    Stmt dup(db.db, "INSERT INTO u VALUES ($1)");
    REQUIRE(msql_bind_int64(dup.st, 1, 1) == MSQL_OK);
    CHECK(msql_step(dup.st) == MSQL_ERROR);
    CHECK(std::string(msql_stmt_errdetail(dup.st)) == "Key (k)=(1) already exists.");
    REQUIRE(msql_exec(db.db, "DROP TABLE u") == MSQL_OK);
    CHECK(std::string(msql_errdetail(db.db)).empty());
    // After a reset it runs again.
    REQUIRE(msql_reset(div.st) == MSQL_OK);
    REQUIRE(msql_bind_int64(div.st, 1, 1) == MSQL_OK);
    CHECK(msql_step(div.st) == MSQL_ROW);
    CHECK(msql_column_int64(div.st, 0) == 1);
    CHECK(std::string(msql_stmt_sqlstate(div.st)).empty());
    // A position in characters, not bytes.
    CHECK(msql_prepare(db.db, "SELECT 'ж', nope", size_t(-1), &st, nullptr) == MSQL_ERROR);
    CHECK(msql_error_position(db.db) == 13);
    // NULL handles: misuse, not a crash.
    CHECK(msql_exec(nullptr, "SELECT 1") == MSQL_MISUSE);
    CHECK(msql_step(nullptr) == MSQL_MISUSE);
    CHECK(msql_prepare(db.db, nullptr, 0, &st, nullptr) == MSQL_MISUSE);
    CHECK(msql_finalize(nullptr) == MSQL_OK);
    CHECK(msql_close(nullptr) == MSQL_OK);
}

TEST_CASE("capi: a script by prepare and tail is exec's", "[capi]")
{
    Db db;
    const std::string script = "CREATE TABLE t(x int, s text); -- a comment; not the end\nINSERT INTO t VALUES (1, 'a;b'), (2, ';');\n"
                               "UPDATE t SET x = x + 1 /* ; */; SELECT * FROM t WHERE s <> 'it''s;'; DELETE FROM t WHERE x = 2; /* end */ ";
    std::vector<std::string> tags;
    const char* at = script.c_str();
    const char* end = script.c_str() + script.size();
    while (at < end) {
        msql_stmt* st = nullptr;
        const int prc = msql_prepare(db.db, at, size_t(end - at), &st, &at);
        INFO(msql_errmsg(db.db) << " at " << at);
        REQUIRE(prc == MSQL_OK);
        if (!st) break;
        int rc;
        while ((rc = msql_step(st)) == MSQL_ROW) {}
        REQUIRE(rc == MSQL_DONE);
        tags.push_back(msql_tag(st));
        msql_finalize(st);
    }
    CHECK(tags == std::vector<std::string>{"CREATE TABLE", "INSERT 0 2", "UPDATE 2", "SELECT 2", "DELETE 1"});
    CHECK(at == end);
    // An empty text: no statement, OK.
    msql_stmt* st = reinterpret_cast<msql_stmt*>(1);
    CHECK(msql_prepare(db.db, " -- nothing\n ", size_t(-1), &st, nullptr) == MSQL_OK);
    CHECK(st == nullptr);
}

TEST_CASE("capi: transactions, notices, a statement after close", "[capi]")
{
    msql_db* db = nullptr;
    REQUIRE(msql_open(nullptr, &db) == MSQL_OK);
    CHECK(msql_transaction_status(db) == 'I');
    REQUIRE(msql_exec(db, "BEGIN") == MSQL_OK);
    CHECK(msql_transaction_status(db) == 'T');
    CHECK(msql_exec(db, "SELECT 1 / 0") == MSQL_ERROR);
    CHECK(msql_transaction_status(db) == 'E');
    REQUIRE(msql_exec(db, "ROLLBACK") == MSQL_OK);
    msql_stmt* st = nullptr;
    REQUIRE(msql_prepare(db, "DROP TABLE IF EXISTS nope", size_t(-1), &st, nullptr) == MSQL_OK);
    REQUIRE(msql_step(st) == MSQL_DONE);
    REQUIRE(msql_notice_count(st) == 1);
    CHECK(std::string(msql_notice(st, 0, 'S')) == "NOTICE");
    CHECK(std::string(msql_notice(st, 0, 'C')) == "00000");
    CHECK(std::string(msql_notice(st, 0, 'M')) == "table \"nope\" does not exist, skipping");
    CHECK(msql_notice(st, 0, 'X') == nullptr);
    CHECK(msql_notice(st, 1, 'M') == nullptr);
    msql_finalize(st);
    // A statement keeps the engine: it runs after its database's close.
    REQUIRE(msql_prepare(db, "SELECT 40 + 2", size_t(-1), &st, nullptr) == MSQL_OK);
    REQUIRE(msql_close(db) == MSQL_OK);
    REQUIRE(msql_step(st) == MSQL_ROW);
    CHECK(msql_column_int64(st, 0) == 42);
    msql_finalize(st);
}

TEST_CASE("capi: a file database written at close", "[capi]")
{
    const auto path = std::filesystem::temp_directory_path() / ("memoria_capi_" + std::to_string(::getpid()) + ".mdb");
    std::filesystem::remove(path);
    {
        Db db(path.c_str());
        REQUIRE(msql_exec(db.db, "CREATE TABLE t(x text); INSERT INTO t VALUES ('kept'); BEGIN; INSERT INTO t VALUES ('rolled back')") ==
                MSQL_OK);
    }
    {
        Db db(path.c_str());
        Stmt s(db.db, "SELECT string_agg(x, ',') FROM t");
        REQUIRE(msql_step(s.st) == MSQL_ROW);
        CHECK(text_of(s.st, 0) == "kept");
        CHECK(msql_checkpoint(db.db) == MSQL_OK);
    }
    std::filesystem::remove(path);
    // A memory database has no file.
    Db mem;
    CHECK(msql_checkpoint(mem.db) == MSQL_OK);   // nothing to write
    CHECK(std::string(msql_version()) == "0.1.0");
}
