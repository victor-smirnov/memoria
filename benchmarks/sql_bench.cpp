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
// by `insert` (its runs after the first fail on the key: run it alone); k, a's
// columns without keys, filled by `copy-from*` (a's rows as COPY's text or binary,
// made before q_run, given in 64 KiB chunks) and by `insert-select` (the same rows
// by INSERT ... SELECT: the cost COPY is held to); `copy-to*` write a's rows to a
// counting sink, beside `select-all` stepping them (docs/sql-copy-design.md, C5). With
// `query`, that query once, inside `q_run` (callgrind --toggle-collect=*q_run*);
// without, every query: the best of 5 runs, in ns per row of a.

#include <memoria/sql/database.hpp>
#include <memoria/sql/json.hpp>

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
    // `~` (docs/sql-regex-design.md, R4): a literal prefix, a class, an alternation.
    {"regex-prefix", "SELECT count(*) FROM a WHERE s ~ '^row9'"},
    {"regex-class", "SELECT count(*) FROM a WHERE s ~ '[0-9]{3}7$'"},
    {"regex-alt", "SELECT count(*) FROM a WHERE s ~ 'row(12|345|9999)'"},
    {"join", "SELECT count(*) FROM a JOIN b ON a.id = b.id WHERE b.w = 3"},
    {"group", "SELECT g, count(*), sum(v), max(s) FROM a GROUP BY g"},
    // H-R6: window aggregates: a sliding frame re-summed, a running one, RANGE's
    // offsets, an exclusion.
    {"window-rows", "SELECT sum(x) FROM (SELECT sum(v) OVER (PARTITION BY g ORDER BY id ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) x FROM a) t"},
    {"window-running", "SELECT sum(x) FROM (SELECT sum(v) OVER (ORDER BY id) x FROM a) t"},
    {"window-range", "SELECT sum(x) FROM (SELECT count(*) OVER (ORDER BY id RANGE BETWEEN 2 PRECEDING AND 2 FOLLOWING EXCLUDE CURRENT ROW) x FROM a) t"},
    {"sort", "SELECT id FROM a ORDER BY s DESC LIMIT 10"},
    {"distinct", "SELECT count(*) FROM (SELECT DISTINCT substr(s, 1, 6) FROM a) t"},
    {"except", "SELECT count(*) FROM (SELECT g FROM a EXCEPT ALL SELECT w FROM b) t"},
    {"recursive", "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 100000) SELECT count(*) FROM r"},
    {"in", "SELECT count(*) FROM a WHERE id IN (SELECT id FROM b WHERE w = 1)"},
    // H-R10: an IN list's comparisons; a DISTINCT aggregate's sorted duplicates.
    {"in-list", "SELECT count(*) FROM a WHERE g + 0 IN (1, 3, 5, 7)"},
    {"agg-distinct", "SELECT g, cardinality(array_agg(DISTINCT v)) FROM a GROUP BY g"},
    {"rows", "SELECT id, s FROM a"},
    // numeric's short form (docs/sql-numeric-design.md, N6): casts, a product,
    // sums and an average (a division) per group, a comparison.
    {"numeric", "SELECT g, sum(id::numeric * 1.5), avg(id::numeric) FROM a WHERE id::numeric > 10.5 GROUP BY g"},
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
    // GIN (docs/sql-gin-design.md, G5): e(id, j jsonb) indexed by gin (j); the reads
    // beside the scan (`|| '{}'` hides the column); n rows into f (gin) and into h (none).
    {"gin-contains", "SELECT count(*) FROM e WHERE j @> '{\"k\": 7}'"},
    {"gin-contains-scan", "SELECT count(*) FROM e WHERE j || '{}' @> '{\"k\": 7}'"},
    {"gin-path", "SELECT count(*) FROM e WHERE j @@ '$.k == 7'"},
    {"gin-path-scan", "SELECT count(*) FROM e WHERE j || '{}' @@ '$.k == 7'"},
    {"gin-insert", "INSERT INTO f SELECT id, j FROM e"},
    {"copy-from", "COPY k FROM STDIN"},
    {"copy-from-binary", "COPY k FROM STDIN (FORMAT binary)"},
    {"insert-select", "INSERT INTO k SELECT id, g, v, s FROM a"},
    {"copy-to", "COPY a TO STDOUT"},
    {"copy-to-binary", "COPY a TO STDOUT (FORMAT binary)"},
    {"select-all", "SELECT id, g, v, s FROM a"},
    {"jsonb-insert", "INSERT INTO h SELECT id, j FROM e"},
    // Sequences (docs/sql-sequences-design.md, S-R8): n rows into sq, its key a
    // default nextval, beside sk's given; n values in one statement; one value
    // in a statement of its own (it writes: the writer, the commit).
    {"serial-insert", "INSERT INTO sq(g) SELECT g FROM a"},
    {"keyed-insert", "INSERT INTO sk SELECT id, g FROM a"},
    {"nextval-rows", "SELECT nextval('qs') FROM a"},
    {"nextval-one", "SELECT nextval('qs')"},
    // SQ3: n rows into si, its key an identity column (ALWAYS).
    {"identity-insert", "INSERT INTO si(g) SELECT g FROM a"},
    // Arrays (docs/sql-pg-gaps-design.md, G12): built, subscripted, aggregated, searched.
    {"array-sub", "SELECT sum((ARRAY[id, g, v])[2]) FROM a"},
    {"array-agg", "SELECT g, cardinality(array_agg(id)) FROM a GROUP BY g"},
    {"array-any", "SELECT count(*) FROM a WHERE g = ANY('{1,5,9,13}'::int[])"},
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
    check(db->exec("CREATE TABLE k(id int, g int, v float8, s text)"));
    check(db->exec("CREATE SEQUENCE qs; CREATE TABLE sq(id bigint PRIMARY KEY DEFAULT nextval('qs'), g int); "
                   "CREATE TABLE sk(id bigint PRIMARY KEY, g int); "
                   "CREATE TABLE si(id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY, g int)"));
    check(db->exec("INSERT INTO c WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 100 FROM r WHERE n < 99901) SELECT n FROM r"));
    const bool jsonb = jsonb_supported();
    if (jsonb) {
        check(db->exec("CREATE TABLE e(id int PRIMARY KEY, j jsonb); CREATE TABLE f(id int PRIMARY KEY, j jsonb); "
                       "CREATE TABLE h(id int PRIMARY KEY, j jsonb); CREATE INDEX e_j ON e USING gin (j); CREATE INDEX f_j ON f USING gin (j)"));
        check(db->exec("INSERT INTO e " + gen + "SELECT n, jsonb_build_object('k', n % 1000, 'g', n % 100, 't', jsonb_build_array('x' || (n % 3))) FROM r"));
    }

    // COPY's data: a's rows in the format, by COPY TO.
    auto copied = [&](const char* sql) {
        std::string data;
        auto st = db->prepare(sql);
        if (!st) {
            fmt::print(stderr, "{}\n", to_string(st.error()));
            std::exit(1);
        }
        st->copy_streams({{}, [&](std::string_view b) -> Expected<void> {
            data += b;
            return {};
        }});
        // Not by q_run: outside the count.
        if (auto r = st->step(); !r) {
            fmt::print(stderr, "{}\n", to_string(r.error()));
            std::exit(1);
        }
        return data;
    };
    std::string source;
    size_t at = 0;
    size_t sunk = 0;
    for (const auto& [name, sql]: queries) {
        const bool load = name.ends_with("insert") || name.starts_with("copy-from") || name == "insert-select" || name.starts_with("nextval");
        if ((!only.empty() && name != only) || (only.empty() && load)) continue;
        if (!jsonb && (name.starts_with("gin") || name.starts_with("jsonb"))) continue;
        auto st = db->prepare(sql);
        if (!st) {
            fmt::print(stderr, "{}: {}\n", name, to_string(st.error()));
            return 1;
        }
        if (name.starts_with("copy-from")) {
            source = copied(name.ends_with("binary") ? "COPY a TO STDOUT (FORMAT binary)" : "COPY a TO STDOUT");
            st->copy_streams({[&]() -> Expected<std::optional<std::string_view>> {
                if (at == source.size()) return std::optional<std::string_view>();
                const size_t m = std::min<size_t>(65536, source.size() - at);
                at += m;
                return std::optional<std::string_view>(std::string_view(source).substr(at - m, m));
            }, {}});
        }
        if (name.starts_with("copy-to")) {
            st->copy_streams({{}, [&](std::string_view b) -> Expected<void> {
                sunk += b.size();
                return {};
            }});
        }
        if (!only.empty()) {
            const int64_t rows = q_run(*st);
            fmt::print("{} {} rows, {} changed, {} bytes in, {} bytes out\n", name, rows, st->changes(), source.size(), sunk);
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
