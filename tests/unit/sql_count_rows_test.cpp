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

// count(*) of a whole table by its containers' sizes (Plan::count_rows,
// docs/sql-fts-extensions-design.md, P1e). The law: on tables of every kind
// (a heap, one clustered by its integer key, a partitioned one, a temporary
// one) through random INSERTs, DELETEs, UPDATEs (of a partition key: rows
// moving between leaves), TRUNCATEs, savepoints and rollbacks, count(*) is
// what a read of the rows counts (count(id), id NOT NULL) and what the
// test's model says; after a reopen of a file store too. Row security and a
// WHERE are not by the sizes: their counts are the rows they let through.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <random>
#include <set>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

std::string one(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) {
        FAIL(text + ": " + to_string(st.error()));
    }
    auto more = st->step();
    if (!more || !*more) {
        FAIL(text + ": no row");
    }
    return format(st->column(0)).value_or("NULL");
}

void exec(Database& db, const std::string& text)
{
    auto r = db.exec(text);
    if (!r) {
        FAIL(text + ": " + to_string(r.error()));
    }
}

const char* const Tables[] = {"th", "tc", "tp", "tt"};

void make(Database& db)
{
    exec(db, "CREATE TABLE th (id int NOT NULL, a int, s text)");
    exec(db, "CREATE TABLE tc (id int PRIMARY KEY, a int, s text)");   // clustered by id
    exec(db, "CREATE TABLE tp (id int NOT NULL, a int, s text) PARTITION BY RANGE (a)");
    exec(db, "CREATE TABLE tp1 PARTITION OF tp FOR VALUES FROM (MINVALUE) TO (10)");
    exec(db, "CREATE TABLE tp2 PARTITION OF tp FOR VALUES FROM (10) TO (20) PARTITION BY LIST (id)");
    exec(db, "CREATE TABLE tp21 PARTITION OF tp2 FOR VALUES IN (1, 2, 3, 4, 5)");
    exec(db, "CREATE TABLE tp2d PARTITION OF tp2 DEFAULT");
    exec(db, "CREATE TABLE tpd PARTITION OF tp DEFAULT");
}

using Model = std::vector<std::set<int>>;   // a table's ids

void check(Database& db, const Model& m)
{
    for (size_t t = 0; t < std::size(Tables); t++) {
        if (m[t].empty() && t == 3 && one(db, "SELECT count(*) FROM pg_class WHERE relname = 'tt'") == "0") continue;
        const auto fast = one(db, std::format("SELECT count(*) FROM {}", Tables[t]));
        CHECK(fast == one(db, std::format("SELECT count(id) FROM {}", Tables[t])));
        CHECK(fast == std::to_string(m[t].size()));
    }
    // A partition's and a partitioned partition's own.
    CHECK(one(db, "SELECT count(*) FROM tp2") == one(db, "SELECT count(id) FROM tp2"));
    CHECK(one(db, "SELECT count(*) FROM tp21") == one(db, "SELECT count(id) FROM tp21"));
    CHECK(one(db, "SELECT count(*) FROM ONLY tp") == "0");
}

}   // namespace

TEST_CASE("sql count(*) of a table is its rows' count", "[sql][count-rows]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-count-rows-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::mt19937 rng(20261218 + unsigned(kind));
        Model m(std::size(Tables));
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            make(*db);
            exec(*db, "CREATE TEMPORARY TABLE tt (id int NOT NULL, a int, s text)");
            int next = 1;
            for (int step = 0; step < 400; step++) {
                const size_t t = rng() % std::size(Tables);
                const char* name = Tables[t];
                const int op = int(rng() % 10);
                if (op < 4) {
                    // Some rows (a batch past 64 at times).
                    const int n = rng() % 5 == 0 ? 70 + int(rng() % 60) : 1 + int(rng() % 4);
                    std::string vals;
                    for (int i = 0; i < n; i++) {
                        const int id = next++;
                        vals += std::format("{}({}, {}, 'x')", i ? ", " : "", id, int(rng() % 30) - 3);
                        m[t].insert(id);
                    }
                    exec(*db, std::format("INSERT INTO {} VALUES {}", name, vals));
                }
                else if (op < 6) {
                    const int k = int(rng() % 7);
                    exec(*db, std::format("DELETE FROM {} WHERE id % 7 = {}", name, k));
                    std::erase_if(m[t], [&](int id) { return id % 7 == k; });
                }
                else if (op < 8) {
                    // a moves rows between partitions; the count stays.
                    exec(*db, std::format("UPDATE {} SET a = (a + {}) % 30, s = s || 'u' WHERE id % 3 = {}", name, int(rng() % 20), step % 3));
                }
                else if (op < 9 && t != 3) {
                    // A savepoint's writes rolled back, the transaction's kept
                    // (not a temporary table's: its store has no savepoints, 0A000).
                    exec(*db, "BEGIN");
                    exec(*db, std::format("INSERT INTO {} VALUES ({}, 1, 'b')", name, next));
                    m[t].insert(next++);
                    exec(*db, "SAVEPOINT s");
                    exec(*db, std::format("INSERT INTO {} VALUES ({}, 15, 'r')", name, next++));
                    exec(*db, std::format("DELETE FROM {} WHERE id % 2 = 0", name));
                    CHECK(one(*db, std::format("SELECT count(*) FROM {}", name)) == one(*db, std::format("SELECT count(id) FROM {}", name)));
                    exec(*db, "ROLLBACK TO SAVEPOINT s");
                    if (rng() % 2) {
                        exec(*db, "COMMIT");
                    }
                    else {
                        exec(*db, "ROLLBACK");
                        m[t].erase(next - 2);
                    }
                }
                else if (rng() % 4 == 0) {
                    exec(*db, std::format("TRUNCATE {}", name));
                    m[t].clear();
                }
                if (step % 20 == 19) check(*db, m);
            }
            check(*db, m);
            // A WHERE and row security count the rows they let through.
            CHECK(one(*db, "SELECT count(*) FROM th WHERE id % 2 = 0") == one(*db, "SELECT count(id) FROM th WHERE id % 2 = 0"));
            exec(*db, "CREATE ROLE cr LOGIN");
            exec(*db, "GRANT SELECT ON th TO cr");
            exec(*db, "ALTER TABLE th ENABLE ROW LEVEL SECURITY");
            exec(*db, "CREATE POLICY even ON th FOR SELECT TO cr USING (id % 2 = 0)");
            exec(*db, "SET ROLE cr");
            CHECK(one(*db, "SELECT count(*) FROM th") == one(*db, "SELECT count(id) FROM th"));
            const auto evens = std::ranges::count_if(m[0], [](int id) { return id % 2 == 0; });
            CHECK(one(*db, "SELECT count(*) FROM th") == std::to_string(evens));
            exec(*db, "RESET ROLE");
            exec(*db, "ALTER TABLE th DISABLE ROW LEVEL SECURITY");
            REQUIRE(db->close());
        }
        m[3].clear();   // the temporary table went with the session
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            check(*db, m);
            REQUIRE(db->close());
        }
        std::filesystem::remove(path, ec);
    }
}
