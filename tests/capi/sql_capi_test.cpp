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
#include <cstdlib>
#include <cstdio>
#include <array>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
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
    // G5 (F14): the error's object, by PostgreSQL's letters.
    CHECK(std::string(msql_stmt_errfield(dup.st, 's')) == "public");
    CHECK(std::string(msql_stmt_errfield(dup.st, 't')) == "u");
    CHECK(std::string(msql_stmt_errfield(dup.st, 'n')) == "u_pkey");
    CHECK(std::string(msql_stmt_errfield(dup.st, 'c')).empty());
    CHECK(std::string(msql_stmt_errfield(dup.st, 'C')) == "23505");
    REQUIRE(msql_exec(db.db, "CREATE TABLE nn(a int NOT NULL)") == MSQL_OK);
    CHECK(msql_exec(db.db, "INSERT INTO nn VALUES (NULL)") == MSQL_ERROR);
    CHECK(std::string(msql_errfield(db.db, 'c')) == "a");
    CHECK(std::string(msql_errfield(db.db, 't')) == "nn");
    CHECK(std::string(msql_errfield(db.db, 'D')) == "Failing row contains (null).");
    CHECK(msql_exec(db.db, "SELECT nosuch()") == MSQL_ERROR);
    CHECK(std::string(msql_errfield(db.db, 'D')) == "There is no function of that name.");
    CHECK(std::string(msql_errfield(db.db, 't')).empty());
    REQUIRE(msql_exec(db.db, "DROP TABLE u, nn") == MSQL_OK);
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

// Review Q-R10 (docs/sql-ctr-review.md): parameters across a re-plan, a
// parse error in a transaction, nested comments, stale errors, an unwritable
// path.
TEST_CASE("capi: review Q-R10", "[capi]")
{
    {
        // A value bound as text, the statement re-planned by DDL to an array
        // parameter: converted, not read as an array.
        Db db;
        REQUIRE(msql_exec(db.db, "CREATE TABLE t(c text); INSERT INTO t VALUES ('{1}')") == MSQL_OK);
        Stmt st(db.db, "SELECT coalesce($1, c) FROM t");
        REQUIRE(msql_bind_text(st.st, 1, "{1,2}", size_t(-1)) == MSQL_OK);
        REQUIRE(msql_step(st.st) == MSQL_ROW);
        CHECK(text_of(st.st, 0) == "{1,2}");
        msql_reset(st.st);
        REQUIRE(msql_exec(db.db, "DROP TABLE t; CREATE TABLE t(c int4[]); INSERT INTO t VALUES ('{1}')") == MSQL_OK);
        REQUIRE(msql_step(st.st) == MSQL_ROW);
        CHECK(text_of(st.st, 0) == "{1,2}");
    }
    {
        // A statement that does not parse aborts the transaction.
        Db db;
        REQUIRE(msql_exec(db.db, "CREATE TABLE t(a int); BEGIN; INSERT INTO t VALUES (1)") == MSQL_OK);
        msql_stmt* st = nullptr;
        CHECK(msql_prepare(db.db, "SELEC 1", size_t(-1), &st, nullptr) == MSQL_ERROR);
        CHECK(msql_transaction_status(db.db) == 'E');
        REQUIRE(msql_exec(db.db, "ROLLBACK") == MSQL_OK);
        // A misuse's message is its own, not the last error's.
        CHECK(msql_prepare(db.db, nullptr, 0, &st, nullptr) == MSQL_MISUSE);
        CHECK(std::string(msql_sqlstate(db.db)) == "");
        CHECK(std::string(msql_errmsg(db.db)) == "no SQL text");
    }
    {
        // PostgreSQL's comments nest: the prepare/tail loop and msql_exec
        // see the same statements.
        Db db;
        const std::string script = "SELECT 1 /* /* */; SELECT 2; */; SELECT 3";
        std::vector<std::string> got;
        const char* at = script.c_str();
        const char* end = at + script.size();
        while (at < end) {
            msql_stmt* st = nullptr;
            const char* tail = nullptr;
            REQUIRE(msql_prepare(db.db, at, size_t(end - at), &st, &tail) == MSQL_OK);
            if (st) {
                REQUIRE(msql_step(st) == MSQL_ROW);
                got.push_back(text_of(st, 0));
                msql_finalize(st);
            }
            at = tail;
        }
        CHECK(got == std::vector<std::string>{"1", "3"});
        CHECK(msql_exec(db.db, script.c_str()) == MSQL_OK);
    }
    {
        // A path whose directory cannot take the file: refused at open.
        msql_db* db = nullptr;
        CHECK(msql_open("/nonexistent-q10/dir/x.mdb", &db) != MSQL_OK);
        msql_close(db);
    }
}

// Review Q-R10: databases on threads of their own are independent, the JIT
// they share too (compiles at once crashed in LLVM).
TEST_CASE("capi: databases on eight threads compile at once", "[capi]")
{
    std::vector<int> failures(8);
    std::vector<std::thread> threads;
    for (int id = 0; id < 8; id++) {
        threads.emplace_back([id, &failures] {
            msql_db* db = nullptr;
            if (msql_open(nullptr, &db) != MSQL_OK) { failures[id]++; return; }
            msql_exec(db, "CREATE TABLE t(a int, b int); INSERT INTO t SELECT g, g % 7 FROM generate_series(1, 2000) g");
            for (int r = 0; r < 60; r++) {
                const std::string q = "SELECT sum(a * " + std::to_string(r) + ") FROM t WHERE b <> " + std::to_string(r % 7);
                msql_stmt* x = nullptr;
                if (msql_prepare(db, q.c_str(), q.size(), &x, nullptr) != MSQL_OK) { failures[id]++; continue; }
                if (msql_step(x) != MSQL_ROW) failures[id]++;
                msql_reset(x);
                if (msql_step(x) != MSQL_ROW) failures[id]++;
                msql_finalize(x);
            }
            msql_close(db);
        });
    }
    for (auto& t: threads) t.join();
    CHECK(failures == std::vector<int>(8, 0));
}

// F58 C4: COPY through the C callbacks.
namespace {

struct Source {
    std::vector<std::string> chunks;
    size_t at{};
    const char* fail{};   // returned as the error at the end, instead of MSQL_DONE
    static int read(void* ctx, const char** data, size_t* len, const char** error)
    {
        auto& s = *static_cast<Source*>(ctx);
        if (s.at == s.chunks.size()) {
            if (s.fail) {
                *error = s.fail;
                return MSQL_ERROR;
            }
            return MSQL_DONE;
        }
        *data = s.chunks[s.at].data();
        *len = s.chunks[s.at].size();
        s.at++;
        return MSQL_ROW;
    }
};

struct Sink {
    std::string data;
    int calls{};
    int fail_at{-1};
    static int write(void* ctx, const char* data, size_t len, const char** error)
    {
        auto& s = *static_cast<Sink*>(ctx);
        if (s.calls++ == s.fail_at) {
            *error = "disk full";
            return MSQL_ERROR;
        }
        s.data.append(data, len);
        return MSQL_OK;
    }
};

}

TEST_CASE("capi: COPY FROM STDIN and TO STDOUT through callbacks", "[capi]")
{
    Db d;
    REQUIRE(msql_exec(d.db, "CREATE TABLE t(a int, b text)") == MSQL_OK);
    {
        Stmt s(d.db, "COPY t FROM STDIN");
        CHECK(msql_copy_direction(s.st) == 1);
        CHECK(msql_copy_binary(s.st) == 0);
        // Chunks split inside lines and fields, an empty one between.
        Source src{{"1\tx\n2\t", "", "y\n3", "\t\\N\n"}};
        REQUIRE(msql_copy_streams(s.st, &Source::read, nullptr, &src) == MSQL_OK);
        REQUIRE(msql_step(s.st) == MSQL_DONE);
        CHECK(std::string(msql_tag(s.st)) == "COPY 3");
        CHECK(msql_changes(s.st) == 3);
    }
    {
        Stmt s(d.db, "COPY (SELECT * FROM t ORDER BY a) TO STDOUT (FORMAT csv)");
        CHECK(msql_copy_direction(s.st) == 2);
        Sink out;
        REQUIRE(msql_copy_streams(s.st, nullptr, &Sink::write, &out) == MSQL_OK);
        REQUIRE(msql_step(s.st) == MSQL_DONE);
        CHECK(out.data == "1,x\n2,y\n3,\n");
        // The streams stay for a reset's run.
        msql_reset(s.st);
        REQUIRE(msql_step(s.st) == MSQL_DONE);
        CHECK(out.data == "1,x\n2,y\n3,\n1,x\n2,y\n3,\n");
    }
    {
        // Binary out, then in again: the same rows.
        Stmt o(d.db, "COPY t TO STDOUT (FORMAT binary)");
        CHECK(msql_copy_binary(o.st) == 1);
        Sink out;
        REQUIRE(msql_copy_streams(o.st, nullptr, &Sink::write, &out) == MSQL_OK);
        REQUIRE(msql_step(o.st) == MSQL_DONE);
        CHECK(out.data.starts_with(std::string("PGCOPY\n\377\r\n\0", 11)));
        REQUIRE(msql_exec(d.db, "CREATE TABLE u(a int, b text)") == MSQL_OK);
        Stmt i(d.db, "COPY u FROM STDIN (FORMAT binary)");
        Source src{{out.data}};
        REQUIRE(msql_copy_streams(i.st, &Source::read, nullptr, &src) == MSQL_OK);
        REQUIRE(msql_step(i.st) == MSQL_DONE);
        Stmt n(d.db, "SELECT count(*) FROM (SELECT * FROM t EXCEPT SELECT * FROM u) x");
        REQUIRE(msql_step(n.st) == MSQL_ROW);
        CHECK(msql_column_int64(n.st, 0) == 0);
    }
    {
        // The source's error: 57014 with its message; nothing written.
        Stmt s(d.db, "COPY t FROM STDIN");
        Source src{{"9\tz\n"}, 0, "the client went away"};
        REQUIRE(msql_copy_streams(s.st, &Source::read, nullptr, &src) == MSQL_OK);
        REQUIRE(msql_step(s.st) == MSQL_ERROR);
        CHECK(std::string(msql_stmt_sqlstate(s.st)) == "57014");
        CHECK(std::string(msql_stmt_errmsg(s.st)) == "COPY from stdin failed: the client went away");
        Stmt n(d.db, "SELECT count(*) FROM t");
        REQUIRE(msql_step(n.st) == MSQL_ROW);
        CHECK(msql_column_int64(n.st, 0) == 3);
    }
    {
        Stmt s(d.db, "COPY t TO STDOUT");
        Sink out;
        out.fail_at = 0;
        REQUIRE(msql_copy_streams(s.st, nullptr, &Sink::write, &out) == MSQL_OK);
        REQUIRE(msql_step(s.st) == MSQL_ERROR);
        CHECK(std::string(msql_stmt_sqlstate(s.st)) == "57014");
        CHECK(std::string(msql_stmt_errmsg(s.st)) == "COPY to stdout failed: disk full");
    }
    {
        // No streams: 0A000; another statement's direction is 0.
        Stmt s(d.db, "COPY t FROM STDIN");
        REQUIRE(msql_step(s.st) == MSQL_ERROR);
        CHECK(std::string(msql_stmt_sqlstate(s.st)) == "0A000");
        Stmt q(d.db, "SELECT 1");
        CHECK(msql_copy_direction(q.st) == 0);
        CHECK(msql_copy_direction(nullptr) == 0);
        CHECK(msql_copy_streams(nullptr, nullptr, nullptr, nullptr) == MSQL_MISUSE);
    }
    {
        // Q-R21: the connection's statements inside the stream's callback are
        // refused (a DROP TABLE of the COPY's table crashed); after it they run.
        struct Reenter {
            msql_db* db;
            msql_stmt* self;
            int calls{};
            std::vector<std::pair<int, std::string>> seen;
            static int read(void* ctx, const char** data, size_t* len, const char**)
            {
                auto& r = *static_cast<Reenter*>(ctx);
                if (r.calls++ > 0) return MSQL_DONE;
                r.seen.emplace_back(msql_exec(r.db, "DROP TABLE t"), msql_sqlstate(r.db));
                msql_stmt* other = nullptr;
                r.seen.emplace_back(msql_prepare(r.db, "SELECT 1", size_t(-1), &other, nullptr), msql_sqlstate(r.db));
                r.seen.emplace_back(msql_step(r.self), msql_stmt_sqlstate(r.self));
                r.seen.emplace_back(msql_finalize(r.self), "");
                r.seen.emplace_back(msql_checkpoint(r.db), "");
                const int closed = msql_close(r.db);
                r.seen.emplace_back(closed, msql_sqlstate(r.db));
                // Q-R29: the running statement's streams replaced from its own
                // callback (std::bad_function_call, an abort).
                const int streams = msql_copy_streams(r.self, nullptr, nullptr, nullptr);
                r.seen.emplace_back(streams, msql_stmt_sqlstate(r.self));
                *data = "7\tq\n";
                *len = 4;
                return MSQL_ROW;
            }
        };
        Stmt s(d.db, "COPY t FROM STDIN");
        Reenter r{d.db, s.st};
        REQUIRE(msql_copy_streams(s.st, &Reenter::read, nullptr, &r) == MSQL_OK);
        REQUIRE(msql_step(s.st) == MSQL_DONE);
        CHECK(std::string(msql_tag(s.st)) == "COPY 1");
        // The step's success is the statement's last word, not a refusal in it.
        CHECK(std::string(msql_stmt_sqlstate(s.st)).empty());
        REQUIRE(r.seen.size() == 7);
        // finalize and close: MSQL_MISUSE, the handle kept (Q-R29); the others MSQL_ERROR.
        for (size_t k = 0; k < r.seen.size(); k++) CHECK(r.seen[k].first == (k == 3 || k == 5 ? MSQL_MISUSE : MSQL_ERROR));
        CHECK(r.seen[0].second == "55000");
        CHECK(r.seen[1].second == "55000");
        CHECK(r.seen[2].second == "55000");
        CHECK(r.seen[5].second == "55000");
        CHECK(r.seen[6].second == "55000");
        CHECK(std::string(msql_errmsg(d.db)) == "another command is already in progress");
        Stmt n(d.db, "SELECT count(*) FROM t");
        REQUIRE(msql_step(n.st) == MSQL_ROW);
        CHECK(msql_column_int64(n.st, 0) == 4);
    }
    {
        // A notice's context: field 'W'.
        Stmt s(d.db, "COPY t FROM STDIN (ON_ERROR ignore, LOG_VERBOSITY verbose)");
        Source src{{"5\tok\nx\tbad\n"}};
        REQUIRE(msql_copy_streams(s.st, &Source::read, nullptr, &src) == MSQL_OK);
        REQUIRE(msql_step(s.st) == MSQL_DONE);
        REQUIRE(msql_notice_count(s.st) == 2);
        CHECK(std::string(msql_notice(s.st, 0, 'M')).starts_with("skipping row due to data type incompatibility at line 2"));
        CHECK(std::string(msql_notice(s.st, 1, 'M')) == "1 row was skipped due to data type incompatibility");
        CHECK(std::string(msql_notice(s.st, 1, 'W')).empty());
    }
}

// docs/session-store-design.md 7.3.7 (SS6e): a database lives on its home
// reactor; the application's threads take turns on it.
TEST_CASE("capi: SS6e, a transaction begun on one thread and committed on another", "[capi]")
{
    const auto path = std::filesystem::temp_directory_path() / ("capi-ss6e-" + std::to_string(getpid()) + ".mdb");
    std::filesystem::remove(path);
    {
        Db db(path.c_str());
        REQUIRE(msql_exec(db.db, "CREATE TABLE t(id int PRIMARY KEY, s text)") == MSQL_OK);
        std::thread([&] { REQUIRE(msql_exec(db.db, "BEGIN; INSERT INTO t VALUES (1, 'one')") == MSQL_OK); }).join();
        CHECK(msql_transaction_status(db.db) == 'T');
        std::thread([&] {
            Stmt st(db.db, "INSERT INTO t VALUES ($1, 'two')");
            REQUIRE(msql_bind_int64(st.st, 1, 2) == MSQL_OK);
            CHECK(msql_step(st.st) == MSQL_DONE);
        }).join();
        REQUIRE(msql_exec(db.db, "COMMIT") == MSQL_OK);
        CHECK(msql_transaction_status(db.db) == 'I');
    }
    {
        Db db(path.c_str());
        Stmt st(db.db, "SELECT count(*) FROM t");
        REQUIRE(msql_step(st.st) == MSQL_ROW);
        CHECK(msql_column_int64(st.st, 0) == 2);
    }
    std::filesystem::remove(path);
}

TEST_CASE("capi: SS6e, rows past a batch, an error after rows, reset in a batch", "[capi]")
{
    Db db;
    {
        // 256 rows or 64 KiB a call: rows of 1 KiB cut a batch at 65.
        Stmt st(db.db, "SELECT x, repeat(md5(x::text), 32) FROM generate_series(1, 3000) x");
        int64_t n = 0;
        while (msql_step(st.st) == MSQL_ROW) {
            n++;
            REQUIRE(msql_column_int64(st.st, 0) == n);
            size_t len = 0;
            REQUIRE(msql_column_text(st.st, 1, &len));
            REQUIRE(len == 1024);
        }
        CHECK(n == 3000);
        CHECK(std::string(msql_tag(st.st)) == "SELECT 3000");
    }
    {
        // The error of row 300 comes after the 299 rows before it.
        Stmt st(db.db, "SELECT 1 / (300 - x) FROM generate_series(1, 400) x");
        int n = 0;
        int rc;
        while ((rc = msql_step(st.st)) == MSQL_ROW) n++;
        CHECK(n == 299);
        CHECK(rc == MSQL_ERROR);
        CHECK(std::string(msql_stmt_sqlstate(st.st)) == "22012");
    }
    {
        // A reset in the middle of a batch: the run from its first row.
        Stmt st(db.db, "SELECT x FROM generate_series(1, 1000) x");
        for (int i = 1; i <= 10; i++) REQUIRE(msql_step(st.st) == MSQL_ROW);
        CHECK(msql_column_int64(st.st, 0) == 10);
        REQUIRE(msql_reset(st.st) == MSQL_OK);
        REQUIRE(msql_step(st.st) == MSQL_ROW);
        CHECK(msql_column_int64(st.st, 0) == 1);
    }
    {
        // extra_float_digits is the session's, the text made on the caller's thread.
        REQUIRE(msql_exec(db.db, "SET extra_float_digits = 0") == MSQL_OK);
        Stmt st(db.db, "SELECT 0.1::float8 + 0.2::float8");
        REQUIRE(msql_step(st.st) == MSQL_ROW);
        CHECK(text_of(st.st, 0) == "0.3");
        REQUIRE(msql_exec(db.db, "RESET extra_float_digits") == MSQL_OK);
        Stmt st2(db.db, "SELECT 0.1::float8 + 0.2::float8");
        REQUIRE(msql_step(st2.st) == MSQL_ROW);
        CHECK(text_of(st2.st, 0) == "0.30000000000000004");
    }
}

namespace {

struct CopyThreads {
    std::thread::id caller;
    int wrong{};
    int calls{};
    int fed{};
    msql_db* db{};
    int refused{};
};

}

TEST_CASE("capi: SS6e, a COPY stream's callbacks run on the caller's thread", "[capi]")
{
    Db db;
    REQUIRE(msql_exec(db.db, "CREATE TABLE t(a int, b text)") == MSQL_OK);
    CopyThreads ct{std::this_thread::get_id()};
    ct.db = db.db;
    {
        Stmt st(db.db, "COPY t FROM STDIN");
        REQUIRE(msql_copy_streams(st.st, [](void* c, const char** data, size_t* len, const char**) -> int {
            auto& t = *static_cast<CopyThreads*>(c);
            t.calls++;
            if (std::this_thread::get_id() != t.caller) t.wrong++;
            if (t.fed == 3) return MSQL_DONE;
            static const char* lines[] = {"1\tone\n", "2\ttwo\n", "3\tthree\n"};
            *data = lines[t.fed];
            *len = std::char_traits<char>::length(lines[t.fed]);
            t.fed++;
            return MSQL_ROW;
        }, nullptr, &ct) == MSQL_OK);
        CHECK(msql_step(st.st) == MSQL_DONE);
        CHECK(msql_changes(st.st) == 3);
    }
    {
        Stmt st(db.db, "COPY t TO STDOUT");
        REQUIRE(msql_copy_streams(st.st, nullptr, [](void* c, const char*, size_t, const char**) -> int {
            auto& t = *static_cast<CopyThreads*>(c);
            t.calls++;
            if (std::this_thread::get_id() != t.caller) t.wrong++;
            // A call on the database from the callback: refused (55000), not a deadlock.
            if (msql_exec(t.db, "SELECT 1") == MSQL_ERROR && std::string(msql_sqlstate(t.db)) == "55000") t.refused++;
            return MSQL_OK;
        }, &ct) == MSQL_OK);
        CHECK(msql_step(st.st) == MSQL_DONE);
    }
    CHECK(ct.calls >= 5);
    CHECK(ct.refused >= 1);
    CHECK(ct.wrong == 0);
}

TEST_CASE("capi: SS6e, a process forked after the reactors started", "[capi]")
{
    Db db;
    REQUIRE(msql_exec(db.db, "SELECT 1") == MSQL_OK);
    const pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        // The reactors' threads are not in the child: refused, not a hang.
        msql_db* d = nullptr;
        const int rc = msql_open(nullptr, &d);
        const bool ok = rc == MSQL_MISUSE && msql_exec(db.db, "SELECT 1") == MSQL_MISUSE;
        _exit(ok ? 0 : 1);
    }
    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}

// The cost probe of SS6e (docs/session-store-design.md 7.3.7): MSQL_PROBE=point
// (100,000 bind, step, reset of a primary-key lookup) or scan (1M rows of
// (int, md5 text)) through the C API, on the home reactor. Its twin without
// a reactor: unit "SS6e cost probe direct". Hidden; under perf stat.
TEST_CASE("capi: SS6e cost probe", "[.][ss6e-cost]")
{
    const char* what = std::getenv("MSQL_PROBE");
    const std::string probe = what ? what : "point";
    Db db;
    REQUIRE(msql_exec(db.db, "CREATE TABLE t(id int PRIMARY KEY, s text); "
                             "INSERT INTO t SELECT x, md5(x::text) FROM generate_series(1, 10000) x") == MSQL_OK);
    int64_t sum = 0;
    if (probe == "point") {
        Stmt st(db.db, "SELECT s FROM t WHERE id = $1");
        for (int i = 0; i < 100000; i++) {
            REQUIRE(msql_bind_int64(st.st, 1, 1 + i % 10000) == MSQL_OK);
            REQUIRE(msql_step(st.st) == MSQL_ROW);
            size_t n = 0;
            msql_column_text(st.st, 0, &n);
            sum += int64_t(n);
            msql_reset(st.st);
        }
        CHECK(sum == 3200000);
    }
    else {
        Stmt st(db.db, "SELECT x, md5(x::text) FROM generate_series(1, 1000000) x");
        while (msql_step(st.st) == MSQL_ROW) {
            size_t n = 0;
            msql_column_text(st.st, 1, &n);
            sum += msql_column_int64(st.st, 0) + int64_t(n);
        }
        CHECK(sum == 500000500000 + 32000000);
    }
}

namespace {

// The session files of this process in `dir`.
int session_files(const std::string& dir)
{
    const std::string prefix = "msql-session-" + std::to_string(getpid()) + "-";
    int n = 0;
    for (const auto& e: std::filesystem::directory_iterator(dir)) {
        n += e.path().filename().string().starts_with(prefix);
    }
    return n;
}

struct TmpDir {
    std::string dir, saved;
    bool had{};
    explicit TmpDir(const char* what)
    {
        const char* t = std::getenv("TMPDIR");
        had = t != nullptr;
        saved = t ? t : "";
        dir = std::string(t && *t ? t : "/tmp") + "/capi-" + what + "-" + std::to_string(getpid());
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        setenv("TMPDIR", dir.c_str(), 1);
    }
    ~TmpDir()
    {
        if (had) setenv("TMPDIR", saved.c_str(), 1);
        else unsetenv("TMPDIR");
        std::filesystem::remove_all(dir);
    }
};

}

// T-R5 (docs/session-store-review.md): databases used by application threads
// in turns (SS6e: a database's calls run on its home reactor), each with
// spills, temporary tables and statements read in part on one thread and
// read on by another; every session file gone at the end.
TEST_CASE("capi: T-R5, spills and temporary tables from threads in turns", "[capi]")
{
    TmpDir tmp("t-r5");
    constexpr int DBS = 3;
    struct Shared {
        msql_db* db{};
        std::mutex m;
        msql_stmt* open{};    // a spilled query read in part, read on by whoever comes next
        int64_t open_rows{};
        int64_t temp_rows{};
        bool temp{};
    };
    std::array<Shared, DBS> dbs;
    for (auto& d: dbs) {
        REQUIRE(msql_open(nullptr, &d.db) == MSQL_OK);
        REQUIRE(msql_exec(d.db, "SET work_mem = '64kB'") == MSQL_OK);
    }
    const std::string spilled = "SELECT md5(g::text) AS m FROM generate_series(1, 30000) g ORDER BY m";
    std::atomic<int> errors{0};
    std::vector<std::string> what;
    std::mutex what_m;
    auto fail = [&](const std::string& s) {
        errors++;
        std::lock_guard lk(what_m);
        if (what.size() < 5) what.push_back(s);
    };
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; t++) {
        threads.emplace_back([&, t] {
            uint32_t seed = 1234 + t;
            for (int i = 0; i < 60; i++) {
                seed = seed * 1103515245 + 12345;
                auto& d = dbs[(seed >> 8) % DBS];
                std::lock_guard lk(d.m);
                switch ((seed >> 16) % 5) {
                    case 0: {   // a query read in part, or read on
                        if (!d.open) {
                            if (msql_prepare(d.db, spilled.c_str(), spilled.size(), &d.open, nullptr) != MSQL_OK) {
                                fail(msql_errmsg(d.db));
                                break;
                            }
                            d.open_rows = 0;
                        }
                        for (int k = 0; k < 7000; k++) {
                            const int rc = msql_step(d.open);
                            if (rc == MSQL_ROW) { d.open_rows++; continue; }
                            if (rc != MSQL_DONE) fail(msql_stmt_errmsg(d.open));
                            else if (d.open_rows != 30000) fail("rows read on " + std::to_string(d.open_rows));
                            msql_finalize(d.open);
                            d.open = nullptr;
                            break;
                        }
                        break;
                    }
                    case 1: {   // a temporary table made or grown
                        const char* sql = d.temp ? "INSERT INTO tt SELECT g, md5(g::text) FROM generate_series(1, 5000) g"
                                                 : "CREATE TEMP TABLE tt AS SELECT g AS k, md5(g::text) AS m FROM generate_series(1, 5000) g";
                        if (msql_exec(d.db, sql) != MSQL_OK) fail(msql_errmsg(d.db));
                        else { d.temp = true; d.temp_rows += 5000; }
                        break;
                    }
                    case 2: {   // the temporary table's spilled read
                        if (!d.temp) break;
                        const std::string sql = "SELECT count(*) FROM (SELECT m FROM tt ORDER BY m OFFSET 0) x";
                        msql_stmt* st{};
                        if (msql_prepare(d.db, sql.c_str(), sql.size(), &st, nullptr) != MSQL_OK) { fail(msql_errmsg(d.db)); break; }
                        if (msql_step(st) != MSQL_ROW) fail(msql_stmt_errmsg(st));
                        else if (msql_column_int64(st, 0) != d.temp_rows) fail("temporary rows");
                        msql_finalize(st);
                        break;
                    }
                    case 3: {   // a spilled aggregate in a block
                        const std::string sql = "SELECT count(*) FROM (SELECT g % 20000, count(*) FROM generate_series(1, 60000) g GROUP BY 1) x";
                        if (msql_exec(d.db, "BEGIN") != MSQL_OK) { fail(msql_errmsg(d.db)); break; }
                        msql_stmt* st{};
                        if (msql_prepare(d.db, sql.c_str(), sql.size(), &st, nullptr) != MSQL_OK) fail(msql_errmsg(d.db));
                        else {
                            if (msql_step(st) != MSQL_ROW || msql_column_int64(st, 0) != 20000) fail("grouped rows");
                            msql_finalize(st);
                        }
                        if (msql_exec(d.db, "COMMIT") != MSQL_OK) fail(msql_errmsg(d.db));
                        break;
                    }
                    case 4: {   // the temporary table gone
                        if (msql_exec(d.db, "DISCARD TEMP") != MSQL_OK) fail(msql_errmsg(d.db));
                        d.temp = false;
                        d.temp_rows = 0;
                        break;
                    }
                }
            }
        });
    }
    for (auto& t: threads) t.join();
    INFO((what.empty() ? std::string() : what[0]));
    CHECK(errors == 0);
    for (auto& d: dbs) {
        if (d.open) msql_finalize(d.open);
        msql_close(d.db);
    }
    CHECK(session_files(tmp.dir) == 0);
}

// T-R5: a database closed while a statement of it is read in part past
// work_mem (its rows in a spill): the statement reads on, its session's files
// go with its end.
TEST_CASE("capi: T-R5, a database closed under a spilled statement", "[capi]")
{
    TmpDir tmp("t-r5-close");
    msql_db* db{};
    REQUIRE(msql_open(nullptr, &db) == MSQL_OK);
    REQUIRE(msql_exec(db, "SET work_mem = '64kB'; CREATE TEMP TABLE t AS SELECT g AS k FROM generate_series(1, 1000) g") == MSQL_OK);
    const std::string sql = "SELECT m FROM (SELECT md5(g::text) AS m FROM generate_series(1, 40000) g) x ORDER BY m";
    msql_stmt* st{};
    REQUIRE(msql_prepare(db, sql.c_str(), sql.size(), &st, nullptr) == MSQL_OK);
    for (int i = 0; i < 10; i++) REQUIRE(msql_step(st) == MSQL_ROW);
    CHECK(session_files(tmp.dir) > 0);
    msql_close(db);
    int n = 10;
    int rc;
    while ((rc = msql_step(st)) == MSQL_ROW) n++;
    INFO(msql_stmt_errmsg(st));
    CHECK(rc == MSQL_DONE);
    CHECK(n == 40000);
    msql_finalize(st);
    CHECK(session_files(tmp.dir) == 0);
}
