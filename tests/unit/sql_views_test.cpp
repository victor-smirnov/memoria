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

// Automatically updatable views (docs/sql-fts-extensions-design.md, P1a). The
// laws:
//  - DML through a chain of views is the same DML on the table, its columns
//    renamed and the views' quals added (PostgreSQL's rewriteTargetView);
//  - WITH CHECK OPTION: a row written through a view is refused exactly when
//    a level that checks (its own option, or CASCADED above it) does not see
//    it;
//  - pg_relation_is_updatable and pg_column_is_updatable say what the DML
//    takes: a column is updatable exactly when UPDATE ... SET c = c is not
//    refused, the view deletable exactly when DELETE is not.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <format>
#include <random>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

std::vector<std::string> column(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) {
        FAIL(text + ": " + to_string(st.error()));
    }
    std::vector<std::string> r;
    while (true) {
        auto more = st->step();
        if (!more) {
            FAIL(text + ": " + to_string(more.error()));
        }
        if (!*more) break;
        r.push_back(format(st->column(0)).value_or("NULL"));
    }
    return r;
}

std::string contents(Database& db, const std::string& table)
{
    return column(db, std::format("SELECT coalesce(string_agg(format('%s:%s:%s', id, a, b), ' ' ORDER BY id), '') FROM {}", table)).at(0);
}

std::string state_of(const Expected<void>& r)
{
    return r ? std::string("ok") : sqlstate(r.error());
}

}   // namespace

TEST_CASE("sql views: DML through updatable views is the table's with the views' quals", "[sql][views]")
{
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE t (id int PRIMARY KEY, a int NOT NULL, b text)"));
    REQUIRE(db->exec("CREATE TABLE u (id int PRIMARY KEY, a int NOT NULL, b text)"));
    // Two levels: renamed and reordered columns, a computed one, a qual each.
    REQUIRE(db->exec("CREATE VIEW v1 AS SELECT b AS s, a AS n, id AS k, a * 2 AS n2 FROM t WHERE a % 3 <> 0"));
    REQUIRE(db->exec("CREATE VIEW v2 AS SELECT k, n, s, n2 FROM v1 WHERE n > 10"));
    const char* words[] = {"x", "y", "z"};
    std::mt19937_64 rng(20261218);
    int next_id = 1;
    for (int i = 0; i < 60; i++) {
        const int a = int(rng() % 40);
        const char* w = words[rng() % 3];
        REQUIRE(db->exec(std::format("INSERT INTO t VALUES ({}, {}, '{}')", next_id, a, w)));
        REQUIRE(db->exec(std::format("INSERT INTO u VALUES ({}, {}, '{}')", next_id, a, w)));
        next_id++;
    }
    const std::string quals = "a % 3 <> 0 AND a > 10";
    for (int step = 0; step < 300; step++) {
        std::string through, direct;
        const int m = 2 + int(rng() % 4), r = int(rng() % 2), d = int(rng() % 7) - 3;
        const char* w = words[rng() % 3];
        switch (rng() % 5) {
            case 0:
                through = std::format("UPDATE v2 SET n = n + {} WHERE k % {} = {}", d, m, r);
                direct = std::format("UPDATE u SET a = a + {} WHERE {} AND id % {} = {}", d, quals, m, r);
                break;
            case 1:
                through = std::format("UPDATE v2 SET s = '{}', n = n2 / 2 + 1 WHERE s <> '{}'", w, w);
                direct = std::format("UPDATE u SET b = '{}', a = a * 2 / 2 + 1 WHERE {} AND b <> '{}'", w, quals, w);
                break;
            case 2:
                through = std::format("DELETE FROM v2 WHERE s = '{}' AND k % {} = {}", w, m, r);
                direct = std::format("DELETE FROM u WHERE {} AND b = '{}' AND id % {} = {}", quals, w, m, r);
                break;
            case 3: {
                const int a = int(rng() % 40);
                through = std::format("INSERT INTO v2 (s, k, n) VALUES ('{}', {}, {})", w, next_id, a);
                direct = std::format("INSERT INTO u (b, id, a) VALUES ('{}', {}, {})", w, next_id, a);
                next_id++;
                break;
            }
            default: {
                // ON CONFLICT through the views: an existing key updated when
                // the views see it, a new one inserted; a conflicting row the
                // views do not see refused (PostgreSQL 19's
                // WCO_VIEW_CONFLICT_CHECK, 55000).
                const int k = 1 + int(rng() % uint64_t(next_id));
                through = std::format("INSERT INTO v2 (k, n, s) VALUES ({}, 13, '{}') ON CONFLICT (k) DO UPDATE SET s = excluded.s || v2.s", k, w);
                const auto seen = column(*db, std::format("SELECT count(*) FROM u WHERE id = {} AND {}", k, quals)).at(0);
                const auto exists = column(*db, std::format("SELECT count(*) FROM u WHERE id = {}", k)).at(0);
                if (exists == "0") direct = std::format("INSERT INTO u VALUES ({}, 13, '{}')", k, w);
                else if (seen == "1") direct = std::format("UPDATE u SET b = '{}' || b WHERE id = {}", w, k);
                if (k == next_id) next_id++;
                break;
            }
        }
        INFO(through);
        INFO(direct);
        auto a = db->exec(through);
        if (direct.empty()) CHECK(state_of(a) == "55000");
        else CHECK(state_of(a) == state_of(db->exec(direct)));
        REQUIRE(contents(*db, "t") == contents(*db, "u"));
    }
}

TEST_CASE("sql views: WITH CHECK OPTION refuses what a checking level does not see", "[sql][views]")
{
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE t (id int PRIMARY KEY, a int NOT NULL, b text)"));
    REQUIRE(db->exec("CREATE VIEW base AS SELECT * FROM t WHERE a > 0"));
    REQUIRE(db->exec("CREATE VIEW loc AS SELECT * FROM base WHERE a < 100 WITH LOCAL CHECK OPTION"));
    REQUIRE(db->exec("CREATE VIEW cas AS SELECT * FROM base WHERE a < 100 WITH CASCADED CHECK OPTION"));
    REQUIRE(db->exec("CREATE VIEW top AS SELECT * FROM loc WHERE a % 2 = 0"));
    REQUIRE(db->exec("CREATE VIEW topc AS SELECT * FROM loc WHERE a % 2 = 0 WITH CASCADED CHECK OPTION"));
    struct Level {
        const char* name;
        bool (*sees)(int);   // the quals a row must meet, the checking levels'
    };
    const Level levels[] = {
        {"base", [](int) { return true; }},
        {"loc", [](int a) { return a < 100; }},
        {"cas", [](int a) { return a > 0 && a < 100; }},
        {"top", [](int a) { return a < 100; }},   // loc's own check only
        {"topc", [](int a) { return a % 2 == 0 && a < 100 && a > 0; }},
    };
    std::mt19937_64 rng(1812);
    int id = 1;
    for (int i = 0; i < 400; i++) {
        const Level& l = levels[rng() % std::size(levels)];
        const int a = int(rng() % 220) - 60;
        if (rng() % 2) {
            auto r = db->exec(std::format("INSERT INTO {} (id, a, b) VALUES ({}, {}, 'r')", l.name, id++, a));
            INFO(std::format("INSERT INTO {} a = {}", l.name, a));
            CHECK(state_of(r) == (l.sees(a) ? "ok" : "44000"));
        }
        else {
            // An UPDATE of the rows the view sees: refused when a new value
            // is not seen by the checking levels and a row was there.
            const int k = 1 + int(rng() % uint64_t(id));
            const auto visible = column(*db, std::format("SELECT count(*) FROM {} WHERE id = {}", l.name, k)).at(0);
            auto r = db->exec(std::format("UPDATE {} SET a = {} WHERE id = {}", l.name, a, k));
            INFO(std::format("UPDATE {} SET a = {} WHERE id = {}", l.name, a, k));
            CHECK(state_of(r) == (visible == "0" || l.sees(a) ? "ok" : "44000"));
        }
    }
}

TEST_CASE("sql views: pg_relation_is_updatable and pg_column_is_updatable are the DML's", "[sql][views]")
{
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE t (id int PRIMARY KEY, a int, b text)"));
    REQUIRE(db->exec("INSERT INTO t VALUES (1, 1, 'x')"));
    const char* selects[] = {"id, a, b", "a, b", "a + 1 AS a1, b", "b, upper(b) AS ub, id", "*", "t", "count(*) AS n",
                             "a, b, 1 AS one", "id AS i, id AS j"};
    const char* tails[] = {"", " WHERE a > 0", " GROUP BY a, b, id", " LIMIT 1", " ORDER BY a", " OFFSET 0"};
    const char* prefixes[] = {"", "DISTINCT "};
    std::mt19937_64 rng(77);
    for (int i = 0; i < 120; i++) {
        const std::string def = std::format("SELECT {}{} FROM t{}", prefixes[rng() % 2 ? 0 : rng() % 2], selects[rng() % std::size(selects)],
                                            tails[rng() % std::size(tails)]);
        if (!db->exec("CREATE VIEW v AS " + def)) continue;   // count(*) with GROUP BY a, ...
        INFO(def);
        const int events = std::stoi(column(*db, "SELECT pg_relation_is_updatable('v'::regclass, false)").at(0));
        auto del = db->exec("DELETE FROM v WHERE false");
        CHECK(state_of(del) == ((events & 16) ? "ok" : "55000"));
        const auto names = column(*db, "SELECT attname FROM pg_attribute WHERE attrelid = 'v'::regclass AND attnum > 0 ORDER BY attnum");
        bool any = false;
        for (size_t c = 0; c < names.size(); c++) {
            const bool up = column(*db, std::format("SELECT pg_column_is_updatable('v'::regclass, {}::int2, false)", c + 1)).at(0) == "t";
            any = any || up;
            auto r = db->exec(std::format("UPDATE v SET \"{0}\" = \"{0}\" WHERE false", names[c]));
            INFO(names[c]);
            CHECK(state_of(r) == (up ? "ok" : (events & 16) ? "0A000" : "55000"));
        }
        CHECK(bool(events & 4) == any);
        CHECK(bool(events & 8) == any);
        REQUIRE(db->exec("DROP VIEW v"));
    }
}
