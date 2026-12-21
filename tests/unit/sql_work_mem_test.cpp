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

// A statement's memory bounded (docs/sql-work-mem.md). W1: a SELECT's rows
// release the strings made for them; its results equal those of the same
// query run where nothing is released (CREATE TABLE AS), every operator that
// gives rows in a loop or keeps values across rows exercised with computed
// strings and long numerics. Run under ASan, a value read after its release
// fails.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(text << ": " << to_string(r.error()));
}

std::vector<std::string> rows(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(text << ": " << to_string(st.error()));
    std::vector<std::string> r;
    while (true) {
        auto more = st->step();
        if (!more) FAIL(text << ": " << to_string(more.error()));
        if (!*more) break;
        std::string line;
        for (size_t c = 0; c < st->column_count(); c++) {
            line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        }
        r.push_back(line);
    }
    return r;
}

std::vector<std::string> streamed(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(text << ": " << to_string(st.error()));
    std::vector<std::string> r;
    auto res = st->stream([&]() -> Expected<void> {
        std::string line;
        for (size_t c = 0; c < st->column_count(); c++) {
            line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        }
        r.push_back(line);
        return {};
    });
    if (!res) FAIL(text << ": " << to_string(res.error()));
    return r;
}

}

TEST_CASE("sql work_mem: W1, released strings against kept ones", "[sql][work-mem]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int PRIMARY KEY, g int, s text, n numeric)");
    exec(*db, "INSERT INTO t SELECT x, x % 13, md5(x::text) || repeat('z', x % 40), (x::numeric * 1e40) / 7 FROM generate_series(1, 3000) x");
    const char* queries[] = {
        // pass-through over a source, computed strings
        "SELECT id, upper(s) || '-' || id::text FROM t WHERE id % 3 = 0",
        // a join's probe: the left row's strings kept across its matches
        "SELECT a.k, b.id FROM (SELECT md5(id::text) || 'x' AS k, g FROM t WHERE id < 200) a JOIN t b ON b.g = a.g WHERE b.id < 300",
        "SELECT a.k, b.id FROM (SELECT md5(id::text) AS k, g FROM t WHERE id < 50) a LEFT JOIN (SELECT * FROM t WHERE id < 40) b ON b.g = a.g AND b.s > a.k",
        "SELECT a.id, b.k FROM (SELECT * FROM t WHERE id < 30) a FULL JOIN (SELECT id, upper(s) AS k FROM t WHERE id BETWEEN 20 AND 60) b ON a.id = b.id",
        // a sort over computed keys, top-N
        "SELECT reverse(s), id FROM t ORDER BY reverse(s) DESC LIMIT 50",
        "SELECT reverse(s), n * 3 FROM t ORDER BY 1",
        // aggregates keeping values: min, max, sums of long numerics, string_agg, array_agg
        "SELECT g, min(reverse(s)), max(upper(s)), sum(n * n), avg(n), stddev(n), string_agg(left(s, 3), ',' ORDER BY id DESC), array_agg(lower(s) ORDER BY s) FROM t GROUP BY g ORDER BY g",
        "SELECT count(DISTINCT left(s, 2)), max(s || 'q'), min(n + 1) FROM t",
        // a lateral's frame, apply, set-returning functions in the select list
        "SELECT t.id, l.v FROM t, LATERAL (SELECT t.s || u.s AS v FROM t u WHERE u.id BETWEEN t.id AND t.id + 2) l WHERE t.id < 100",
        "SELECT id, unnest(ARRAY[upper(s), lower(s), s || s]) FROM t WHERE id < 200",
        "SELECT id, regexp_matches(s || s, '([a-f]+)([0-9])', 'g') FROM t WHERE id < 100",
        "SELECT id, generate_series(n, n + 2) FROM t WHERE id < 100",
        "SELECT x FROM generate_series(1e40::numeric, 1e40::numeric + 500) x",
        // windows over strings
        "SELECT id, lag(upper(s)) OVER (ORDER BY id), max(reverse(s)) OVER (PARTITION BY g ORDER BY id), first_value(s || 'w') OVER (PARTITION BY g) FROM t WHERE id < 500",
        // subqueries: scalar cached and correlated, IN, EXISTS, ARRAY
        "SELECT id, (SELECT max(u.s || 'm') FROM t u WHERE u.g = t.g), (SELECT upper(min(s)) FROM t) FROM t WHERE id < 300",
        "SELECT id FROM t WHERE upper(s) IN (SELECT upper(s) FROM t WHERE id % 7 = 1) AND EXISTS (SELECT 1 FROM t u WHERE u.s > t.s || 'z')",
        "SELECT id, ARRAY(SELECT reverse(u.s) FROM t u WHERE u.id BETWEEN t.id AND t.id + 3 ORDER BY 1) FROM t WHERE id < 100",
        // set operations, DISTINCT, a recursive CTE making strings
        "SELECT upper(left(s, 2)) FROM t UNION SELECT lower(left(s, 2)) FROM t ORDER BY 1",
        "SELECT left(s, 1) || 'a' FROM t INTERSECT ALL SELECT left(s, 1) || 'a' FROM t WHERE id % 2 = 0 ORDER BY 1",
        "SELECT DISTINCT ON (g) g, upper(s) FROM t ORDER BY g, upper(s) DESC",
        "WITH RECURSIVE r(i, v) AS (SELECT 1, 'a'::text UNION ALL SELECT i + 1, v || md5(i::text) FROM r WHERE i < 60) SELECT i, length(v), right(v, 10) FROM r",
        // json
        "SELECT g, json_agg(json_build_object('s', upper(s), 'n', n) ORDER BY id) FROM t WHERE id < 200 GROUP BY g ORDER BY g",
        "SELECT id, j.* FROM t, jsonb_each_text(jsonb_build_object('a', upper(s), 'b', reverse(s))) j WHERE id < 100",
    };
    int i = 0;
    for (const char* q: queries) {
        INFO(q);
        const auto table = std::format("kept{}", i++);
        exec(*db, std::format("CREATE TABLE {} AS {}", table, q));
        const auto kept = rows(*db, std::format("SELECT * FROM {}", table));
        CHECK(rows(*db, q) == kept);
        CHECK(streamed(*db, q) == kept);
        exec(*db, std::format("DROP TABLE {}", table));
    }
}

namespace {

size_t open_fds()
{
    size_t n = 0;
    for ([[maybe_unused]] const auto& e: std::filesystem::directory_iterator("/proc/self/fd")) n++;
    return n;
}

// The rows of `q` by stream(), and whether a spill was alive while they were
// given (docs/session-store-design.md, SS6: a Vector<UBigInt> of the session
// store, no file of its own).
std::pair<std::vector<std::string>, bool> spilled_rows(Database& db, const std::string& q, size_t fds_before)
{
    auto st = db.prepare(q);
    if (!st) FAIL(q << ": " << to_string(st.error()));
    std::vector<std::string> r;
    bool spilled = false;
    auto res = st->stream([&]() -> Expected<void> {
        (void)fds_before;
        if (r.empty()) spilled = db.spills_alive() > 0;
        std::string line;
        for (size_t c = 0; c < st->column_count(); c++) {
            line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        }
        r.push_back(line);
        return {};
    });
    if (!res) FAIL(q << ": " << to_string(res.error()));
    return {r, spilled};
}

}

TEST_CASE("sql work_mem: W3, an external sort against the sort in memory", "[sql][work-mem]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int PRIMARY KEY, g int, s text, n numeric, f float8)");
    // 80,000 rows: at 64kB a run is 1024 rows (a Rows' batch is 64 KB of
    // words), 79 runs, more than MERGE_WAYS (a merge pass).
    exec(*db, "INSERT INTO t SELECT x, CASE WHEN x % 17 = 0 THEN NULL ELSE (x * 7919) % 101 END, md5((x % 5000)::text) || repeat('y', x % 50), "
              "CASE WHEN x % 3 = 0 THEN (x::numeric * 1e45) / 7 ELSE x % 23 END, CASE WHEN x % 31 = 0 THEN 'NaN'::float8 ELSE (x % 977) / 3.0 END "
              "FROM generate_series(1, 80000) x");
    const char* queries[] = {
        "SELECT id, g, s FROM t ORDER BY g, s DESC",                    // ties: stable, the input's order
        "SELECT id, g FROM t ORDER BY g NULLS FIRST",
        "SELECT id, n, f FROM t ORDER BY f DESC NULLS LAST, n",
        "SELECT id, upper(s) FROM t ORDER BY upper(s), id DESC",       // a computed key
        "SELECT s, count(*) FROM t GROUP BY s ORDER BY 2 DESC, 1",
        "SELECT id, s FROM t ORDER BY s LIMIT 20000 OFFSET 10",        // a bound that does not fit
        "SELECT id FROM t ORDER BY g DESC, id LIMIT 5",                // one that does
        "SELECT a.id, b.s FROM t a JOIN t b ON b.id = a.id + 1 WHERE a.id < 30000 ORDER BY b.s, a.id",
    };
    for (const char* q: queries) {
        INFO(q);
        exec(*db, "SET work_mem = '1GB'");
        const auto fds = open_fds();
        const auto [whole, spilled_whole] = spilled_rows(*db, q, fds);
        CHECK_FALSE(spilled_whole);
        exec(*db, "SET work_mem = '64kB'");
        const auto [ext, spilled] = spilled_rows(*db, q, fds);
        CHECK(ext == whole);
        CHECK(rows(*db, q) == whole);
        CHECK(db->spills_alive() == 0);   // W-L4: the files closed
        if (!std::string_view(q).ends_with("LIMIT 5")) CHECK(spilled);
    }
    // An error and a stop mid-merge close the files too.
    {
        exec(*db, "SET work_mem = '64kB'");
        const auto fds = open_fds();
        auto st = db->prepare("SELECT id, 1 / (id - 79990) FROM t ORDER BY s");
        REQUIRE(st);
        int n = 0;
        auto r = st->stream([&]() -> Expected<void> { n++; return {}; });
        CHECK_FALSE(r);
        CHECK(db->spills_alive() == 0);
        auto st2 = db->prepare("SELECT id FROM t ORDER BY s DESC");
        REQUIRE(st2);
        auto r2 = st2->stream([&]() -> Expected<void> {
            if (++n > 100) return make_error(ErrorCode::CLOSED, "enough");
            return {};
        });
        CHECK_FALSE(r2);
        CHECK(db->spills_alive() == 0);
    }
    exec(*db, "RESET work_mem");
}

TEST_CASE("sql work_mem: W4, a hash aggregate's partitions against the aggregate in memory", "[sql][work-mem]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int PRIMARY KEY, g int, s text, n numeric, f float8, b boolean)");
    exec(*db, "INSERT INTO t SELECT x, CASE WHEN x % 19 = 0 THEN NULL ELSE (x * 7919) % 30011 END, md5((x % 9000)::text), "
              "CASE WHEN x % 3 = 0 THEN (x::numeric * 1e45) / 7 ELSE x % 23 END, (x % 977) / 3.0, x % 5 <> 0 "
              "FROM generate_series(1, 80000) x");
    const char* queries[] = {
        "SELECT g, count(*), sum(n), min(s), max(upper(s)), avg(f), bool_and(b) FROM t GROUP BY g",
        "SELECT s, count(DISTINCT g), string_agg(id::text, ',' ORDER BY id DESC), array_agg(DISTINCT g % 7 ORDER BY g % 7) FROM t GROUP BY s",
        "SELECT g % 2000, left(s, 3), sum(f) FILTER (WHERE b), json_agg(id ORDER BY id) FROM t GROUP BY 1, 2",
        "SELECT g, stddev(n), variance(f), max(n) FROM t GROUP BY g HAVING count(*) > 1",
        "SELECT DISTINCT s FROM t",
        "SELECT x % 50000, count(*) FROM (SELECT id * 3 AS x FROM t) q GROUP BY 1",
    };
    for (const char* q: queries) {
        INFO(q);
        exec(*db, "SET work_mem = '1GB'");
        const auto fds = open_fds();
        auto [whole, spilled_whole] = spilled_rows(*db, q, fds);
        CHECK_FALSE(spilled_whole);
        exec(*db, "SET work_mem = '64kB'");
        auto [part, spilled] = spilled_rows(*db, q, fds);
        CHECK(db->spills_alive() == 0);
        // No order without ORDER BY: the rows as a multiset.
        std::sort(whole.begin(), whole.end());
        std::sort(part.begin(), part.end());
        CHECK(part == whole);
        if (!std::string_view(q).starts_with("SELECT DISTINCT")) CHECK(spilled);
    }
    exec(*db, "RESET work_mem");
}

TEST_CASE("sql work_mem: SS4, DISTINCT and set operations' partitions against the sets in memory", "[sql][work-mem]")
{
    // docs/session-store-design.md, SS4: past work_mem a row of a new key goes
    // to a partition, each made distinct after; DISTINCT ON over its ORDER BY
    // keeps the last key only; INTERSECT and EXCEPT partition both sides.
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int PRIMARY KEY, g int, s text, n numeric)");
    exec(*db, "INSERT INTO t SELECT x, CASE WHEN x % 19 = 0 THEN NULL ELSE (x * 7919) % 30011 END, md5((x % 9000)::text), "
              "CASE WHEN x % 3 = 0 THEN (x::numeric * 1e45) / 7 ELSE x % 23 END FROM generate_series(1, 80000) x");
    struct Q {
        const char* text;
        bool ordered;   // its rows compared in order
        bool spills;
    };
    const Q queries[] = {
        {"SELECT DISTINCT s FROM t", false, true},
        {"SELECT DISTINCT g, n FROM t", false, true},
        {"SELECT DISTINCT ON (g) g, id FROM t", false, true},
        {"SELECT DISTINCT ON (g) g, id, s FROM t ORDER BY g, id DESC", true, true},   // the sort spills
        {"SELECT s FROM t UNION SELECT md5(id::text) FROM t WHERE id % 4 = 0", false, true},
        {"SELECT g FROM t UNION SELECT g + 1 FROM t ORDER BY 1", true, true},
        {"SELECT DISTINCT s FROM t LIMIT 10", false, false},
        // SS4b: the right side past work_mem; EXCEPT's emitted rows past it.
        {"SELECT s, g FROM t INTERSECT SELECT s, g FROM t WHERE id % 3 = 0", false, true},
        {"SELECT s FROM t INTERSECT ALL SELECT md5((id % 7000)::text) FROM t", false, true},
        {"SELECT g, n FROM t EXCEPT SELECT g, n FROM t WHERE id % 5 = 0", false, true},
        {"SELECT s FROM t EXCEPT ALL SELECT md5((id % 4000)::text) FROM t WHERE id < 60000", false, true},
        {"SELECT id, s FROM t EXCEPT SELECT 1, 'x'", false, true},   // a small right side, many rows emitted
    };
    for (const auto& q: queries) {
        INFO(q.text);
        exec(*db, "SET work_mem = '1GB'");
        const auto fds = open_fds();
        auto [whole, spilled_whole] = spilled_rows(*db, q.text, fds);
        CHECK_FALSE(spilled_whole);
        exec(*db, "SET work_mem = '64kB'");
        // Spilled: a partition's file open by the last rows (the rows in memory come first).
        auto st = db->prepare(q.text);
        REQUIRE(st);
        std::vector<std::string> part;
        bool spilled = false;
        REQUIRE(st->stream([&]() -> Expected<void> {
            if (part.size() % 2000 == 0) spilled = spilled || db->spills_alive() > 0;
            std::string line;
            for (size_t c = 0; c < st->column_count(); c++) line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
            part.push_back(line);
            return {};
        }));
        CHECK(db->spills_alive() == 0);
        if (!q.ordered) {
            std::sort(whole.begin(), whole.end());
            std::sort(part.begin(), part.end());
        }
        if (std::string_view(q.text).ends_with("LIMIT 10")) CHECK(part.size() == 10);
        else CHECK(part == whole);
        CHECK(spilled == q.spills);
    }
    exec(*db, "RESET work_mem");
}

TEST_CASE("sql work_mem: SS4c, a window node's partitions against the window in memory", "[sql][work-mem]")
{
    // docs/session-store-design.md, SS4c: past work_mem, with PARTITION BY keys
    // common to the functions, the input goes to files by those keys' hash.
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int PRIMARY KEY, g int, s text, n numeric)");
    exec(*db, "INSERT INTO t SELECT x, CASE WHEN x % 19 = 0 THEN NULL ELSE x % 3001 END, md5((x % 9000)::text), "
              "CASE WHEN x % 3 = 0 THEN (x::numeric * 1e45) / 7 ELSE x % 23 END FROM generate_series(1, 60000) x");
    struct Q {
        const char* text;
        bool spills;
    };
    const Q queries[] = {
        {"SELECT id, g, row_number() OVER (PARTITION BY g ORDER BY id), sum(n) OVER (PARTITION BY g) FROM t", true},
        {"SELECT id, rank() OVER (PARTITION BY g, s ORDER BY n), lag(s) OVER (PARTITION BY s, g ORDER BY id), "
         "count(*) OVER (PARTITION BY g ORDER BY id ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) FROM t", true},
        {"SELECT id, s, first_value(id) OVER (PARTITION BY s ORDER BY id DESC), max(n) OVER (PARTITION BY s), avg(g) OVER (PARTITION BY s) FROM t", true},
        // No common key: SS4g's chain of sorts.
        {"SELECT id, row_number() OVER (ORDER BY id), sum(g) OVER (PARTITION BY g) FROM t", true},
    };
    for (const auto& q: queries) {
        INFO(q.text);
        exec(*db, "SET work_mem = '1GB'");
        const auto fds = open_fds();
        auto [whole, spilled_whole] = spilled_rows(*db, q.text, fds);
        CHECK_FALSE(spilled_whole);
        exec(*db, "SET work_mem = '64kB'");
        auto [part, spilled] = spilled_rows(*db, q.text, fds);
        CHECK(db->spills_alive() == 0);
        std::sort(whole.begin(), whole.end());
        std::sort(part.begin(), part.end());
        CHECK(part == whole);
        CHECK(spilled == q.spills);
    }
    exec(*db, "RESET work_mem");
    // A window's max of long numerics, one partition after another: each row
    // its own copy (own() kept only strings: a view of the state's buffer,
    // freed at the next partition; garbage, an OOM).
    CHECK(rows(*db, "SELECT count(*) FROM (SELECT s, max(n) OVER (PARTITION BY s) AS m FROM t) a "
                    "JOIN (SELECT s, max(n) AS m FROM t GROUP BY s) b USING (s) WHERE a.m IS DISTINCT FROM b.m")
          == std::vector<std::string>{"0"});
}

TEST_CASE("sql work_mem: W5, a hash join's batches against the join in memory", "[sql][work-mem]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE a(id int PRIMARY KEY, k int, s text)");
    exec(*db, "CREATE TABLE b(id int PRIMARY KEY, k int, s text)");
    exec(*db, "INSERT INTO a SELECT x, CASE WHEN x % 23 = 0 THEN NULL ELSE x % 40000 END, md5(x::text) FROM generate_series(1, 30000) x");
    // b: 60,000 rows, NULL keys, a skewed key (7: a twentieth of the rows, more than a batch holds)
    exec(*db, "INSERT INTO b SELECT x, CASE WHEN x % 29 = 0 THEN NULL WHEN x % 20 = 0 THEN 7 ELSE (x * 7) % 45000 END, md5((x * 3)::text) FROM generate_series(1, 60000) x");
    const char* queries[] = {
        "SELECT a.id, b.id FROM a JOIN b ON a.k = b.k",
        "SELECT a.id, b.s FROM a LEFT JOIN b ON a.k = b.k",
        "SELECT a.s, b.id FROM a RIGHT JOIN b ON a.k = b.k",
        "SELECT a.id, b.id FROM a FULL JOIN b ON a.k = b.k",
        "SELECT a.id, b.id FROM a FULL JOIN b ON a.k = b.k AND a.s < b.s",
        "SELECT a.id, b.id FROM a JOIN b ON a.k + 1 = b.k - 1 AND left(a.s, 1) = left(b.s, 1)",
        "SELECT a.id, b.id FROM a LEFT JOIN b ON upper(a.s) = upper(b.s)",
        "SELECT count(*), count(b.id), count(a.id) FROM a FULL JOIN b ON a.k = b.k",
    };
    for (const char* q: queries) {
        INFO(q);
        exec(*db, "SET work_mem = '1GB'");
        const auto fds = open_fds();
        auto [whole, spilled_whole] = spilled_rows(*db, q, fds);
        CHECK_FALSE(spilled_whole);
        exec(*db, "SET work_mem = '64kB'");
        auto [batched, spilled] = spilled_rows(*db, q, fds);
        CHECK(db->spills_alive() == 0);
        std::sort(whole.begin(), whole.end());
        std::sort(batched.begin(), batched.end());
        CHECK(batched.size() == whole.size());
        CHECK(batched == whole);
        if (!std::string_view(q).starts_with("SELECT count")) CHECK(spilled);
    }
    exec(*db, "RESET work_mem");
}

TEST_CASE("sql work_mem: SS4d, a block nested loop against the nested loop in memory", "[sql][work-mem]")
{
    // docs/session-store-design.md 5.3, SS4d: a join without hash keys past
    // work_mem keeps its inner side in a spill, the outer rows in blocks.
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE a(id int PRIMARY KEY, k int, s text)");
    exec(*db, "CREATE TABLE b(id int PRIMARY KEY, k int, s text)");
    exec(*db, "INSERT INTO a SELECT x, CASE WHEN x % 23 = 0 THEN NULL ELSE x * 20 END, md5(x::text) FROM generate_series(1, 300) x");
    exec(*db, "INSERT INTO b SELECT x, CASE WHEN x % 29 = 0 THEN NULL ELSE (x * 7) % 6100 END, md5((x * 3)::text) FROM generate_series(1, 6000) x");
    struct Q {
        const char* text;
        bool spills;
    };
    const Q queries[] = {
        {"SELECT a.id, b.id FROM a JOIN b ON a.k > b.k AND a.k < b.k + 40", true},
        {"SELECT a.id, b.s FROM a LEFT JOIN b ON a.k BETWEEN b.k AND b.k + 3", true},
        {"SELECT a.s, b.id FROM a RIGHT JOIN b ON a.k < b.k AND a.k + 5 > b.k", true},
        {"SELECT a.id, b.id FROM a FULL JOIN b ON a.k <= b.k AND a.k + 2 >= b.k AND a.s < b.s", true},
        {"SELECT a.id, b.id FROM a CROSS JOIN b WHERE a.id = 7 AND b.id % 100 = 3", true},
        {"SELECT count(*), count(a.id), count(b.id) FROM a FULL JOIN b ON a.k <> b.k", false},
    };
    for (const auto& q: queries) {
        INFO(q.text);
        exec(*db, "SET work_mem = '1GB'");
        const auto fds = open_fds();
        auto [whole, spilled_whole] = spilled_rows(*db, q.text, fds);
        CHECK_FALSE(spilled_whole);
        exec(*db, "SET work_mem = '64kB'");
        auto [part, spilled] = spilled_rows(*db, q.text, fds);
        CHECK(db->spills_alive() == 0);
        std::sort(whole.begin(), whole.end());
        std::sort(part.begin(), part.end());
        CHECK(part.size() == whole.size());
        CHECK(part == whole);
        if (q.spills) CHECK(spilled);
    }
    // A LIMIT stops the loop inside a block's pass.
    exec(*db, "SET work_mem = '64kB'");
    CHECK(rows(*db, "SELECT count(*) FROM (SELECT a.id FROM a JOIN b ON a.k > b.k LIMIT 1000) q") == std::vector<std::string>{"1000"});
    CHECK(db->spills_alive() == 0);
    exec(*db, "RESET work_mem");
}

TEST_CASE("sql work_mem: SS4f, ordered aggregates' external sorts against the sorts in memory", "[sql][work-mem]")
{
    // docs/session-store-design.md 5.3, SS4f: an ordered aggregate's rows
    // through an external sort, runs in a spill past its share of work_mem.
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int PRIMARY KEY, g int, s text, n numeric)");
    exec(*db, "INSERT INTO t SELECT x, CASE WHEN x % 19 = 0 THEN NULL ELSE x % 7 END, "
              "CASE WHEN x % 31 = 0 THEN NULL ELSE md5((x % 9000)::text) END, "
              "CASE WHEN x % 3 = 0 THEN (x::numeric * 1e45) / 7 WHEN x % 11 = 0 THEN NULL ELSE x % 23 END "
              "FROM generate_series(1, 40000) x");
    const char* queries[] = {
        "SELECT g, string_agg(s, ',' ORDER BY s DESC NULLS FIRST, id) FROM t GROUP BY g",
        "SELECT md5(string_agg(s, ',' ORDER BY n NULLS FIRST, id DESC)) FROM t",
        "SELECT md5(array_agg(id ORDER BY n DESC NULLS LAST, s, id)::text), count(*) FROM t",
        "SELECT g, md5(json_agg(s ORDER BY id DESC)::text), md5(string_agg(DISTINCT s, ';' ORDER BY s)) FROM t GROUP BY g",
        "SELECT id % 3000, array_agg(n ORDER BY s, id) FROM t GROUP BY 1",
        "SELECT md5(jsonb_object_agg(id, s ORDER BY s, id)::text) FROM t",
    };
    for (const char* q: queries) {
        INFO(q);
        exec(*db, "SET work_mem = '1GB'");
        const auto fds = open_fds();
        const uint64_t made0 = db->spills_made();
        auto [whole, spilled_whole] = spilled_rows(*db, q, fds);
        CHECK(db->spills_made() == made0);
        exec(*db, "SET work_mem = '64kB'");
        const uint64_t made1 = db->spills_made();
        auto [part, spilled] = spilled_rows(*db, q, fds);
        CHECK(db->spills_made() > made1);
        CHECK(db->spills_alive() == 0);
        std::sort(whole.begin(), whole.end());
        std::sort(part.begin(), part.end());
        CHECK(part == whole);
    }
    exec(*db, "RESET work_mem");
}

TEST_CASE("sql work_mem: SS4f an aggregate value past 1 GB", "[sql][work-mem]")
{
    // PostgreSQL's MaxAllocSize bounds a value: string_agg's (Q-R8), array_agg's and json_agg's (SS4f).
    auto db = Database::open();
    REQUIRE(db);
    for (const char* q: {"SELECT length(array_agg(repeat('x', 1000000))::text) FROM generate_series(1, 1100)",
                         "SELECT length(json_agg(repeat('x', 1000000))::text) FROM generate_series(1, 1100)"}) {
        INFO(q);
        auto st = db->prepare(q);
        REQUIRE(st);
        auto r = st->step();
        REQUIRE_FALSE(r);
        CHECK(to_string(r.error()).find("larger than 1 GB") != std::string::npos);
    }
}

TEST_CASE("sql work_mem: SS4e, subquery caches and IN sets against those in memory", "[sql][work-mem]")
{
    // docs/session-store-design.md 5.3, SS4e: a correlated subquery's cache
    // emptied past work_mem; an IN set past it in a spill sorted by hash.
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int PRIMARY KEY, g int, s text, n numeric)");
    exec(*db, "INSERT INTO t SELECT x, CASE WHEN x % 19 = 0 THEN NULL ELSE x % 5000 END, "
              "CASE WHEN x % 31 = 0 THEN NULL ELSE md5((x % 9000)::text) END, "
              "CASE WHEN x % 3 = 0 THEN (x::numeric * 1e45) / 7 ELSE x % 23 END FROM generate_series(1, 30000) x");
    exec(*db, "CREATE TABLE u AS SELECT id, g % 1000 AS g, s FROM t WHERE id <= 2000");
    struct Q {
        const char* text;
        bool spills;   // an IN set's spill
    };
    const Q queries[] = {
        // Correlated over u (2,000 rows): 1,000 keys and more, past 64kB of results.
        {"SELECT id, (SELECT max(s) || min(s) FROM u WHERE u.g = t.g % 1000) FROM t WHERE id % 10 = 0", false},
        {"SELECT id FROM t WHERE id < 4000 AND EXISTS (SELECT 1 FROM u WHERE u.g = t.id % 1500 AND u.id % 3 = 0)", false},
        {"SELECT id, ARRAY(SELECT u.s FROM u WHERE u.g = t.g % 1000 ORDER BY u.id) FROM t WHERE id < 3000", false},
        // IN sets past work_mem.
        {"SELECT id FROM t WHERE s IN (SELECT md5(x::text) FROM generate_series(1, 20000) x)", true},
        {"SELECT id FROM t WHERE s NOT IN (SELECT md5(x::text) FROM generate_series(1, 20000) x WHERE x % 7 <> 0)", true},
        {"SELECT id FROM t WHERE s NOT IN (SELECT CASE WHEN x = 5 THEN NULL ELSE md5(x::text) END FROM generate_series(1, 20000) x)", true},
        {"SELECT id FROM t WHERE (g, s) IN (SELECT x % 5000, md5((x % 9000)::text) FROM generate_series(1, 30000, 2) x)", true},
        {"SELECT id FROM t WHERE (g, s) NOT IN (SELECT CASE WHEN x = 3 THEN NULL ELSE x % 5000 END, md5((x % 9000)::text) "
         "FROM generate_series(1, 30000, 2) x)", true},
        {"SELECT id FROM t WHERE n = ANY (SELECT (x::numeric * 1e45) / 7 FROM generate_series(1, 30000, 6) x)", true},
        {"SELECT id FROM t WHERE s > ALL (SELECT md5(x::text) FROM generate_series(1, 20000) x)", true},
        {"SELECT id, s IN (SELECT md5((x * 2)::text) FROM generate_series(1, 20000) x) FROM t WHERE id % 5 = 0", true},
    };
    for (const auto& q: queries) {
        INFO(q.text);
        exec(*db, "SET work_mem = '1GB'");
        const auto fds = open_fds();
        const uint64_t made0 = db->spills_made();
        auto [whole, spilled_whole] = spilled_rows(*db, q.text, fds);
        CHECK(db->spills_made() == made0);
        exec(*db, "SET work_mem = '64kB'");
        const uint64_t made1 = db->spills_made();
        auto [part, spilled] = spilled_rows(*db, q.text, fds);
        CHECK((db->spills_made() > made1) == q.spills);
        CHECK(db->spills_alive() == 0);
        std::sort(whole.begin(), whole.end());
        std::sort(part.begin(), part.end());
        CHECK(part.size() == whole.size());
        CHECK(part == whole);
    }
    exec(*db, "RESET work_mem");
}

TEST_CASE("sql work_mem: SS4g, windows without a common key against the window in memory", "[sql][work-mem]")
{
    // docs/session-store-design.md 5.3, SS4g: past the budget each function's
    // rows through an external sort by its keys, its values appended; the
    // functions that need rows after a row keep only its partition.
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int PRIMARY KEY, g int, s text, n numeric)");
    exec(*db, "INSERT INTO t SELECT x, CASE WHEN x % 19 = 0 THEN NULL ELSE x % 3001 END, "
              "CASE WHEN x % 31 = 0 THEN NULL ELSE md5((x % 9000)::text) END, "
              "CASE WHEN x % 3 = 0 THEN (x::numeric * 1e45) / 7 WHEN x % 11 = 0 THEN NULL ELSE x % 23 END "
              "FROM generate_series(1, 60000) x");
    struct Q {
        const char* text;
        bool ordered;
    };
    const Q queries[] = {
        {"SELECT id, row_number() OVER (ORDER BY s, id), row_number() OVER () > 0, rank() OVER (ORDER BY g NULLS FIRST), "
         "dense_rank() OVER (ORDER BY s DESC) FROM t", false},
        {"SELECT id, lag(s, 2, 'x') OVER (ORDER BY id DESC), lag(n) OVER (PARTITION BY g % 5 ORDER BY id), "
         "lag(id, 1500) OVER (ORDER BY id), lag(id, 70000, -1) OVER (ORDER BY id), lag(id, 0) OVER (ORDER BY n, id) FROM t", false},
        {"SELECT id, sum(n) OVER (ORDER BY g), count(*) OVER (ORDER BY s ROWS UNBOUNDED PRECEDING) - row_number() OVER (ORDER BY s), "
         "avg(id) OVER (PARTITION BY s ORDER BY g RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW), "
         "max(s) OVER (ORDER BY id), count(*) OVER (ORDER BY g % 3) FROM t", false},
        {"SELECT id, ntile(7) OVER (ORDER BY n, id), percent_rank() OVER (PARTITION BY g ORDER BY id), cume_dist() OVER (ORDER BY g), "
         "first_value(s) OVER (PARTITION BY s ORDER BY id), last_value(id) OVER (ORDER BY g, id ROWS BETWEEN 2 PRECEDING AND 2 FOLLOWING), "
         "lead(id) OVER (ORDER BY id) FROM t", false},
        {"SELECT id, sum(g) OVER (ORDER BY id), rank() OVER (PARTITION BY s ORDER BY n) FROM t ORDER BY 2 DESC, 1", true},
    };
    for (const auto& q: queries) {
        INFO(q.text);
        exec(*db, "SET work_mem = '1GB'");
        const auto fds = open_fds();
        const uint64_t made0 = db->spills_made();
        auto [whole, spilled_whole] = spilled_rows(*db, q.text, fds);
        CHECK(db->spills_made() == made0);
        exec(*db, "SET work_mem = '64kB'");
        const uint64_t made1 = db->spills_made();
        auto [part, spilled] = spilled_rows(*db, q.text, fds);
        CHECK(db->spills_made() > made1);
        CHECK(db->spills_alive() == 0);
        if (!q.ordered) {
            std::sort(whole.begin(), whole.end());
            std::sort(part.begin(), part.end());
        }
        CHECK(part.size() == whole.size());
        CHECK(part == whole);
    }
    // A LIMIT stops the chain inside a sort's merge.
    exec(*db, "SET work_mem = '64kB'");
    CHECK(rows(*db, "SELECT count(*) FROM (SELECT row_number() OVER (ORDER BY s), rank() OVER (ORDER BY id) FROM t LIMIT 5) q")
          == std::vector<std::string>{"5"});
    CHECK(db->spills_alive() == 0);
    exec(*db, "RESET work_mem");
}

// X-R1 (docs/system-review.md): every column type through a spilled sort, a
// partitioned aggregate and batched join, against the same in memory.
TEST_CASE("sql work_mem: X-R1, every type spilled", "[sql][work-mem]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int PRIMARY KEY, i2 smallint, i8 bigint, f4 real, f8 float8, n numeric, s varchar(40), c char(6), "
              "by bytea, b boolean, d date, ts timestamp, tz timestamptz, iv interval, u oid, j jsonb, arr int[], ta text[])");
    exec(*db, "INSERT INTO t SELECT x, (x % 300)::smallint, x::bigint * 1000003 % 77777, (x % 101) / 7.0, "
              "CASE x % 13 WHEN 0 THEN 'NaN' WHEN 1 THEN '-0' WHEN 2 THEN 'Infinity' WHEN 3 THEN '-Infinity' WHEN 4 THEN '0' ELSE (x % 97) / 3.0 END, "
              "CASE x % 11 WHEN 0 THEN 'NaN'::numeric WHEN 1 THEN 'Infinity'::numeric WHEN 2 THEN -((x::numeric * 1e50) / 7) ELSE (x % 89)::numeric / 4 END, "
              "md5((x % 700)::text), CASE WHEN x % 3 = 0 THEN 'ab' ELSE left(md5(x::text), (x % 5) + 1) END, "
              "decode(md5((x % 500)::text), 'hex'), x % 2 = 0, date '2000-01-01' + (x % 1000), timestamp '2020-01-01' + (x % 777) * interval '37 minutes', "
              "timestamptz '2020-01-01 00:00+00' + (x % 555) * interval '1 hour', (x % 50) * interval '1 day 2 hours' + (x % 7) * interval '1 month', "
              "((x % 400) * 7)::oid, jsonb_build_object('k', x % 60, 'v', ARRAY[x % 3, x % 5]), ARRAY[x % 9, NULLIF(x % 4, 0), x % 2], "
              "ARRAY[left(md5(x::text), 2), NULL] "
              "FROM generate_series(1, 20000) x");
    // Some NULLs in every column.
    exec(*db, "UPDATE t SET i2 = NULL, i8 = NULL, f4 = NULL, f8 = NULL, n = NULL, s = NULL, c = NULL, by = NULL, b = NULL, d = NULL, ts = NULL, "
              "tz = NULL, iv = NULL, u = NULL, j = NULL, arr = NULL, ta = NULL WHERE id % 37 = 0");
    const char* cols[] = {"i2", "i8", "f4", "f8", "n", "s", "c", "by", "b", "d", "ts", "tz", "iv", "u", "j", "arr", "ta"};
    auto both = [&](const std::string& q, bool ordered) {
        INFO(q);
        exec(*db, "SET work_mem = '1GB'");
        auto whole = rows(*db, q);
        exec(*db, "SET work_mem = '64kB'");
        auto small = rows(*db, q);
        if (!ordered) {
            std::sort(whole.begin(), whole.end());
            std::sort(small.begin(), small.end());
        }
        CHECK(small.size() == whole.size());
        CHECK(small == whole);
    };
    for (const char* c: cols) {
        both(std::format("SELECT id, {0} FROM t ORDER BY {0}, id DESC", c), true);
        both(std::format("SELECT id, {0} FROM t ORDER BY {0} DESC NULLS LAST", c), true);
        both(std::format("SELECT {0}, count(*), min(id) FROM t GROUP BY {0}", c), false);
        both(std::format("SELECT a.id, b.id FROM t a JOIN t b ON a.{0} = b.{0} WHERE a.id % 50 = 0", c), false);
    }
    exec(*db, "RESET work_mem");
}

// X-R1: a temporary file that cannot be made: the error names the directory
// and what decides it.
TEST_CASE("sql work_mem: X-R1, the temporary directory's error", "[sql][work-mem]")
{
    auto db = Database::open();
    REQUIRE(db);
    const char* old = std::getenv("TMPDIR");
    const std::string saved = old ? old : "";
    ::setenv("TMPDIR", "/nonexistent-memoria-dir", 1);
    exec(*db, "SET work_mem = '64kB'");
    auto r = db->exec("SELECT count(*) FROM (SELECT x FROM generate_series(1, 100000) x ORDER BY md5(x::text)) s");
    if (old) ::setenv("TMPDIR", saved.c_str(), 1);
    else ::unsetenv("TMPDIR");
    REQUIRE_FALSE(r);
    const auto text = to_string(r.error());
    CHECK(text.find("could not create the session's store in \"/nonexistent-memoria-dir\"") != std::string::npos);
    CHECK(sqlstate(r.error()) == "58030");
    CHECK(sql_message(r.error()).find("No such file or directory") != std::string::npos);
    // The session goes on.
    CHECK(rows(*db, "SELECT 1") == std::vector<std::string>{"1"});
}

// X-R7: a store's error without an SQL state gets its code's PostgreSQL class
// (a full disk at a commit was XX000), its context kept.
TEST_CASE("X-R7, a store's error's SQL state", "[sql][work-mem]")
{
    auto full = make_io_error(ENOSPC, "file:{}: can't grow", "x.mdb");
    CHECK(sqlstate(full.error()) == "53100");
    auto wrapped = with_context(std::move(full.error()), "Snapshot {} failed", 1);
    CHECK(sqlstate(wrapped.error()) == "53100");
    CHECK(sqlstate(make_io_error(EFBIG, "file:{}: can't grow", "x.mdb").error()) == "58030");
    CHECK(sqlstate(make_error(ErrorCode::CORRUPT_DATA, "a block's checksum").error()) == "XX001");
    CHECK(sqlstate(make_error(ErrorCode::INTERNAL, "a bug").error()) == "XX000");
}

TEST_CASE("sql work_mem: SS6d, a recursive CTE's iterations against the iterations in memory", "[sql][work-mem]")
{
    // docs/session-store-design.md 7.3.6: an iteration's rows past work_mem in
    // a spill, read by the next; UNION's seen rows stay in memory.
    auto db = Database::open();
    REQUIRE(db);
    const char* queries[] = {
        "WITH RECURSIVE r(n, s) AS (SELECT g, md5(g::text) FROM generate_series(1, 20000) g "
        "UNION ALL SELECT n + 20000, md5(s) FROM r WHERE n <= 100000) SELECT n, s FROM r",
        "WITH RECURSIVE r(n, s) AS (SELECT g, md5(g::text) FROM generate_series(1, 20000) g "
        "UNION SELECT (n * 7) % 60000, left(s, 2) FROM r WHERE n < 50000) SELECT n, s FROM r",
        "WITH RECURSIVE r(n, s) AS (SELECT 1, md5('1') UNION ALL SELECT n + 1, md5(s) FROM r WHERE n < 30000) "
        "SELECT count(*), max(s), sum(n) FROM r",
    };
    for (const char* q: queries) {
        INFO(q);
        exec(*db, "SET work_mem = '1GB'");
        const uint64_t before = db->spills_made();
        auto whole = rows(*db, q);
        CHECK(db->spills_made() == before);
        exec(*db, "SET work_mem = '64kB'");
        auto part = rows(*db, q);
        CHECK(db->spills_alive() == 0);
        std::sort(whole.begin(), whole.end());
        std::sort(part.begin(), part.end());
        CHECK(part == whole);
        // The third's iterations are a row each: nothing to spill.
        if (!std::string_view(q).contains("n < 30000")) CHECK(db->spills_made() > before);
    }
    exec(*db, "RESET work_mem");
}

// The cost probe of SS6d's recursive CTE (docs/session-store-design.md
// 7.3.6): iterations of 200,000 rows of (bigint, md5 text), 1M rows in all,
// at work_mem MEMORIA_RECURSIVE_WORK_MEM (1GB: in memory; 4MB: spilled).
// Hidden; under perf stat -e instructions:u and /usr/bin/time -f %M.
TEST_CASE("sql work_mem: SS6d recursive cost probe", "[.][recursive-cost]")
{
    const char* wm = std::getenv("MEMORIA_RECURSIVE_WORK_MEM");
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, std::format("SET work_mem = '{}'", wm ? wm : "4MB"));
    auto r = rows(*db, "WITH RECURSIVE r(n, s) AS (SELECT g, md5(g::text) FROM generate_series(1, 200000) g "
                       "UNION ALL SELECT n + 200000, md5(s) FROM r WHERE n <= 800000) SELECT count(*), max(s) FROM r");
    REQUIRE(r.size() == 1);
    CHECK(r[0].starts_with("1000000|"));
}

// T-R3 (docs/session-store-review.md): a spill its store cannot take (a full
// disk: here the file size limit, SIGXFSZ ignored, so the store's growth
// fails with EFBIG). The error is in the user's terms; the store, whose
// writer then can only be rolled back, is retired, and the next spill of the
// session goes to a new one (it failed for good before).
TEST_CASE("sql work_mem: T-R3, a spill on a full disk", "[sql][work-mem]")
{
    const char* t = std::getenv("TMPDIR");
    const std::string dir = std::format("{}/memoria-t-r3-{}", t && *t ? t : "/tmp", ::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string saved = t ? t : "";
    ::setenv("TMPDIR", dir.c_str(), 1);
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "SET work_mem = '64kB'");
    const std::string big = "SELECT count(*), min(m) FROM (SELECT md5(g::text) AS m FROM generate_series(1, 1000000) g ORDER BY m OFFSET 0) x";
    const std::string small = "SELECT count(*), min(m) FROM (SELECT md5(g::text) AS m FROM generate_series(1, 20000) g ORDER BY m OFFSET 0) x";
    const auto small_rows = rows(*db, small);
    rlimit old{};
    REQUIRE(::getrlimit(RLIMIT_FSIZE, &old) == 0);
    auto old_handler = std::signal(SIGXFSZ, SIG_IGN);
    rlimit lim = old;
    lim.rlim_cur = 24u << 20;
    REQUIRE(::setrlimit(RLIMIT_FSIZE, &lim) == 0);
    auto r = db->exec(big);
    const bool failed = !r;
    const std::string text = r ? "" : to_string(r.error());
    const std::string state = r ? "" : sqlstate(r.error());
    // A transaction's statements after it (a new store for the next spill).
    auto after = rows(*db, small);
    REQUIRE(::setrlimit(RLIMIT_FSIZE, &old) == 0);
    std::signal(SIGXFSZ, old_handler);
    REQUIRE(failed);
    CHECK(text.find("could not write to the session's store") != std::string::npos);
    // EFBIG is the store's IO error (58030); a full disk's ENOSPC is 53100.
    CHECK(state == "58030");
    CHECK(after == small_rows);
    CHECK(db->spills_alive() == 0);
    // With room again, the large one spills.
    CHECK(rows(*db, big).size() == 1);
    CHECK(db->spills_alive() == 0);
    CHECK(db->close());
    if (t) ::setenv("TMPDIR", saved.c_str(), 1);
    else ::unsetenv("TMPDIR");
    std::filesystem::remove_all(dir);
}

// T-R6 (docs/session-store-review.md): a hash join whose inner side is one key
// on rows past work_mem. Its partitions do not split it; it was built in
// memory at the last level, every row of it. Now joined by a block nested
// loop on its keys, the rows equal to those in memory, the memory bounded:
// measured in a child process (its peak resident set before and after).
// A child's maxrss measures the operators' memory, not under a sanitizer:
// ASan keeps freed memory in its quarantine (256 MiB), so every measurement
// grows to about that (T-R10).
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define TR6_SKIP_UNDER_SANITIZER() SKIP("maxrss is not the operators' memory under a sanitizer")
#else
#define TR6_SKIP_UNDER_SANITIZER() (void)0
#endif

TEST_CASE("sql work_mem: T-R6, a hash join's inner side of one key", "[sql][work-mem]")
{
    TR6_SKIP_UNDER_SANITIZER();
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE a AS SELECT CASE WHEN g % 50 = 0 THEN NULL ELSE 7 END AS k, md5(g::text) AS m FROM generate_series(1, 20000) g");
    exec(*db, "CREATE TABLE b AS SELECT CASE WHEN g % 4 = 0 THEN 8 ELSE 7 END AS k, g AS v FROM generate_series(1, 6) g "
              "UNION ALL SELECT NULL, 0");
    const char* queries[] = {
        "SELECT b.v, a.m FROM b JOIN a ON a.k = b.k",
        "SELECT b.v, a.m FROM b LEFT JOIN a ON a.k = b.k",
        "SELECT b.v, a.m FROM b RIGHT JOIN a ON a.k = b.k AND a.m < '8'",
        "SELECT b.v, a.m FROM b FULL JOIN a ON a.k = b.k AND b.v <> 2",
        "SELECT b.v, a.m FROM b FULL JOIN a ON a.k + 0 = b.k * 1",
    };
    for (const char* q: queries) {
        INFO(q);
        exec(*db, "SET work_mem = '1GB'");
        auto whole = rows(*db, q);
        exec(*db, "SET work_mem = '64kB'");
        auto batched = rows(*db, q);
        CHECK(db->spills_alive() == 0);
        std::sort(whole.begin(), whole.end());
        std::sort(batched.begin(), batched.end());
        CHECK(batched.size() == whole.size());
        CHECK(batched == whole);
    }
    exec(*db, "RESET work_mem");

    // The memory: 600,000 inner rows of one key (about 60 MB in memory)
    // against an external sort of the same rows (the results store's cache,
    // what a spilling node is bounded by), each in a child process.
    auto grown_mb = [](const char* q) {
        const pid_t pid = fork();
        REQUIRE(pid >= 0);
        if (pid == 0) {
            // The child's database closed before it ends (an OLTP or SWMR store's
            // file removed: MEMORIA_SQL_STORE runs).
            const int code = [&]() -> int {
                auto d = Database::open();
                if (!d) return 255;
                if (!d->exec("CREATE TABLE a AS SELECT 7 AS k, md5(g::text) AS m FROM generate_series(1, 600000) g; "
                             "CREATE TABLE b AS SELECT 7 AS k, g AS v FROM generate_series(1, 3) g; SET work_mem = '4MB'")) return 255;
                rusage before{}, after{};
                getrusage(RUSAGE_SELF, &before);
                auto st = d->prepare(q);
                if (!st) return 255;
                auto more = st->step();
                if (!more || !*more) return 255;
                getrusage(RUSAGE_SELF, &after);
                return int(std::min((after.ru_maxrss - before.ru_maxrss) / 1024, 250L));
            }();
            _exit(code);
        }
        int status = 0;
        REQUIRE(waitpid(pid, &status, 0) == pid);
        REQUIRE(WIFEXITED(status));
        return WEXITSTATUS(status);
    };
    const int sorted = grown_mb("SELECT count(*), max(m) FROM (SELECT m FROM a ORDER BY m OFFSET 0) x");
    const int joined = grown_mb("SELECT count(*), max(a.m) FROM b JOIN a ON a.k = b.k");
    INFO("MB grown: the sort " << sorted << ", the join " << joined);
    CHECK(sorted < 255);
    CHECK(joined <= sorted + 16);   // before: +58
}

// T-R6: DISTINCT aggregates of many values in a group. Their set of the
// values seen was unbounded; now past a share of work_mem the values not in
// it are made distinct by partitions (count, sum, ...) or sorted (array_agg,
// string_agg, the json ones). The results equal those in memory; the memory
// of one group of 600,000 values against a sort of them.
TEST_CASE("sql work_mem: T-R6, DISTINCT aggregates of many values", "[sql][work-mem]")
{
    TR6_SKIP_UNDER_SANITIZER();
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t AS SELECT g AS id, g % 3 AS k, CASE WHEN g % 17 = 0 THEN NULL ELSE g % 9000 END AS i, "
              "md5((g % 7000)::text) AS s, ((g % 5000) / 7.0)::numeric(12,3) AS n FROM generate_series(1, 40000) g");
    const char* queries[] = {
        "SELECT count(DISTINCT i), sum(DISTINCT i), count(DISTINCT s), min(DISTINCT s), max(DISTINCT n), avg(DISTINCT n) FROM t",
        "SELECT k, count(DISTINCT i), sum(DISTINCT i), count(DISTINCT s), avg(DISTINCT n), count(*) FROM t GROUP BY k",
        "SELECT k, count(DISTINCT i) FILTER (WHERE id % 2 = 0), count(DISTINCT s) FILTER (WHERE id % 3 = 0) FROM t GROUP BY k",
        "SELECT i % 100, count(DISTINCT s), stddev_samp(DISTINCT i)::numeric(20,6), bool_and(DISTINCT i > 3) FROM t GROUP BY 1",
        "SELECT k, md5(string_agg(DISTINCT s, ',')), md5(array_agg(DISTINCT i)::text) FROM t GROUP BY k",
        "SELECT k, md5(string_agg(DISTINCT s, ',' ORDER BY s DESC)), md5(array_agg(DISTINCT n ORDER BY n DESC)::text) FROM t GROUP BY k",
        "SELECT k, md5(json_agg(DISTINCT i)::text), md5(jsonb_object_agg(DISTINCT left(s, 3), k)::text) FROM t GROUP BY k",
        "SELECT count(DISTINCT i) FROM t WHERE false",
    };
    for (const char* q: queries) {
        INFO(q);
        exec(*db, "SET work_mem = '1GB'");
        auto whole = rows(*db, q);
        exec(*db, "SET work_mem = '64kB'");
        auto parted = rows(*db, q);
        CHECK(db->spills_alive() == 0);
        std::sort(whole.begin(), whole.end());
        std::sort(parted.begin(), parted.end());
        CHECK(parted == whole);
    }
    exec(*db, "RESET work_mem");

    auto grown_mb = [](const char* q) {
        const pid_t pid = fork();
        REQUIRE(pid >= 0);
        if (pid == 0) {
            // The child's database closed before it ends (an OLTP or SWMR store's
            // file removed: MEMORIA_SQL_STORE runs).
            const int code = [&]() -> int {
                auto d = Database::open();
                if (!d) return 255;
                if (!d->exec("CREATE TABLE a AS SELECT g AS k, md5(g::text) AS m FROM generate_series(1, 600000) g; SET work_mem = '4MB'")) return 255;
                rusage before{}, after{};
                getrusage(RUSAGE_SELF, &before);
                auto st = d->prepare(q);
                if (!st) return 255;
                auto more = st->step();
                if (!more || !*more) return 255;
                getrusage(RUSAGE_SELF, &after);
                return int(std::min((after.ru_maxrss - before.ru_maxrss) / 1024, 250L));
            }();
            _exit(code);
        }
        int status = 0;
        REQUIRE(waitpid(pid, &status, 0) == pid);
        REQUIRE(WIFEXITED(status));
        return WEXITSTATUS(status);
    };
    const int sorted = grown_mb("SELECT count(*), max(m) FROM (SELECT m FROM a ORDER BY m OFFSET 0) x");
    const int counted = grown_mb("SELECT count(DISTINCT m), count(DISTINCT k) FROM a");
    // string_agg: against the same aggregate without DISTINCT (SS4f's sort,
    // the same result held).
    const int ordered = grown_mb("SELECT length(string_agg(m, ',' ORDER BY m)) FROM a");
    const int agged = grown_mb("SELECT length(string_agg(DISTINCT m, ',')) FROM a");
    INFO("MB grown: the sort " << sorted << ", count(DISTINCT) " << counted << ", string_agg " << ordered
                                << ", string_agg(DISTINCT) " << agged);
    CHECK(sorted < 255);
    CHECK(counted <= sorted + 16);   // the set's share of work_mem, the pairs' spill (before: +80)
    CHECK(agged <= ordered + 8);
}

// T-R6: an external sort of more runs than it merges at once (64). Its
// passes merged the oldest runs into one at the front again and again, all in
// one file: the writes grew as the square of the runs (1,758 runs of 1.8M
// rows: 21 s and 400 MB). Now each pass merges every run once into a new
// file. The order (ties kept in the input's order) equals the sort in memory;
// the memory against a sort of one column of the same rows.
TEST_CASE("sql work_mem: T-R6, an external sort's merge passes", "[sql][work-mem]")
{
    TR6_SKIP_UNDER_SANITIZER();
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t AS SELECT g AS id, g % 97 AS k, md5(g::text) AS m FROM generate_series(1, 120000) g");
    // 120,000 rows of about 100 bytes at 64kB: runs of 1,024 rows, about 117 of them.
    const char* q = "SELECT id, m, k FROM t ORDER BY k DESC, left(m, 1)";
    exec(*db, "SET work_mem = '1GB'");
    const auto whole = streamed(*db, q);
    exec(*db, "SET work_mem = '64kB'");
    const auto merged = streamed(*db, q);
    CHECK(db->spills_alive() == 0);
    CHECK(merged.size() == whole.size());
    CHECK(merged == whole);
    exec(*db, "RESET work_mem");

    auto grown_mb = [](const char* sql) {
        const pid_t pid = fork();
        REQUIRE(pid >= 0);
        if (pid == 0) {
            // The child's database closed before it ends (an OLTP or SWMR store's
            // file removed: MEMORIA_SQL_STORE runs).
            const int code = [&]() -> int {
                auto d = Database::open();
                if (!d) return 255;
                if (!d->exec("CREATE TABLE a AS SELECT g AS k, md5(g::text) AS m FROM generate_series(1, 1000000) g; SET work_mem = '64kB'")) return 255;
                rusage before{}, after{};
                getrusage(RUSAGE_SELF, &before);
                auto st = d->prepare(sql);
                if (!st) return 255;
                auto more = st->step();
                if (!more || !*more) return 255;
                getrusage(RUSAGE_SELF, &after);
                return int(std::min((after.ru_maxrss - before.ru_maxrss) / 1024, 250L));
            }();
            _exit(code);
        }
        int status = 0;
        REQUIRE(waitpid(pid, &status, 0) == pid);
        REQUIRE(WIFEXITED(status));
        return WEXITSTATUS(status);
    };
    const int narrow = grown_mb("SELECT count(*), max(m) FROM (SELECT m FROM a ORDER BY m OFFSET 0) x");
    const int wide = grown_mb("SELECT count(*), max(m2) FROM (SELECT k, m, m || m AS m2 FROM a ORDER BY m OFFSET 0) x");
    INFO("MB grown: one column " << narrow << ", three " << wide);
    CHECK(narrow < 255);
    // Twice the bytes spilled: the session store's writer state grows with them
    // (SS6b, about 5% of a spill alive). The old passes: +83 MB.
    CHECK(wide <= narrow + 32);
}
