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

// A sort under a LIMIT keeps LIMIT + OFFSET rows (docs/sql-top-n.md): T1 and
// T3 against the whole sort sliced, on random rows with ties and nulls, the
// bounds small (many trims) and large (none).

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <cstdlib>
#include <format>
#include <random>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(to_string(r.error()));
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

std::vector<std::string> slice(const std::vector<std::string>& all, size_t offset, size_t limit)
{
    std::vector<std::string> r;
    for (size_t i = offset; i < all.size() && i < offset + limit; i++) r.push_back(all[i]);
    return r;
}

}

TEST_CASE("sql top-N: T1, T3 against the whole sort", "[sql][top-n]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int PRIMARY KEY, a int, b text, f float8)");
    std::mt19937 rng(20261213);
    const int n = 6000;
    for (int from = 0; from < n; from += 500) {
        std::string ins = "INSERT INTO t VALUES ";
        for (int i = from; i < from + 500; i++) {
            const int a = int(rng() % 40);
            const bool a_null = rng() % 11 == 0;
            const int f = int(rng() % 9);
            ins += std::format("{}({}, {}, '{}', {})", i > from ? ", " : "", i,
                a_null ? std::string("NULL") : std::to_string(a),
                std::string(1, char('a' + rng() % 5)) + std::to_string(rng() % 7),
                f == 0 ? std::string("'NaN'") : f == 1 ? std::string("NULL") : std::format("{}.5", int(rng() % 30) - 15));
        }
        exec(*db, ins);
    }
    const char* orders[] = {
        "a",                       // ties: the input's order kept
        "a DESC",
        "a NULLS FIRST",
        "a DESC NULLS LAST",
        "b, a DESC",
        "f",                       // NaN after the numbers, NULL last
        "f DESC NULLS LAST, id",
        "a % 7, b DESC",           // an expression's key
        "length(b) DESC, f NULLS FIRST",
    };
    const std::pair<int, int> bounds[] = {
        {1, 0}, {5, 0}, {5, 3}, {10, 2000}, {100, 0}, {1029, 1}, {3000, 500}, {5999, 0}, {6000, 0}, {10000, 0}, {7, 5995},
    };
    for (const char* o: orders) {
        const std::string q = std::format("SELECT id, a, b, f FROM t ORDER BY {}", o);
        const auto all = rows(*db, q);
        REQUIRE(all.size() == size_t(n));
        for (auto [limit, offset]: bounds) {
            INFO(q << " LIMIT " << limit << " OFFSET " << offset);
            CHECK(rows(*db, std::format("{} LIMIT {} OFFSET {}", q, limit, offset)) == slice(all, size_t(offset), size_t(limit)));
        }
        INFO(q);
        CHECK(rows(*db, q + " LIMIT ALL") == all);
        CHECK(rows(*db, q + " OFFSET 5990") == slice(all, 5990, 100));
        CHECK(rows(*db, q + " LIMIT 0").empty());
        CHECK(rows(*db, q + " LIMIT NULL OFFSET 3") == slice(all, 3, size_t(n)));
    }
    // Over a join, a set operation, a parameter's LIMIT, a correlated subquery.
    {
        const std::string q = "SELECT x.id, y.b FROM t x JOIN t y ON y.id = x.id + 1 ORDER BY y.b DESC, x.a";
        const auto all = rows(*db, q);
        CHECK(rows(*db, q + " LIMIT 13 OFFSET 2") == slice(all, 2, 13));
    }
    {
        const std::string q = "SELECT a FROM t UNION ALL SELECT a + 1 FROM t ORDER BY 1 DESC";
        const auto all = rows(*db, q);
        CHECK(rows(*db, q + " LIMIT 40") == slice(all, 0, 40));
    }
    {
        auto st = db->prepare("SELECT id FROM t ORDER BY b, id DESC LIMIT $1 OFFSET $2");
        REQUIRE(st);
        REQUIRE(st->bind(1, Value::of_int(TypeId::int8, 4)));
        REQUIRE(st->bind(2, Value::of_int(TypeId::int8, 10)));
        std::vector<std::string> got;
        while (st->step().value_or(false)) got.push_back(format(st->column(0)).value_or("NULL"));
        CHECK(got == slice(rows(*db, "SELECT id FROM t ORDER BY b, id DESC"), 10, 4));
    }
    CHECK(rows(*db, "SELECT id, (SELECT u.id FROM t u WHERE u.a = t.a ORDER BY u.f DESC NULLS LAST, u.id LIMIT 1) AS best FROM t WHERE id < 50 ORDER BY id") ==
          rows(*db, "SELECT id, (SELECT min(u.id) FROM t u WHERE u.a = t.a AND u.f IS NOT DISTINCT FROM (SELECT max(v.f) FROM t v WHERE v.a = t.a)) AS best FROM t WHERE id < 50 ORDER BY id"));
}

// FETCH FIRST n ROWS WITH TIES (docs/system-review.md, X-R4): LIMIT n and then
// the rows equal to the n-th on the ORDER BY keys, against the whole sort; in
// memory and spilled (work_mem 64kB), the keys with NULLs and NaN.
TEST_CASE("sql top-N: FETCH FIRST WITH TIES against the whole sort", "[sql][top-n]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int PRIMARY KEY, a int, b text, f float8)");
    exec(*db, "INSERT INTO t SELECT x, CASE WHEN x % 13 = 0 THEN NULL ELSE (x * 7919) % 37 END, "
              "chr(97 + (x * 31) % 5) || ((x * 17) % 3)::text, CASE x % 9 WHEN 0 THEN 'NaN' WHEN 1 THEN NULL ELSE ((x * 53) % 11)::float8 END "
              "FROM generate_series(1, 4000) x");
    // An order and its keys, as one text a row's ties share.
    const std::pair<const char*, const char*> orders[] = {
        {"a", "a"}, {"a DESC NULLS LAST", "a"}, {"b, a DESC", "b, a"}, {"f", "f"}, {"a % 5, f DESC", "a % 5, f"},
        {"id", "id"},
    };
    const std::pair<int, int> bounds[] = {{1, 0}, {3, 0}, {7, 11}, {100, 0}, {150, 3800}, {3999, 0}, {4000, 0}, {5000, 0}, {1, 3999}};
    for (const char* mem: {"4MB", "64kB"}) {
        exec(*db, std::format("SET work_mem = '{}'", mem));
        for (auto [o, keys]: orders) {
            const std::string q = std::format("SELECT id, a, b, f FROM t ORDER BY {}", o);
            const auto all = rows(*db, q);
            const auto all_keys = rows(*db, std::format("SELECT ROW({})::text FROM t ORDER BY {}", keys, o));
            REQUIRE(all.size() == 4000);
            REQUIRE(all_keys.size() == 4000);
            for (auto [limit, offset]: bounds) {
                auto want = slice(all, size_t(offset), size_t(limit));
                const size_t last = size_t(offset + limit) - 1;
                for (size_t i = last + 1; last < all.size() && i < all.size() && all_keys[i] == all_keys[last]; i++) want.push_back(all[i]);
                INFO(mem << ": " << q << " OFFSET " << offset << " FETCH FIRST " << limit << " ROWS WITH TIES");
                CHECK(rows(*db, std::format("{} OFFSET {} FETCH FIRST {} ROWS WITH TIES", q, offset, limit)) == want);
            }
        }
    }
    exec(*db, "SET work_mem = '4MB'");
    // The keys not selected, DISTINCT, a set operation, FETCH FIRST ROW.
    CHECK(rows(*db, "SELECT id FROM t WHERE id <= 20 ORDER BY id % 4 FETCH FIRST 2 ROWS WITH TIES").size() == 5);
    CHECK(rows(*db, "SELECT DISTINCT a % 3 FROM t ORDER BY 1 NULLS FIRST FETCH FIRST ROW WITH TIES") == std::vector<std::string>{"NULL"});
    CHECK(rows(*db, "SELECT id % 2 FROM t WHERE id <= 10 UNION ALL SELECT 0 ORDER BY 1 FETCH NEXT 1 ROW WITH TIES").size() == 6);
    CHECK(rows(*db, "SELECT id FROM t ORDER BY a FETCH FIRST 0 ROWS WITH TIES").empty());
    // PostgreSQL's errors: no ORDER BY; a NULL count.
    for (const char* bad: {"SELECT id FROM t FETCH FIRST 2 ROWS WITH TIES",
                           "SELECT id FROM t UNION SELECT 1 FETCH FIRST 2 ROWS WITH TIES"}) {
        auto st = db->prepare(bad);
        REQUIRE(!st);
        CHECK(sqlstate(st.error()) == "42601");
    }
    auto st = db->prepare("SELECT id FROM t ORDER BY a FETCH FIRST (SELECT NULL::int) ROWS WITH TIES");
    REQUIRE(st);
    auto r = st->step();
    REQUIRE(!r);
    CHECK(sqlstate(r.error()) == "2201W");
}

// The cost probe (docs/sql-top-n.md, Costs): MEMORIA_TOPN_ROWS rows, ORDER BY a
// random key LIMIT MEMORIA_TOPN_LIMIT (0: no LIMIT, the whole sort read). Under
// `perf stat -e instructions:u`.
TEST_CASE("sql top-N: cost probe", "[.][top-n-cost]")
{
    const char* n = std::getenv("MEMORIA_TOPN_ROWS");
    const char* l = std::getenv("MEMORIA_TOPN_LIMIT");
    const int64_t count = n ? std::atoll(n) : 1000000, limit = l ? std::atoll(l) : 10;
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, std::format("CREATE TABLE t AS SELECT x AS k, md5(x::text) AS s FROM generate_series(1, {}) x", count));
    const std::string q = limit > 0 ? std::format("SELECT k, s FROM t ORDER BY s LIMIT {}", limit) : "SELECT k, s FROM t ORDER BY s";
    auto st = db->prepare(limit >= 0 ? q : "SELECT count(*) FROM t");
    REQUIRE(st);
    size_t got = 0;
    while (st->step().value_or(false)) got++;
    std::printf("rows %lld limit %lld got %zu\n", (long long)count, (long long)limit, got);
}
