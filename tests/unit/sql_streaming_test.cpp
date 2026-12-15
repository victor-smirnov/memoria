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

// A query's rows streamed (docs/sql-streaming-results.md): the laws S1-S5
// against step(), on the memory store and an OLTP store.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <cstdlib>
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
    if (!r) FAIL(to_string(r.error()));
}

std::string line_of(const Statement& st)
{
    std::string line;
    for (size_t c = 0; c < st.column_count(); c++) {
        line += (c ? "|" : "") + format(st.column(c)).value_or("NULL");
    }
    return line;
}

struct Run {
    std::vector<std::string> rows;
    std::string tag;
    std::string error;   // SQLSTATE, empty: none
};

Run by_step(Database& db, std::string_view text)
{
    Run r;
    auto st = db.prepare(text);
    REQUIRE(st);
    while (true) {
        auto more = st->step();
        if (!more) {
            r.error = to_string(more.error());
            break;
        }
        if (!*more) break;
        r.rows.push_back(line_of(*st));
    }
    r.tag = st->tag();
    return r;
}

Run by_stream(Database& db, std::string_view text)
{
    Run r;
    auto st = db.prepare(text);
    REQUIRE(st);
    auto res = st->stream([&]() -> Expected<void> {
        r.rows.push_back(line_of(*st));
        return {};
    });
    if (!res) r.error = to_string(res.error());
    r.tag = st->tag();
    return r;
}

void laws(Database& db)
{
    exec(db, "CREATE TABLE t(k int PRIMARY KEY, g int, s text, f float8)");
    exec(db, "INSERT INTO t SELECT x, x % 7, md5(x::text), x / 3.0 FROM generate_series(1, 5000) x");
    // S1, S2: the rows step() gives, in its order, the tag counting them.
    const char* queries[] = {
        "SELECT * FROM t",
        "SELECT * FROM t ORDER BY s DESC LIMIT 50",
        "SELECT g, count(*), sum(f) FROM t GROUP BY g ORDER BY g",
        "SELECT a.k, b.s FROM t a JOIN t b ON a.k = b.k + 1 WHERE a.k < 100 ORDER BY 1",
        "SELECT k FROM t WHERE false",
        "EXPLAIN SELECT * FROM t WHERE k = 3",
        "SHOW search_path",
        "VALUES (1, 'a'), (2, NULL)",
        "INSERT INTO t VALUES (100001, 1, 'x', 0.5), (100002, 2, 'y', 1.5) RETURNING k, s",
        "UPDATE t SET g = g WHERE k > 4990 RETURNING k",
        "CREATE TABLE u(a int)",
    };
    for (const char* q: queries) {
        INFO(q);
        if (std::string_view(q).starts_with("INSERT") || std::string_view(q).starts_with("UPDATE") ||
            std::string_view(q).starts_with("CREATE")) {
            // Writes: each way on its own copy of the change.
            exec(db, "BEGIN");
            const Run a = by_step(db, q);
            exec(db, "ROLLBACK");
            exec(db, "BEGIN");
            const Run b = by_stream(db, q);
            exec(db, "ROLLBACK");
            CHECK(a.rows == b.rows);
            CHECK(a.tag == b.tag);
            CHECK(a.error == b.error);
            continue;
        }
        const Run a = by_step(db, q);
        const Run b = by_stream(db, q);
        CHECK(a.error.empty());
        CHECK(a.rows == b.rows);
        CHECK(a.tag == b.tag);
        CHECK(b.error.empty());
    }

    // S4: an error after rows: those rows given, then the error; in a
    // transaction block, the block aborted.
    exec(db, "BEGIN");
    const Run e = by_stream(db, "SELECT 10 / (5 - x) FROM generate_series(1, 9) x");
    CHECK(e.rows == std::vector<std::string>{"2", "3", "5", "10"});
    CHECK(e.error.find("22012") != std::string::npos);
    CHECK(db.transaction_status() == 'E');
    exec(db, "ROLLBACK");

    // S5: a sink's error ends the run with it; the next statement runs.
    {
        auto st = db.prepare("SELECT k FROM t ORDER BY k");
        REQUIRE(st);
        int n = 0;
        auto r = st->stream([&]() -> Expected<void> {
            if (++n == 3) return make_error(ErrorCode::CLOSED, "the client is gone");
            return {};
        });
        REQUIRE_FALSE(r);
        CHECK(to_string(r.error()).find("the client is gone") != std::string::npos);
        CHECK(n == 3);
    }
    CHECK(by_stream(db, "SELECT count(*) FROM t").rows == std::vector<std::string>{"5000"});

    // After step()s, the rows left (a portal suspended, then run to its end).
    {
        auto st = db.prepare("SELECT k FROM t WHERE k <= 10 ORDER BY k");
        REQUIRE(st);
        for (int i = 0; i < 4; i++) REQUIRE(st->step().value_or(false));
        std::vector<std::string> left;
        REQUIRE(st->stream([&]() -> Expected<void> { left.push_back(line_of(*st)); return {}; }));
        CHECK(left == std::vector<std::string>{"5", "6", "7", "8", "9", "10"});
    }

    // A Suspension in the sink (a server's flush): another session of the
    // database runs a statement meanwhile, and the stream goes on with its
    // own settings (the float digits: S6).
    {
        auto other = db.session();
        exec(other, "SET extra_float_digits = -3");
        exec(db, "SET extra_float_digits = 1");
        auto st = db.prepare("SELECT f FROM t WHERE k IN (1, 2) ORDER BY k");
        REQUIRE(st);
        std::vector<std::string> got;
        REQUIRE(st->stream([&]() -> Expected<void> {
            got.push_back(line_of(*st));
            Statement::Suspension suspended;
            auto o = other.prepare("SELECT 1.0::float8 / 3");
            REQUIRE(o);
            REQUIRE(o->step().value_or(false));
            CHECK(format(o->column(0)).value_or("") == "0.333333333333");
            return {};
        }));
        CHECK(got == std::vector<std::string>{"0.3333333333333333", "0.6666666666666666"});
        exec(db, "RESET extra_float_digits");
    }
}

}

TEST_CASE("sql streaming: S1-S6 on the memory store", "[sql][streaming]")
{
    auto db = Database::open();
    REQUIRE(db);
    laws(*db);
}

TEST_CASE("sql streaming: S1-S6 on an OLTP store", "[sql][streaming]")
{
    const auto path = (std::filesystem::temp_directory_path() / ("memoria-streaming-" + std::to_string(::getpid()) + ".mdb")).string();
    std::filesystem::remove(path);
    {
        auto db = Database::open(path, StoreKind::oltp);
        REQUIRE(db);
        laws(*db);
    }
    std::filesystem::remove(path);
}

// The cost probe (docs/sql-streaming-results.md, Costs): a SELECT of
// MEMORIA_STREAM_ROWS rows read by step() or by stream() (MEMORIA_STREAM_MODE
// = step | stream | none), each value formatted as a server does. Hidden: run
// under `perf stat -e instructions:u`, the difference of two modes over the
// rows is the cost a row.
TEST_CASE("sql streaming: cost probe", "[.][streaming-cost]")
{
    const char* m = std::getenv("MEMORIA_STREAM_MODE");
    const std::string mode = m ? m : "stream";
    const char* n = std::getenv("MEMORIA_STREAM_ROWS");
    const int64_t rows = n ? std::atoll(n) : 1000000;
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(k int PRIMARY KEY, s text)");
    exec(*db, std::format("INSERT INTO t SELECT x, md5(x::text) FROM generate_series(1, {}) x", rows));
    size_t bytes = 0;
    auto take = [&](const Statement& st) {
        for (size_t c = 0; c < st.column_count(); c++) bytes += format(st.column(c)).value_or("").size();
    };
    auto st = db->prepare("SELECT k, s FROM t");
    REQUIRE(st);
    if (mode == "step") {
        while (st->step().value_or(false)) take(*st);
    }
    else if (mode == "stream") {
        REQUIRE(st->stream([&]() -> Expected<void> { take(*st); return {}; }));
    }
    std::printf("mode %s rows %lld bytes %zu\n", mode.c_str(), (long long)rows, bytes);
}
