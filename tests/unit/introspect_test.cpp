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

// The Datascope relation model (memoria::introspect) and its SQLite adapter, over the
// synthetic relations (docs/datascope-design.md, order of work, step 2).

#include <memoria/introspect/row_relation.hpp>
#include <memoria/introspect/sqlite.hpp>
#include <memoria/introspect/synthetic.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <generator>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace memoria::introspect;
using Row = std::vector<Value>;
using Rows = std::vector<Row>;

namespace {

Rows read_all(Cursor& c, std::size_t ncols) {
    Rows out;
    while (c.next()) {
        Row r;
        for (std::size_t i = 0; i < ncols; i++) r.push_back(c.column(i));
        out.push_back(std::move(r));
    }
    return out;
}

Rows sorted(Rows r) {
    std::sort(r.begin(), r.end());
    return r;
}

Rows full_scan(const Relation& rel) {
    auto p = rel.best_pattern(ColumnSet{});
    REQUIRE(p);
    auto c = rel.open(Bindings{});
    return read_all(*c, rel.columns().size());
}

// The binding tuples to try for `pattern`: every distinct tuple of the bound columns
// in the full scan, and one that matches nothing.
std::vector<Row> probe_tuples(const Relation& rel, ColumnSet pattern, const Rows& all) {
    std::set<Row> tuples;
    auto cols = pattern.indices();
    for (auto& r: all) {
        Row t;
        for (auto c: cols) t.push_back(r[c]);
        tuples.insert(t);
    }
    Row missing;
    for (auto c: cols) {
        auto type = rel.columns()[c].type;
        if (type == ValueType::integer) missing.push_back(Value(std::int64_t{-12345}));
        else if (type == ValueType::identifier) missing.push_back(Value::identifier("missing"));
        else missing.push_back(Value("missing"));
    }
    tuples.insert(missing);
    return {tuples.begin(), tuples.end()};
}

Rows filter(const Rows& all, const std::vector<std::size_t>& cols, const Row& t) {
    Rows out;
    for (auto& r: all) {
        bool ok = true;
        for (std::size_t k = 0; k < cols.size(); k++) ok = ok && r[cols[k]] == t[k];
        if (ok) out.push_back(r);
    }
    return out;
}

// SQL text for a value bound in a WHERE clause.
std::string sql_literal(const Value& v) {
    if (v.is_null()) return "NULL";
    if (auto i = v.if_integer()) return std::to_string(*i);
    std::string s = "'";
    for (char c: *v.as_text()) {
        if (c == '\'') s += '\'';
        s += c;
    }
    return s + "'";
}

// SQLite rows come back with identifiers as text; this maps a relation row the same way.
Row as_sql(Row r) {
    for (auto& v: r)
        if (auto id = v.if_identifier()) v = Value(id->text);
    return r;
}

Rows sql_rows(sqlite::Database& db, const std::string& sql) {
    auto rs = db.run(sql);
    REQUIRE(rs.size() == 1);
    return rs[0].rows;
}

std::string select_all(const Relation& rel) {
    std::string s = "SELECT ";
    for (std::size_t i = 0; i < rel.columns().size(); i++) {
        if (i) s += ", ";
        s += rel.columns()[i].name;
    }
    return s + " FROM " + rel.name();
}

std::set<std::int64_t> ids_of(const Rows& rows, std::size_t col = 0) {
    std::set<std::int64_t> s;
    for (auto& r: rows) s.insert(*r[col].as_integer());
    return s;
}

}

TEST_CASE("introspect.value", "[introspect]") {
    CHECK(Value().type() == ValueType::null);
    CHECK(Value(5).type() == ValueType::integer);
    CHECK(Value(true) == Value(1));
    CHECK(Value(2.5).type() == ValueType::real);
    CHECK(Value("x").type() == ValueType::text);
    CHECK(Value::identifier("n1").type() == ValueType::identifier);
    CHECK(Value(Bytes{1, 255}).to_display() == "x'01ff'");
    CHECK(Value(std::optional<std::int64_t>{}).is_null());
    CHECK(Value(std::optional<std::int64_t>{3}) == Value(3));
    CHECK(Value(1.0).to_display() == "1.0");
    CHECK_FALSE(Value("n1") == Value::identifier("n1"));

    CHECK(*coerce(Value("42"), ValueType::integer) == Value(42));
    CHECK(*coerce(Value(42.0), ValueType::integer) == Value(42));
    CHECK_FALSE(coerce(Value(42.5), ValueType::integer));
    CHECK_FALSE(coerce(Value("4x"), ValueType::integer));
    CHECK(*coerce(Value(7), ValueType::text) == Value("7"));
    CHECK(*coerce(Value("n7"), ValueType::identifier) == Value::identifier("n7"));
    CHECK(*coerce(Value(3), ValueType::real) == Value(3.0));
    CHECK(coerce(Value(), ValueType::integer)->is_null());
    CHECK_FALSE(coerce(Value("ab"), ValueType::bytes));
}

TEST_CASE("introspect.relation_contract", "[introspect]") {
    auto set = synthetic::make_synthetic({.nodes = 50});
    auto& rel = *set.catalog.find("tnodes");
    CHECK(rel.columns().size() == 6);
    CHECK(rel.column_index("parent_id") == 1);
    CHECK(rel.pattern_for(ColumnSet{0}) == 0);
    CHECK(rel.best_pattern(ColumnSet{0, 1}) == 0);   // {id} is the cheapest inside {id, parent_id}
    CHECK(rel.best_pattern(ColumnSet{2}) == 2);      // only the scan fits
    CHECK_THROWS_AS(rel.open(Bindings{{2, Value(1)}}), std::invalid_argument);   // no pattern {depth}

    // open_filtered binds the best pattern and filters the rest.
    auto c = rel.open_filtered(Bindings{{1, Value(0)}, {2, Value(1)}});
    auto rows = read_all(*c, 6);
    CHECK(rows.size() == set.forest->children(0).size());

    auto* trange = set.catalog.find("trange");
    CHECK_FALSE(trange->best_pattern(ColumnSet{}));
    CHECK_THROWS_AS(trange->open(Bindings{}), std::invalid_argument);

    Catalog dup;
    dup.add(set.catalog.get("tnodes"));
    CHECK_THROWS_AS(dup.add(set.catalog.get("tnodes")), std::invalid_argument);

    CHECK_THROWS_AS(Relation(RelationInfo{"bad", "", {{"a", ValueType::integer, ""}, {"a", ValueType::text, ""}}, {{ColumnSet{}, 1, 1}}},
                             [](const Bindings&) { return empty_cursor(); }),
                    std::invalid_argument);
    CHECK_THROWS_AS(Relation(RelationInfo{"bad", "", {{"a", ValueType::integer, ""}}, {{ColumnSet{3}, 1, 1}}},
                             [](const Bindings&) { return empty_cursor(); }),
                    std::invalid_argument);
}

TEST_CASE("introspect.forest_is_deterministic", "[introspect]") {
    auto a = synthetic::make_synthetic({.nodes = 300, .roots = 3, .seed = 9});
    auto b = synthetic::make_synthetic({.nodes = 300, .roots = 3, .seed = 9});
    auto ra = full_scan(*a.catalog.find("tnodes"));
    auto rb = full_scan(*b.catalog.find("tnodes"));
    CHECK(ra == rb);
    CHECK(a.forest->roots().size() == 3);
    std::size_t total = 0;
    for (auto r: a.forest->roots()) total += a.forest->subtree(r).size();
    CHECK(total == 300);
}

TEST_CASE("introspect.access_pattern_equivalence", "[introspect]") {
    auto set = synthetic::make_synthetic({.nodes = 120, .roots = 2, .damage_every = 11});
    sqlite::Database db(set.catalog);

    for (auto name: {"tnodes", "edges"}) {
        auto& rel = *set.catalog.find(name);
        auto all = full_scan(rel);
        REQUIRE(all.size() == 120);
        for (std::size_t p = 0; p < rel.access_patterns().size(); p++) {
            auto bound = rel.access_patterns()[p].bound;
            auto cols = bound.indices();
            for (auto& t: probe_tuples(rel, bound, all)) {
                Bindings b;
                for (std::size_t k = 0; k < cols.size(); k++) b.bind(cols[k], t[k]);
                auto expected = sorted(filter(all, cols, t));

                // Native: the bound read equals the filtered full scan.
                auto c = rel.open(b);
                CHECK(sorted(read_all(*c, rel.columns().size())) == expected);

                // SQL: the bound read (pattern chosen by xBestIndex) equals the filtered
                // scan (`+col` hides the constraint from xBestIndex).
                std::string bound_where, scan_where;
                for (std::size_t k = 0; k < cols.size(); k++) {
                    auto col = rel.columns()[cols[k]].name;
                    auto op = t[k].is_null() ? " IS " : " = ";
                    bound_where += (k ? " AND " : " WHERE ") + col + op + sql_literal(t[k]);
                    scan_where += (k ? " AND " : " WHERE ") + std::string("+") + col + op + sql_literal(t[k]);
                }
                Rows sql_expected;
                for (auto& r: expected) sql_expected.push_back(as_sql(r));
                CHECK(sorted(sql_rows(db, select_all(rel) + bound_where)) == sorted(sql_expected));
                CHECK(sorted(sql_rows(db, select_all(rel) + scan_where)) == sorted(sql_expected));
            }
        }
    }
}

TEST_CASE("introspect.sqlite_best_index", "[introspect]") {
    auto set = synthetic::make_synthetic({.nodes = 500});
    sqlite::Database db(set.catalog);
    auto plan = [&](const std::string& sql) {
        auto rs = db.run("EXPLAIN QUERY PLAN " + sql);
        std::string s;
        for (auto& r: rs[0].rows) { s += *r[3].as_text(); s += "\n"; }
        return s;
    };

    CHECK(plan("SELECT * FROM tnodes WHERE id = 5").find("INDEX 0:0:id=") != std::string::npos);
    CHECK(plan("SELECT * FROM tnodes WHERE parent_id = 5").find("INDEX 1:1:parent_id=") != std::string::npos);
    CHECK(plan("SELECT * FROM tnodes WHERE parent_id IS NULL").find("INDEX 1:1:parent_id ISNULL") != std::string::npos);
    CHECK(plan("SELECT * FROM tnodes WHERE depth = 5").find("INDEX 2:") != std::string::npos);
    CHECK(plan("SELECT * FROM tnodes WHERE id = 5 AND parent_id = 2").find("INDEX 0:0:id=") != std::string::npos);
    CHECK(plan("SELECT * FROM edges WHERE child_id = 'n5'").find("INDEX 0:3:child_id=") != std::string::npos);
    // A join: the inner side is bound by the outer row.
    CHECK(plan("SELECT * FROM tnodes a JOIN tnodes b ON b.parent_id = a.id WHERE a.id = 3").find("INDEX 1:1:parent_id=") != std::string::npos);

    // Point lookup: one open of the {id} pattern, one row produced.
    set.stats->reset();
    auto rows = sql_rows(db, "SELECT label FROM tnodes WHERE id = 42");
    CHECK(rows.size() == 1);
    CHECK(set.stats->tnodes_by_pattern[0] == 1);
    CHECK(set.stats->tnodes_by_pattern[2] == 0);
    CHECK(set.stats->tnodes.rows == 1);

    // A query that stops early reads lazily.
    set.stats->reset();
    CHECK(sql_rows(db, "SELECT id FROM tnodes LIMIT 5").size() == 5);
    CHECK(set.stats->tnodes.rows <= 6);

    // Run with a row limit stops reading the statement.
    set.stats->reset();
    auto limited = db.run("SELECT id FROM tnodes", 10);
    CHECK(limited[0].rows.size() == 10);
    CHECK(limited[0].truncated);
    CHECK(set.stats->tnodes.rows <= 11);
}

TEST_CASE("introspect.sqlite_bindings_and_types", "[introspect]") {
    auto set = synthetic::make_synthetic({.nodes = 40, .roots = 3});
    sqlite::Database db(set.catalog);

    CHECK(sql_rows(db, "SELECT id FROM tnodes WHERE id = '5'") == Rows{{Value(5)}});   // affinity
    CHECK(sql_rows(db, "SELECT id FROM tnodes WHERE id = 5.0") == Rows{{Value(5)}});
    CHECK(sql_rows(db, "SELECT id FROM tnodes WHERE id = 5.5").empty());
    CHECK(sql_rows(db, "SELECT id FROM tnodes WHERE id = 'abc'").empty());
    CHECK(sql_rows(db, "SELECT id FROM tnodes WHERE parent_id = NULL").empty());
    set.stats->reset();
    CHECK(ids_of(sql_rows(db, "SELECT id FROM tnodes WHERE parent_id IS NULL")) == std::set<std::int64_t>{0, 1, 2});
    CHECK(set.stats->tnodes_by_pattern[1] == 1);   // the roots through {parent_id}, not a scan
    CHECK(set.stats->tnodes.rows == 3);
    auto children = set.forest->children(0);
    CHECK(ids_of(sql_rows(db, "SELECT id FROM tnodes WHERE parent_id IS 0")) == std::set<std::int64_t>(children.begin(), children.end()));
    CHECK(sql_rows(db, "SELECT count(*) FROM tnodes WHERE id IN (1, 2, 3)") == Rows{{Value(3)}});

    auto types = sql_rows(db, "SELECT typeof(id), typeof(parent_id), typeof(label) FROM tnodes WHERE id = 0");
    CHECK(types == Rows{{Value("integer"), Value("null"), Value("text")}});
    CHECK(sql_rows(db, "SELECT typeof(child_id) FROM edges LIMIT 1") == Rows{{Value("text")}});

    // Collation: a NOCASE constraint is not passed to the relation; SQLite filters it.
    CHECK(sql_rows(db, "SELECT child_id FROM edges WHERE child_id = 'N5' COLLATE NOCASE") == Rows{{Value("n5")}});

    // Real and bytes columns.
    struct R { double x; Bytes b; };
    Catalog extra;
    extra.add(RowRelation<R>("treals", "reals and bytes")
                  .column("x", &R::x, "a real")
                  .column("b", &R::b, "bytes")
                  .pattern({}, 3, 3)
                  .build([](const Bindings&) { return std::vector<R>{{0.5, {1, 2}}, {-2.25, {}}, {1e300, {255}}}; }));
    db.add(extra);
    CHECK(sql_rows(db, "SELECT typeof(x), typeof(b), hex(b) FROM treals LIMIT 1") == Rows{{Value("real"), Value("blob"), Value("0102")}});
    CHECK(sql_rows(db, "SELECT x FROM treals WHERE x < 0") == Rows{{Value(-2.25)}});

    // Read-only, and no files.
    CHECK_THROWS_AS(db.run("INSERT INTO tnodes(id) VALUES (1000)"), sqlite::SqlError);
    CHECK_THROWS_AS(db.run("DELETE FROM tnodes"), sqlite::SqlError);
    CHECK_THROWS_AS(db.run("ATTACH '/tmp/datascope_attach_test.db' AS x"), sqlite::SqlError);
    CHECK_NOTHROW(db.run("CREATE TEMP TABLE t AS SELECT id FROM tnodes; SELECT count(*) FROM t"));

    // A relation whose columns must be bound.
    CHECK_THROWS_AS(db.run("SELECT * FROM trange"), sqlite::SqlError);
    CHECK(sql_rows(db, "SELECT value FROM trange WHERE start = 10 AND count = 3") == Rows{{Value(10)}, {Value(11)}, {Value(12)}});
    CHECK(sql_rows(db, "SELECT t.id, r.value FROM tnodes t JOIN trange r ON r.start = t.id * 10 AND r.count = 2 WHERE t.id < 2 ORDER BY 1, 2")
          == Rows{{Value(0), Value(0)}, {Value(0), Value(1)}, {Value(1), Value(10)}, {Value(1), Value(11)}});
}

TEST_CASE("introspect.recursive_queries", "[introspect]") {
    auto set = synthetic::make_synthetic({.nodes = 2000, .roots = 2, .seed = 3});
    sqlite::Database db(set.catalog);
    auto& f = *set.forest;

    // The largest subtree below the roots' children, so the walk is not trivial.
    std::int64_t top = f.children(0).at(0);
    for (auto c: f.children(0))
        if (f.subtree(c).size() > f.subtree(top).size()) top = c;
    auto expected = f.subtree(top);
    REQUIRE(expected.size() > 10);
    REQUIRE(expected.size() < 1000);

    SECTION("subtree over tnodes touches only the subtree") {
        set.stats->reset();
        auto rows = sql_rows(db,
            "WITH RECURSIVE sub(id) AS (SELECT id FROM tnodes WHERE id = " + std::to_string(top) +
            " UNION ALL SELECT t.id FROM tnodes t JOIN sub ON t.parent_id = sub.id) SELECT id FROM sub");
        CHECK(ids_of(rows) == std::set<std::int64_t>(expected.begin(), expected.end()));
        CHECK(rows.size() == expected.size());
        CHECK(set.stats->tnodes.rows == expected.size());           // 1 lookup + each child once
        CHECK(set.stats->tnodes_by_pattern[2] == 0);                // no full scan
        CHECK(set.stats->tnodes_by_pattern[1] == expected.size());  // one {parent_id} open per node
    }

    SECTION("path to the root") {
        auto leaf = expected.back();
        auto path = f.path_to_root(leaf);
        set.stats->reset();
        auto rows = sql_rows(db,
            "WITH RECURSIVE p(id, parent, depth) AS (SELECT id, parent_id, depth FROM tnodes WHERE id = " + std::to_string(leaf) +
            " UNION ALL SELECT t.id, t.parent_id, t.depth FROM tnodes t JOIN p ON t.id = p.parent) SELECT id FROM p ORDER BY depth DESC");
        Rows want;
        for (auto id: path) want.push_back({Value(id)});
        CHECK(rows == want);
        CHECK(set.stats->tnodes.rows == path.size());
        CHECK(set.stats->tnodes_by_pattern[2] == 0);
    }

    SECTION("subtree over edges, from the forest object") {
        set.stats->reset();
        auto rows = sql_rows(db,
            "WITH RECURSIVE w(id) AS (SELECT 'forest' UNION ALL SELECT e.child_id FROM edges e JOIN w ON e.parent_id = w.id) "
            "SELECT count(*) FROM w WHERE id <> 'forest'");
        CHECK(rows == Rows{{Value(2000)}});
        CHECK(set.stats->edges.rows == 2000);

        set.stats->reset();
        auto sub = sql_rows(db,
            "WITH RECURSIVE w(id) AS (SELECT 'n" + std::to_string(top) + "' UNION ALL SELECT e.child_id FROM edges e JOIN w ON e.parent_id = w.id) "
            "SELECT CAST(substr(id, 2) AS INTEGER) FROM w");
        CHECK(ids_of(sub) == std::set<std::int64_t>(expected.begin(), expected.end()));
        CHECK(set.stats->edges.rows == expected.size() - 1);
    }

    SECTION("ancestors over edges, upwards through child_id") {
        auto leaf = expected.back();
        auto rows = sql_rows(db,
            "WITH RECURSIVE up(id) AS (SELECT 'n" + std::to_string(leaf) + "' UNION ALL "
            "SELECT e.parent_id FROM edges e JOIN up ON e.child_id = up.id) SELECT id FROM up");
        CHECK(rows.size() == f.path_to_root(leaf).size() + 1);   // the path and the forest object
        CHECK(rows.back() == Row{Value("forest")});
    }
}

TEST_CASE("introspect.errors_are_values", "[introspect]") {
    auto set = synthetic::make_synthetic({.nodes = 200, .damage_every = 10});
    sqlite::Database db(set.catalog);

    auto damaged = sql_rows(db, "SELECT id, label, error FROM tnodes WHERE error IS NOT NULL");
    CHECK(damaged.size() == 20);
    for (auto& r: damaged) {
        CHECK(*r[0].as_integer() % 10 == 9);
        CHECK(r[1].is_null());
        CHECK(r[2].as_text()->find("unreadable") != std::string_view::npos);
    }
    // The whole relation is still readable, and a walk passes through damaged nodes.
    CHECK(sql_rows(db, "SELECT count(*) FROM tnodes") == Rows{{Value(200)}});
    auto walk = sql_rows(db,
        "WITH RECURSIVE sub(id) AS (SELECT 0 UNION ALL SELECT t.id FROM tnodes t JOIN sub ON t.parent_id = sub.id) SELECT count(*) FROM sub");
    CHECK(walk == Rows{{Value(200)}});

    // An exception in a relation (a bug, not data) fails the statement with its message
    // and leaves the connection usable.
    Catalog bad;
    struct N { std::int64_t n; };
    bad.add(RowRelation<N>("tbroken", "throws after 3 rows")
                .column("n", &N::n, "n")
                .pattern({}, 10, 10)
                .build([](const Bindings&) -> std::generator<N> {
                    for (std::int64_t i = 0; i < 3; i++) co_yield N{i};
                    throw std::runtime_error("synthetic failure");
                }));
    db.add(bad);
    try {
        db.run("SELECT * FROM tbroken");
        FAIL("no exception");
    }
    catch (const sqlite::SqlError& e) {
        CHECK(std::string(e.what()).find("tbroken") != std::string::npos);
        CHECK(std::string(e.what()).find("synthetic failure") != std::string::npos);
    }
    CHECK(sql_rows(db, "SELECT count(*) FROM tnodes") == Rows{{Value(200)}});
}

TEST_CASE("introspect.catalogs_and_connections", "[introspect]") {
    auto small = synthetic::make_synthetic({.nodes = 10});
    auto large = synthetic::make_synthetic({.nodes = 30});

    sqlite::Database a(small.catalog), b(large.catalog);
    CHECK(sql_rows(a, "SELECT count(*) FROM tnodes") == Rows{{Value(10)}});
    CHECK(sql_rows(b, "SELECT count(*) FROM tnodes") == Rows{{Value(30)}});

    // One relation in two connections, and two catalogs on one connection.
    Catalog mixed;
    mixed.add(small.catalog.get("tnodes"));
    struct K { std::int64_t k; };
    Catalog other;
    other.add(RowRelation<K>("tconst", "one row").column("k", &K::k, "k").pattern({}, 1, 1)
                  .build([](const Bindings&) { return std::vector<K>{{7}}; }));
    sqlite::Database c(mixed);
    c.add(other);
    CHECK(sql_rows(c, "SELECT count(*), (SELECT k FROM tconst) FROM tnodes") == Rows{{Value(10), Value(7)}});
    CHECK(c.catalog().size() == 2);
    CHECK_THROWS_AS(c.add(other), std::invalid_argument);
    CHECK_THROWS_AS(sql_rows(a, "SELECT * FROM tconst"), sqlite::SqlError);   // not registered on a

    // Connections in several threads over the same relations.
    auto shared = synthetic::make_synthetic({.nodes = 3000});
    std::vector<std::thread> threads;
    std::vector<Rows> results(4);
    for (int t = 0; t < 4; t++)
        threads.emplace_back([&, t] {
            sqlite::Database db(shared.catalog);
            for (int k = 0; k < 20; k++)
                results[t] = db.run("WITH RECURSIVE sub(id) AS (SELECT 0 UNION ALL SELECT t.id FROM tnodes t JOIN sub ON t.parent_id = sub.id) "
                                    "SELECT count(*), sum(id) FROM sub")[0].rows;
        });
    for (auto& t: threads) t.join();
    for (auto& r: results) CHECK(r == Rows{{Value(3000), Value(std::int64_t{3000} * 2999 / 2)}});
}


// ---------------------------------------------------------------- M-R10 (docs/memoria-review.md)

#include <memoria/introspect/store/registry.hpp>

TEST_CASE("M-R10: a snapshot history with a cycle of parent links loses no snapshot", "[introspect][memoria-review]")
{
    // Snapshots on a cycle were reached from no root: their index stayed 0,
    // the last loop overwrote snapshot 0's children with theirs and they
    // vanished, or (all on a cycle) indexed an empty vector.
    using memoria::introspect::store::SnapshotRecord;
    auto rec = [](std::string id, std::optional<std::string> parent, std::int64_t seq) {
        SnapshotRecord r;
        r.snapshot_id = std::move(id);
        r.parent_id = std::move(parent);
        r.sequence_id = seq;
        return r;
    };
    auto check_forest = [](const std::vector<SnapshotRecord>& s, const std::vector<std::size_t>& roots, std::size_t n) {
        REQUIRE(s.size() == n);
        std::set<std::string> ids;
        for (const auto& r: s) ids.insert(r.snapshot_id);
        CHECK(ids.size() == n);
        // Every snapshot is reached once from the roots.
        std::vector<int> seen(n);
        std::vector<std::size_t> st(roots.begin(), roots.end());
        while (!st.empty()) {
            auto i = st.back();
            st.pop_back();
            REQUIRE(i < n);
            seen[i]++;
            for (auto c: s[i].children) st.push_back(c);
        }
        for (auto v: seen) CHECK(v == 1);
    };

    SECTION("every snapshot on a cycle") {
        std::vector<SnapshotRecord> s{rec("a", "b", 1), rec("b", "a", 2)};
        std::vector<std::size_t> roots;
        memoria::introspect::store::index_snapshot_tree(s, roots);
        check_forest(s, roots, 2);
        REQUIRE(roots.size() == 1);
        CHECK(s[roots[0]].snapshot_id == "a");
    }
    SECTION("a self-parent beside a tree") {
        std::vector<SnapshotRecord> s{rec("r", std::nullopt, 1), rec("c", "r", 2), rec("x", "x", 3), rec("y", "x", 4)};
        std::vector<std::size_t> roots;
        memoria::introspect::store::index_snapshot_tree(s, roots);
        check_forest(s, roots, 4);
        CHECK(roots.size() == 2);
    }
    SECTION("a tree is in preorder") {
        std::vector<SnapshotRecord> s{rec("c2", "r", 3), rec("r", std::nullopt, 1), rec("c1", "r", 2), rec("g", "c1", 4)};
        std::vector<std::size_t> roots;
        memoria::introspect::store::index_snapshot_tree(s, roots);
        check_forest(s, roots, 4);
        std::vector<std::string> order;
        for (const auto& r: s) order.push_back(r.snapshot_id);
        CHECK(order == std::vector<std::string>{"r", "c1", "g", "c2"});
    }
}
