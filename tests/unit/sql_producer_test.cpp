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

// SS6c (docs/session-store-design.md 7.3.2): a query read by step() runs in a
// fiber that makes its rows a batch at a time. Its rows equal those of the
// same query streamed; it is not run past what was taken (a query without
// end is read in part); SS-L8: another statement of the session drains it
// first; its writers (a sequence's, a spill's, the transaction's) are the
// session's after it in both stores.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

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
    if (!r) FAIL(text << ": " << to_string(r.error()));
}

std::string line(const Statement& st)
{
    std::string l;
    for (size_t c = 0; c < st.column_count(); c++) {
        l += (c ? "|" : "") + format(st.column(c)).value_or("NULL");
    }
    return l;
}

std::vector<std::string> stepped(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(text << ": " << to_string(st.error()));
    std::vector<std::string> r;
    while (true) {
        auto more = st->step();
        if (!more) FAIL(text << ": " << to_string(more.error()));
        if (!*more) break;
        r.push_back(line(*st));
    }
    return r;
}

std::vector<std::string> streamed(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(text << ": " << to_string(st.error()));
    std::vector<std::string> r;
    auto res = st->stream([&]() -> Expected<void> {
        r.push_back(line(*st));
        return {};
    });
    if (!res) FAIL(text << ": " << to_string(res.error()));
    return r;
}

std::string one(Database& db, const std::string& text)
{
    auto r = stepped(db, text);
    return r.size() == 1 ? r[0] : std::format("{} rows", r.size());
}

std::string temp_dir(const char* what)
{
    const char* t = std::getenv("TMPDIR");
    auto dir = std::format("{}/memoria-producer-{}-{}", t && *t ? t : "/tmp", what, ::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

}

TEST_CASE("SS6c: stepped rows equal streamed ones", "[sql][producer]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(k int, s text)");
    exec(*db, "INSERT INTO t SELECT g, repeat(md5(g::text), 1 + g % 7) FROM generate_series(1, 20000) g");
    for (const char* q: {
        "SELECT k, s FROM t ORDER BY k DESC",
        "SELECT k % 100, count(*), max(s) FROM t GROUP BY 1 ORDER BY 1",
        "SELECT DISTINCT length(s) FROM t ORDER BY 1",
        "SELECT g FROM generate_series(1, 1000) g",
        "SELECT 1 WHERE false",
        "EXPLAIN SELECT * FROM t",
        "SHOW work_mem",
    }) {
        INFO(q);
        CHECK(stepped(*db, q) == streamed(*db, q));
    }
    CHECK(stepped(*db, "SELECT k FROM t").size() == 20000);
}

TEST_CASE("SS6c: a query read in part, reset, dropped", "[sql][producer]")
{
    auto db = Database::open();
    REQUIRE(db);
    // Made at once, its rows would not end (nor fit in memory).
    auto st = db->prepare("SELECT g, md5(g::text) FROM generate_series(1, 1000000000000) g");
    REQUIRE(st);
    for (int round = 0; round < 3; round++) {
        for (int i = 1; i <= 1000; i++) {
            auto more = st->step();
            REQUIRE(more);
            REQUIRE(*more);
            REQUIRE(st->column(0).i == i);
        }
        st->reset();
    }
    REQUIRE(st->step());
    // Reset: another statement's run would drain it first (SS-L8), here for ever.
    st->reset();
    // Dropped with its producer suspended.
    {
        auto st2 = db->prepare("SELECT g FROM generate_series(1, 1000000000000) g");
        REQUIRE(st2);
        REQUIRE(st2->step());
    }
    CHECK(one(*db, "SELECT 42") == "42");
}

TEST_CASE("SS6c: an error after some rows", "[sql][producer]")
{
    auto db = Database::open();
    REQUIRE(db);
    auto st = db->prepare("SELECT 1 / (g - 3000) FROM generate_series(1, 5000) g");
    REQUIRE(st);
    int rows = 0;
    Expected<bool> more = true;
    while (true) {
        more = st->step();
        if (!more || !*more) break;
        rows++;
    }
    REQUIRE(!more);
    CHECK(sqlstate(more.error()) == "22012");
    CHECK(rows < 3000);
    CHECK(one(*db, "SELECT 1") == "1");
}

TEST_CASE("SS6c SS-L8: another statement drains the suspended one", "[sql][producer]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(k int)");
    exec(*db, "INSERT INTO t SELECT g FROM generate_series(1, 5000) g");
    auto st = db->prepare("SELECT k FROM t ORDER BY k");
    REQUIRE(st);
    int64_t sum = 0, n = 0;
    for (int i = 0; i < 10; i++) {
        auto more = st->step();
        REQUIRE(more);
        REQUIRE(*more);
        sum += st->column(0).i;
        n++;
    }
    // The insert runs after the query's rows are all made: none of its rows read.
    exec(*db, "INSERT INTO t SELECT g FROM generate_series(5001, 6000) g");
    CHECK(one(*db, "SELECT count(*) FROM t") == "6000");
    while (true) {
        auto more = st->step();
        REQUIRE(more);
        if (!*more) break;
        sum += st->column(0).i;
        n++;
    }
    CHECK(n == 5000);
    CHECK(sum == 5000 * 5001 / 2);
    CHECK(st->tag() == "SELECT 5000");
}

TEST_CASE("SS6c: the writers stay the session's", "[sql][producer]")
{
    auto dir = temp_dir("writers");
    for (bool file: {false, true}) {
        INFO((file ? "file" : "memory"));
        auto db = file ? Database::open(dir + "/db.mdb") : Database::open();
        REQUIRE(db);
        exec(*db, "CREATE TABLE d(k int)");
        exec(*db, "CREATE SEQUENCE s");
        exec(*db, "CREATE TEMP TABLE t(k int)");
        exec(*db, "BEGIN");
        exec(*db, "INSERT INTO d VALUES (1)");
        exec(*db, "INSERT INTO t VALUES (1)");
        // A sequence written and a spill made by the producer's fiber.
        exec(*db, "SET work_mem = '64kB'");
        auto st = db->prepare("SELECT DISTINCT nextval('s') % 100000, md5(g::text) FROM generate_series(1, 30000) g");
        REQUIRE(st);
        size_t rows = 0;
        while (true) {
            auto more = st->step();
            REQUIRE(more);
            if (!*more) break;
            rows++;
        }
        CHECK(rows == 30000);
        CHECK(db->spills_made() > 0);
        CHECK(db->spills_alive() == 0);
        // Savepoints where the store has them (not OLTP or SWMR: ctest's oltp.sql, swmr.sql).
        const char* kind = std::getenv("MEMORIA_SQL_STORE");
        const bool savepoints = !(kind && (std::string_view(kind) == "oltp" || std::string_view(kind) == "swmr"));
        if (savepoints) exec(*db, "SAVEPOINT p");
        exec(*db, "INSERT INTO d VALUES (2)");
        exec(*db, "INSERT INTO t VALUES (2)");
        if (savepoints) exec(*db, "RELEASE p");
        // Read in part, then a write: drained first.
        auto st2 = db->prepare("SELECT nextval('s') FROM generate_series(1, 2000)");
        REQUIRE(st2);
        REQUIRE(st2->step());
        exec(*db, "INSERT INTO t VALUES (3)");
        exec(*db, "COMMIT");
        CHECK(one(*db, "SELECT count(*) FROM d") == "2");
        CHECK(one(*db, "SELECT count(*) FROM t") == "3");
        CHECK(one(*db, "SELECT last_value FROM s") == "32000");
        REQUIRE(db->close());
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("SS6c: a cursor's rows made as FETCH takes them", "[sql][producer][cursor]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(k int)");
    exec(*db, "INSERT INTO t SELECT g FROM generate_series(1, 3000) g");
    exec(*db, "BEGIN");
    // Without end: only what FETCH reaches is made.
    exec(*db, "DECLARE c NO SCROLL CURSOR FOR SELECT g FROM generate_series(1, 1000000000000) g");
    CHECK(stepped(*db, "FETCH 3 FROM c") == std::vector<std::string>{"1", "2", "3"});
    CHECK(stepped(*db, "FETCH ABSOLUTE 1000 FROM c") == std::vector<std::string>{"1000"});
    CHECK(stepped(*db, "MOVE 100000 IN c").empty());
    CHECK(stepped(*db, "FETCH NEXT FROM c") == std::vector<std::string>{"101001"});
    CHECK(!db->exec("FETCH PRIOR FROM c"));   // 55000: NO SCROLL
    exec(*db, "ROLLBACK");
    // SS-L7: the DECLARE's snapshot; a scrollable cursor goes back.
    exec(*db, "BEGIN");
    exec(*db, "DECLARE s SCROLL CURSOR FOR SELECT k FROM t ORDER BY k");
    exec(*db, "DECLARE d CURSOR FOR SELECT count(*) FROM t");
    exec(*db, "INSERT INTO t VALUES (0)");
    CHECK(stepped(*db, "FETCH LAST FROM s") == std::vector<std::string>{"3000"});
    CHECK(stepped(*db, "FETCH ABSOLUTE 1 FROM s") == std::vector<std::string>{"1"});
    CHECK(stepped(*db, "FETCH RELATIVE 2 FROM s") == std::vector<std::string>{"3"});
    CHECK(stepped(*db, "FETCH BACKWARD 2 FROM s") == std::vector<std::string>{"2", "1"});
    CHECK(stepped(*db, "FETCH FORWARD ALL FROM d") == std::vector<std::string>{"3000"});
    CHECK(stepped(*db, "SELECT count(*) FROM t") == std::vector<std::string>{"3001"});
    exec(*db, "CLOSE s");
    exec(*db, "COMMIT");
    // WITH HOLD: drained at COMMIT, read after.
    exec(*db, "BEGIN");
    exec(*db, "DECLARE h CURSOR WITH HOLD FOR SELECT k FROM t WHERE k > 0 ORDER BY k");
    CHECK(stepped(*db, "FETCH 2 FROM h") == std::vector<std::string>{"1", "2"});
    exec(*db, "COMMIT");
    exec(*db, "DELETE FROM t");
    CHECK(stepped(*db, "MOVE FORWARD ALL IN h").empty());
    CHECK(stepped(*db, "FETCH BACKWARD 1 FROM h") == std::vector<std::string>{"3000"});
    exec(*db, "CLOSE h");
    // Its query's error at the FETCH that reaches it.
    exec(*db, "BEGIN");
    exec(*db, "DECLARE e CURSOR FOR SELECT 1 / (g - 2000) FROM generate_series(1, 3000) g");
    CHECK(stepped(*db, "FETCH 5 FROM e").size() == 5);
    auto bad = db->exec("FETCH ALL FROM e");
    REQUIRE(!bad);
    CHECK(sqlstate(bad.error()) == "22012");
    auto aborted = db->exec("FETCH 1 FROM e");
    REQUIRE(!aborted);
    CHECK(sqlstate(aborted.error()) == "25P02");
    exec(*db, "ROLLBACK");
    CHECK(stepped(*db, "SELECT count(*) FROM pg_cursors") == std::vector<std::string>{"0"});
}

// The memory probe (docs/session-store-design.md 7.3.3): MEMORIA_PRODUCER_ROWS
// rows of a query read by step(), none stored; run under /usr/bin/time -f %M,
// its peak RSS is the batch's, where it was the whole result's. Hidden.
TEST_CASE("SS6c: memory probe", "[.][producer-memory]")
{
    const char* n = std::getenv("MEMORIA_PRODUCER_ROWS");
    const int64_t rows = n ? std::atoll(n) : 10000000;
    auto db = Database::open();
    REQUIRE(db);
    auto st = db->prepare(std::format("SELECT g, md5(g::text) FROM generate_series(1, {}) g", rows));
    REQUIRE(st);
    int64_t seen = 0;
    while (st->step().value_or(false)) seen++;
    CHECK(seen == rows);
}


TEST_CASE("SS6d: a SCROLL cursor's rows past work_mem in a table", "[sql][producer][cursor]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "SET work_mem = '64kB'");
    exec(*db, "BEGIN");
    exec(*db, "DECLARE s SCROLL CURSOR FOR SELECT g, md5(g::text) FROM generate_series(1, 20000) g");
    const auto all = stepped(*db, "FETCH ALL FROM s");
    REQUIRE(all.size() == 20000);
    CHECK(all[19999] == "20000|" + one(*db, "SELECT md5('20000')"));
    CHECK(db->row_tables_alive() == 1);
    CHECK(stepped(*db, "FETCH ABSOLUTE 5 FROM s") == std::vector<std::string>{"5|" + one(*db, "SELECT md5('5')")});
    CHECK(stepped(*db, "FETCH PRIOR FROM s") == std::vector<std::string>{"4|" + one(*db, "SELECT md5('4')")});
    CHECK(stepped(*db, "FETCH RELATIVE 15000 FROM s") == std::vector<std::string>{"15004|" + one(*db, "SELECT md5('15004')")});
    auto back = stepped(*db, "FETCH BACKWARD ALL FROM s");
    REQUIRE(back.size() == 15003);
    CHECK(back.back() == all[0]);
    exec(*db, "CLOSE s");
    CHECK(db->row_tables_alive() == 0);
    exec(*db, "COMMIT");
}

TEST_CASE("SS6d: a WITH HOLD cursor drained past work_mem at COMMIT", "[sql][producer][cursor]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(k int, s text)");
    exec(*db, "INSERT INTO t SELECT g, md5(g::text) FROM generate_series(1, 20000) g");
    exec(*db, "SET work_mem = '64kB'");
    exec(*db, "BEGIN");
    exec(*db, "DECLARE h CURSOR WITH HOLD FOR SELECT k, s FROM t ORDER BY k");
    CHECK(stepped(*db, "FETCH 2 FROM h").size() == 2);
    exec(*db, "COMMIT");
    CHECK(db->row_tables_alive() >= 1);
    exec(*db, "DELETE FROM t");
    exec(*db, "SELECT count(*) FROM t");
    int64_t sum = 2 + 1;
    auto rest = stepped(*db, "FETCH ALL FROM h");
    REQUIRE(rest.size() == 19998);
    for (const auto& r: rest) sum += std::stoll(r.substr(0, r.find('|')));
    CHECK(sum == int64_t(20000) * 20001 / 2);
    CHECK(stepped(*db, "FETCH ABSOLUTE 3 FROM h") == std::vector<std::string>{"3|" + one(*db, "SELECT md5('3')")});
    exec(*db, "CLOSE h");
    CHECK(db->row_tables_alive() == 0);
}

TEST_CASE("SS6d: a query drained past work_mem (SS-L8)", "[sql][producer]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "SET work_mem = '64kB'");
    auto st = db->prepare("SELECT g, md5(g::text) FROM generate_series(1, 50000) g");
    REQUIRE(st);
    int64_t sum = 0, n = 0;
    for (int i = 0; i < 10; i++) {
        REQUIRE(*st->step());
        sum += st->column(0).i;
        n++;
    }
    exec(*db, "SELECT 1");   // drains it
    CHECK(db->row_tables_alive() == 1);
    bool md5_ok = true;
    while (true) {
        auto more = st->step();
        REQUIRE(more);
        if (!*more) break;
        sum += st->column(0).i;
        n++;
        if (n == 30000) md5_ok = format(st->column(1)).value_or("") == one(*db, "SELECT md5('30000')");
    }
    CHECK(n == 50000);
    CHECK(sum == int64_t(50000) * 50001 / 2);
    CHECK(md5_ok);
    st->reset();
    CHECK(db->row_tables_alive() == 0);
}

// The cost probe of SS6d (docs/session-store-design.md 7.3.5): a SCROLL
// cursor over MEMORIA_SCROLL_ROWS rows of (bigint, md5 text), FETCH ALL then
// 10,000 FETCH ABSOLUTE; work_mem MEMORIA_SCROLL_WORK_MEM (1GB: in memory;
// 4MB: in its table). Hidden; under perf stat -e instructions:u and
// /usr/bin/time -f %M.
TEST_CASE("SS6d: cost probe", "[.][scroll-cost]")
{
    const char* n = std::getenv("MEMORIA_SCROLL_ROWS");
    const int64_t rows = n ? std::atoll(n) : 1000000;
    const char* wm = std::getenv("MEMORIA_SCROLL_WORK_MEM");
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, std::format("SET work_mem = '{}'", wm ? wm : "4MB"));
    exec(*db, "BEGIN");
    exec(*db, std::format("DECLARE s SCROLL CURSOR FOR SELECT g, md5(g::text) FROM generate_series(1, {}) g", rows));
    CHECK(stepped(*db, "MOVE FORWARD ALL IN s").empty());
    uint64_t x = 88172645463325252ull;
    for (int i = 0; i < 10000; i++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        auto r = stepped(*db, std::format("FETCH ABSOLUTE {} FROM s", 1 + int64_t(x % uint64_t(rows))));
        REQUIRE(r.size() == 1);
    }
    exec(*db, "COMMIT");
}

// The twin of the C API's "capi: SS6e cost probe" without a reactor: the same
// loops on sql::Database in the calling thread (the path the C API took
// before SS6e). MSQL_PROBE=point or scan. Hidden.
TEST_CASE("SS6e cost probe direct", "[.][ss6e-cost]")
{
    const char* what = std::getenv("MSQL_PROBE");
    const std::string probe = what ? what : "point";
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE t(id int PRIMARY KEY, s text); "
                     "INSERT INTO t SELECT x, md5(x::text) FROM generate_series(1, 10000) x"));
    int64_t sum = 0;
    if (probe == "point") {
        auto st = db->prepare("SELECT s FROM t WHERE id = $1");
        REQUIRE(st);
        for (int i = 0; i < 100000; i++) {
            REQUIRE(st->bind(1, Value::of_int(TypeId::int8, 1 + i % 10000)));
            auto r = st->step();
            REQUIRE((r && *r));
            sum += int64_t(format(st->column(0))->size());
            st->reset();
        }
        CHECK(sum == 3200000);
    }
    else {
        auto st = db->prepare("SELECT x, md5(x::text) FROM generate_series(1, 1000000) x");
        REQUIRE(st);
        while (true) {
            auto r = st->step();
            REQUIRE(r);
            if (!*r) break;
            sum += st->column(0).i + int64_t(format(st->column(1))->size());
        }
        CHECK(sum == 500000500000 + 32000000);
    }
}

// T-R3 (docs/session-store-review.md): a cursor's query runs ahead of its
// FETCH (SS6c); its error aborted the transaction at once, so the statements
// between failed with 25P02 and no error seen, and a WITH HOLD cursor's
// COMMIT was a silent ROLLBACK. PostgreSQL's: the error at the FETCH that
// reaches it, or at the COMMIT that runs a holdable cursor's query.
TEST_CASE("SS6c T-R3: a cursor's error is given where PostgreSQL gives it", "[cursor][producer][sql]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE w(k int)");
    auto state = [&](const char* text) -> std::string {
        auto r = db->exec(text);
        return r ? "ok" : sqlstate(r.error());
    };
    // Between DECLARE and FETCH the block goes on; the FETCH fails.
    CHECK(state("BEGIN") == "ok");
    CHECK(state("DECLARE c CURSOR FOR SELECT 1 / (g - 3) FROM generate_series(1, 10) g") == "ok");
    CHECK(state("INSERT INTO w VALUES (1)") == "ok");
    CHECK(stepped(*db, "SELECT count(*) FROM w") == std::vector<std::string>{"1"});
    CHECK(state("FETCH 5 FROM c") == "22012");
    CHECK(state("INSERT INTO w VALUES (2)") == "25P02");
    CHECK(state("ROLLBACK") == "ok");
    // A cursor not read to its error: the block commits (its rows never asked).
    CHECK(state("BEGIN") == "ok");
    CHECK(state("DECLARE c CURSOR FOR SELECT 1 / (g - 3) FROM generate_series(1, 10) g") == "ok");
    CHECK(state("INSERT INTO w VALUES (3)") == "ok");
    CHECK(state("COMMIT") == "ok");
    CHECK(stepped(*db, "SELECT k FROM w") == std::vector<std::string>{"3"});
    // A WITH HOLD cursor: the COMMIT fails with its error and rolls back.
    CHECK(state("BEGIN") == "ok");
    CHECK(state("DECLARE h CURSOR WITH HOLD FOR SELECT 1 / (g - 3) FROM generate_series(1, 10) g") == "ok");
    CHECK(state("INSERT INTO w VALUES (4)") == "ok");
    CHECK(state("COMMIT") == "22012");
    CHECK(stepped(*db, "SELECT k FROM w") == std::vector<std::string>{"3"});
    CHECK(state("FETCH 1 FROM h") == "34000");
    // A query's rows read by step() in a block: the error at the step that reaches it.
    CHECK(state("BEGIN") == "ok");
    {
        auto st = db->prepare("SELECT 1 / (g - 300) FROM generate_series(1, 1000) g");
        REQUIRE(st);
        Expected<bool> more = true;
        int n = 0;
        while (more && *more) {
            more = st->step();
            n += more && *more;
        }
        CHECK(n == 299);
        REQUIRE_FALSE(more);
        CHECK(sqlstate(more.error()) == "22012");
    }
    CHECK(state("SELECT 1") == "25P02");
    CHECK(state("ROLLBACK") == "ok");
}
