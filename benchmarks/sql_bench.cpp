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

// The SQL engine's queries over intermediates (docs/sql-engine-design.md, 6.3):
// scans, a hash join, grouping, a sort, DISTINCT, a set operation, recursion,
// IN of a subquery, and a result of n rows stepped through.
//
//   sql_bench [n] [query]
//
// Tables: a(id int PRIMARY KEY, g int, v float8, s text) and b(id int PRIMARY
// KEY, w int), n rows each (g = id % 100, w = id % 7, s = 'row' || id); c(k int),
// 1000 rows (k = 1, 101, ...); d(id int PRIMARY KEY, g int), indexed by g, filled
// by `insert` (its runs after the first fail on the key: run it alone). With
// `query`, that query once, inside `q_run` (callgrind --toggle-collect=*q_run*);
// without, every query: the best of 5 runs, in ns per row of a.

#include <memoria/sql/database.hpp>

#include <fmt/format.h>

#include <chrono>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

const std::vector<std::pair<std::string, std::string>> queries = {
    {"scan", "SELECT count(*) FROM a"},
    {"filter", "SELECT count(*) FROM a WHERE s LIKE 'row9%'"},
    {"join", "SELECT count(*) FROM a JOIN b ON a.id = b.id WHERE b.w = 3"},
    {"group", "SELECT g, count(*), sum(v), max(s) FROM a GROUP BY g"},
    {"sort", "SELECT id FROM a ORDER BY s DESC LIMIT 10"},
    {"distinct", "SELECT count(*) FROM (SELECT DISTINCT substr(s, 1, 6) FROM a) t"},
    {"except", "SELECT count(*) FROM (SELECT g FROM a EXCEPT ALL SELECT w FROM b) t"},
    {"recursive", "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 100000) SELECT count(*) FROM r"},
    {"in", "SELECT count(*) FROM a WHERE id IN (SELECT id FROM b WHERE w = 1)"},
    {"rows", "SELECT id, s FROM a"},
    // Reads by an index (12.1, C5), beside the same query planned without it
    // (`+ 0` hides the column): the plan before.
    {"point", "SELECT s FROM a WHERE id = 54321"},
    {"point-scan", "SELECT s FROM a WHERE id + 0 = 54321"},
    {"range", "SELECT count(*) FROM a WHERE id BETWEEN 50000 AND 50999"},
    {"range-scan", "SELECT count(*) FROM a WHERE id + 0 BETWEEN 50000 AND 50999"},
    {"ixjoin", "SELECT count(*) FROM c JOIN a ON a.id = c.k"},
    {"ixjoin-hash", "SELECT count(*) FROM c JOIN a ON a.id + 0 = c.k"},
    // Index maintenance (C14): n rows into a table with a primary key and an index.
    {"ixrange", "SELECT count(*) FROM c JOIN a ON a.id BETWEEN c.k AND c.k + 9"},
    {"ixrange-scan", "SELECT count(*) FROM c JOIN a ON a.id + 0 BETWEEN c.k AND c.k + 9"},
    {"ixleft", "SELECT count(a.id) FROM c LEFT JOIN a ON a.id BETWEEN c.k AND c.k + 9"},
    {"ixleft-scan", "SELECT count(a.id) FROM c LEFT JOIN a ON a.id + 0 BETWEEN c.k AND c.k + 9"},
    {"insert", "INSERT INTO d SELECT id, g FROM a"},
};

void check(const Expected<void>& r)
{
    if (!r) {
        fmt::print(stderr, "{}\n", to_string(r.error()));
        std::exit(1);
    }
}

[[gnu::noinline]] int64_t q_run(Statement& st)
{
    int64_t rows = 0;
    while (true) {
        auto r = st.step();
        if (!r) {
            fmt::print(stderr, "{}\n", to_string(r.error()));
            std::exit(1);
        }
        if (!*r) break;
        rows++;
    }
    return rows;
}

}

int main(int argc, char** argv)
{
    const size_t n = argc > 1 ? size_t(std::atoll(argv[1])) : 100000;
    const std::string only = argc > 2 ? argv[2] : "";

    auto db = Database::open();
    if (!db) {
        fmt::print(stderr, "{}\n", to_string(db.error()));
        return 1;
    }
    check(db->exec("CREATE TABLE a(id int PRIMARY KEY, g int, v float8, s text); CREATE TABLE b(id int PRIMARY KEY, w int)"));
    const std::string gen = fmt::format("WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < {}) ", n);
    check(db->exec("INSERT INTO a " + gen + "SELECT n, n % 100, n * 0.5, 'row' || n FROM r"));
    check(db->exec("INSERT INTO b " + gen + "SELECT n, n % 7 FROM r"));
    check(db->exec("CREATE TABLE c(k int); CREATE TABLE d(id int PRIMARY KEY, g int); CREATE INDEX d_g ON d(g)"));
    check(db->exec("INSERT INTO c WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 100 FROM r WHERE n < 99901) SELECT n FROM r"));

    for (const auto& [name, sql]: queries) {
        if ((!only.empty() && name != only) || (only.empty() && name == "insert")) continue;
        auto st = db->prepare(sql);
        if (!st) {
            fmt::print(stderr, "{}: {}\n", name, to_string(st.error()));
            return 1;
        }
        if (!only.empty()) {
            fmt::print("{} {} rows\n", name, q_run(*st));
            return 0;
        }
        double best = 1e300;
        int64_t rows = 0;
        for (int i = 0; i < 5; i++) {
            st->reset();
            const auto t0 = std::chrono::steady_clock::now();
            rows = q_run(*st);
            const auto t1 = std::chrono::steady_clock::now();
            best = std::min(best, std::chrono::duration<double, std::nano>(t1 - t0).count());
        }
        fmt::print("{:<10} {:8.1f} ns/row  ({} rows out)\n", name, best / double(n), rows);
    }
    return 0;
}
