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

// Partitioned tables (docs/sql-fts-extensions-design.md, P1b). The laws:
//  - a row goes to the leaf partition its keys name, level by level (LIST,
//    RANGE with MINVALUE / MAXVALUE, HASH, DEFAULT): a reference router in the
//    test says which, or that none takes it (23514), and tableoid says the
//    same;
//  - the leaves split the root's rows: each row in exactly one, a partition's
//    rows the root's its constraint takes;
//  - DML through a partition is the root's DML on its rows: an INSERT, an
//    UPDATE that leaves the partition refused (23514), a DELETE of its rows
//    only; ONLY a partitioned table has no rows;
//  - all of it holds after a reopen of a file store, after renames;
//  - P1c1: a row's NOT NULLs and CHECKs are its leaf's (the table's and its
//    partitions' down to the leaf), checked in ExecInsert's order (the route,
//    NOT NULLs, CHECKs by name, a leaf written to its partition constraint
//    last), the errors naming the leaf; a partition's defaults are an INSERT's
//    into it; all of it after a reopen.
//  - P1e: a leaf's rows are in its own containers: a leaf's rows are exactly
//    the model's rows its bound takes, a key of the root (its columns the
//    partition key's) is unique, looked up by it, through ON CONFLICT and
//    UPDATEs that move rows between leaves; DROP TABLE and TRUNCATE of a leaf
//    take its rows only; ALTER TABLE of the root that rewrites the rows (a
//    column added with a default, one dropped, a type changed) keeps each
//    leaf's; all of it after a reopen.
//  - E2: reads of a partitioned table pruned by the conjuncts of its keys'
//    columns and by its leaves' indexes are the rows of the same query over a
//    plain table of the same rows (WHERE, parameters, joins' outer rows,
//    UPDATE, DELETE), with enable_partition_pruning on and off.
//  - E3: ATTACH PARTITION and DETACH PARTITION keep a table's rows (its
//    containers), refused while a row is out of the bound (23514); the root's
//    rows are its attached tables', routed to them, found by the root's key
//    and index; a detached table takes any row; after reopens, of a table
//    clustered by its key too.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <iterator>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

std::vector<std::string> rows(Database& db, const std::string& text)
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
        std::string line;
        for (size_t c = 0; c < st->column_count(); c++) {
            line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        }
        r.push_back(line);
    }
    return r;
}

std::string one(Database& db, const std::string& text)
{
    auto r = rows(db, text);
    REQUIRE(r.size() == 1);
    return r[0];
}

std::string state_of(const Expected<void>& r)
{
    return r ? std::string("ok") : sqlstate(r.error());
}

void exec(Database& db, const std::string& text)
{
    auto r = db.exec(text);
    if (!r) {
        FAIL(text + ": " + to_string(r.error()));
    }
}

std::string lit(const std::optional<int>& v)
{
    return v ? std::to_string(*v) : std::string("NULL");
}

// The tree:
//   t LIST (a): l1 IN (0, 1, 2); l2 IN (3, 4) RANGE (b); l3 IN (5, NULL) HASH (b); ld DEFAULT
//   l2 RANGE (b): r1 FROM (MINVALUE) TO (0), r2 FROM (0) TO (50); no default
//   l3 HASH (b): h0, h1, h2 (MODULUS 3)
// The reference router: the leaf, "hash" for l3's (the hash's leaf is the
// engine's), empty for none.
std::string leaf_of(std::optional<int> a, std::optional<int> b)
{
    if (a && *a >= 0 && *a <= 2) return "l1";
    if (a && (*a == 3 || *a == 4)) {
        if (!b) return "";
        if (*b < 0) return "r1";
        if (*b < 50) return "r2";
        return "";
    }
    if (!a || *a == 5) return "hash";
    return "ld";
}

const char* const Leaves[] = {"l1", "r1", "r2", "h0", "h1", "h2", "ld"};

void make_tree(Database& db)
{
    exec(db, "CREATE TABLE t (id int, a int, b int, c text) PARTITION BY LIST (a)");
    exec(db, "CREATE TABLE l1 PARTITION OF t FOR VALUES IN (0, 1, 2)");
    exec(db, "CREATE TABLE l2 PARTITION OF t FOR VALUES IN (3, 4) PARTITION BY RANGE (b)");
    exec(db, "CREATE TABLE r1 PARTITION OF l2 FOR VALUES FROM (MINVALUE) TO (0)");
    exec(db, "CREATE TABLE r2 PARTITION OF l2 FOR VALUES FROM (0) TO (50)");
    exec(db, "CREATE TABLE l3 PARTITION OF t FOR VALUES IN (5, NULL) PARTITION BY HASH (b)");
    for (int r = 0; r < 3; r++) exec(db, std::format("CREATE TABLE h{} PARTITION OF l3 FOR VALUES WITH (MODULUS 3, REMAINDER {})", r, r));
    exec(db, "CREATE TABLE ld PARTITION OF t DEFAULT");
}

struct Model {
    std::map<int, std::pair<std::optional<int>, std::optional<int>>> rows;   // id -> (a, b)
    std::map<std::optional<int>, std::string> hash_leaf;                     // b -> its hash leaf, once seen
};

// The laws over the whole tree: each row's leaf (tableoid), the leaves' rows,
// a hash leaf a function of b.
void check_tree(Database& db, Model& m)
{
    std::map<int, std::string> seen;
    for (const auto& line: rows(db, "SELECT id, tableoid::regclass FROM t ORDER BY id")) {
        const auto bar = line.find('|');
        seen[std::stoi(line.substr(0, bar))] = line.substr(bar + 1);
    }
    REQUIRE(seen.size() == m.rows.size());
    std::map<std::string, size_t> counts;
    for (const auto& [id, ab]: m.rows) {
        REQUIRE(seen.count(id));
        const auto want = leaf_of(ab.first, ab.second);
        const auto& got = seen[id];
        if (want == "hash") {
            CHECK((got == "h0" || got == "h1" || got == "h2"));
            auto [it, fresh] = m.hash_leaf.emplace(ab.second, got);
            CHECK(it->second == got);   // a function of b
        }
        else {
            CHECK(got == want);
        }
        counts[got]++;
    }
    size_t total = 0;
    for (const char* leaf: Leaves) {
        const auto n = std::stoul(one(db, std::format("SELECT count(*) FROM {}", leaf)));
        CHECK(n == counts[leaf]);
        total += n;
        // Its rows are the root's of that tableoid.
        CHECK(one(db, std::format("SELECT count(*) FROM (SELECT id FROM {0} EXCEPT SELECT id FROM t WHERE tableoid = '{0}'::regclass) x", leaf))
              == "0");
    }
    CHECK(total == m.rows.size());
    CHECK(one(db, "SELECT count(*) FROM l2") == std::to_string(counts["r1"] + counts["r2"]));
    CHECK(one(db, "SELECT count(*) FROM l3") == std::to_string(counts["h0"] + counts["h1"] + counts["h2"]));
    CHECK(one(db, "SELECT count(*) FROM ONLY t") == "0");
    CHECK(one(db, "SELECT count(*) FROM ONLY l2") == "0");
}

}   // namespace

TEST_CASE("sql partitions: rows go to the leaf their keys name, DML through partitions is the root's", "[sql][partitions]")
{
    auto db = Database::open();
    REQUIRE(db);
    make_tree(*db);
    Model m;
    std::mt19937 rng(20261218);
    auto key = [&](int lo, int hi) -> std::optional<int> {
        if (rng() % 10 == 0) return std::nullopt;
        return lo + int(rng() % unsigned(hi - lo + 1));
    };
    int next_id = 1;
    for (int step = 0; step < 600; step++) {
        const int op = int(rng() % 10);
        if (op < 4) {
            // An INSERT into the root: the reference's leaf, or 23514.
            const auto a = key(-1, 7), b = key(-60, 70);
            const int id = next_id++;
            const auto r = db->exec(std::format("INSERT INTO t VALUES ({}, {}, {}, 'x')", id, lit(a), lit(b)));
            if (leaf_of(a, b).empty()) {
                CHECK(state_of(r) == "23514");
            }
            else {
                REQUIRE(r);
                m.rows[id] = {a, b};
            }
        }
        else if (op < 6) {
            // An INSERT into a leaf: taken exactly when the reference routes it there.
            const char* leaf = Leaves[rng() % std::size(Leaves)];
            const auto a = key(-1, 7), b = key(-60, 70);
            const int id = next_id++;
            const auto r = db->exec(std::format("INSERT INTO {} VALUES ({}, {}, {}, 'y')", leaf, id, lit(a), lit(b)));
            const auto want = leaf_of(a, b);
            bool fits = want == leaf;
            if (want == "hash" && std::string_view(leaf).starts_with('h')) {
                auto it = m.hash_leaf.find(b);
                if (it == m.hash_leaf.end()) fits = bool(r);   // not seen yet: the engine's word, kept below
                else fits = it->second == leaf;
            }
            CHECK(state_of(r) == (fits ? "ok" : "23514"));
            if (r) {
                m.rows[id] = {a, b};
                if (want == "hash") m.hash_leaf.emplace(b, leaf);
            }
        }
        else if (op < 8 && !m.rows.empty()) {
            // An UPDATE of a row's keys through its leaf: refused unless it stays
            // there; through the root it moves.
            auto it = m.rows.begin();
            std::advance(it, ptrdiff_t(rng() % m.rows.size()));
            const int id = it->first;
            const auto from = one(*db, std::format("SELECT tableoid::regclass FROM t WHERE id = {}", id));
            const auto a = key(-1, 7), b = key(-60, 70);
            const bool via_root = rng() % 2;
            const auto r = db->exec(std::format("UPDATE {} SET a = {}, b = {} WHERE id = {}", via_root ? "t" : from, lit(a), lit(b), id));
            const auto want = leaf_of(a, b);
            bool ok = via_root ? !want.empty() : want == from;
            if (want == "hash") {
                auto h = m.hash_leaf.find(b);
                if (!via_root) ok = from.starts_with('h') && (h == m.hash_leaf.end() ? bool(r) : h->second == from);
            }
            CHECK(state_of(r) == (ok ? "ok" : "23514"));
            if (r) it->second = {a, b};
        }
        else if (!m.rows.empty()) {
            // A DELETE through a leaf: its rows only.
            const char* leaf = Leaves[rng() % std::size(Leaves)];
            const auto before = rows(*db, std::format("SELECT id FROM {} WHERE id % 7 = {}", leaf, step % 7));
            exec(*db, std::format("DELETE FROM {} WHERE id % 7 = {}", leaf, step % 7));
            for (const auto& id: before) m.rows.erase(std::stoi(id));
        }
        if (step % 50 == 49) check_tree(*db, m);
    }
    check_tree(*db, m);
    // TRUNCATE of a partition: its rows only.
    const auto in_r2 = rows(*db, "SELECT id FROM r2");
    exec(*db, "TRUNCATE r2");
    for (const auto& id: in_r2) m.rows.erase(std::stoi(id));
    check_tree(*db, m);
    CHECK(state_of(db->exec("TRUNCATE ONLY t")) == "42809");
    CHECK(state_of(db->exec("UPDATE ONLY t SET c = 'z'")) == "ok");
    CHECK(one(*db, "SELECT count(*) FROM t WHERE c = 'z'") == "0");
}

TEST_CASE("sql partitions: the tree after a reopen and renames", "[sql][partitions]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-partitions-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        Model m;
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            make_tree(*db);
            for (int id = 1; id <= 200; id++) {
                const std::optional<int> a = id % 11 == 0 ? std::nullopt : std::optional<int>(id % 8 - 1);
                const std::optional<int> b = id % 13 == 0 ? std::nullopt : std::optional<int>(id % 101 - 50);
                if (leaf_of(a, b).empty()) continue;
                exec(*db, std::format("INSERT INTO t VALUES ({}, {}, {}, 'x')", id, lit(a), lit(b)));
                m.rows[id] = {a, b};
            }
            check_tree(*db, m);
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            check_tree(*db, m);
            // Renames: the root, a partitioned partition, a key's column.
            exec(*db, "ALTER TABLE t RENAME TO tt");
            exec(*db, "ALTER TABLE tt RENAME TO t");
            exec(*db, "ALTER TABLE l2 RENAME TO l2x");
            exec(*db, "ALTER TABLE l2x RENAME TO l2");
            exec(*db, "ALTER TABLE t RENAME COLUMN b TO bb");
            exec(*db, "ALTER TABLE t RENAME COLUMN bb TO b");
            CHECK(state_of(db->exec("ALTER TABLE t DROP COLUMN b")) == "42P16");
            CHECK(state_of(db->exec("ALTER TABLE l1 ADD COLUMN z int")) == "42P16");
            exec(*db, "INSERT INTO t VALUES (1000, 3, 10, 'w')");
            m.rows[1000] = {3, 10};
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            check_tree(*db, m);
            CHECK(one(*db, "SELECT pg_get_partkeydef('l2'::regclass)") == "RANGE (b)");
            CHECK(one(*db, "SELECT count(*) FROM pg_partition_tree('t')") == "10");
        }
        std::filesystem::remove(path, ec);
    }
}

namespace {

// P1c1's tree: t LIST (a): l1 IN (0, 1, 2) (b NOT NULL, CHECK l1_b b > -10);
// l2 IN (3, 4) (CHECK l2_b b < 40) RANGE (b): r1 FROM (MINVALUE) TO (0)
// (CHECK r1_c c <> 'bad'), r2 FROM (0) TO (50) (c DEFAULT 'r2'); ld DEFAULT
// (c NOT NULL); t's CHECK a_root (b > -100).
void make_own_tree(Database& db)
{
    exec(db, "CREATE TABLE t (id int, a int, b int, c text, CONSTRAINT a_root CHECK (b > -100)) PARTITION BY LIST (a)");
    exec(db, "CREATE TABLE l1 PARTITION OF t (b NOT NULL, CONSTRAINT l1_b CHECK (b > -10)) FOR VALUES IN (0, 1, 2)");
    exec(db, "CREATE TABLE l2 PARTITION OF t (CONSTRAINT l2_b CHECK (b < 40)) FOR VALUES IN (3, 4) PARTITION BY RANGE (b)");
    exec(db, "CREATE TABLE r1 PARTITION OF l2 (CONSTRAINT r1_c CHECK (c <> 'bad')) FOR VALUES FROM (MINVALUE) TO (0)");
    exec(db, "CREATE TABLE r2 PARTITION OF l2 (c DEFAULT 'r2') FOR VALUES FROM (0) TO (50)");
    exec(db, "CREATE TABLE ld PARTITION OF t (c NOT NULL) DEFAULT");
}

struct OwnRow {
    std::optional<int> a, b;
    std::optional<std::string> c;
};

std::string own_route(const OwnRow& r)
{
    if (r.a && *r.a >= 0 && *r.a <= 2) return "l1";
    if (r.a && (*r.a == 3 || *r.a == 4)) {
        if (!r.b) return "";
        if (*r.b < 0) return "r1";
        if (*r.b < 50) return "r2";
        return "";
    }
    return "ld";
}

// The leaf's NOT NULLs (by column order) and CHECKs (by name): its error's
// SQLSTATE, or "".
std::string own_checks(const std::string& leaf, const OwnRow& r)
{
    if (leaf == "l1" && !r.b) return "23502";
    if (leaf == "ld" && !r.c) return "23502";
    auto fails = [](bool known, bool holds) { return known && !holds; };
    if (fails(bool(r.b), r.b && *r.b > -100)) return "23514";                                     // a_root
    if (leaf == "l1" && fails(bool(r.b), r.b && *r.b > -10)) return "23514";                      // l1_b
    if ((leaf == "r1" || leaf == "r2") && fails(bool(r.b), r.b && *r.b < 40)) return "23514";     // l2_b
    if (leaf == "r1" && fails(bool(r.c), r.c && *r.c != "bad")) return "23514";                   // r1_c
    return "";
}

// What an INSERT of r into `target` (t or a leaf) does: "ok", or the SQLSTATE
// and the relation its error names.
std::pair<std::string, std::string> own_expected(const std::string& target, const OwnRow& r)
{
    const std::string leaf = own_route(r);
    if (target == "t") {
        if (leaf.empty()) return {"23514", leaf};
        auto e = own_checks(leaf, r);
        return e.empty() ? std::pair<std::string, std::string>{"ok", ""} : std::pair<std::string, std::string>{e, leaf};
    }
    if (auto e = own_checks(target, r); !e.empty()) return {e, target};
    if (leaf != target) return {"23514", target};   // its partition constraint
    return {"ok", ""};
}

std::string text_lit(const std::optional<std::string>& v)
{
    return v ? "'" + *v + "'" : std::string("NULL");
}

void check_own_inserts(Database& db, std::mt19937& rng, int n, int& id)
{
    const char* const targets[] = {"t", "t", "l1", "r1", "r2", "ld"};
    for (int i = 0; i < n; i++) {
        OwnRow r;
        if (rng() % 8) r.a = int(rng() % 7);
        if (rng() % 8) r.b = int(rng() % 211) - 150;
        if (rng() % 4) r.c = rng() % 3 ? "ok" : "bad";
        const std::string target = targets[rng() % 6];
        const auto [state, rel] = own_expected(target, r);
        const auto sql = std::format("INSERT INTO {} VALUES ({}, {}, {}, {})", target, ++id, lit(r.a), lit(r.b), text_lit(r.c));
        auto res = db.exec(sql);
        INFO(sql);
        CHECK(state_of(res) == state);
        if (!res && !rel.empty()) CHECK(to_string(res.error()).find(std::format("relation \"{}\"", rel)) != std::string::npos);
        if (res) CHECK(one(db, std::format("SELECT tableoid::regclass FROM t WHERE id = {}", id)) == own_route(r));
    }
}

}

TEST_CASE("sql partitions: a partition's NOT NULLs, CHECKs and defaults are its rows'", "[sql][partitions]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-partitions-own-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::mt19937 rng(20261218);
        int id = 0;
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            make_own_tree(*db);
            check_own_inserts(*db, rng, 400, id);
            // Defaults: the target's own, else its parents', else the table's.
            CHECK(one(*db, "INSERT INTO r2 (id, a, b) VALUES (9001, 3, 5) RETURNING c") == "r2");
            CHECK(one(*db, "INSERT INTO t (id, a, b) VALUES (9002, 3, 5) RETURNING c") == "NULL");
            CHECK(one(*db, "INSERT INTO l2 (id, a, b) VALUES (9003, 3, 5) RETURNING tableoid::regclass, c") == "r2|NULL");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            check_own_inserts(*db, rng, 200, id);
            CHECK(one(*db, "INSERT INTO r2 (id, a, b) VALUES (9004, 3, 6) RETURNING c") == "r2");
            // A partition's CHECK dropped and added again, a NOT NULL dropped.
            CHECK(state_of(db->exec("ALTER TABLE r1 DROP CONSTRAINT a_root")) == "42P16");
            exec(*db, "ALTER TABLE r1 DROP CONSTRAINT r1_c");
            CHECK(state_of(db->exec("INSERT INTO t VALUES (9005, 3, -1, 'bad')")) == "ok");
            CHECK(state_of(db->exec("ALTER TABLE r1 ADD CONSTRAINT r1_c CHECK (c <> 'bad')")) == "23514");
            exec(*db, "DELETE FROM t WHERE id = 9005");
            exec(*db, "ALTER TABLE r1 ADD CONSTRAINT r1_c CHECK (c <> 'bad')");
            exec(*db, "ALTER TABLE ld ALTER COLUMN c DROP NOT NULL");
            CHECK(state_of(db->exec("ALTER TABLE l1 ALTER COLUMN b DROP NOT NULL")) == "ok");
            CHECK(state_of(db->exec("INSERT INTO t VALUES (9006, 9, 1, NULL)")) == "ok");
            exec(*db, "DELETE FROM t WHERE id = 9006");
            exec(*db, "ALTER TABLE ld ALTER COLUMN c SET NOT NULL");
            exec(*db, "ALTER TABLE l1 ALTER COLUMN b SET NOT NULL");
            check_own_inserts(*db, rng, 200, id);
            // A column renamed: the partitions' CHECKs and options read it by its new name.
            exec(*db, "ALTER TABLE t RENAME COLUMN c TO cc");
            CHECK(state_of(db->exec("INSERT INTO t VALUES (9007, 3, -1, 'bad')")) == "23514");
            CHECK(one(*db, "INSERT INTO r2 (id, a, b) VALUES (9008, 3, 7) RETURNING cc") == "r2");
            exec(*db, "ALTER TABLE t RENAME COLUMN cc TO c");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            check_own_inserts(*db, rng, 200, id);
            CHECK(one(*db, "SELECT count(*) FROM pg_constraint WHERE conrelid = 'r1'::regclass AND contype = 'c'") == "3");
            CHECK(one(*db, "SELECT string_agg(conname || ':' || conislocal || ':' || coninhcount, ',' ORDER BY conname) "
                           "FROM pg_constraint WHERE conrelid = 'r1'::regclass") == "a_root:false:1,l2_b:false:1,r1_c:true:0");
        }
        std::filesystem::remove(path, ec);
    }
}

namespace {

// The keyed tree: k RANGE (a): k1 [0, 10), k2 [10, 20), k3 [20, 30), kd DEFAULT;
// PRIMARY KEY (a, id).
std::string key_leaf(int a)
{
    if (a >= 0 && a < 10) return "k1";
    if (a >= 10 && a < 20) return "k2";
    if (a >= 20 && a < 30) return "k3";
    return "kd";
}

const char* const KeyLeaves[] = {"k1", "k2", "k3", "kd"};

using KeyModel = std::map<std::pair<int, int>, std::string>;   // (a, id) -> v

void check_keyed(Database& db, const KeyModel& m, const std::string& vcol = "v")
{
    std::map<std::string, std::vector<std::string>> want;
    for (const auto& [k, v]: m) want[key_leaf(k.first)].push_back(std::format("{}|{}|{}", k.first, k.second, v));
    size_t total = 0;
    for (const char* leaf: KeyLeaves) {
        auto got = rows(db, std::format("SELECT a, id, {} FROM {} ORDER BY a, id", vcol, leaf));
        CHECK(got == want[leaf]);
        total += got.size();
    }
    CHECK(total == m.size());
    CHECK(one(db, "SELECT count(*) FROM k") == std::to_string(m.size()));
    // Its key looked up (an index's read in the leaf).
    size_t i = 0;
    for (const auto& [k, v]: m) {
        if (i++ % 17) continue;
        CHECK(one(db, std::format("SELECT {} FROM k WHERE a = {} AND id = {}", vcol, k.first, k.second)) == v);
    }
}

}   // namespace

TEST_CASE("sql partitions: a leaf's rows in its own containers, the root's keys per leaf", "[sql][partitions]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-partitions-keys-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        KeyModel m;
        std::mt19937 rng(20261219 + unsigned(kind));
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            exec(*db, "CREATE TABLE k (id int, a int, v text, PRIMARY KEY (a, id)) PARTITION BY RANGE (a)");
            exec(*db, "CREATE TABLE k1 PARTITION OF k FOR VALUES FROM (0) TO (10)");
            exec(*db, "CREATE TABLE k2 PARTITION OF k FOR VALUES FROM (10) TO (20)");
            exec(*db, "CREATE TABLE k3 PARTITION OF k FOR VALUES FROM (20) TO (30)");
            exec(*db, "CREATE TABLE kd PARTITION OF k DEFAULT");
            for (int step = 0; step < 800; step++) {
                const int op = int(rng() % 10);
                const int a = int(rng() % 40) - 5, id = int(rng() % 30);
                const std::string v = std::format("v{}", step);
                if (op < 4) {
                    // INSERT: 23505 exactly when the key is there.
                    const char* into = rng() % 3 ? "k" : KeyLeaves[rng() % 4];
                    const auto r = db->exec(std::format("INSERT INTO {} VALUES ({}, {}, '{}')", into, id, a, v));
                    const bool fits = std::string_view(into) == "k" || key_leaf(a) == into;
                    CHECK(state_of(r) == (!fits ? "23514" : m.contains({a, id}) ? "23505" : "ok"));
                    if (r) m[{a, id}] = v;
                }
                else if (op < 6) {
                    // ON CONFLICT on the key: the row there updated.
                    exec(*db, std::format("INSERT INTO k VALUES ({}, {}, '{}') ON CONFLICT (a, id) DO UPDATE SET v = excluded.v || 'u'", id, a, v));
                    m[{a, id}] = m.contains({a, id}) ? v + "u" : v;
                }
                else if (op < 8 && !m.empty()) {
                    // An UPDATE of a row's key through the root: it moves to the
                    // leaf of its new key, 23505 when that key is there.
                    auto it = m.begin();
                    std::advance(it, ptrdiff_t(rng() % m.size()));
                    const auto from = it->first;
                    const auto r = db->exec(std::format("UPDATE k SET a = {}, v = v || 'm' WHERE a = {} AND id = {}", a, from.first, from.second));
                    const bool clash = a != from.first && m.contains({a, from.second});
                    CHECK(state_of(r) == (clash ? "23505" : "ok"));
                    if (r) {
                        auto val = it->second + "m";
                        m.erase(it);
                        m[{a, from.second}] = val;
                    }
                }
                else {
                    // A DELETE through a leaf or the root.
                    const char* from = rng() % 2 ? "k" : KeyLeaves[rng() % 4];
                    exec(*db, std::format("DELETE FROM {} WHERE id % 5 = {}", from, step % 5));
                    std::erase_if(m, [&](const auto& kv) {
                        return kv.first.second % 5 == step % 5 && (std::string_view(from) == "k" || key_leaf(kv.first.first) == from);
                    });
                }
                if (step % 100 == 99) check_keyed(*db, m);
            }
            check_keyed(*db, m);
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            check_keyed(*db, m);
            // TRUNCATE of a leaf, DROP TABLE of one: its rows only; made again empty.
            exec(*db, "TRUNCATE k2");
            std::erase_if(m, [](const auto& kv) { return key_leaf(kv.first.first) == "k2"; });
            check_keyed(*db, m);
            exec(*db, "DROP TABLE k3");
            std::erase_if(m, [](const auto& kv) { return key_leaf(kv.first.first) == "k3"; });
            CHECK(one(*db, "SELECT count(*) FROM k") == std::to_string(m.size()));
            exec(*db, "CREATE TABLE k3 PARTITION OF k FOR VALUES FROM (20) TO (30)");
            check_keyed(*db, m);
            // ALTERs that rewrite the rows: each leaf's kept, its key's index made again.
            exec(*db, "ALTER TABLE k ADD COLUMN w int DEFAULT 7");
            exec(*db, "ALTER TABLE k ALTER COLUMN v TYPE varchar(40)");
            exec(*db, "ALTER TABLE k DROP COLUMN w");
            exec(*db, "ALTER TABLE k RENAME COLUMN v TO vv");
            check_keyed(*db, m, "vv");
            exec(*db, "INSERT INTO k VALUES (1000, 25, 'n')");
            m[{25, 1000}] = "n";
            CHECK(state_of(db->exec("INSERT INTO k VALUES (1000, 25, 'n')")) == "23505");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            check_keyed(*db, m, "vv");
            REQUIRE(db->close());
        }
        std::filesystem::remove(path, ec);
    }
}

namespace {

// E2's trees: each a partitioned q<i> and a plain m<i> of the same rows.
const char* const PruneTrees[] = {
    // RANGE of two columns, a LIST under it, a DEFAULT.
    "CREATE TABLE q1 (id int, a int, b int, s text) PARTITION BY RANGE (a, b);"
    "CREATE TABLE q1a PARTITION OF q1 FOR VALUES FROM (MINVALUE, MINVALUE) TO (0, 0);"
    "CREATE TABLE q1b PARTITION OF q1 FOR VALUES FROM (0, 0) TO (10, 50);"
    "CREATE TABLE q1c PARTITION OF q1 FOR VALUES FROM (10, 50) TO (10, MAXVALUE);"
    "CREATE TABLE q1e PARTITION OF q1 FOR VALUES FROM (11, MINVALUE) TO (20, 0) PARTITION BY LIST (b);"
    "CREATE TABLE q1e1 PARTITION OF q1e FOR VALUES IN (-1, -2, -3);"
    "CREATE TABLE q1e2 PARTITION OF q1e FOR VALUES IN (NULL, -4);"
    "CREATE TABLE q1ed PARTITION OF q1e DEFAULT;"
    "CREATE TABLE q1d PARTITION OF q1 DEFAULT;"
    "CREATE INDEX ON q1 (b)",
    // LIST with NULL, a HASH and a RANGE (no DEFAULT) under it.
    "CREATE TABLE q2 (id int, a int, b int, s text) PARTITION BY LIST (a);"
    "CREATE TABLE q2a PARTITION OF q2 FOR VALUES IN (1, 2, 3);"
    "CREATE TABLE q2b PARTITION OF q2 FOR VALUES IN (4, NULL) PARTITION BY HASH (b);"
    "CREATE TABLE q2b0 PARTITION OF q2b FOR VALUES WITH (MODULUS 2, REMAINDER 0);"
    "CREATE TABLE q2b1 PARTITION OF q2b FOR VALUES WITH (MODULUS 2, REMAINDER 1);"
    "CREATE TABLE q2c PARTITION OF q2 FOR VALUES IN (5, 6) PARTITION BY RANGE (b);"
    "CREATE TABLE q2c1 PARTITION OF q2c FOR VALUES FROM (MINVALUE) TO (0);"
    "CREATE TABLE q2c2 PARTITION OF q2c FOR VALUES FROM (0) TO (100);"
    "CREATE TABLE q2d PARTITION OF q2 DEFAULT;"
    "CREATE INDEX ON q2 (id)",
    // HASH of two columns.
    "CREATE TABLE q3 (id int, a int, b int, s text) PARTITION BY HASH (a, b);"
    "CREATE TABLE q30 PARTITION OF q3 FOR VALUES WITH (MODULUS 3, REMAINDER 0);"
    "CREATE TABLE q31 PARTITION OF q3 FOR VALUES WITH (MODULUS 3, REMAINDER 1);"
    "CREATE TABLE q32 PARTITION OF q3 FOR VALUES WITH (MODULUS 3, REMAINDER 2)",
    // LIST of text with NULL, an index of two columns.
    "CREATE TABLE q4 (id int, a int, b int, s text) PARTITION BY LIST (s);"
    "CREATE TABLE q4a PARTITION OF q4 FOR VALUES IN ('a', 'b');"
    "CREATE TABLE q4b PARTITION OF q4 FOR VALUES IN ('c', NULL);"
    "CREATE TABLE q4d PARTITION OF q4 DEFAULT;"
    "CREATE INDEX ON q4 (a, b)",
    // RANGE of text, no DEFAULT; an expression's key under it (not pruned).
    "CREATE TABLE q5 (id int, a int, b int, s text) PARTITION BY RANGE (s);"
    "CREATE TABLE q5a PARTITION OF q5 FOR VALUES FROM (MINVALUE) TO ('m');"
    "CREATE TABLE q5b PARTITION OF q5 FOR VALUES FROM ('m') TO (MAXVALUE) PARTITION BY LIST ((a % 2));"
    "CREATE TABLE q5b0 PARTITION OF q5b FOR VALUES IN (0);"
    "CREATE TABLE q5b1 PARTITION OF q5b DEFAULT;"
    "CREATE INDEX ON q5 (s)",
};

const char* const Texts[] = {"'a'", "'b'", "'c'", "'d'", "'m'", "'n'", "'z'", "NULL"};

std::string int_lit(std::mt19937& rng)
{
    switch (rng() % 12) {
        case 0: return "NULL";
        case 1: return "3000000000";
        case 2: return "-3000000000";
        case 3: return std::format("{}::int8", int(rng() % 30) - 5);
        default: return std::to_string(int(rng() % 120) - 6);
    }
}

// A conjunct over q's columns (the keys' and others').
std::string atom(std::mt19937& rng, const char* q)
{
    static const char* const ints[] = {"id", "a", "a", "b", "b"};
    if (rng() % 5 == 0) {
        const char* t = Texts[rng() % 8];
        switch (rng() % 6) {
            case 0: return std::format("{}.s = {}", q, t);
            case 1: return std::format("{}.s < {}", q, t);
            case 2: return std::format("{}.s >= {}", q, t);
            case 3: return std::format("{}.s IN ({}, {})", q, t, Texts[rng() % 8]);
            case 4: return std::format("{}.s BETWEEN {} AND {}", q, t, Texts[rng() % 8]);
            default: return std::format("{}.s IS NULL", q);
        }
    }
    const std::string c = std::format("{}.{}", q, ints[rng() % 5]);
    switch (rng() % 11) {
        case 0: return std::format("{} = {}", c, int_lit(rng));
        case 1: return std::format("{} = {}", int_lit(rng), c);
        case 2: return std::format("{} < {}", c, int_lit(rng));
        case 3: return std::format("{} <= {}", c, int_lit(rng));
        case 4: return std::format("{} > {}", c, int_lit(rng));
        case 5: return std::format("{} >= {}", int_lit(rng), c);
        case 6: return std::format("{} BETWEEN {} AND {}", c, int_lit(rng), int_lit(rng));
        case 7: return std::format("{} IN ({}, {}, {})", c, int_lit(rng), int_lit(rng), int_lit(rng));
        case 8: return std::format("({} = {} OR {} = {})", c, int_lit(rng), c, int_lit(rng));
        case 9: return std::format("{} IS NULL", c);
        default: return std::format("{} = {}", c, int(rng() % 20) - 2);
    }
}

std::string pred(std::mt19937& rng, const char* q)
{
    std::string p = atom(rng, q);
    for (int n = int(rng() % 3); n > 0; n--) p += " AND " + atom(rng, q);
    return p;
}

}   // namespace

// P1e E2: a partitioned table's reads pruned and by its leaves' indexes give
// the rows a plain table of the same rows gives: WHERE's conjuncts on the
// keys' columns (=, IN, <, BETWEEN, NULL, another integer type, beyond the
// key's type), prepared statements' parameters, a nested loop's and a LEFT
// join's outer row, a correlated subquery's, UPDATE and DELETE; with
// enable_partition_pruning on and off; after a reopen.
TEST_CASE("sql partitions: pruned reads are the rows of the unpruned", "[sql][partitions][prune]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-partitions-prune-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::mt19937 rng(20261220 + unsigned(kind));
        const size_t nt = std::size(PruneTrees);
        auto same = [&](Database& db, size_t t, const std::string& where) {
            const auto q = rows(db, std::format("SELECT id, a, b, s FROM q{} q WHERE {} ORDER BY 1, 2, 3, 4", t + 1, where));
            const auto m = rows(db, std::format("SELECT id, a, b, s FROM m{} q WHERE {} ORDER BY 1, 2, 3, 4", t + 1, where));
            CHECK(q == m);
            if (q != m) UNSCOPED_INFO("q" << t + 1 << " WHERE " << where);
        };
        auto tables_same = [&](Database& db) {
            for (size_t t = 0; t < nt; t++) {
                CHECK(rows(db, std::format("SELECT id, a, b, s FROM q{} ORDER BY 1, 2, 3, 4", t + 1))
                      == rows(db, std::format("SELECT id, a, b, s FROM m{} ORDER BY 1, 2, 3, 4", t + 1)));
            }
        };
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            exec(*db, "CREATE TABLE o (x int, y int)");
            exec(*db, "INSERT INTO o VALUES (1, 0), (4, 50), (5, -3), (11, -10), (NULL, 2), (10, 60), (2, NULL)");
            for (size_t t = 0; t < nt; t++) {
                exec(*db, PruneTrees[t]);
                exec(*db, std::format("CREATE TABLE m{} (id int, a int, b int, s text)", t + 1));
            }
            auto insert = [&](int n) {
                for (int i = 0; i < n; i++) {
                    const auto a = rng() % 8 == 0 ? std::string("NULL") : std::to_string(int(rng() % 26) - 3);
                    const auto b = rng() % 8 == 0 ? std::string("NULL") : std::to_string(int(rng() % 116) - 6);
                    const std::string row = std::format("({}, {}, {}, {})", int(rng() % 50), a, b, Texts[rng() % 8]);
                    for (size_t t = 0; t < nt; t++) {
                        const auto r = db->exec(std::format("INSERT INTO q{} VALUES {}", t + 1, row));
                        if (!r) {
                            CHECK(sqlstate(r.error()) == "23514");   // no partition takes it
                            continue;
                        }
                        exec(*db, std::format("INSERT INTO m{} VALUES {}", t + 1, row));
                    }
                }
            };
            insert(500);
            for (size_t t = 0; t < nt; t++) {
                const auto i = t + 1;
                exec(*db, std::format("PREPARE pq{0}(int, int) AS SELECT id, a, b, s FROM q{0} WHERE a = $1 AND b <= $2 ORDER BY 1, 2, 3, 4", i));
                exec(*db, std::format("PREPARE pm{0}(int, int) AS SELECT id, a, b, s FROM m{0} WHERE a = $1 AND b <= $2 ORDER BY 1, 2, 3, 4", i));
                exec(*db, std::format("PREPARE pr{0}(text, int[]) AS SELECT id, a, b, s FROM q{0} WHERE s = $1 AND b = ANY ($2) ORDER BY 1, 2, 3, 4", i));
                exec(*db, std::format("PREPARE ps{0}(text, int[]) AS SELECT id, a, b, s FROM m{0} WHERE s = $1 AND b = ANY ($2) ORDER BY 1, 2, 3, 4", i));
            }
            for (int round = 0; round < 6; round++) {
                exec(*db, std::format("SET enable_partition_pruning = {}", round % 2 ? "off" : "on"));
                for (int k = 0; k < 60; k++) {
                    const size_t t = rng() % nt;
                    const auto i = t + 1;
                    same(*db, t, pred(rng, "q"));
                    // Parameters.
                    const auto a = int_lit(rng), b = int_lit(rng);
                    if (a.find("000000") == std::string::npos && b.find("000000") == std::string::npos) {
                        CHECK(rows(*db, std::format("EXECUTE pq{}({}, {})", i, a, b)) == rows(*db, std::format("EXECUTE pm{}({}, {})", i, a, b)));
                    }
                    const char* s = Texts[rng() % 8];
                    const auto arr = std::format("ARRAY[{}, {}]", int(rng() % 30) - 5, int(rng() % 30) - 5);
                    CHECK(rows(*db, std::format("EXECUTE pr{}({}, {})", i, s, arr)) == rows(*db, std::format("EXECUTE ps{}({}, {})", i, s, arr)));
                    // A nested loop's and a LEFT join's outer row; a correlated subquery.
                    const char* const joins[] = {
                        "SELECT o.x, o.y, q.id, q.a, q.b, q.s FROM o JOIN {} q ON q.a = o.x AND q.b > o.y ORDER BY 1, 2, 3, 4, 5, 6",
                        "SELECT o.x, o.y, q.id, q.a, q.b, q.s FROM o JOIN {} q ON q.id = o.x AND q.a BETWEEN o.x AND o.x + 5 ORDER BY 1, 2, 3, 4, 5, 6",
                        "SELECT o.x, o.y, q.id, q.a, q.b, q.s FROM o LEFT JOIN {} q ON q.a = o.x AND q.b < o.y ORDER BY 1, 2, 3, 4, 5, 6",
                        "SELECT o.x, o.y, (SELECT count(*) FROM {} q WHERE q.a = o.x AND q.b >= o.y) FROM o ORDER BY 1, 2, 3",
                        "SELECT o.x, o.y, (SELECT max(q.id) FROM {} q WHERE q.s = 'b' AND q.b = o.y) FROM o ORDER BY 1, 2, 3",
                    };
                    const char* j = joins[rng() % std::size(joins)];
                    const std::string qn = "q" + std::to_string(i), mn = "m" + std::to_string(i);
                    CHECK(rows(*db, std::vformat(j, std::make_format_args(qn))) == rows(*db, std::vformat(j, std::make_format_args(mn))));
                }
                // UPDATE and DELETE by the same conjuncts.
                for (int k = 0; k < 8; k++) {
                    const size_t t = rng() % nt;
                    const auto where = pred(rng, "q");
                    if (rng() % 2) {
                        const auto set = t >= 3 ? "b = b + 1" : "s = coalesce(s, '') || 'u'";
                        exec(*db, std::format("UPDATE q{} AS q SET {} WHERE {}", t + 1, set, where));
                        exec(*db, std::format("UPDATE m{} AS q SET {} WHERE {}", t + 1, set, where));
                    }
                    else {
                        exec(*db, std::format("DELETE FROM q{} AS q WHERE {}", t + 1, where));
                        exec(*db, std::format("DELETE FROM m{} AS q WHERE {}", t + 1, where));
                    }
                }
                tables_same(*db);
                insert(60);
            }
            exec(*db, "RESET enable_partition_pruning");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            tables_same(*db);
            for (int k = 0; k < 40; k++) {
                const size_t t = rng() % nt;
                same(*db, t, pred(rng, "q"));
            }
            REQUIRE(db->close());
        }
        std::filesystem::remove(path, ec);
    }
}

namespace {

// E3: a RANGE tree of four slots by a (slot i takes [10i, 10i + 10)), each
// slot's table attached or not; a table's rows (a, id) -> v.
using SlotRows = std::map<std::pair<int, int>, std::string>;

struct AttachTree {
    std::string root;
    bool clustered;   // the key one integer column (a): a table clustered by it, a leaf not
    std::array<bool, 4> attached{};
    std::array<SlotRows, 4> rows;

    std::string table(int i) const { return std::format("{}{}", root, i); }
};

void check_attach_tree(Database& db, const AttachTree& t)
{
    std::vector<std::string> all;
    for (int i = 0; i < 4; i++) {
        std::vector<std::string> mine;
        for (const auto& [k, v]: t.rows[size_t(i)]) mine.push_back(std::format("{}|{}|{}", k.second, k.first, v));
        CHECK(rows(db, std::format("SELECT id, a, v FROM {} ORDER BY a, id", t.table(i))) == mine);
        if (t.attached[size_t(i)]) {
            for (const auto& [k, v]: t.rows[size_t(i)]) all.push_back(std::format("{}|{}|{}|{}", t.table(i), k.second, k.first, v));
        }
    }
    CHECK(rows(db, std::format("SELECT tableoid::regclass, id, a, v FROM {} ORDER BY a, id", t.root)) == all);
    CHECK(one(db, std::format("SELECT count(*) FROM {}", t.root)) == std::to_string(all.size()));
    // By the root's index on v (each attached leaf's, the leaves' own kept on
    // detach) and by the key, pruned.
    for (int i = 0; i < 4; i++) {
        for (const auto& [k, v]: t.rows[size_t(i)]) {
            const auto want = t.attached[size_t(i)] ? std::vector<std::string>{std::format("{}|{}", k.first, k.second)} : std::vector<std::string>{};
            CHECK(rows(db, std::format("SELECT a, id FROM {} WHERE v = '{}'", t.root, v)) == want);
            // The key's slot's row (a detached table may hold another slot's keys).
            const auto& there = t.rows[size_t(k.first / 10)];
            const auto in_root = t.attached[size_t(k.first / 10)] && there.contains(k)
                                     ? std::vector<std::string>{std::format("{}|{}|{}", k.first, k.second, there.at(k))}
                                     : std::vector<std::string>{};
            CHECK(rows(db, std::format("SELECT a, id, v FROM {} WHERE a = {} AND id = {}", t.root, k.first, k.second)) == in_root);
            CHECK(one(db, std::format("SELECT count(*) FROM {} WHERE v = '{}'", t.table(i), v)) == "1");
            break;
        }
    }
}

}   // namespace

TEST_CASE("sql partitions: ATTACH and DETACH keep a table's rows, routing follows them", "[sql][partitions][attach]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-partitions-attach-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::mt19937 rng(20261218 + unsigned(kind));
        std::array<AttachTree, 2> trees{AttachTree{"k", false}, AttachTree{"c", true}};
        std::optional<Database> db;
        {
            auto o = Database::open(path.string(), kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        }
        for (auto& t: trees) {
            exec(*db, std::format("CREATE TABLE {} (id int NOT NULL, a int NOT NULL, v text, PRIMARY KEY ({})) PARTITION BY RANGE (a)", t.root,
                                  t.clustered ? "a" : "a, id"));
            exec(*db, std::format("CREATE INDEX ON {} (v)", t.root));
            for (int i = 0; i < 4; i++) {
                if (i % 2) {
                    exec(*db, std::format("CREATE TABLE {} PARTITION OF {} FOR VALUES FROM ({}) TO ({})", t.table(i), t.root, 10 * i, 10 * i + 10));
                }
                else {
                    // A table of its own, attached later.
                    exec(*db, std::format("CREATE TABLE {} (id int NOT NULL, a int NOT NULL, v text, PRIMARY KEY ({}))", t.table(i),
                                          t.clustered ? "a" : "a, id"));
                }
                t.attached[size_t(i)] = i % 2;
            }
        }
        int attaches = 0, detaches = 0;
        for (int step = 0; step < 600; step++) {
            auto& t = trees[rng() % 2];
            const int slot = int(rng() % 4);
            auto& at = t.attached[size_t(slot)];
            auto& mine = t.rows[size_t(slot)];
            const int op = int(rng() % 12);
            const int a = int(rng() % 40), id = t.clustered ? 0 : int(rng() % 5);
            const auto v = std::format("{}v{}", t.root, step);
            if (op < 4) {
                // An INSERT through the root: the slot of a, if attached.
                const auto r = db->exec(std::format("INSERT INTO {} VALUES ({}, {}, '{}')", t.root, id, a, v));
                auto& dest = t.rows[size_t(a / 10)];
                CHECK(state_of(r) == (!t.attached[size_t(a / 10)] ? "23514" : dest.contains({a, id}) ? "23505" : "ok"));
                if (r) dest[{a, id}] = v;
            }
            else if (op < 6) {
                // An INSERT into the slot's table: a detached one takes any a.
                const auto r = db->exec(std::format("INSERT INTO {} VALUES ({}, {}, '{}')", t.table(slot), id, a, v));
                CHECK(state_of(r) == (at && a / 10 != slot ? "23514" : mine.contains({a, id}) ? "23505" : "ok"));
                if (r) mine[{a, id}] = v;
            }
            else if (op < 8) {
                // ATTACH: refused while a row is out of its bound.
                const auto r = db->exec(std::format("ALTER TABLE {} ATTACH PARTITION {} FOR VALUES FROM ({}) TO ({})", t.root, t.table(slot), 10 * slot,
                                                    10 * slot + 10));
                const bool out = std::ranges::any_of(mine, [&](const auto& kv) { return kv.first.first / 10 != slot; });
                CHECK(state_of(r) == (at ? "42809" : out ? "23514" : "ok"));
                if (r) {
                    at = true;
                    attaches++;
                }
            }
            else if (op < 10) {
                const auto r = db->exec(std::format("ALTER TABLE {} DETACH PARTITION {}", t.root, t.table(slot)));
                CHECK(state_of(r) == (at ? "ok" : "42P01"));
                detaches += at;
                at = false;
            }
            else if (op < 11) {
                // The rows out of the slot's bound deleted.
                exec(*db, std::format("DELETE FROM {} WHERE a < {} OR a >= {}", t.table(slot), 10 * slot, 10 * slot + 10));
                std::erase_if(mine, [&](const auto& kv) { return kv.first.first / 10 != slot; });
            }
            else if (!mine.empty()) {
                // An UPDATE of a row through the root (attached) or its table.
                auto it = mine.begin();
                std::advance(it, ptrdiff_t(rng() % mine.size()));
                const auto k = it->first;
                const auto r = db->exec(std::format("UPDATE {} SET v = '{}' WHERE a = {} AND id = {}", at ? t.root : t.table(slot), v, k.first, k.second));
                CHECK(state_of(r) == "ok");
                it->second = v;
            }
            if (step % 50 == 49) {
                for (const auto& x: trees) check_attach_tree(*db, x);
                if (kind != StoreKind::memory && step % 150 == 149) {
                    db.reset();
                    auto o = Database::open(path.string(), kind);
                    REQUIRE(o);
                    db.emplace(std::move(*o));
                    for (const auto& x: trees) check_attach_tree(*db, x);
                }
            }
        }
        for (const auto& x: trees) check_attach_tree(*db, x);
        CHECK(attaches >= 10);
        CHECK(detaches >= 10);
        INFO(std::format("{} attaches, {} detaches", attaches, detaches));
        db.reset();
        std::filesystem::remove(path, ec);
    }
}

namespace {

// E4: a tree whose partitions' columns are in their own orders: ob RANGE (k)
// of ob1 (its order), ob2 (attached), obm (attached, LIST (g) of obm_a
// (attached; detached and attached again), obm_b (obm's order), obm_d
// (attached, DEFAULT)). A row's table: `at`.
struct OrdRow {
    int id, k;
    std::optional<std::string> g;
    int v;
    std::optional<int> e;
    std::string at;
};

struct OrdTree {
    std::map<std::string, std::vector<std::string>> cols;   // a relation's columns, its order
    std::map<int, OrdRow> rows;                              // by id
    bool has_e = false;
    std::string vname = "v";
    bool a_attached = true;
};

// The leaf the route gives a row (none: "").
std::string ord_route(const OrdRow& r, const OrdTree& t)
{
    if (r.k >= 0 && r.k < 10) return "ob1";
    if (r.k >= 10 && r.k < 20) return "ob2";
    if (r.k >= 20 && r.k < 40) return r.g == "a" && t.a_attached ? "obm_a" : r.g == "b" ? "obm_b" : "obm_d";
    return "";
}

// A table is `rel` or under it.
bool ord_under(const std::string& rel, const std::string& at, const OrdTree& t)
{
    if (at.empty()) return false;
    if (rel == at) return true;
    if (at == "obm_a" && !t.a_attached) return false;
    if (rel == "ob") return true;
    return rel == "obm" && at.starts_with("obm_");
}

std::string ord_value(const OrdRow& r, const std::string& c, const OrdTree& t, bool sql)
{
    if (c == "id") return std::to_string(r.id);
    if (c == "k") return std::to_string(r.k);
    if (c == "g") return r.g ? (sql ? "'" + *r.g + "'" : *r.g) : std::string("NULL");
    if (c == t.vname) return std::to_string(r.v);
    if (c == "e") return r.e ? std::to_string(*r.e) : "NULL";
    return "?";
}

void check_ord_tree(Database& db, const OrdTree& t)
{
    for (const auto& [rel, cols]: t.cols) {
        std::vector<std::string> want;
        for (const auto& [id, r]: t.rows) {
            if (!ord_under(rel, r.at, t)) continue;
            std::string line;
            for (size_t i = 0; i < cols.size(); i++) line += (i ? "|" : "") + ord_value(r, cols[i], t, false);
            want.push_back(line);
        }
        INFO(rel);
        CHECK(rows(db, std::format("SELECT * FROM {} ORDER BY id", rel)) == want);
    }
    // tableoid, the index on v, the pruning by k and g.
    for (const auto& [id, r]: t.rows) {
        const bool in_root = ord_under("ob", r.at, t);
        CHECK(rows(db, std::format("SELECT tableoid::regclass, id FROM ob WHERE {} = {}", t.vname, r.v))
              == (in_root ? std::vector<std::string>{std::format("{}|{}", r.at, id)} : std::vector<std::string>{}));
        CHECK(rows(db, std::format("SELECT id FROM ob WHERE k = {} AND g IS NOT DISTINCT FROM {} AND id = {}", r.k, ord_value(r, "g", t, true), id))
              == (in_root ? std::vector<std::string>{std::to_string(id)} : std::vector<std::string>{}));
    }
}

}   // namespace

TEST_CASE("sql partitions: partitions of their own column orders hold the rows of the tree", "[sql][partitions][order]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-partitions-order-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::mt19937 rng(20261219 + unsigned(kind));
        std::optional<Database> db;
        auto open = [&] {
            db.reset();
            auto o = Database::open(path.string(), kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        };
        open();
        OrdTree t;
        const std::vector<std::string> base{"id", "k", "g", "v"};
        auto shuffled = [&] {
            auto c = base;
            do std::ranges::shuffle(c, rng);
            while (c == base);
            return c;
        };
        auto col_def = [](const std::string& c) { return c == "g" ? std::string("g text") : c + " int"; };
        auto make = [&](const std::string& name, const std::vector<std::string>& cols, const std::string& tail) {
            std::string sql = "CREATE TABLE " + name + " (";
            for (size_t i = 0; i < cols.size(); i++) sql += (i ? ", " : "") + col_def(cols[i]);
            exec(*db, sql + ")" + tail);
            t.cols[name] = cols;
        };
        int next_id = 1;
        make("ob", base, " PARTITION BY RANGE (k)");
        exec(*db, "CREATE INDEX ON ob (v)");
        exec(*db, "CREATE TABLE ob1 PARTITION OF ob FOR VALUES FROM (0) TO (10)");
        t.cols["ob1"] = base;
        make("ob2", shuffled(), "");
        make("obm", shuffled(), " PARTITION BY LIST (g)");
        make("obm_a", shuffled(), "");
        make("obm_d", shuffled(), "");
        auto insert_into = [&](const std::string& rel, const OrdRow& r) {
            std::string vals;
            for (const auto& c: t.cols[rel]) vals += (vals.empty() ? "" : ", ") + ord_value(r, c, t, true);
            return db->exec(std::format("INSERT INTO {} VALUES ({})", rel, vals));
        };
        // Rows in the tables before they are attached (checked in their order).
        for (int i = 0; i < 5; i++) {
            OrdRow r{next_id++, 10 + i, "x", 1000 + i, {}, "ob2"};
            REQUIRE(insert_into("ob2", r));
            t.rows[r.id] = r;
            OrdRow q{next_id++, 25 + i, "a", 2000 + i, {}, "obm_a"};
            REQUIRE(insert_into("obm_a", q));
            t.rows[q.id] = q;
        }
        exec(*db, "ALTER TABLE obm ATTACH PARTITION obm_a FOR VALUES IN ('a')");
        exec(*db, "CREATE TABLE obm_b PARTITION OF obm FOR VALUES IN ('b')");
        t.cols["obm_b"] = t.cols["obm"];
        exec(*db, "ALTER TABLE obm ATTACH PARTITION obm_d DEFAULT");
        exec(*db, "ALTER TABLE ob ATTACH PARTITION ob2 FOR VALUES FROM (10) TO (20)");
        exec(*db, "ALTER TABLE ob ATTACH PARTITION obm FOR VALUES FROM (20) TO (40)");
        check_ord_tree(*db, t);
        const std::vector<std::string> rels{"ob", "ob1", "ob2", "obm", "obm_a", "obm_b", "obm_d"};
        const std::array<std::optional<std::string>, 4> gs{std::string("a"), std::string("b"), std::string("c"), std::nullopt};
        auto pick = [&]() -> OrdRow& {
            auto it = t.rows.begin();
            std::advance(it, ptrdiff_t(rng() % t.rows.size()));
            return it->second;
        };
        int attaches = 0, moves = 0;
        for (int step = 0; step < 500; step++) {
            const int op = int(rng() % 12);
            if (op < 5) {
                // A positional INSERT into a relation in its order: 23514
                // exactly when the row's leaf is not under it (a detached
                // table takes any row).
                const auto& rel = rels[rng() % rels.size()];
                OrdRow r{next_id++, int(rng() % 50) - 5, gs[rng() % 4], 10000 + step, {}, {}};
                if (t.has_e && (rel != "obm_a" || t.a_attached)) r.e = 7;
                r.at = rel == "obm_a" && !t.a_attached ? "obm_a" : ord_route(r, t);
                const auto res = insert_into(rel, r);
                INFO(rel << " k=" << r.k);
                CHECK(state_of(res) == (ord_under(rel, r.at, t) ? "ok" : "23514"));
                if (res) t.rows[r.id] = r;
            }
            else if (op < 7 && !t.rows.empty()) {
                // An UPDATE through the root moving a row (another leaf, level).
                OrdRow& x = pick();
                if (!ord_under("ob", x.at, t)) continue;
                OrdRow r = x;
                r.k = int(rng() % 45);
                r.g = gs[rng() % 4];
                r.at = ord_route(r, t);
                const auto res = db->exec(std::format("UPDATE ob SET k = {}, g = {} WHERE id = {}", r.k, ord_value(r, "g", t, true), r.id));
                CHECK(state_of(res) == (r.at.empty() ? "23514" : "ok"));
                if (res) {
                    moves += r.at != x.at;
                    x = r;
                }
            }
            else if (op < 8 && !t.rows.empty()) {
                // An UPDATE through its table or its level, the row staying.
                OrdRow& x = pick();
                const std::string rel = x.at.starts_with("obm_") && ord_under("obm", x.at, t) && rng() % 2 ? "obm" : x.at;
                const std::string vcol = x.at == "obm_a" && !t.a_attached ? "v" : t.vname;
                exec(*db, std::format("UPDATE {} SET {} = {} + 100000 WHERE id = {}", rel, vcol, vcol, x.id));
                x.v += 100000;
            }
            else if (op < 9 && !t.rows.empty()) {
                // A DELETE by v through the root (its leaves' indexes).
                OrdRow& x = pick();
                if (!ord_under("ob", x.at, t)) continue;
                exec(*db, std::format("DELETE FROM ob WHERE {} = {}", t.vname, x.v));
                t.rows.erase(x.id);
            }
            else if (op < 10 && t.a_attached) {
                // ALTERs of the root: a column added (last in every
                // partition), dropped, one renamed.
                if (!t.has_e) {
                    exec(*db, "ALTER TABLE ob ADD COLUMN e int DEFAULT 7");
                    for (auto& [rel, cols]: t.cols) cols.push_back("e");
                    for (auto& [id, r]: t.rows) r.e = 7;
                    t.has_e = true;
                }
                else if (rng() % 2) {
                    exec(*db, "ALTER TABLE ob DROP COLUMN e");
                    for (auto& [rel, cols]: t.cols) std::erase(cols, "e");
                    for (auto& [id, r]: t.rows) r.e.reset();
                    t.has_e = false;
                }
                else {
                    const std::string to = t.vname == "v" ? "w" : "v";
                    exec(*db, std::format("ALTER TABLE ob RENAME COLUMN {} TO {}", t.vname, to));
                    for (auto& [rel, cols]: t.cols) std::ranges::replace(cols, t.vname, to);
                    t.vname = to;
                }
            }
            else if (op < 11 && t.vname == "v") {
                // obm_a detached (a table: any row), attached again: refused
                // while one of its rows or a DEFAULT's 'a' is out.
                if (t.a_attached) {
                    exec(*db, "ALTER TABLE obm DETACH PARTITION obm_a");
                    t.a_attached = false;
                }
                else {
                    bool out = false, def = false;
                    for (const auto& [id, r]: t.rows) {
                        out |= r.at == "obm_a" && (r.k < 20 || r.k >= 40 || r.g != "a");
                        def |= r.at == "obm_d" && r.g == "a";
                    }
                    const bool cols_same = t.cols["obm_a"].size() == t.cols["obm"].size();
                    const auto res = db->exec("ALTER TABLE obm ATTACH PARTITION obm_a FOR VALUES IN ('a')");
                    CHECK(state_of(res) == (!cols_same ? "42804" : out || def ? "23514" : "ok"));
                    if (res) {
                        t.a_attached = true;
                        attaches++;
                    }
                    else if (out) {
                        exec(*db, "DELETE FROM obm_a WHERE k < 20 OR k >= 40 OR g IS DISTINCT FROM 'a'");
                        std::erase_if(t.rows, [](const auto& kv) {
                            const auto& r = kv.second;
                            return r.at == "obm_a" && (r.k < 20 || r.k >= 40 || r.g != "a");
                        });
                    }
                    else if (def) {
                        exec(*db, "DELETE FROM obm_d WHERE g = 'a'");
                        std::erase_if(t.rows, [](const auto& kv) { return kv.second.at == "obm_d" && kv.second.g == "a"; });
                    }
                }
            }
            else if (kind != StoreKind::memory) {
                open();
            }
            if (step % 50 == 49) check_ord_tree(*db, t);
        }
        check_ord_tree(*db, t);
        CHECK(attaches >= 3);
        CHECK(moves >= 20);
        db.reset();
        std::filesystem::remove(path, ec);
    }
}

namespace {

// P1c2a: a model of a tree's partitioned indexes. Tables q (RANGE (k)), its
// partitions q<i> (a partitioned one RANGE (k) of q<i>_<j>), detached ones;
// indexes of the columns `def` ("a", "b", "a, b").
struct IxTab {
    std::string parent;   // its parent table ("" the root's, a detached one's)
    bool parted{};
    int lo{};
};
struct IxIdx {
    std::string table, def, parent;
    bool valid = true;
    int seq{};
};
struct IxModel {
    std::map<std::string, IxTab> tabs;
    std::map<std::string, IxIdx> ixs;
    int seq{};

    std::vector<std::string> children(const std::string& t) const
    {
        std::vector<std::pair<int, std::string>> r;
        for (const auto& [n, x]: tabs) {
            if (x.parent == t) r.emplace_back(x.lo, n);
        }
        std::ranges::sort(r);
        std::vector<std::string> out;
        for (auto& [lo, n]: r) out.push_back(n);
        return out;
    }
    bool taken(const std::string& n) const { return tabs.contains(n) || ixs.contains(n); }
    std::string auto_name(const std::string& t, const std::string& def) const
    {
        std::string cols = def;
        std::erase(cols, ' ');
        std::ranges::replace(cols, ',', '_');
        std::string r = t + "_" + cols + "_idx";
        for (int n = 1; taken(r); n++) r = t + "_" + cols + "_idx" + std::to_string(n);
        return r;
    }
    // DefineIndex's step for a partition (`attaching`: an invalid one not taken).
    std::string ensure(const std::string& pname, const std::string& c, bool attaching)
    {
        const std::string def = ixs.at(pname).def;
        std::string best;
        for (const auto& [n, x]: ixs) {
            if (x.table == c && x.parent.empty() && x.def == def && (x.valid || !attaching) && (best.empty() || x.seq < ixs.at(best).seq)) best = n;
        }
        if (!best.empty()) {
            ixs.at(best).parent = pname;
            return best;
        }
        const std::string n = auto_name(c, def);
        ixs[n] = IxIdx{c, def, pname, true, seq++};
        if (tabs.at(c).parted) define_children(n);
        return n;
    }
    void define_children(const std::string& pname)
    {
        bool invalid = false;
        for (const auto& c: children(ixs.at(pname).table)) invalid |= !ixs.at(ensure(pname, c, false)).valid;
        if (invalid) ixs.at(pname).valid = false;
    }
    void create(const std::string& name, const std::string& t, const std::string& def, bool only)
    {
        ixs[name] = IxIdx{t, def, "", true, seq++};
        if (!tabs.at(t).parted) return;
        if (only) ixs.at(name).valid = children(t).empty();
        else define_children(name);
    }
    // A partition `c` of `t` new or attached: t's indexes in it.
    void attached(const std::string& t, const std::string& c)
    {
        std::vector<std::pair<int, std::string>> its;
        for (const auto& [n, x]: ixs) {
            if (x.table == t) its.emplace_back(x.seq, n);
        }
        std::ranges::sort(its);
        for (const auto& [s, n]: its) ensure(n, c, true);
    }
    void validate(std::string p)
    {
        while (!p.empty()) {
            auto& x = ixs.at(p);
            if (x.valid) return;
            size_t v = 0;
            for (const auto& [n, y]: ixs) v += y.parent == p && y.valid;
            if (v != children(x.table).size()) return;
            x.valid = true;
            p = x.parent;
        }
    }
    // ALTER INDEX p ATTACH PARTITION c: its SQLSTATE.
    std::string attach_index(const std::string& p, const std::string& c)
    {
        const auto& px = ixs.at(p);
        auto& cx = ixs.at(c);
        if (!tabs.at(px.table).parted) return "42809";
        if (cx.parent != p) {
            for (const auto& [n, y]: ixs) {
                if (y.parent == p && y.table == cx.table) return "55000";
            }
            if (!cx.parent.empty()) return "55000";
            if (tabs.at(cx.table).parent != px.table) return "55000";
            if (cx.def != px.def) return "42P17";
            cx.parent = p;
        }
        validate(p);
        return "ok";
    }
    std::string drop(const std::string& x)
    {
        if (!ixs.at(x).parent.empty()) return "2BP01";
        std::vector<std::string> todo{x};
        while (!todo.empty()) {
            const std::string n = todo.back();
            todo.pop_back();
            for (const auto& [m, y]: ixs) {
                if (y.parent == n) todo.push_back(m);
            }
            ixs.erase(n);
        }
        return "ok";
    }
    void detach(const std::string& c)
    {
        const std::string t = tabs.at(c).parent;
        tabs.at(c).parent.clear();
        for (auto& [n, x]: ixs) {
            if (x.table == c && !x.parent.empty() && ixs.at(x.parent).table == t) x.parent.clear();
        }
    }
};

void check_ix_model(Database& db, const IxModel& m)
{
    std::vector<std::string> want;
    for (const auto& [n, x]: m.ixs) {
        want.push_back(std::format("{}|{}|{}|{}", n, m.tabs.at(x.table).parted ? "I" : "i", x.parent, x.valid ? "v" : "n"));
    }
    CHECK(rows(db, "SELECT c.relname, c.relkind::text, coalesce(pc.relname, ''), CASE WHEN i.indisvalid THEN 'v' ELSE 'n' END "
                   "FROM pg_class c JOIN pg_index i ON i.indexrelid = c.oid LEFT JOIN pg_inherits h ON h.inhrelid = c.oid "
                   "LEFT JOIN pg_class pc ON pc.oid = h.inhparent WHERE c.relname LIKE 'q%' ORDER BY 1") == want);
}


// P1c2b: a tree's keys (a partition's own, attached to its parent's), the
// rows of its leaves.
struct PKeyTab {
    std::string parent;   // its parent (empty: q, or a table detached)
    bool parted{};
    int lo{};
};
struct PKeyDef {
    std::string table, def;   // its columns ("k, a")
    bool primary{};
    std::string parent;       // the key it is attached to
    bool made_inh{}, valid{true};
    int seq{};
};
struct PKeyModel {
    std::map<std::string, PKeyTab> tabs;
    std::map<std::string, PKeyDef> keys;
    std::map<std::string, std::vector<std::array<int, 3>>> rows;   // a leaf's (k, a, b)
    int seq{};

    std::vector<std::string> children(const std::string& t) const
    {
        std::vector<std::pair<int, std::string>> r;
        for (const auto& [n, x]: tabs) {
            if (x.parent == t) r.emplace_back(x.lo, n);
        }
        std::ranges::sort(r);
        std::vector<std::string> out;
        for (auto& [lo, n]: r) out.push_back(n);
        return out;
    }
    // A table's keys in its SQL's order (its primary key first).
    std::vector<std::string> keys_of(const std::string& t) const
    {
        std::vector<std::tuple<int, int, std::string>> r;
        for (const auto& [n, k]: keys) {
            if (k.table == t) r.emplace_back(k.primary ? 0 : 1, k.seq, n);
        }
        std::ranges::sort(r);
        std::vector<std::string> out;
        for (auto& [a, b, n]: r) out.push_back(n);
        return out;
    }
    bool taken(const std::string& n) const { return tabs.contains(n) || keys.contains(n); }
    std::string auto_name(const std::string& t, const PKeyDef& k) const
    {
        std::string cols = k.def;
        std::erase(cols, ' ');
        std::ranges::replace(cols, ',', '_');
        const std::string base = k.primary ? t + "_pkey" : t + "_" + cols + "_key";
        std::string r = base;
        for (int n = 1; taken(r); n++) r = base + std::to_string(n);
        return r;
    }
    static std::vector<int> cols_of(const std::string& def)
    {
        std::vector<int> r;
        for (char c: def) {
            if (c == 'k') r.push_back(0);
            if (c == 'a') r.push_back(1);
            if (c == 'b') r.push_back(2);
        }
        return r;
    }
    static bool unique_rows(const std::vector<std::array<int, 3>>& rs, const std::string& def)
    {
        const auto cs = cols_of(def);
        std::set<std::vector<int>> seen;
        for (const auto& r: rs) {
            std::vector<int> v;
            for (int c: cs) v.push_back(r[size_t(c)]);
            if (!seen.insert(v).second) return false;
        }
        return true;
    }
    std::vector<std::string> leaves(const std::string& t) const
    {
        if (!tabs.at(t).parted) return {t};
        std::vector<std::string> r;
        for (const auto& c: children(t)) {
            auto l = leaves(c);
            r.insert(r.end(), l.begin(), l.end());
        }
        return r;
    }
    // DefineIndex's step: the key `p` in the partition `c`; its SQLSTATE. A
    // new or attached partition's own key of another kind is not attached
    // (`same_kind`: AttachPartitionEnsureIndexes', PB4).
    std::string ensure(const std::string& p, const std::string& c, bool& valid, bool same_kind = false)
    {
        const PKeyDef pk = keys.at(p);
        for (const auto& n: keys_of(c)) {
            auto& k = keys.at(n);
            if (k.parent.empty() && k.def == pk.def && (!same_kind || k.primary == pk.primary)) {
                k.parent = p;
                valid = k.valid;
                return "ok";
            }
        }
        if (pk.primary) {
            for (const auto& n: keys_of(c)) {
                if (keys.at(n).primary) return "42P16";
            }
        }
        PKeyDef k{c, pk.def, pk.primary, p, true, true, seq++};
        const std::string n = auto_name(c, k);
        if (!tabs.at(c).parted && !unique_rows(rows[c], pk.def)) return "23505";
        keys[n] = k;
        valid = true;
        if (tabs.at(c).parted) {
            const auto st = define_children(n);
            if (st != "ok") return st;
            valid = keys.at(n).valid;
        }
        return "ok";
    }
    std::string define_children(const std::string& n)
    {
        bool all = true;
        for (const auto& c: children(keys.at(n).table)) {
            bool v = true;
            const auto st = ensure(n, c, v);
            if (st != "ok") return st;
            all &= v;
        }
        if (!all) keys.at(n).valid = false;
        return "ok";
    }
    // ALTER TABLE [ONLY] t ADD CONSTRAINT n ...: its SQLSTATE.
    std::string add(const std::string& t, const std::string& n, const std::string& def, bool primary, bool only)
    {
        if (taken(n)) return "42P07";
        if (primary) {
            for (const auto& x: keys_of(t)) {
                if (keys.at(x).primary) return "42P16";
            }
        }
        if (!tabs.at(t).parted && !unique_rows(rows[t], def)) return "23505";
        keys[n] = PKeyDef{t, def, primary, "", false, true, seq++};
        if (!tabs.at(t).parted) return "ok";
        if (only) {
            keys.at(n).valid = children(t).empty();
            return "ok";
        }
        return define_children(n);
    }
    // A partition `c` of `t`, new or attached: t's keys in it.
    std::string attached(const std::string& t, const std::string& c)
    {
        for (const auto& n: keys_of(t)) {
            bool v = true;
            const auto st = ensure(n, c, v, true);
            if (st != "ok") return st;
        }
        return "ok";
    }
    void validate(std::string p)
    {
        while (!p.empty()) {
            auto& x = keys.at(p);
            if (x.valid) return;
            for (const auto& c: children(x.table)) {
                bool ok = false;
                for (const auto& [n, y]: keys) ok |= y.table == c && y.parent == p && y.valid;
                if (!ok) return;
            }
            x.valid = true;
            p = x.parent;
        }
    }
    std::string attach_key(const std::string& p, const std::string& c)
    {
        const auto& pk = keys.at(p);
        auto& ck = keys.at(c);
        if (!tabs.at(pk.table).parted) return "42809";
        if (ck.parent == p && tabs.at(ck.table).parent == pk.table) {
            validate(p);
            return "ok";
        }
        for (const auto& [n, y]: keys) {
            if (y.table == ck.table && y.parent == p) return "55000";
        }
        if (!ck.parent.empty()) return "55000";
        if (tabs.at(ck.table).parent != pk.table) return "55000";
        if (ck.def != pk.def) return "42P17";
        ck.parent = p;
        validate(p);
        return "ok";
    }
    std::string drop(const std::string& n)
    {
        if (!keys.at(n).parent.empty()) return "42P16";
        std::vector<std::string> todo{n};
        while (!todo.empty()) {
            const std::string x = todo.back();
            todo.pop_back();
            for (const auto& [m, y]: keys) {
                if (y.parent == x) todo.push_back(m);
            }
            keys.erase(x);
        }
        return "ok";
    }
    void detach(const std::string& c)
    {
        const std::string t = tabs.at(c).parent;
        tabs.at(c).parent.clear();
        for (auto& [n, k]: keys) {
            if (k.table == c && !k.parent.empty() && keys.at(k.parent).table == t) k.parent.clear();
        }
    }
    // A row written into the leaf `leaf`: its SQLSTATE.
    std::string write(const std::string& leaf, std::array<int, 3> r)
    {
        auto rs = rows[leaf];
        rs.push_back(r);
        for (const auto& n: keys_of(leaf)) {
            if (!unique_rows(rs, keys.at(n).def)) return "23505";
        }
        rows[leaf] = std::move(rs);
        return "ok";
    }
};

void check_pkey_model(Database& db, const PKeyModel& m)
{
    std::vector<std::string> want;
    for (const auto& [n, k]: m.keys) {
        want.push_back(std::format("{}|{}|{}|{}|{}|{}", n, k.table, k.primary ? "p" : "u", k.parent, k.made_inh ? "f" : "t", k.valid ? "v" : "n"));
    }
    std::ranges::sort(want);
    auto got = rows(db, "SELECT c.conname, t.relname, c.contype::text, coalesce(pc.conname, ''), CASE WHEN c.connoinherit THEN 't' ELSE 'f' END, "
                   "CASE WHEN i.indisvalid THEN 'v' ELSE 'n' END FROM pg_constraint c JOIN pg_class t ON t.oid = c.conrelid "
                   "JOIN pg_index i ON i.indexrelid = c.conindid LEFT JOIN pg_constraint pc ON pc.oid = c.conparentid "
                   "WHERE c.contype IN ('p', 'u') AND t.relname LIKE 'q%'");
    std::ranges::sort(got);
    std::vector<std::string> missing, extra;
    std::ranges::set_difference(want, got, std::back_inserter(missing));
    std::ranges::set_difference(got, want, std::back_inserter(extra));
    CHECK(missing == std::vector<std::string>{});
    CHECK(extra == std::vector<std::string>{});
    for (const auto& [t, x]: m.tabs) {
        if (x.parted) continue;
        std::vector<std::string> rs;
        if (auto it = m.rows.find(t); it != m.rows.end()) {
            for (const auto& r: it->second) rs.push_back(std::format("{}|{}|{}", r[0], r[1], r[2]));
        }
        std::ranges::sort(rs);
        INFO(t);
        CHECK(rows(db, std::format("SELECT k, a, b FROM {} ORDER BY k, a, b", t)) == rs);
    }
}


}   // namespace

TEST_CASE("sql partitions: the indexes of a tree are PostgreSQL's partitioned indexes", "[sql][partitions][p1c2a]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-partitions-ix-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::mt19937 rng(20261219 + 7 * unsigned(kind));
        std::optional<Database> db;
        auto open = [&] {
            db.reset();
            auto o = Database::open(path.string(), kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        };
        open();
        IxModel m;
        exec(*db, "CREATE TABLE q (k int, a int, b int) PARTITION BY RANGE (k)");
        m.tabs["q"] = IxTab{"", true, 0};
        const std::array<std::string, 3> defs{"a", "b", "a, b"};
        int next_part = 1, attaches = 0, valid_ups = 0, refusals = 0;
        auto pick = [&](const auto& map) {
            auto it = map.begin();
            std::advance(it, ptrdiff_t(rng() % map.size()));
            return it->first;
        };
        for (int step = 0; step < 400; step++) {
            const int op = int(rng() % 10);
            if (op < 3) {
                // CREATE INDEX [ON ONLY] on any table.
                const std::string t = pick(m.tabs);
                const std::string def = defs[rng() % defs.size()];
                const bool only = m.tabs.at(t).parted && rng() % 3 == 0;
                const std::string name = std::format("qx{}", m.seq);
                exec(*db, std::format("CREATE INDEX {} ON {}{} ({})", name, only ? "ONLY " : "", t, def));
                m.create(name, t, def, only);
            }
            else if (op < 5 && !m.ixs.empty()) {
                // ALTER INDEX p ATTACH PARTITION c.
                std::string p = pick(m.ixs);
                std::string c = pick(m.ixs);
                if (rng() % 4) {
                    // Mostly an invalid one's partition missing: an index of
                    // that partition of its definition (made when none).
                    std::vector<std::string> inv;
                    for (const auto& [n, x]: m.ixs) {
                        if (!x.valid) inv.push_back(n);
                    }
                    if (!inv.empty()) {
                        p = inv[rng() % inv.size()];
                        const auto& px = m.ixs.at(p);
                        for (const auto& part: m.children(px.table)) {
                            if (std::ranges::any_of(m.ixs, [&](const auto& kv) { return kv.second.parent == p && kv.second.table == part; })) continue;
                            std::string own;
                            for (const auto& [n, x]: m.ixs) {
                                if (x.table == part && x.parent.empty() && x.def == px.def) own = n;
                            }
                            if (own.empty() || rng() % 4 == 0) {
                                own = std::format("qx{}", m.seq);
                                const bool only = m.tabs.at(part).parted && rng() % 2;
                                const std::string def = rng() % 5 ? px.def : defs[rng() % defs.size()];   // (another: 42P17)
                                exec(*db, std::format("CREATE INDEX {} ON {}{} ({})", own, only ? "ONLY " : "", part, def));
                                m.create(own, part, def, only);
                            }
                            c = own;
                            break;
                        }
                    }
                }
                const bool was_valid = m.ixs.at(p).valid;
                const std::string want = m.attach_index(p, c);
                INFO(p << " <- " << c);
                CHECK(state_of(db->exec(std::format("ALTER INDEX {} ATTACH PARTITION {}", p, c))) == want);
                attaches += want == "ok";
                valid_ups += !was_valid && m.ixs.at(p).valid;
                refusals += want != "ok";
            }
            else if (op < 6 && !m.ixs.empty()) {
                const std::string x = pick(m.ixs);
                const std::string want = m.drop(x);
                CHECK(state_of(db->exec(std::format("DROP INDEX {}", x))) == want);
            }
            else if (op < 7 && next_part < 8) {
                // A new partition: of q or of a partitioned partition of it.
                std::vector<std::string> parents{"q"};
                for (const auto& [n, x]: m.tabs) {
                    if (x.parted && x.parent == "q") parents.push_back(n);
                }
                const std::string pt = parents[rng() % parents.size()];
                if (pt == "q") {
                    const std::string c = std::format("q{}", next_part);
                    const bool parted = rng() % 2;
                    exec(*db, std::format("CREATE TABLE {} PARTITION OF q FOR VALUES FROM ({}) TO ({}){}", c, next_part * 100, next_part * 100 + 100,
                                          parted ? " PARTITION BY RANGE (k)" : ""));
                    m.tabs[c] = IxTab{"q", parted, next_part * 100};
                    m.attached("q", c);
                    next_part++;
                }
                else {
                    const int j = int(m.children(pt).size());
                    if (j >= 3) continue;
                    const std::string c = std::format("{}_{}", pt, j);
                    const int lo = m.tabs.at(pt).lo + 10 * j;
                    exec(*db, std::format("CREATE TABLE {} PARTITION OF {} FOR VALUES FROM ({}) TO ({})", c, pt, lo, lo + 10));
                    m.tabs[c] = IxTab{pt, false, lo};
                    m.attached(pt, c);
                }
            }
            else if (op < 9) {
                // A partition of q detached, or a detached one attached again.
                const std::string c = pick(m.tabs);
                if (c == "q" || (m.tabs.at(c).parent != "q" && !m.tabs.at(c).parent.empty())) continue;
                if (m.tabs.at(c).parent == "q") {
                    exec(*db, std::format("ALTER TABLE q DETACH PARTITION {}", c));
                    m.detach(c);
                }
                else {
                    const int lo = m.tabs.at(c).lo;
                    exec(*db, std::format("ALTER TABLE q ATTACH PARTITION {} FOR VALUES FROM ({}) TO ({})", c, lo, lo + 100));
                    m.tabs.at(c).parent = "q";
                    m.attached("q", c);
                }
            }
            else if (kind != StoreKind::memory) {
                open();
            }
            if (step % 20 == 19) check_ix_model(*db, m);
        }
        check_ix_model(*db, m);
        CHECK(attaches >= 5);
        CHECK(valid_ups >= 2);
        CHECK(refusals >= 5);
        db.reset();
        std::filesystem::remove(path, ec);
    }
}

TEST_CASE("sql partitions: a partition's keys are its own, attached to its parent's", "[sql][partitions][p1c2b]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-partitions-keys-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::mt19937 rng(20261220 + 11 * unsigned(kind));
        std::optional<Database> db;
        auto open = [&] {
            db.reset();
            auto o = Database::open(path.string(), kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        };
        open();
        PKeyModel m;
        exec(*db, "CREATE TABLE q (k int NOT NULL, a int NOT NULL, b int NOT NULL) PARTITION BY RANGE (k)");
        m.tabs["q"] = PKeyTab{"", true, 0};
        const std::array<std::string, 3> parted_defs{"k", "k, a", "k, b"};
        const std::array<std::string, 5> leaf_defs{"k", "a", "b", "a, b", "k, a"};
        int next_part = 1, attaches = 0, refusals = 0, dups = 0, writes = 0, made = 0;
        auto pick = [&](const auto& map) {
            auto it = map.begin();
            std::advance(it, ptrdiff_t(rng() % map.size()));
            return it->first;
        };
        auto key_sql = [](const std::string& n, const std::string& def, bool primary) {
            return std::format("CONSTRAINT {} {} ({})", n, primary ? "PRIMARY KEY" : "UNIQUE", def);
        };
        for (int step = 0; step < 500; step++) {
            const int op = int(rng() % 16);
            if (op < 3) {
                // ALTER TABLE [ONLY] t ADD a key: a partitioned table's of k.
                const std::string t = pick(m.tabs);
                const bool parted = m.tabs.at(t).parted;
                const std::string def = parted ? parted_defs[rng() % 3] : leaf_defs[rng() % leaf_defs.size()];
                const bool primary = rng() % 3 == 0;
                const bool only = parted && !primary && rng() % 3 == 0;
                const std::string n = std::format("qk{}", m.seq);
                PKeyModel before = m;
                const std::string want = m.add(t, n, def, primary, only);
                if (want != "ok") m = before;
                INFO("add " << n << " " << def << " on " << t);
                CHECK(state_of(db->exec(std::format("ALTER TABLE {}{} ADD {}", only ? "ONLY " : "", t, key_sql(n, def, primary)))) == want);
                refusals += want != "ok";
                made += want == "ok";
            }
            else if (op < 5 && !m.keys.empty()) {
                // ALTER INDEX p ATTACH PARTITION c: mostly an invalid key's missing partition's.
                std::string p = pick(m.keys), c = pick(m.keys);
                std::vector<std::string> inv;
                for (const auto& [n, k]: m.keys) {
                    if (!k.valid) inv.push_back(n);
                }
                if (!inv.empty() && rng() % 4) {
                    p = inv[rng() % inv.size()];
                    for (const auto& part: m.children(m.keys.at(p).table)) {
                        if (std::ranges::any_of(m.keys, [&](const auto& kv) { return kv.second.parent == p && kv.second.table == part; })) continue;
                        std::string own;
                        for (const auto& n: m.keys_of(part)) {
                            if (m.keys.at(n).parent.empty() && m.keys.at(n).def == m.keys.at(p).def) own = n;
                        }
                        if (own.empty()) {
                            own = std::format("qk{}", m.seq);
                            PKeyModel before = m;
                            const bool only = m.tabs.at(part).parted && rng() % 2;
                            const std::string def = m.keys.at(p).def;
                            const std::string w = m.add(part, own, def, false, only);
                            if (w != "ok") m = before;
                            CHECK(state_of(db->exec(std::format("ALTER TABLE {}{} ADD {}", only ? "ONLY " : "", part, key_sql(own, def, false)))) == w);
                            if (w != "ok") continue;
                        }
                        c = own;
                        break;
                    }
                }
                if (!m.keys.contains(p) || !m.keys.contains(c)) continue;
                const bool was_valid = m.keys.at(p).valid;
                const std::string want = m.attach_key(p, c);
                INFO(p << " <- " << c);
                CHECK(state_of(db->exec(std::format("ALTER INDEX {} ATTACH PARTITION {}", p, c))) == want);
                attaches += want == "ok" && !was_valid;
                refusals += want != "ok";
            }
            else if (op < 6 && !m.keys.empty()) {
                const std::string n = pick(m.keys);
                const std::string t = m.keys.at(n).table;
                CHECK(state_of(db->exec(std::format("DROP INDEX {}", n))) == "2BP01");
                const std::string want = m.drop(n);
                CHECK(state_of(db->exec(std::format("ALTER TABLE {} DROP CONSTRAINT {}", t, n))) == want);
            }
            else if (op < 7 && next_part < 8) {
                // A new partition of q (its own keys maybe), or of a partitioned one.
                std::vector<std::string> parents{"q"};
                for (const auto& [n, x]: m.tabs) {
                    if (x.parted && x.parent == "q") parents.push_back(n);
                }
                const std::string pt = parents[rng() % parents.size()];
                std::string c;
                int lo = 0, hi = 0;
                bool parted = false;
                if (pt == "q") {
                    c = std::format("q{}", next_part);
                    parted = rng() % 2;
                    lo = next_part * 100;
                    hi = lo + 100;
                }
                else {
                    const int j = int(m.children(pt).size());
                    if (j >= 3) continue;
                    c = std::format("{}_{}", pt, j);
                    lo = m.tabs.at(pt).lo + 10 * j;
                    hi = lo + 10;
                }
                PKeyModel before = m;
                m.tabs[c] = PKeyTab{pt, parted, lo};
                std::string own;
                if (rng() % 2) {   // its own key, maybe the parent's columns
                    const std::string n = std::format("qk{}", m.seq);
                    const std::string def = parted ? parted_defs[rng() % 3] : leaf_defs[rng() % leaf_defs.size()];
                    const bool primary = rng() % 3 == 0;
                    m.keys[n] = PKeyDef{c, def, primary, "", false, true, m.seq++};
                    own = "(" + key_sql(n, def, primary) + ") ";
                }
                std::string want = m.attached(pt, c);
                if (want != "ok") m = before;
                CHECK(state_of(db->exec(std::format("CREATE TABLE {} PARTITION OF {} {}FOR VALUES FROM ({}) TO ({}){}", c, pt, own, lo, hi,
                                                    parted ? " PARTITION BY RANGE (k)" : ""))) == want);
                if (want == "ok" && pt == "q") next_part++;
                refusals += want != "ok";
            }
            else if (op < 9) {
                // A partition of q detached, or a detached one attached again.
                const std::string c = pick(m.tabs);
                if (c == "q" || (m.tabs.at(c).parent != "q" && !m.tabs.at(c).parent.empty())) continue;
                if (m.tabs.at(c).parent == "q") {
                    exec(*db, std::format("ALTER TABLE q DETACH PARTITION {}", c));
                    m.detach(c);
                }
                else {
                    const int lo = m.tabs.at(c).lo;
                    PKeyModel before = m;
                    m.tabs.at(c).parent = "q";
                    const std::string want = m.attached("q", c);
                    if (want != "ok") m = before;
                    INFO("attach " << c);
                    CHECK(state_of(db->exec(std::format("ALTER TABLE q ATTACH PARTITION {} FOR VALUES FROM ({}) TO ({})", c, lo, lo + 100))) == want);
                    refusals += want != "ok";
                }
            }
            else if (op < 14) {
                // A row through q (or a partitioned partition) or into a leaf.
                std::vector<std::string> ls;
                for (const auto& [n, x]: m.tabs) {
                    if (!x.parted) ls.push_back(n);
                }
                if (ls.empty()) continue;
                const std::string leaf = ls[rng() % ls.size()];
                const int span = m.tabs.at(leaf).parent.empty() || m.tabs.at(leaf).parent == "q" ? 100 : 10;
                const std::array<int, 3> r{m.tabs.at(leaf).lo + int(rng() % 3) * (span / 4), int(rng() % 4), int(rng() % 4)};
                std::string via = leaf;
                for (std::string up = m.tabs.at(leaf).parent; !up.empty() && rng() % 2; up = m.tabs.at(up).parent) via = up;
                const std::string want = m.write(leaf, r);
                INFO("write " << via << " -> " << leaf);
                if (rng() % 3 == 0) {
                    CHECK(state_of(db->exec(std::format("INSERT INTO {} VALUES ({}, {}, {}) ON CONFLICT DO NOTHING", via, r[0], r[1], r[2]))) == "ok");
                }
                else {
                    CHECK(state_of(db->exec(std::format("INSERT INTO {} VALUES ({}, {}, {})", via, r[0], r[1], r[2]))) == want);
                }
                dups += want != "ok";
                writes += want == "ok";
            }
            else if (op < 15) {
                // A row's a changed through q.
                std::vector<std::pair<std::string, size_t>> all;
                for (const auto& [t, rs]: m.rows) {
                    if (!m.tabs.contains(t) || m.tabs.at(t).parent.empty() && t != "q") continue;
                    std::string up = t;
                    while (!m.tabs.at(up).parent.empty()) up = m.tabs.at(up).parent;
                    if (up != "q") continue;
                    for (size_t i = 0; i < rs.size(); i++) all.emplace_back(t, i);
                }
                if (all.empty()) continue;
                const auto [t, i] = all[rng() % all.size()];
                auto r = m.rows.at(t)[i];
                if (std::ranges::count(m.rows.at(t), r) != 1) continue;
                auto rs = m.rows.at(t);
                std::erase(rs, r);
                const int a = int(rng() % 4);
                std::array<int, 3> nr{r[0], a, r[2]};
                PKeyModel before = m;
                m.rows.at(t) = rs;
                const std::string want = m.write(t, nr);
                if (want != "ok") m = before;
                CHECK(state_of(db->exec(std::format("UPDATE q SET a = {} WHERE k = {} AND a = {} AND b = {}", a, r[0], r[1], r[2]))) == want);
            }
            else if (kind != StoreKind::memory) {
                open();
            }
            if (step % 25 == 24) check_pkey_model(*db, m);
        }
        check_pkey_model(*db, m);
        CHECK(made >= 10);
        CHECK(attaches >= 1);
        CHECK(refusals >= 5);
        CHECK(dups >= 5);
        CHECK(writes >= 10);
        db.reset();
        std::filesystem::remove(path, ec);
    }
}

TEST_CASE("sql partitions: a write through a partitioned table checks its leaf's keys only", "[sql][partitions][p1c2b]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-partitions-leafkeys-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::optional<Database> db;
        auto open = [&] {
            db.reset();
            auto o = Database::open(path.string(), kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        };
        open();
        exec(*db, "CREATE TABLE p (k int, a int, b int) PARTITION BY RANGE (k)");
        exec(*db, "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10)");
        exec(*db, "CREATE TABLE p2 PARTITION OF p FOR VALUES FROM (10) TO (20)");
        // A leaf's unique index: a row through the root checked by it.
        exec(*db, "CREATE UNIQUE INDEX p1_b ON p1 (b)");
        exec(*db, "INSERT INTO p VALUES (1, 1, 1), (11, 1, 1)");
        CHECK(state_of(db->exec("INSERT INTO p VALUES (2, 2, 1)")) == "23505");
        CHECK(state_of(db->exec("INSERT INTO p VALUES (12, 2, 1)")) == "ok");
        CHECK(state_of(db->exec("UPDATE p SET b = 1 WHERE k = 2")) == "ok");   // (no row: k = 2 refused)
        exec(*db, "INSERT INTO p VALUES (3, 3, 3)");
        CHECK(state_of(db->exec("UPDATE p SET b = 1 WHERE k = 3")) == "23505");
        CHECK(state_of(db->exec("INSERT INTO p VALUES (4, 4, 1) ON CONFLICT DO NOTHING")) == "ok");
        CHECK(one(*db, "SELECT count(*) FROM p1") == "2");
        // An invalid key (ONLY) is no arbiter and checks nothing.
        exec(*db, "ALTER TABLE ONLY p ADD CONSTRAINT p_k UNIQUE (k)");
        CHECK(one(*db, "SELECT indisvalid FROM pg_index WHERE indexrelid = 'p_k'::regclass") == "f");
        CHECK(state_of(db->exec("INSERT INTO p VALUES (1, 5, 5) ON CONFLICT (k) DO NOTHING")) == "42P10");
        CHECK(state_of(db->exec("INSERT INTO p VALUES (1, 5, 5) ON CONFLICT DO NOTHING")) == "ok");
        CHECK(one(*db, "SELECT count(*) FROM p WHERE k = 1") == "2");
        // Its partitions' keys attached: valid, an arbiter, its conflicts found.
        exec(*db, "DELETE FROM p WHERE k = 1 AND a = 5");
        exec(*db, "ALTER TABLE p1 ADD CONSTRAINT p1_k UNIQUE (k)");
        exec(*db, "ALTER TABLE p2 ADD CONSTRAINT p2_k UNIQUE (k)");
        exec(*db, "ALTER INDEX p_k ATTACH PARTITION p1_k");
        CHECK(one(*db, "SELECT indisvalid FROM pg_index WHERE indexrelid = 'p_k'::regclass") == "f");
        exec(*db, "ALTER INDEX p_k ATTACH PARTITION p2_k");
        CHECK(one(*db, "SELECT indisvalid FROM pg_index WHERE indexrelid = 'p_k'::regclass") == "t");
        if (kind != StoreKind::memory) open();
        CHECK(state_of(db->exec("INSERT INTO p VALUES (1, 6, 6) ON CONFLICT (k) DO NOTHING")) == "ok");
        CHECK(state_of(db->exec("INSERT INTO p VALUES (11, 6, 6) ON CONFLICT (k) DO UPDATE SET a = 7")) == "ok");
        CHECK(one(*db, "SELECT a FROM p WHERE k = 11") == "7");
        CHECK(state_of(db->exec("INSERT INTO p VALUES (11, 6, 6)")) == "23505");
        // Two keys of one partition on the same columns: two, through DETACH and a reopen.
        exec(*db, "ALTER TABLE p2 ADD CONSTRAINT p2_ab1 UNIQUE (a, b)");
        exec(*db, "ALTER TABLE p2 ADD CONSTRAINT p2_ab2 UNIQUE (a, b)");
        exec(*db, "ALTER TABLE p DETACH PARTITION p2");
        if (kind != StoreKind::memory) open();
        CHECK(rows(*db, "SELECT conname, connoinherit::text FROM pg_constraint WHERE conrelid = 'p2'::regclass AND contype = 'u' ORDER BY 1")
              == std::vector<std::string>{"p2_ab1|true", "p2_ab2|true", "p2_k|true"});
        CHECK(state_of(db->exec("INSERT INTO p2 VALUES (15, 7, 1)")) == "23505");
        CHECK(state_of(db->exec("ALTER TABLE p2 DROP CONSTRAINT p2_ab1")) == "ok");
        CHECK(state_of(db->exec("INSERT INTO p2 VALUES (15, 7, 1)")) == "23505");
        CHECK(state_of(db->exec("ALTER TABLE p2 DROP CONSTRAINT p2_ab2")) == "ok");
        CHECK(state_of(db->exec("INSERT INTO p2 VALUES (15, 7, 1)")) == "ok");
        db.reset();
        std::filesystem::remove(path, ec);
    }
}

// P1c3 (docs/sql-fts-extensions-design.md): a tree's row triggers. The law: a
// row written through any relation of the tree fires its leaf's row triggers
// (the leaf's own and its clones of its ancestors', in name order, enabled
// each by itself), TG_TABLE_NAME the leaf, its values the leaf's (a leaf of
// another column order too); a row an UPDATE moves fires the old leaf's BEFORE
// UPDATE, BEFORE DELETE, the new leaf's BEFORE INSERT, then AFTER DELETE and
// AFTER INSERT (no AFTER UPDATE), a NULL of a BEFORE trigger keeping the row
// (UPDATE, DELETE) or deleting it (the move's INSERT); statement triggers are
// the written relation's; the clones are made by CREATE TRIGGER and ATTACH
// PARTITION, with their parent's state, dropped by DETACH, a clone's DROP
// 2BP01 and RENAME 0A000, ENABLE / DISABLE recursive but under ONLY; all of it
// after reopens. A reference model gives each statement's events and rows.
namespace {

struct TrgDef {
    std::string rel;   // the relation it was made on
    char timing{};     // 'b', 'a'
    bool row{};
    int events{};      // 1 INSERT, 2 UPDATE, 4 DELETE
    int fn{};          // 0 logf, 1 skipf (NULL when a % 5 = 0), 2 bumpf (a + 100 under 100)
};

struct TrgModel {
    std::map<std::string, std::string> parent{{"r", ""}, {"r1", "r"}, {"r11", "r1"}, {"r12", "r1"}, {"r2", "r"}};
    std::set<std::string> parted{"r", "r1"};
    std::map<std::string, TrgDef> trgs;                         // by name
    std::map<std::pair<std::string, std::string>, bool> inst;   // (relation, name): enabled
    std::map<std::string, std::map<int, int>> rows{{"r11", {}}, {"r12", {}}, {"r2", {}}};
    std::vector<std::string> log;
    int skips = 0, moves = 0;

    bool under(std::string l, const std::string& x) const
    {
        while (true) {
            if (l == x) return true;
            l = parent.at(l);
            if (l.empty()) return false;
        }
    }
    static std::string leaf_of(int k) { return k < 0 || k >= 100 ? "" : k < 25 ? "r11" : k < 50 ? "r12" : "r2"; }
    std::string holder(int k) const
    {
        for (const auto& [l, rs]: rows) {
            if (rs.contains(k)) return l;
        }
        return "";
    }
    void create(const std::string& name, const TrgDef& d)
    {
        trgs[name] = d;
        inst[{d.rel, name}] = true;
        if (d.row && parted.contains(d.rel)) {
            for (const auto& [y, p]: parent) {
                if (y != d.rel && under(y, d.rel)) inst[{y, name}] = true;
            }
        }
    }
    static std::string event(int ev) { return ev == 1 ? "INSERT" : ev == 2 ? "UPDATE" : "DELETE"; }
    std::vector<std::string> firing(const std::string& rel, char timing, bool row, int ev) const
    {
        std::vector<std::string> r;
        for (const auto& [k, en]: inst) {
            if (k.first != rel || !en) continue;
            const auto& d = trgs.at(k.second);
            if (d.timing == timing && d.row == row && (d.events & ev)) r.push_back(k.second);
        }
        return r;
    }
    void put(const std::string& name, const std::string& rel, int ev, const std::optional<std::pair<int, int>>& nw,
             const std::optional<std::pair<int, int>>& old, bool row = true)
    {
        const auto& d = trgs.at(name);
        std::string e = std::format("{} {} {} {} {}", name, d.timing == 'b' ? "BEFORE" : "AFTER", row ? "ROW" : "STATEMENT", event(ev), rel);
        if (nw) e += std::format(" {}/{}", nw->first, nw->second);
        if (old) e += std::format(" {}/{}", old->first, old->second);
        log.push_back(e);
    }
    void statement(const std::string& x, char timing, int ev)
    {
        for (const auto& n: firing(x, timing, false, ev)) put(n, x, ev, std::nullopt, std::nullopt, false);
    }
    bool before(const std::string& l, int ev, const std::optional<std::pair<int, int>>& old, std::pair<int, int>* nw)
    {
        for (const auto& n: firing(l, 'b', true, ev)) {
            put(n, l, ev, nw ? std::optional(*nw) : std::nullopt, old);
            const int fn = trgs.at(n).fn;
            if (fn == 1 && (ev == 4 ? old->second : nw->second) % 5 == 0) {
                skips++;
                return false;
            }
            if (fn == 2 && nw && nw->second < 100) nw->second += 100;
        }
        return true;
    }
    struct After {
        std::string leaf;
        int ev;
        std::optional<std::pair<int, int>> nw, old;
    };
    void after(const std::vector<After>& evs)
    {
        for (const auto& a: evs) {
            for (const auto& n: firing(a.leaf, 'a', true, a.ev)) put(n, a.leaf, a.ev, a.nw, a.old);
        }
    }
    std::string insert(const std::string& x, const std::vector<std::pair<int, int>>& rs)
    {
        statement(x, 'b', 1);
        std::vector<After> evs;
        for (auto r: rs) {
            if (!parted.contains(x)) {
                // Into a leaf: its BEFORE triggers, then its partition constraint (ExecInsert's).
                if (!before(x, 1, std::nullopt, &r)) continue;
                if (!parent.at(x).empty() && leaf_of(r.first) != x) return "23514";
                rows.at(x)[r.first] = r.second;
                evs.push_back({x, 1, r, std::nullopt});
                continue;
            }
            const std::string l = leaf_of(r.first);   // routed first (ExecFindPartition)
            if (l.empty() || !under(l, x)) return "23514";
            if (!before(l, 1, std::nullopt, &r)) continue;
            rows.at(l)[r.first] = r.second;
            evs.push_back({l, 1, r, std::nullopt});
        }
        after(evs);
        statement(x, 'a', 1);
        return "ok";
    }
    std::string update(const std::string& x, int k, int nk, int na)
    {
        statement(x, 'b', 2);
        std::vector<After> evs;
        const std::string l = holder(k);
        if (!l.empty() && under(l, x)) {
            const std::pair<int, int> old{k, rows.at(l).at(k)};
            std::pair<int, int> nw{nk, na};
            if (before(l, 2, old, &nw)) {
                const std::string l2 = parent.at(l).empty() ? l : leaf_of(nw.first);
                if (l2 == l) {
                    rows.at(l).erase(k);
                    rows.at(l)[nw.first] = nw.second;
                    evs.push_back({l, 2, nw, old});
                }
                else if (!parted.contains(x)) {
                    return "23514";
                }
                else if (before(l, 4, old, nullptr)) {
                    if (l2.empty() || !under(l2, x)) return "23514";
                    moves++;
                    rows.at(l).erase(k);
                    evs.push_back({l, 4, std::nullopt, old});
                    if (before(l2, 1, std::nullopt, &nw)) {
                        rows.at(l2)[nw.first] = nw.second;
                        evs.push_back({l2, 1, nw, std::nullopt});
                    }
                }
            }
        }
        after(evs);
        statement(x, 'a', 2);
        return "ok";
    }
    std::string remove(const std::string& x, int k)
    {
        statement(x, 'b', 4);
        std::vector<After> evs;
        const std::string l = holder(k);
        if (!l.empty() && under(l, x)) {
            const std::pair<int, int> old{k, rows.at(l).at(k)};
            if (before(l, 4, old, nullptr)) {
                rows.at(l).erase(k);
                evs.push_back({l, 4, std::nullopt, old});
            }
        }
        after(evs);
        statement(x, 'a', 4);
        return "ok";
    }
};

void check_trg_model(Database& db, const TrgModel& m)
{
    std::vector<std::string> want;
    for (const auto& [k, en]: m.inst) want.push_back(std::format("{}|{}|{}|{}", k.first, k.second, m.trgs.at(k.second).rel != k.first ? "t" : "f", en ? "O" : "D"));
    CHECK(rows(db, "SELECT c.relname, t.tgname, t.tgparentid <> 0, t.tgenabled FROM pg_trigger t JOIN pg_class c ON c.oid = t.tgrelid "
                   "WHERE NOT t.tgisinternal AND c.relname IN ('r', 'r1', 'r11', 'r12', 'r2') ORDER BY 1, 2") == want);
    for (const auto& [l, rs]: m.rows) {
        std::vector<std::string> w;
        for (const auto& [k, a]: rs) w.push_back(std::format("{}|{}", k, a));
        INFO(l);
        CHECK(rows(db, std::format("SELECT k, a FROM {} ORDER BY k", l)) == w);
    }
}

} // namespace

TEST_CASE("sql partitions: a write through a tree fires its leaves' row triggers", "[sql][partitions][p1c3]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-partitions-triggers-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::mt19937 rng(20261221 + 13 * unsigned(kind));
        std::optional<Database> db;
        auto open = [&] {
            db.reset();
            auto o = Database::open(path.string(), kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        };
        open();
        exec(*db, "CREATE TABLE r (k int, a int) PARTITION BY RANGE (k)");
        exec(*db, "CREATE TABLE r1 PARTITION OF r FOR VALUES FROM (0) TO (50) PARTITION BY RANGE (k)");
        exec(*db, "CREATE TABLE r11 PARTITION OF r1 FOR VALUES FROM (0) TO (25)");
        exec(*db, "CREATE TABLE r12 PARTITION OF r1 FOR VALUES FROM (25) TO (50)");
        exec(*db, "CREATE TABLE r2 (a int, k int)");   // another column order (E4)
        exec(*db, "ALTER TABLE r ATTACH PARTITION r2 FOR VALUES FROM (50) TO (100)");
        exec(*db, "CREATE TABLE tlog (id serial, e text)");
        const std::string logging =
            "DECLARE n text; o text; BEGIN "
            "IF TG_LEVEL = 'ROW' AND TG_OP <> 'DELETE' THEN n := NEW.k || '/' || NEW.a; END IF; "
            "IF TG_LEVEL = 'ROW' AND TG_OP <> 'INSERT' THEN o := OLD.k || '/' || OLD.a; END IF; "
            "INSERT INTO tlog (e) VALUES (concat_ws(' ', TG_NAME, TG_WHEN, TG_LEVEL, TG_OP, TG_TABLE_NAME, n, o)); ";
        exec(*db, "CREATE FUNCTION logf() RETURNS trigger LANGUAGE plpgsql AS $$" + logging +
                      "IF TG_LEVEL = 'STATEMENT' THEN RETURN NULL; END IF; IF TG_OP = 'DELETE' THEN RETURN OLD; END IF; RETURN NEW; END $$");
        exec(*db, "CREATE FUNCTION skipf() RETURNS trigger LANGUAGE plpgsql AS $$" + logging +
                      "IF TG_OP = 'DELETE' THEN IF OLD.a % 5 = 0 THEN RETURN NULL; END IF; RETURN OLD; END IF; "
                      "IF NEW.a % 5 = 0 THEN RETURN NULL; END IF; RETURN NEW; END $$");
        exec(*db, "CREATE FUNCTION bumpf() RETURNS trigger LANGUAGE plpgsql AS $$" + logging +
                      "IF NEW.a < 100 THEN NEW.a := NEW.a + 100; END IF; RETURN NEW; END $$");
        TrgModel m;
        const std::array<std::string, 5> rels{"r", "r1", "r11", "r12", "r2"};
        int seq = 0, refused = 0, fired = 0, attaches = 0;
        auto fresh = [&](int lo, int hi) -> std::optional<int> {
            for (int i = 0; i < 20; i++) {
                const int k = lo + int(rng() % unsigned(hi - lo));
                if (m.holder(k).empty()) return k;
            }
            return std::nullopt;
        };
        auto any_a = [&] {   // (a multiple of 5, skipped by skipf, one in six)
            return rng() % 6 == 0 ? 5 * int(rng() % 4) : 5 * int(rng() % 4) + 1 + int(rng() % 4);
        };
        auto range_of = [&](const std::string& x) -> std::pair<int, int> {
            if (x == "r11") return {0, 25};
            if (x == "r12") return {25, 50};
            if (x == "r1") return {0, 50};
            if (x == "r2") return {50, 100};
            return {0, 100};
        };
        auto any_trigger_on = [&](const std::string& x) -> std::optional<std::string> {
            std::vector<std::string> ns;
            for (const auto& [k, en]: m.inst) {
                if (k.first == x) ns.push_back(k.second);
            }
            if (ns.empty()) return std::nullopt;
            return ns[rng() % ns.size()];
        };
        auto dml = [&](const std::string& sql, TrgModel& next, const std::string& want) {
            INFO(sql);
            const std::string got = state_of(db->exec(sql));
            CHECK(got == want);
            if (want == "ok") {
                CHECK(rows(*db, "SELECT e FROM tlog ORDER BY id") == next.log);
                fired += int(next.log.size());
                next.log.clear();
                m = std::move(next);
                exec(*db, "DELETE FROM tlog");
            }
            else {
                CHECK(one(*db, "SELECT count(*) FROM tlog") == "0");
                refused++;
            }
        };
        for (int step = 0; step < 600; step++) {
            const int op = int(rng() % 20);
            std::string x = rels[rng() % rels.size()];
            if (op >= 14 && op < 17 && rng() % 2) x = "r";   // (moves: mostly through the root)
            if (op < 3) {
                // CREATE TRIGGER: a row trigger of any function, a statement trigger of logf.
                TrgDef d;
                d.rel = x;
                d.row = rng() % 4 != 0;
                d.timing = rng() % 2 ? 'b' : 'a';
                d.fn = d.row && d.timing == 'b' ? int(rng() % 3) : 0;
                d.events = 1 + int(rng() % 7);
                if (d.fn == 2) d.events = 1 + int(rng() % 3);   // INSERT and / or UPDATE
                std::string evs;
                for (int e: {1, 2, 4}) {
                    if (d.events & e) evs += (evs.empty() ? "" : " OR ") + TrgModel::event(e);
                }
                const std::string name = std::format("t{:03}", ++seq);
                exec(*db, std::format("CREATE TRIGGER {} {} {} ON {} FOR EACH {} EXECUTE FUNCTION {}()", name, d.timing == 'b' ? "BEFORE" : "AFTER", evs,
                                      x, d.row ? "ROW" : "STATEMENT", std::array{"logf", "skipf", "bumpf"}[d.fn]));
                m.create(name, d);
            }
            else if (op == 3) {
                // DROP TRIGGER: its own relation's, else 2BP01.
                auto n = any_trigger_on(x);
                if (!n) continue;
                const bool own = m.trgs.at(*n).rel == x;
                CHECK(state_of(db->exec(std::format("DROP TRIGGER {} ON {}", *n, x))) == (own ? "ok" : "2BP01"));
                if (own) {
                    std::erase_if(m.inst, [&](const auto& e) { return e.first.second == *n; });
                    m.trgs.erase(*n);
                }
                else refused++;
            }
            else if (op == 4) {
                // ENABLE / DISABLE [ONLY]: the clones below too, but under ONLY.
                auto n = any_trigger_on(x);
                if (!n) continue;
                const bool en = rng() % 2, only = rng() % 3 == 0;
                exec(*db, std::format("ALTER TABLE {}{} {} TRIGGER {}", only ? "ONLY " : "", x, en ? "ENABLE" : "DISABLE", *n));
                for (auto& [k, e]: m.inst) {
                    if (k.second == *n && (k.first == x || (!only && m.trgs.at(*n).row && m.under(k.first, x)))) e = en;
                }
            }
            else if (op == 5) {
                // ALTER TRIGGER RENAME: its own relation's (the clones too), else 0A000.
                auto n = any_trigger_on(x);
                if (!n) continue;
                const bool own = m.trgs.at(*n).rel == x;
                const std::string to = std::format("t{:03}", ++seq);
                CHECK(state_of(db->exec(std::format("ALTER TRIGGER {} ON {} RENAME TO {}", *n, x, to))) == (own ? "ok" : "0A000"));
                if (own) {
                    m.trgs[to] = m.trgs.at(*n);
                    m.trgs.erase(*n);
                    std::map<std::pair<std::string, std::string>, bool> ni;
                    for (const auto& [k, e]: m.inst) ni[{k.first, k.second == *n ? to : k.second}] = e;
                    m.inst = std::move(ni);
                }
                else refused++;
            }
            else if (op == 6) {
                // DETACH / ATTACH r2: its clones dropped, made again in their parents' state.
                if (!m.parent.at("r2").empty()) {
                    exec(*db, "ALTER TABLE r DETACH PARTITION r2");
                    m.parent["r2"] = "";
                    std::erase_if(m.inst, [&](const auto& e) { return e.first.first == "r2" && m.trgs.at(e.first.second).rel != "r2"; });
                }
                else {
                    exec(*db, "ALTER TABLE r ATTACH PARTITION r2 FOR VALUES FROM (50) TO (100)");
                    m.parent["r2"] = "r";
                    for (const auto& [n, d]: m.trgs) {
                        if (d.rel == "r" && d.row) m.inst[{"r2", n}] = m.inst.at({"r", n});
                    }
                    attaches++;
                }
            }
            else if (op < 11) {
                // INSERT through x: keys mostly in its range, some beyond it.
                auto [lo, hi] = range_of(x);
                if (!(x == "r2" && m.parent.at("r2").empty()) && rng() % 8 == 0) hi += 10;
                std::vector<std::pair<int, int>> rs;
                const int n = 1 + int(rng() % 3);
                for (int i = 0; i < n; i++) {
                    auto k = fresh(lo, hi);
                    if (!k || std::ranges::any_of(rs, [&](const auto& r) { return r.first == *k; })) continue;
                    rs.emplace_back(*k, any_a());
                }
                if (rs.empty()) continue;
                std::string vals;
                for (const auto& [k, a]: rs) vals += std::format("{}({}, {})", vals.empty() ? "" : ", ", k, a);
                TrgModel next = m;
                const std::string want = next.insert(x, rs);
                dml(std::format("INSERT INTO {} (k, a) VALUES {}", x, vals), next, want);
            }
            else if (op < 17) {
                // UPDATE through x of one row: its a, or its key (a move between leaves, or out of x).
                std::vector<int> ks;
                for (const auto& [l, rs]: m.rows) {
                    for (const auto& [k, a]: rs) ks.push_back(k);
                }
                if (ks.empty()) continue;
                int k = ks[rng() % ks.size()];
                if (op >= 14 && x == "r" && rng() % 4) {   // (a row under the root, mostly)
                    std::vector<int> in_r;
                    for (const int c: ks) {
                        if (m.under(m.holder(c), "r")) in_r.push_back(c);
                    }
                    if (!in_r.empty()) k = in_r[rng() % in_r.size()];
                }
                const int na = any_a();
                int nk = k;
                if (op >= 14) {
                    auto f = fresh(x == "r2" && m.parent.at("r2").empty() ? 50 : 0, 100);
                    if (!f) continue;
                    nk = *f;
                }
                TrgModel next = m;
                const std::string want = next.update(x, k, nk, na);
                dml(std::format("UPDATE {} SET k = {}, a = {} WHERE k = {}", x, nk, na, k), next, want);
            }
            else if (op < 19) {
                std::vector<int> ks;
                for (const auto& [l, rs]: m.rows) {
                    for (const auto& [k, a]: rs) ks.push_back(k);
                }
                if (ks.empty()) continue;
                const int k = ks[rng() % ks.size()];
                TrgModel next = m;
                const std::string want = next.remove(x, k);
                dml(std::format("DELETE FROM {} WHERE k = {}", x, k), next, want);
            }
            else if (kind != StoreKind::memory) {
                open();
            }
            if (step % 20 == 19) check_trg_model(*db, m);
        }
        check_trg_model(*db, m);
        CHECK(seq >= 20);
        CHECK(refused >= 5);
        CHECK(fired >= 100);
        CHECK(m.skips >= 5);
        CHECK(m.moves >= 3);
        CHECK(attaches >= 1);
        db.reset();
        std::filesystem::remove(path, ec);
    }
}

TEST_CASE("sql partitions: a BEFORE trigger that moves a row, a clone's DDL, TRUNCATE's triggers", "[sql][partitions][p1c3]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-partitions-trigmove-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::optional<Database> db;
        auto open = [&] {
            db.reset();
            auto o = Database::open(path.string(), kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        };
        open();
        exec(*db, "CREATE TABLE p (k int PRIMARY KEY, a int) PARTITION BY RANGE (k)");
        exec(*db, "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10)");
        exec(*db, "CREATE TABLE p2 PARTITION OF p FOR VALUES FROM (10) TO (20)");
        exec(*db, "CREATE TABLE tlog (id serial, e text)");
        exec(*db, "CREATE FUNCTION mv() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN NEW.k := NEW.k + 10; RETURN NEW; END $$");
        exec(*db, "CREATE FUNCTION lg() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
                  "INSERT INTO tlog (e) VALUES (TG_NAME || ' ' || TG_OP || ' ' || TG_TABLE_NAME); RETURN NULL; END $$");
        // A clone moving the row: 0A000 (ExecBRInsertTriggers); the leaf's own: 23514.
        exec(*db, "CREATE TRIGGER zmv BEFORE INSERT ON p FOR EACH ROW EXECUTE FUNCTION mv()");
        CHECK(state_of(db->exec("INSERT INTO p VALUES (1, 1)")) == "0A000");
        exec(*db, "DROP TRIGGER zmv ON p");
        exec(*db, "CREATE TRIGGER zmv BEFORE INSERT ON p1 FOR EACH ROW EXECUTE FUNCTION mv()");
        CHECK(state_of(db->exec("INSERT INTO p VALUES (1, 1)")) == "23514");
        exec(*db, "DROP TRIGGER zmv ON p1");
        exec(*db, "INSERT INTO p VALUES (1, 1), (11, 1)");
        // ON CONFLICT DO UPDATE moving a row: 0A000.
        CHECK(state_of(db->exec("INSERT INTO p VALUES (1, 2) ON CONFLICT (k) DO UPDATE SET k = 12")) == "0A000");
        CHECK(state_of(db->exec("INSERT INTO p VALUES (1, 2) ON CONFLICT (k) DO UPDATE SET a = 3")) == "ok");
        // A clone: OR REPLACE 42710, DROP 2BP01, RENAME 0A000; a REFERENCING row trigger 0A000.
        exec(*db, "CREATE TRIGGER tg AFTER INSERT ON p FOR EACH ROW EXECUTE FUNCTION lg()");
        CHECK(state_of(db->exec("CREATE OR REPLACE TRIGGER tg AFTER INSERT ON p1 FOR EACH ROW EXECUTE FUNCTION lg()")) == "42710");
        CHECK(state_of(db->exec("CREATE TRIGGER tg AFTER INSERT ON p1 FOR EACH ROW EXECUTE FUNCTION lg()")) == "42710");
        CHECK(state_of(db->exec("DROP TRIGGER tg ON p1")) == "2BP01");
        CHECK(state_of(db->exec("ALTER TRIGGER tg ON p1 RENAME TO tg2")) == "0A000");
        CHECK(state_of(db->exec("CREATE TRIGGER tt AFTER UPDATE ON p REFERENCING OLD TABLE AS o FOR EACH ROW EXECUTE FUNCTION lg()")) == "0A000");
        CHECK(state_of(db->exec("CREATE TRIGGER tt AFTER UPDATE ON p1 REFERENCING OLD TABLE AS o FOR EACH ROW EXECUTE FUNCTION lg()")) == "0A000");
        // A partition made after the trigger has its clone; a reopen keeps them.
        exec(*db, "CREATE TABLE p3 PARTITION OF p FOR VALUES FROM (20) TO (30)");
        if (kind != StoreKind::memory) open();
        CHECK(rows(*db, "SELECT tgrelid::regclass::text, tgparentid = (SELECT oid FROM pg_trigger WHERE tgname = 'tg' AND tgrelid = 'p'::regclass) "
                        "FROM pg_trigger WHERE tgname = 'tg' ORDER BY 1")
              == std::vector<std::string>{"p|f", "p1|t", "p2|t", "p3|t"});
        exec(*db, "INSERT INTO p VALUES (21, 0), (2, 0)");
        CHECK(rows(*db, "SELECT e FROM tlog ORDER BY id") == std::vector<std::string>{"tg INSERT p3", "tg INSERT p1"});
        exec(*db, "DELETE FROM tlog");
        // TRUNCATE: the partitions' TRUNCATE triggers too.
        exec(*db, "CREATE TRIGGER tr BEFORE TRUNCATE ON p2 FOR EACH STATEMENT EXECUTE FUNCTION lg()");
        exec(*db, "CREATE TRIGGER tr BEFORE TRUNCATE ON p FOR EACH STATEMENT EXECUTE FUNCTION lg()");
        exec(*db, "TRUNCATE p");
        CHECK(rows(*db, "SELECT e FROM tlog ORDER BY id") == std::vector<std::string>{"tr TRUNCATE p", "tr TRUNCATE p2"});
        db.reset();
        std::filesystem::remove(path, ec);
    }
}

// P1c4a (docs/sql-fts-extensions-design.md): a partitioned table's foreign
// keys are cloned into its partitions, a partition's own one of the same
// definition attached; rows are checked by their leaves' keys.
namespace {

struct FkM {
    std::string name;
    char col{};            // 'a' | 'k': the column referencing pk (id)
    std::string parent;    // the parent's key it is a clone of ("": its own)
};

struct FkModel {
    std::set<int> pk;
    std::map<int, std::optional<int>> rows;          // k -> a
    std::map<std::string, std::vector<FkM>> fks;    // relation -> its keys
    bool attached = true;                            // r2 a partition of r

    static std::string leaf(int k) { return k < 25 ? "r11" : k < 50 ? "r12" : "r2"; }
    std::vector<std::string> children(const std::string& x) const
    {
        if (x == "r") return attached ? std::vector<std::string>{"r1", "r2"} : std::vector<std::string>{"r1"};
        if (x == "r1") return {"r11", "r12"};
        return {};
    }
    bool partition(const std::string& x) const { return x != "r" && (x != "r2" || attached); }
    std::vector<std::string> leaves_under(const std::string& x) const
    {
        if (x == "r") return attached ? std::vector<std::string>{"r11", "r12", "r2"} : std::vector<std::string>{"r11", "r12"};
        if (x == "r1") return {"r11", "r12"};
        return {x};
    }
    // Row (k, a) satisfies the keys `ks` (a NULL never violates).
    bool fits(int k, const std::optional<int>& a, const std::vector<FkM>& ks) const
    {
        for (const auto& f: ks) {
            if (f.col == 'k' && !pk.contains(k)) return false;
            if (f.col == 'a' && a && !pk.contains(*a)) return false;
        }
        return true;
    }
    bool leaf_rows_fit(const std::string& leaf, const std::vector<FkM>& ks) const
    {
        for (const auto& [k, a]: rows) {
            if (FkModel::leaf(k) == leaf && !fits(k, a, ks)) return false;
        }
        return true;
    }
    // CloneFkReferencing / tryAttachPartitionForeignKey: `pf` of `x`'s parent in `x`.
    // False: a new clone's rows violate it.
    bool clone_into(const FkM& pf, const std::string& x)
    {
        std::vector<FkM*> mine;
        for (auto& f: fks[x]) mine.push_back(&f);
        std::ranges::sort(mine, {}, &FkM::name);
        for (FkM* f: mine) {
            if (f->parent.empty() && f->col == pf.col) {
                f->parent = pf.name;
                return true;
            }
        }
        const auto ls = leaves_under(x);
        if (std::ranges::any_of(ls, [&](const std::string& l) { return !leaf_rows_fit(l, {pf}); })) return false;
        // Its parent's name, else ChooseConstraintName's <table>_<column>_fkey[N].
        auto taken = [&](const std::string& n) { return std::ranges::any_of(fks[x], [&](const FkM& f) { return f.name == n; }); };
        std::string name = pf.name;
        for (int i = 0; taken(name); i++) name = std::format("{}_{}_fkey{}", x, pf.col, i ? std::to_string(i) : std::string());
        fks[x].push_back(FkM{name, pf.col, pf.name});
        for (const auto& c: children(x)) {
            if (!clone_into(fks[x].back(), c)) return false;
        }
        return true;
    }
    void drop(const std::string& x, const std::string& name)
    {
        for (const auto& c: children(x)) {
            std::vector<std::string> mine;
            for (const auto& f: fks[c]) {
                if (f.parent == name) mine.push_back(f.name);
            }
            for (const auto& n: mine) drop(c, n);
        }
        std::erase_if(fks[x], [&](const FkM& f) { return f.name == name; });
    }
};

void check_fk_model(Database& db, const FkModel& m)
{
    std::vector<std::pair<std::pair<std::string, std::string>, std::string>> lines;
    for (const auto& [rel, ks]: m.fks) {
        // (a detached r2 numbers its columns in its order: a, k)
        const bool own = rel == "r2" && !m.attached;
        for (const auto& f: ks) {
            lines.push_back({{rel, f.name}, std::format("{}|{}|{}|{}", rel, f.name, (f.col == 'a') != own ? "{2}" : "{1}", f.parent)});
        }
    }
    std::ranges::sort(lines);
    std::vector<std::string> want;
    for (const auto& l: lines) want.push_back(l.second);
    CHECK(rows(db, "SELECT c.conrelid::regclass::text, c.conname, c.conkey::text, coalesce(p.conname, '') FROM pg_constraint c "
                   "LEFT JOIN pg_constraint p ON p.oid = c.conparentid WHERE c.contype = 'f' ORDER BY 1, 2") == want);
    for (const char* l: {"r11", "r12", "r2"}) {
        std::vector<std::string> lr;
        for (const auto& [k, a]: m.rows) {
            if (FkModel::leaf(k) == l) lr.push_back(std::format("{}|{}", k, lit(a)));
        }
        CHECK(rows(db, std::format("SELECT k, a FROM {} ORDER BY k", l)) == lr);
    }
}

}   // namespace

TEST_CASE("sql partitions: a tree's foreign keys are its partitions' clones, rows checked by their leaves'", "[sql][partitions][p1c4a]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-partitions-fk-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::mt19937 rng(20261222 + 17 * unsigned(kind));
        std::optional<Database> db;
        auto open = [&] {
            db.reset();
            auto o = Database::open(path.string(), kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        };
        open();
        exec(*db, "CREATE TABLE pk (id int PRIMARY KEY)");
        exec(*db, "CREATE TABLE r (k int, a int) PARTITION BY RANGE (k)");
        exec(*db, "CREATE TABLE r1 PARTITION OF r FOR VALUES FROM (0) TO (50) PARTITION BY RANGE (k)");
        exec(*db, "CREATE TABLE r11 PARTITION OF r1 FOR VALUES FROM (0) TO (25)");
        exec(*db, "CREATE TABLE r12 PARTITION OF r1 FOR VALUES FROM (25) TO (50)");
        exec(*db, "CREATE TABLE r2 (a int, k int)");   // another column order (E4)
        exec(*db, "ALTER TABLE r ATTACH PARTITION r2 FOR VALUES FROM (50) TO (100)");
        FkModel m;
        for (int i = 0; i < 100; i += 2) {
            exec(*db, std::format("INSERT INTO pk VALUES ({})", i));
            m.pk.insert(i);
        }
        int seq = 0, refused = 0, violations = 0, attached_own = 0, clones = 0;
        const std::array<std::string, 5> rels{"r", "r1", "r11", "r12", "r2"};
        auto range_of = [&](const std::string& x) -> std::pair<int, int> {
            if (x == "r11") return {0, 25};
            if (x == "r12") return {25, 50};
            if (x == "r1") return {0, 50};
            if (x == "r2") return {50, 100};
            return {0, m.attached ? 100 : 50};
        };
        auto fresh = [&](const std::string& x) -> std::optional<int> {
            const auto [lo, hi] = range_of(x);
            for (int i = 0; i < 20; i++) {
                const int k = lo + int(rng() % unsigned(hi - lo));
                if (!m.rows.contains(k)) return k;
            }
            return std::nullopt;
        };
        auto any_a = [&]() -> std::optional<int> {
            if (rng() % 8 == 0) return std::nullopt;
            if (rng() % 4 == 0) return int(rng() % 110);   // (odd ones and those above 99 not in pk)
            auto it = m.pk.begin();
            std::advance(it, rng() % m.pk.size());
            return *it;
        };
        auto expect = [&](const std::string& sql, const std::string& want, const std::string& leaf = {}) {
            INFO(sql);
            auto r = db->exec(sql);
            const std::string got = state_of(r);
            CHECK(got == want);
            if (!r && want == "23503" && !leaf.empty()) {
                CHECK(to_string(r.error()).find(std::format("on table \"{}\"", leaf)) != std::string::npos);
            }
            if (want != "ok") refused++;
            if (want == "23503") violations++;
            return got == want;
        };
        for (int step = 0; step < 500; step++) {
            unsigned op = rng() % 100;
            if (!m.attached && rng() % 3 == 0) op = 85;   // (r2 attached again soon)
            if (op < 30) {   // INSERT through any relation of the tree
                std::string x = rels[rng() % rels.size()];
                auto k = fresh(x);
                if (!k) continue;
                const auto a = any_a();
                const std::string l = FkModel::leaf(*k);
                const bool ok = m.fits(*k, a, m.fks[l]);
                if (expect(std::format("INSERT INTO {} (k, a) VALUES ({}, {})", x, *k, lit(a)), ok ? "ok" : "23503", l) && ok) m.rows[*k] = a;
            }
            else if (op < 45 && !m.rows.empty()) {   // UPDATE a row's a, or move it (through the root)
                auto it = m.rows.begin();
                std::advance(it, rng() % m.rows.size());
                const int k = it->first;
                if (rng() % 2 && (m.attached || k < 50)) {
                    auto nk = fresh("r");
                    if (!nk) continue;
                    const std::string l = FkModel::leaf(*nk);
                    const bool ok = m.fits(*nk, it->second, m.fks[l]);
                    if (expect(std::format("UPDATE r SET k = {} WHERE k = {}", *nk, k), ok ? "ok" : "23503", l) && ok) {
                        auto a = it->second;
                        m.rows.erase(it);
                        m.rows[*nk] = a;
                    }
                }
                else {
                    const std::string l = FkModel::leaf(k);
                    const std::string via = !m.attached && l == "r2" ? "r2" : (rng() % 2 ? "r" : l);
                    const auto a = any_a();
                    const bool ok = m.fits(k, a, m.fks[l]);
                    if (expect(std::format("UPDATE {} SET a = {} WHERE k = {}", via, lit(a), k), ok ? "ok" : "23503", l) && ok) it->second = a;
                }
            }
            else if (op < 55) {   // DELETE from or INSERT into pk
                const int id = int(rng() % 100);
                if (m.pk.contains(id) && m.pk.size() > 1) {
                    bool used = false;
                    for (const auto& [k, a]: m.rows) {
                        for (const auto& f: m.fks[FkModel::leaf(k)]) used |= (f.col == 'k' ? k == id : a == id);
                    }
                    if (expect(std::format("DELETE FROM pk WHERE id = {}", id), used ? "23503" : "ok") && !used) m.pk.erase(id);
                }
                else {
                    exec(*db, std::format("INSERT INTO pk VALUES ({})", id));
                    m.pk.insert(id);
                }
            }
            else if (op < 70) {   // ADD FOREIGN KEY on any level ([ONLY])
                const std::string x = rels[rng() % rels.size()];
                const char col = rng() % 3 ? 'a' : 'k';
                const bool only = rng() % 5 == 0;
                const std::string name = std::format("f{}", ++seq);
                const std::string sql = std::format("ALTER TABLE {}{} ADD CONSTRAINT {} FOREIGN KEY ({}) REFERENCES pk", only ? "ONLY " : "", x, name, col);
                if (only && (x == "r" || x == "r1")) {
                    expect(sql, "42809");
                    continue;
                }
                FkModel next = m;
                next.fks[x].push_back(FkM{name, col, ""});
                bool ok = std::ranges::all_of(next.leaves_under(x), [&](const std::string& l) { return next.leaf_rows_fit(l, {next.fks[x].back()}); });
                for (const auto& c: next.children(x)) {
                    if (ok) ok = next.clone_into(next.fks[x].back(), c);
                }
                if (expect(sql, ok ? "ok" : "23503") && ok) m = std::move(next);
            }
            else if (op < 80) {   // DROP CONSTRAINT: a clone's refused
                std::vector<std::pair<std::string, std::string>> all;
                for (const auto& [rel, ks]: m.fks) {
                    for (const auto& f: ks) all.emplace_back(rel, f.name);
                }
                if (all.empty()) continue;
                const auto [x, n] = all[rng() % all.size()];
                const auto& f = *std::ranges::find(m.fks[x], n, &FkM::name);
                const bool clone = !f.parent.empty() && m.partition(x);
                if (expect(std::format("ALTER TABLE {} DROP CONSTRAINT {}", x, n), clone ? "42P16" : "ok") && !clone) m.drop(x, n);
            }
            else if (op < 88) {   // DETACH / ATTACH r2
                if (m.attached) {
                    exec(*db, "ALTER TABLE r DETACH PARTITION r2");
                    m.attached = false;
                    for (auto& f: m.fks["r2"]) f.parent.clear();
                }
                else {
                    FkModel next = m;
                    next.attached = true;
                    bool ok = true;
                    std::vector<FkM> pks = next.fks["r"];
                    std::ranges::sort(pks, {}, &FkM::name);
                    const size_t own = std::ranges::count_if(next.fks["r2"], [](const FkM& f) { return f.parent.empty(); });
                    for (const auto& f: pks) {
                        if (ok) ok = next.clone_into(f, "r2");
                    }
                    if (expect("ALTER TABLE r ATTACH PARTITION r2 FOR VALUES FROM (50) TO (100)", ok ? "ok" : "23503") && ok) {
                        attached_own += int(own - size_t(std::ranges::count_if(next.fks["r2"], [](const FkM& f) { return f.parent.empty(); })));
                        m = std::move(next);
                    }
                }
            }
            else if (op < 91) {   // the rows referencing no pk row deleted (a FOREIGN KEY's ADD then succeeds)
                std::vector<int> bad;
                for (const auto& [k, a]: m.rows) {
                    if (!m.pk.contains(k) || (a && !m.pk.contains(*a))) bad.push_back(k);
                }
                for (int k: bad) {
                    const std::string l = FkModel::leaf(k);
                    exec(*db, std::format("DELETE FROM {} WHERE k = {}", !m.attached && l == "r2" ? "r2" : "r", k));
                    m.rows.erase(k);
                }
            }
            else if (op < 95 && !m.rows.empty()) {   // DELETE rows through any level
                auto it = m.rows.begin();
                std::advance(it, rng() % m.rows.size());
                const int k = it->first;
                const std::string l = FkModel::leaf(k);
                exec(*db, std::format("DELETE FROM {} WHERE k = {}", !m.attached && l == "r2" ? "r2" : (rng() % 2 ? "r" : l), k));
                m.rows.erase(it);
            }
            else {
                open();
            }
            for (const auto& [rel, ks]: m.fks) clones += int(std::ranges::count_if(ks, [](const FkM& f) { return !f.parent.empty(); }));
            check_fk_model(*db, m);
        }
        INFO(std::format("refused {}, violations {}, attached own {}, clones {}", refused, violations, attached_own, clones));
        CHECK(violations >= 10);
        CHECK(attached_own >= 1);
        CHECK(clones >= 100);
        db.reset();
        std::filesystem::remove(path, ec);
    }
}

// P1c4b (docs/sql-fts-extensions-design.md): a foreign key referencing a
// partitioned table has a constraint for each partition of it; a write to a
// partition is checked by the keys referencing it and its ancestors, its
// errors naming the leaf (a move's: the statement's relation).
namespace {

struct RefModel {
    std::set<int> pk;               // the tree's keys (and a detached p2's)
    std::multiset<int> f, g;        // f references p, g references p1
    bool attached = true;
    static std::string leaf(int k) { return k < 25 ? "p11" : k < 50 ? "p12" : "p2"; }
    bool in_tree(int k) const { return pk.contains(k) && (k < 50 || attached); }
};

void check_ref_model(Database& db, const RefModel& m)
{
    // The keys' constraints: the referenced partition, its parent's constraint's.
    std::vector<std::string> want;
    for (const char* x: {"p1", "p11", "p12", "p2"}) {
        if (std::string(x) == "p2" && !m.attached) continue;
        const std::string up = std::string(x).size() == 3 ? "p1" : "p";
        want.push_back(std::format("f|{}|{}", x, up));
    }
    want.push_back("f|p|");
    want.push_back("g|p1|");
    want.push_back("g|p11|p1");
    want.push_back("g|p12|p1");
    std::ranges::sort(want);
    auto got = rows(db, "SELECT c.conrelid::regclass::text, c.confrelid::regclass::text, coalesce(pc.confrelid::regclass::text, '') "
                        "FROM pg_constraint c LEFT JOIN pg_constraint pc ON pc.oid = c.conparentid WHERE c.contype = 'f' ORDER BY 1, 2, 3");
    std::ranges::sort(got);
    CHECK(got == want);
    CHECK(one(db, "SELECT count(DISTINCT conname) = count(*) FROM pg_constraint WHERE contype = 'f'") == "t");
    std::vector<std::string> keys;
    for (int k: m.pk) keys.push_back(std::to_string(k));
    std::vector<std::string> in_rows = rows(db, std::string("SELECT k FROM p") + (m.attached ? "" : " UNION ALL SELECT k FROM p2") + " ORDER BY 1");
    CHECK(in_rows == keys);
}

}   // namespace

TEST_CASE("sql partitions: keys referencing a tree are each partition's, its writes checked by them", "[sql][partitions][p1c4b]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-partitions-ref-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::mt19937 rng(20261223 + 19 * unsigned(kind));
        std::optional<Database> db;
        auto open = [&] {
            db.reset();
            auto o = Database::open(path.string(), kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        };
        open();
        exec(*db, "CREATE TABLE p (k int PRIMARY KEY, v int) PARTITION BY RANGE (k)");
        exec(*db, "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (50) PARTITION BY RANGE (k)");
        exec(*db, "CREATE TABLE p11 PARTITION OF p1 FOR VALUES FROM (0) TO (25)");
        exec(*db, "CREATE TABLE p2 (v int, k int NOT NULL)");   // another column order (E4)
        exec(*db, "ALTER TABLE p ATTACH PARTITION p2 FOR VALUES FROM (50) TO (100)");
        exec(*db, "CREATE TABLE f (id serial, k int REFERENCES p)");
        exec(*db, "CREATE TABLE g (id serial, k int REFERENCES p1)");
        exec(*db, "CREATE TABLE p12 PARTITION OF p1 FOR VALUES FROM (25) TO (50)");   // a partition made after the keys
        RefModel m;
        int refused = 0, named = 0, moves = 0, cross = 0;
        const std::array<std::string, 5> levels{"p", "p1", "p11", "p12", "p2"};
        auto range_of = [&](const std::string& x) -> std::pair<int, int> {
            if (x == "p11") return {0, 25};
            if (x == "p12") return {25, 50};
            if (x == "p1") return {0, 50};
            if (x == "p2") return {50, 100};
            return {0, m.attached ? 100 : 50};
        };
        auto expect = [&](const std::string& sql, const std::string& want, const std::string& names = {}) {
            INFO(sql);
            auto r = db->exec(sql);
            CHECK(state_of(r) == want);
            if (!r && !names.empty()) {
                INFO(to_string(r.error()));
                CHECK(to_string(r.error()).find(names) != std::string::npos);
                named++;
            }
            if (want != "ok") refused++;
            return state_of(r) == want;
        };
        auto any_key = [&](bool tree) -> std::optional<int> {
            std::vector<int> ks;
            for (int k: m.pk) {
                if (!tree || m.in_tree(k)) ks.push_back(k);
            }
            if (ks.empty()) return std::nullopt;
            return ks[rng() % ks.size()];
        };
        for (int step = 0; step < 500; step++) {
            const unsigned op = rng() % 100;
            if (op < 20) {   // a key through any level
                const std::string x = levels[rng() % levels.size()];
                const auto [lo, hi] = range_of(x);
                const int k = lo + int(rng() % unsigned(hi - lo));
                if (m.pk.contains(k)) continue;
                exec(*db, std::format("INSERT INTO {} (k, v) VALUES ({}, {})", x, k, k));
                m.pk.insert(k);
            }
            else if (op < 40) {   // a referencing row of f or g
                const bool to_g = rng() % 3 == 0;
                const int k = rng() % 4 ? any_key(false).value_or(0) : int(rng() % 100);
                const bool ok = to_g ? (k < 50 && m.pk.contains(k)) : m.in_tree(k);
                if (expect(std::format("INSERT INTO {} (k) VALUES ({})", to_g ? "g" : "f", k), ok ? "ok" : "23503",
                           ok ? "" : std::format("is not present in table \"{}\"", to_g ? "p1" : "p"))
                    && ok) {
                    (to_g ? m.g : m.f).insert(k);
                }
            }
            else if (op < 55) {   // DELETE a key through any level above it
                auto k = any_key(true);
                if (!k) continue;
                const std::string l = RefModel::leaf(*k);
                std::vector<std::string> via{"p", l};
                if (*k < 50) via.push_back("p1");
                const bool used = m.f.contains(*k) || (*k < 50 && m.g.contains(*k));
                if (expect(std::format("DELETE FROM {} WHERE k = {}", via[rng() % via.size()], *k), used ? "23503" : "ok",
                           used ? std::format("update or delete on table \"{}\"", l) : "")
                    && !used) {
                    m.pk.erase(*k);
                }
            }
            else if (op < 70) {   // UPDATE a key, maybe moving its row
                auto k = any_key(true);
                if (!k) continue;
                const bool via_p1 = *k < 50 && rng() % 2;
                const auto [lo, hi] = range_of(via_p1 ? "p1" : "p");
                const int nk = lo + int(rng() % unsigned(hi - lo));
                if (m.pk.contains(nk)) continue;
                const std::string from = RefModel::leaf(*k), to = RefModel::leaf(nk);
                const bool moved = from != to;
                moves += moved;
                const std::string sql = std::format("UPDATE {} SET k = {} WHERE k = {}", via_p1 ? "p1" : "p", nk, *k);
                // A row moved out of a leaf under p1 by an UPDATE of p: g's key
                // references p1, not the statement's relation (0A000).
                if (moved && !via_p1 && *k < 50) {
                    cross++;
                    expect(sql, "0A000", "A foreign key points to ancestor \"p1\" but not the root ancestor \"p\"");
                    continue;
                }
                const bool used = m.f.contains(*k) || (*k < 50 && m.g.contains(*k));
                const std::string shown = moved ? (via_p1 ? "p1" : "p") : from;
                if (expect(sql, used ? "23503" : "ok", used ? std::format("update or delete on table \"{}\"", shown) : "") && !used) {
                    m.pk.erase(*k);
                    m.pk.insert(nk);
                }
            }
            else if (op < 80) {   // DELETE referencing rows
                if (rng() % 2 && !m.f.empty()) {
                    auto it = m.f.begin();
                    std::advance(it, rng() % m.f.size());
                    exec(*db, std::format("DELETE FROM f WHERE k = {}", *it));
                    m.f.erase(*it);
                }
                else if (!m.g.empty()) {
                    auto it = m.g.begin();
                    std::advance(it, rng() % m.g.size());
                    exec(*db, std::format("DELETE FROM g WHERE k = {}", *it));
                    m.g.erase(*it);
                }
            }
            else if (op < 90) {   // DETACH / ATTACH p2
                if (m.attached) {
                    const bool used = std::ranges::any_of(m.f, [](int k) { return k >= 50; });
                    if (expect("ALTER TABLE p DETACH PARTITION p2", used ? "23503" : "ok", used ? "removing partition \"p2\" violates foreign key constraint" : "")
                        && !used) {
                        m.attached = false;
                    }
                }
                else {
                    exec(*db, "ALTER TABLE p ATTACH PARTITION p2 FOR VALUES FROM (50) TO (100)");
                    m.attached = true;
                }
            }
            else if (op < 94) {
                // DROP TABLE of a referenced partition: refused.
                expect(std::format("DROP TABLE {}", rng() % 2 ? "p11" : "p12"), "2BP01", "depends on table");
            }
            else {
                open();
            }
            check_ref_model(*db, m);
        }
        INFO(std::format("refused {}, named {}, moves {}, cross {}", refused, named, moves, cross));
        CHECK(named >= 30);
        CHECK(moves >= 10);
        CHECK(cross >= 3);
        db.reset();
        std::filesystem::remove(path, ec);
    }
}

TEST_CASE("sql partitions: satisfies_hash_partition holds for a row's leaf only", "[sql][partitions][n-r5]")
{
    // N-R5 (docs/extensions-partitions-review.md): pg_get_partition_constraintdef's
    // function agrees with routing: a row of a hash tree (one key, two keys of
    // other types, NULLs among them) satisfies its leaf's modulus and
    // remainder and no other leaf's of the same modulus.
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE h1 (a int8) PARTITION BY HASH (a)");
    exec(*db, "CREATE TABLE h2 (a text, b int4) PARTITION BY HASH (a, b)");
    for (const char* t: {"h1", "h2"}) {
        exec(*db, std::format("CREATE TABLE {0}_0 PARTITION OF {0} FOR VALUES WITH (MODULUS 2, REMAINDER 0)", t));
        exec(*db, std::format("CREATE TABLE {0}_1 PARTITION OF {0} FOR VALUES WITH (MODULUS 4, REMAINDER 1)", t));
        exec(*db, std::format("CREATE TABLE {0}_3 PARTITION OF {0} FOR VALUES WITH (MODULUS 8, REMAINDER 3)", t));
        exec(*db, std::format("CREATE TABLE {0}_7 PARTITION OF {0} FOR VALUES WITH (MODULUS 8, REMAINDER 7)", t));
    }
    std::mt19937_64 rng(5);
    for (int i = 0; i < 400; i++) {
        const int64_t a = int64_t(rng()) >> int(rng() % 60);
        exec(*db, std::format("INSERT INTO h1 VALUES ({})", rng() % 17 == 0 ? std::string("NULL") : std::to_string(a)));
        exec(*db, std::format("INSERT INTO h2 VALUES ({}, {})", rng() % 13 == 0 ? std::string("NULL") : std::format("'s{}'", rng() % 1000),
                              rng() % 11 == 0 ? std::string("NULL") : std::to_string(int32_t(rng()))));
    }
    // A leaf's (modulus, remainder): its own holds, the others of its modulus do not.
    const char* leaves[] = {"_0", "_1", "_3", "_7"};
    const int mods[] = {2, 4, 8, 8}, rems[] = {0, 1, 3, 7};
    for (const auto& [t, keys]: {std::pair{"h1", "a"}, std::pair{"h2", "a, b"}}) {
        for (size_t l = 0; l < 4; l++) {
            const std::string leaf = std::string(t) + leaves[l];
            CHECK(one(*db, std::format("SELECT count(*) FROM {} WHERE NOT satisfies_hash_partition('{}'::regclass, {}, {}, {})", leaf, t, mods[l], rems[l], keys)) == "0");
            CHECK(one(*db, std::format("SELECT count(*) FROM {} WHERE satisfies_hash_partition('{}'::regclass, {}, {}, {})", leaf, t, mods[l], (rems[l] + 1) % mods[l], keys)) == "0");
        }
        CHECK(one(*db, std::format("SELECT count(*) FROM {}", t)) == "400");
    }
    // Its constraint's text names it (as PostgreSQL's).
    CHECK(one(*db, "SELECT pg_get_partition_constraintdef('h1_3'::regclass)").find("satisfies_hash_partition(") != std::string::npos);
    CHECK(state_of(db->exec("SELECT satisfies_hash_partition('h1'::regclass, 2, 0, 1::int4)")) == "22023");
}
