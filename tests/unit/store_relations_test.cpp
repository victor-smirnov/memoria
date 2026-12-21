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

// The store-level relations of Datascope (docs/datascope-design.md, step 3) over
// the fixture stores of every kind: rows against the known content, access
// pattern equivalence, recursive walks over snapshots and edges, two stores at
// once, the snapshot cache, the files unchanged, and the datascope session.

#include "store_fixture.hpp"

#include <memoria/introspect/sqlite.hpp>
#include <memoria/introspect/store/relations.hpp>

#include <memoria/datascope/json.hpp>
#include <memoria/datascope/mcp.hpp>
#include <memoria/datascope/shell.hpp>

#include <memoria/api/set/set_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/core/tools/sha256.hpp>

#include "expected_checks.hpp"
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::introspect;

namespace fs = std::filesystem;
namespace fx = memoria::fixture;

namespace {

using Row = std::vector<Value>;
using Rows = std::vector<Row>;

class TempDir {
    fs::path path_;
public:
    TempDir() {
        std::random_device rd;
        path_ = fs::temp_directory_path() / ("memoria-relations-" + std::to_string(rd()) + std::to_string(::getpid()));
        fs::create_directories(path_);
    }
    ~TempDir() noexcept {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    fs::path operator/(const std::string& name) const { return path_ / name; }
    const fs::path& path() const { return path_; }
};

std::map<std::string, Sha256::Digest> hash_dir(const fs::path& dir) {
    std::map<std::string, Sha256::Digest> out;
    for (auto& e: fs::directory_iterator(dir)) {
        std::ifstream in(e.path(), std::ios::binary);
        Sha256 sha;
        std::vector<char> buf(1 << 20);
        while (in) {
            in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            sha.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(buf.data()), static_cast<std::size_t>(in.gcount())));
        }
        out[e.path().filename().string()] = sha.finish();
    }
    return out;
}

std::string file_name(fx::Kind k) {
    switch (k) {
        case fx::Kind::swmr_cow: return "cow.mma";
        case fx::Kind::swmr_cowlite: return "cowlite.mma";
        case fx::Kind::lmdb: return "store.lmdb";
        case fx::Kind::memory: return "store.mms";
        case fx::Kind::oltp: return "store.oltp";
    }
    return "store";
}

bool is_swmr(fx::Kind k) { return k == fx::Kind::swmr_cow || k == fx::Kind::swmr_cowlite; }

std::string text(const store::SnapshotUID& id) { return store::to_text(id); }

// A registry, the store catalog and an SQLite connection over it.
struct Env {
    store::RegistryPtr reg = std::make_shared<store::Registry>();
    Catalog catalog = store::make_store_catalog(reg);
    sqlite::Database db{catalog};

    store::StorePtr open(const std::string& name, const fs::path& path, store::OpenOptions o = {}) {
        return reg->open(name, path.string(), o);
    }

    Rows sql(const std::string& q) {
        INFO(q);
        auto r = db.run(q);
        REQUIRE(r.size() == 1);
        return r[0].rows;
    }

    Value one(const std::string& q) {
        auto rows = sql(q);
        REQUIRE(rows.size() == 1);
        REQUIRE(rows[0].size() == 1);
        return rows[0][0];
    }

    std::set<std::string> texts(const std::string& q) {
        std::set<std::string> out;
        for (auto& r: sql(q)) out.insert(r[0].to_display());
        return out;
    }
};

Rows read_all(const Relation& r, const Bindings& b) {
    Rows out;
    auto c = r.open(b);
    while (c->next()) {
        Row row;
        for (std::size_t i = 0; i < r.columns().size(); i++) row.push_back(c->column(i));
        out.push_back(std::move(row));
    }
    return out;
}

Rows sorted(Rows r) {
    std::sort(r.begin(), r.end(), [](const Row& a, const Row& b) {
        return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(),
            [](const Value& x, const Value& y) { return (x <=> y) < 0; });
    });
    return r;
}

// The history as the store API gives it, for the direct walks.
struct History {
    std::vector<std::string> roots;
    std::map<std::string, std::vector<std::string>> children;
    std::map<std::string, std::string> parent;
    std::map<std::string, std::string> heads;   // branch -> head

    std::set<std::string> subtree(const std::string& id) const {
        std::set<std::string> out;
        std::vector<std::string> stack{id};
        while (!stack.empty()) {
            auto s = stack.back();
            stack.pop_back();
            out.insert(s);
            if (auto it = children.find(s); it != children.end())
                for (auto& c: it->second) stack.push_back(c);
        }
        return out;
    }

    std::vector<std::string> path_to_root(std::string id) const {
        std::vector<std::string> out{id};
        for (auto it = parent.find(id); it != parent.end(); it = parent.find(id)) {
            id = it->second;
            out.push_back(id);
        }
        return out;
    }

    std::set<std::string> all() const {
        std::set<std::string> out;
        for (auto& r: roots) {
            auto s = subtree(r);
            out.insert(s.begin(), s.end());
        }
        return out;
    }
};

History direct_history(fx::Kind k, const fs::path& path) {
    History h;
    auto walk = [&](const std::string& root, auto&& kids) {
        h.roots.push_back(root);
        std::vector<std::string> stack{root};
        while (!stack.empty()) {
            auto id = stack.back();
            stack.pop_back();
            for (auto& c: kids(id)) {
                h.children[id].push_back(c);
                h.parent[c] = id;
                stack.push_back(c);
            }
        }
    };
    if (is_swmr(k)) {
        auto s = k == fx::Kind::swmr_cow ? open_swmr_store(path.string(), SWMRParams().inspect())
                                         : open_lite_swmr_store(path.string(), SWMRParams().inspect());
        for (auto& b: s->branches()) h.heads[b.to_std_string()] = text(s->snapshots(b)->front());
        auto chain = *s->snapshots("main");
        walk(text(chain.back()), [&](const std::string& id) {
            std::vector<std::string> out;
            for (auto& c: *s->children(memoria::tests::require_ok(store::SnapshotUID::parse(id)))) out.push_back(text(c));
            return out;
        });
        s->close();
    }
    else if (k == fx::Kind::memory) {
        auto s = load_memory_store(path.string());
        for (auto& b: s->branch_names()) h.heads[b.to_std_string()] = text(s->branch_head(b));
        walk(text(s->root_shaphot_id()), [&](const std::string& id) {
            std::vector<std::string> out;
            for (auto& c: s->children_of(memoria::tests::require_ok(store::SnapshotUID::parse(id)))) out.push_back(text(c));
            return out;
        });
    }
    else {
        auto s = inspect_lmdb_store(path.string());
        walk(text(s->open()->snapshot_id()), [](const std::string&) { return std::vector<std::string>{}; });
    }
    return h;
}

struct Built {
    fx::Kind kind;
    fs::path path;
    fx::Store store;
};

Built build(fx::Kind k, const TempDir& dir) {
    auto path = dir / file_name(k);
    return Built{k, path, fx::build(k, path.string())};
}

std::string q(const std::string& s) { return "'" + s + "'"; }

}


TEST_CASE("store_relations.rows_match_content", "[datascope][store]") {
    for (auto k: fx::all_kinds()) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Env env;
            env.open("s", b.path);

            // stores
            auto st = env.sql("SELECT kind, profile, file_size, block_size, clean, needs_recovery, has_block_counters, shared_lock FROM stores");
            REQUIRE(st.size() == 1);
            CHECK(st[0][0] == Value(fx::kind_name(k)));
            CHECK(st[0][2] == Value(static_cast<std::int64_t>(fs::file_size(b.path))));
            CHECK(st[0][7] == Value(0));
            if (is_swmr(k)) {
                CHECK(st[0][1] == Value(k == fx::Kind::swmr_cow ? "CowProfile" : "CowLiteProfile"));
                CHECK(st[0][3] == Value(4096));
                CHECK(st[0][4] == Value(1));
                CHECK(st[0][5] == Value(0));
                CHECK(st[0][6] == Value(1));
            }
            else {
                CHECK(st[0][1] == Value(k == fx::Kind::lmdb ? "NoCowProfile" : "CowProfile"));
                for (int i: {3, 4, 5, 6}) CHECK(st[0][i].is_null());
            }

            // snapshots: the history the store API walks, every committed snapshot in it
            auto h = direct_history(k, b.path);
            auto ids = env.texts("SELECT snapshot_id FROM snapshots WHERE store_id = 's'");
            CHECK(ids == h.all());
            CHECK(ids.size() == (is_swmr(k) ? 7u : k == fx::Kind::memory ? 6u : 1u));
            for (auto& c: b.store.committed) CHECK(ids.count(text(c.id)) == 1);
            for (auto& [child, parent]: h.parent)
                CHECK(env.one("SELECT parent_id FROM snapshots WHERE store_id = 's' AND snapshot_id = " + q(child)) == Value(parent));
            CHECK(env.one("SELECT count(*) FROM snapshots WHERE parent_id IS NULL").as_integer() == 1);
            if (is_swmr(k)) {
                for (auto& c: b.store.committed)
                    CHECK(env.one("SELECT branch FROM snapshots WHERE store_id = 's' AND snapshot_id = " + q(text(c.id))) == Value(c.branch));
                CHECK(env.one("SELECT count(*) FROM snapshots WHERE system = 1").as_integer() >= 1);
                CHECK(env.one("SELECT count(*) FROM snapshots WHERE timestamp IS NULL AND parent_id IS NOT NULL").as_integer() <= 1);
            }

            // branches and heads
            std::set<std::string> names;
            for (auto& r: env.sql("SELECT name, head_snapshot_id FROM branches WHERE store_id = 's'")) {
                names.insert(r[0].to_display());
                if (h.heads.count(r[0].to_display())) CHECK(r[1].to_display() == h.heads.at(r[0].to_display()));
                CHECK(env.one("SELECT is_head FROM snapshots WHERE store_id = 's' AND snapshot_id = " + q(r[1].to_display())) == Value(1));
            }
            if (is_swmr(k)) CHECK(names == std::set<std::string>{"feature", "main"});
            if (k == fx::Kind::memory) CHECK(names == std::set<std::string>{"feature", "master"});
            if (k == fx::Kind::lmdb) CHECK(names.empty());

            // containers: sizes of every committed snapshot, the datatype, a multi-level tree
            const std::string set_type = make_datatype_signature<Set<Varchar>>().name().to_std_string();
            for (auto& c: b.store.committed) {
                std::map<std::string, std::int64_t> sizes;
                for (auto& r: env.sql("SELECT ctr_id, size, datatype, error FROM containers WHERE store_id = 's' AND snapshot_id = " +
                                      q(text(c.id)) + " AND system_kind IS NULL")) {
                    sizes[r[0].to_display()] = *r[1].as_integer();
                    CHECK(r[2] == Value(set_type));
                    CHECK(r[3].is_null());
                }
                std::map<std::string, std::int64_t> expected;
                for (auto& [id, n]: c.sizes) expected[store::to_text(id)] = static_cast<std::int64_t>(n);
                CHECK(sizes == expected);
            }
            auto last = text(b.store.committed.back().id);
            auto a = env.sql("SELECT height, branch_nodes, leaf_nodes, bytes FROM containers WHERE store_id = 's' AND snapshot_id = " +
                             q(last) + " AND ctr_id = " + q(store::to_text(fx::ctr_a())));
            REQUIRE(a.size() == 1);
            CHECK(*a[0][0].as_integer() > 1);
            CHECK(*a[0][1].as_integer() >= 1);
            CHECK(*a[0][2].as_integer() > 1);
            CHECK(*a[0][3].as_integer() >= (*a[0][1].as_integer() + *a[0][2].as_integer()) * 512);
            CHECK(env.one("SELECT count(*) FROM containers WHERE error IS NOT NULL").as_integer() == 0);

            // properties and references of a, in every snapshot that has a
            auto with_a = env.one("SELECT count(*) FROM containers WHERE store_id = 's' AND ctr_id = " + q(store::to_text(fx::ctr_a()))).as_integer();
            CHECK(*with_a >= 1);
            CHECK(env.sql("SELECT DISTINCT ctr_id, key, value FROM ctr_properties WHERE store_id = 's'") ==
                  Rows{{Value(store::to_text(fx::ctr_a())), Value("label"), Value("alpha")}});
            CHECK(env.one("SELECT count(*) FROM ctr_properties").as_integer() == with_a);
            CHECK(env.sql("SELECT DISTINCT ctr_id, key, ref_ctr_id FROM ctr_references WHERE store_id = 's'") ==
                  Rows{{Value(store::to_text(fx::ctr_a())), Value("peer"), Value(store::to_text(fx::ctr_b()))}});

            if (is_swmr(k)) {
                // System containers by their real ids, rooted where each snapshot's superblock says.
                auto snapshots = *env.one("SELECT count(*) FROM snapshots").as_integer();
                std::vector<std::pair<std::string, std::string>> sys = {
                    {"directory", "directory_root"}, {"allocator", "allocator_root"}, {"history", "history_root"}};
                if (k == fx::Kind::swmr_cow) sys.emplace_back("blockmap", "blockmap_root");
                for (auto& [kind, col]: sys) {
                    INFO(kind);
                    CHECK(*env.one("SELECT count(*) FROM snapshots s JOIN superblocks sb ON sb.store_id = s.store_id AND sb.file_pos = s.superblock_pos "
                                   "JOIN containers c ON c.store_id = s.store_id AND c.snapshot_id = s.snapshot_id AND c.system_kind = " + q(kind) +
                                   " WHERE c.root_block_id = sb." + col + " AND sb.snapshot_id = s.snapshot_id").as_integer() == snapshots);
                }
                CHECK(env.texts("SELECT DISTINCT ctr_id FROM containers WHERE system_kind = 'directory'") ==
                      std::set<std::string>{store::to_text(swmr::DirectoryCtrID)});
                CHECK(env.texts("SELECT DISTINCT ctr_id FROM containers WHERE system_kind = 'history'") ==
                      std::set<std::string>{store::to_text(swmr::HistoryCtrID)});
                if (k == fx::Kind::swmr_cowlite) CHECK(env.one("SELECT count(*) FROM containers WHERE system_kind = 'blockmap'").as_integer() == 0);

                // Superblocks: both header slots, valid, the current one clean.
                auto hdr = env.sql("SELECT valid, status, metadata IS NOT NULL, description FROM superblocks WHERE role = 'header' ORDER BY cp_sequence_id DESC");
                REQUIRE(hdr.size() == 2);
                CHECK(hdr[0][0] == Value(1));
                CHECK(hdr[1][0] == Value(1));
                CHECK(hdr[0][1] == Value("CLEAN"));
                CHECK(hdr[0][2] == Value(1));
                CHECK(hdr[0][3].to_display().starts_with("MEMORIA SWMR MAPPED STORE"));
                CHECK(env.sql("SELECT file_pos FROM superblocks WHERE role = 'header' ORDER BY file_pos") == Rows{{Value(0)}, {Value(4096)}});
                CHECK(*env.one("SELECT count(*) FROM superblocks WHERE role = 'snapshot'").as_integer() == snapshots);
            }
            else {
                CHECK(env.one("SELECT count(*) FROM superblocks").as_integer() == 0);
            }

            // A clean store: no findings.
            CHECK(env.sql("SELECT * FROM checks WHERE store_id = 's'").empty());
        }
    }
}

TEST_CASE("store_relations.bound_reads_equal_filtered_scans", "[datascope][store]") {
    TempDir dir;
    auto cow = build(fx::Kind::swmr_cow, dir);
    auto mem = build(fx::Kind::memory, dir);
    auto lmdb = build(fx::Kind::lmdb, dir);
    Env env;
    env.open("cow", cow.path);
    env.open("mem", mem.path);
    env.open("lmdb", lmdb.path);

    auto containers = env.catalog.get("containers");
    auto container_scan = read_all(*containers, {});
    REQUIRE(container_scan.size() > 20);

    std::size_t compared = 0;
    for (auto& rel: env.catalog.relations()) {
        // No full scan (raw_bytes, block_fields): their own tests cover them.
        if (!rel->pattern_for({})) continue;
        DYNAMIC_SECTION(rel->name()) {
            auto full = read_all(*rel, {});
            for (auto& p: rel->access_patterns()) {
                auto cols = p.bound.indices();
                if (cols.empty()) continue;

                // Tuples to bind: from the relation's own rows, from the containers (for
                // checks, whose clean scan is empty), and some that match nothing.
                std::set<Row> tuples;
                auto take = [&](const Rows& rows, auto&& col_of) {
                    for (std::size_t i = 0; i < rows.size(); i += std::max<std::size_t>(1, rows.size() / 25)) {
                        Row t;
                        for (auto c: cols) {
                            auto src = col_of(c);
                            if (!src) return;
                            t.push_back(rows[i][*src]);
                        }
                        tuples.insert(t);
                    }
                };
                take(full, [](std::size_t c) { return std::optional<std::size_t>(c); });
                take(container_scan, [&](std::size_t c) { return containers->column_index(rel->columns()[c].name); });
                Row none;
                for (auto c: cols) {
                    auto t = rel->columns()[c].type;
                    if (t == ValueType::integer) none.push_back(Value(-12345));
                    else if (t == ValueType::identifier) none.push_back(Value::identifier("{1|no-such-id}"));
                    else none.push_back(Value("no-such-name"));
                }
                tuples.insert(none);

                for (auto& t: tuples) {
                    Bindings b;
                    for (std::size_t i = 0; i < cols.size(); i++) b.bind(cols[i], t[i]);
                    Rows expected;
                    for (auto& r: full) {
                        bool ok = true;
                        for (std::size_t i = 0; i < cols.size(); i++) ok = ok && r[cols[i]] == t[i];
                        if (ok) expected.push_back(r);
                    }
                    std::string what;
                    for (std::size_t i = 0; i < cols.size(); i++) what += rel->columns()[cols[i]].name + "=" + t[i].to_display() + " ";
                    INFO(rel->name() << ": " << what);
                    CHECK(sorted(read_all(*rel, b)) == sorted(expected));
                    compared++;
                }
            }
        }
    }
    CHECK(compared > 0);
}

TEST_CASE("store_relations.recursive_history_equals_direct_walks", "[datascope][store]") {
    for (auto k: fx::all_kinds()) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Env env;
            env.open("s", b.path);
            auto h = direct_history(k, b.path);
            REQUIRE(h.roots.size() == 1);

            auto subtree_sql = [](const std::string& start) {
                return "WITH RECURSIVE t(id) AS (SELECT " + q(start) +
                       " UNION ALL SELECT c.snapshot_id FROM snapshots c JOIN t ON c.store_id = 's' AND c.parent_id = t.id) SELECT id FROM t";
            };
            CHECK(env.texts(subtree_sql(h.roots[0])) == h.all());
            for (auto& c: b.store.committed) CHECK(env.texts(subtree_sql(text(c.id))) == h.subtree(text(c.id)));

            auto plan = env.db.run("EXPLAIN QUERY PLAN " + subtree_sql(h.roots[0]));
            std::string plan_text;
            for (auto& r: plan[0].rows) plan_text += r.back().to_display() + "\n";
            INFO(plan_text);
            CHECK(plan_text.find("store_id=,2:parent_id=") != std::string::npos);

            for (auto& id: h.all()) {
                auto rows = env.sql(
                    "WITH RECURSIVE p(id, parent, n) AS (SELECT snapshot_id, parent_id, 0 FROM snapshots WHERE store_id = 's' AND snapshot_id = " + q(id) +
                    " UNION ALL SELECT s.snapshot_id, s.parent_id, p.n + 1 FROM snapshots s JOIN p ON s.store_id = 's' AND s.snapshot_id = p.parent) "
                    "SELECT id FROM p ORDER BY n");
                std::vector<std::string> path;
                for (auto& r: rows) path.push_back(r[0].to_display());
                CHECK(path == h.path_to_root(id));
            }
        }
    }
}

TEST_CASE("store_relations.edges_walk_from_the_store_to_containers", "[datascope][store]") {
    for (auto k: fx::all_kinds()) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Env env;
            env.open("s", b.path);

            const std::string down =
                "WITH RECURSIVE w(kind, id, depth) AS (SELECT 'store', 's', 0 UNION ALL "
                "SELECT e.child_kind, e.child_id, w.depth + 1 FROM w JOIN edges e ON e.store_id = 's' AND e.parent_kind = w.kind AND e.parent_id = w.id) ";
            CHECK(env.texts(down + "SELECT id FROM w WHERE kind = 'snapshot'") == env.texts("SELECT snapshot_id FROM snapshots"));
            CHECK(env.texts(down + "SELECT id FROM w WHERE kind = 'container'") ==
                  env.texts("SELECT snapshot_id || '/' || ctr_id FROM containers"));
            CHECK(env.one(down + "SELECT count(*) FROM w WHERE kind = 'container'") == env.one("SELECT count(*) FROM containers"));

            // Every object of the walk has a label, by a point lookup.
            CHECK(env.one(down + "SELECT count(*) FROM w JOIN objects o ON o.store_id = 's' AND o.kind = w.kind AND o.id = w.id WHERE o.label IS NOT NULL") ==
                  env.one(down + "SELECT count(*) FROM w"));
            CHECK(env.one("SELECT count(*) FROM objects WHERE kind = 'container'") == env.one("SELECT count(*) FROM containers"));

            // Up from a container of the last snapshot: snapshot by snapshot to the store.
            auto last = text(b.store.committed.back().id);
            auto ctr = store::container_object_id(last, store::to_text(fx::ctr_a()));
            auto up = env.sql(
                "WITH RECURSIVE u(kind, id, n) AS (SELECT 'container', " + q(ctr) + ", 0 UNION ALL "
                "SELECT e.parent_kind, e.parent_id, u.n + 1 FROM u JOIN edges e ON e.store_id = 's' AND e.child_kind = u.kind AND e.child_id = u.id) "
                "SELECT kind, id FROM u ORDER BY n");
            auto h = direct_history(k, b.path);
            auto path = h.path_to_root(last);
            REQUIRE(up.size() == path.size() + 2);
            CHECK(up.front() == Row{Value("container"), Value(ctr)});
            for (std::size_t i = 0; i < path.size(); i++) CHECK(up[i + 1] == Row{Value("snapshot"), Value(path[i])});
            CHECK(up.back() == Row{Value("store"), Value("s")});
        }
    }
}

TEST_CASE("store_relations.two_stores_in_one_query", "[datascope][store]") {
    TempDir dir;
    auto cow = build(fx::Kind::swmr_cow, dir);
    auto lite = build(fx::Kind::swmr_cowlite, dir);
    Env env;
    env.open("x", cow.path);
    env.open("y", lite.path);

    CHECK(env.sql("SELECT store_id, kind FROM stores ORDER BY store_id") ==
          Rows{{Value("x"), Value("swmr-cow")}, {Value("y"), Value("swmr-cowlite")}});

    // The same containers with the same sizes at the head of feature in both.
    auto rows = env.sql(
        "SELECT a.ctr_id, a.size, b.size FROM branches ba "
        "JOIN containers a ON a.store_id = 'x' AND a.snapshot_id = ba.head_snapshot_id "
        "JOIN branches bb ON bb.store_id = 'y' AND bb.name = 'feature' "
        "JOIN containers b ON b.store_id = 'y' AND b.snapshot_id = bb.head_snapshot_id AND b.ctr_id = a.ctr_id "
        "WHERE ba.store_id = 'x' AND ba.name = 'feature' AND a.system_kind IS NULL ORDER BY a.ctr_id");
    REQUIRE(rows.size() == 3);
    for (auto& r: rows) CHECK(r[1] == r[2]);
    CHECK(rows[0] == Row{Value(store::to_text(fx::ctr_a())), Value(3600), Value(3600)});
    CHECK(rows[2] == Row{Value(store::to_text(fx::ctr_c())), Value(300), Value(300)});

    // Closing one leaves the other.
    env.reg->close("x");
    CHECK(env.sql("SELECT store_id FROM stores") == Rows{{Value("y")}});
    CHECK(env.one("SELECT count(*) FROM snapshots WHERE store_id = 'x'") == Value(0));
}

TEST_CASE("store_relations.joins_reuse_open_snapshots", "[datascope][store]") {
    TempDir dir;
    auto b = build(fx::Kind::swmr_cow, dir);
    Env env;
    auto st = env.open("s", b.path);
    auto snapshots = static_cast<std::uint64_t>(*env.one("SELECT count(*) FROM snapshots").as_integer());

    const std::string join =
        "SELECT count(*) FROM snapshots s JOIN containers c ON c.store_id = s.store_id AND c.snapshot_id = s.snapshot_id "
        "JOIN ctr_properties p ON p.store_id = c.store_id AND p.snapshot_id = c.snapshot_id AND p.ctr_id = c.ctr_id";
    auto n = env.one(join);
    CHECK(*n.as_integer() == static_cast<std::int64_t>(b.store.committed.size() + 1));   // a in every data snapshot
    CHECK(st->snapshot_opens() == snapshots);
    CHECK(env.one(join) == n);
    CHECK(st->snapshot_opens() == snapshots);

    // A cache of one snapshot still gives the same rows.
    Env small;
    store::OpenOptions o;
    o.snapshot_cache = 1;
    auto st1 = small.open("s", b.path, o);
    CHECK(small.one(join) == n);
    CHECK(st1->snapshot_opens() >= snapshots);
}

TEST_CASE("store_relations.reading_every_relation_leaves_the_files_unchanged", "[datascope][store]") {
    for (auto k: fx::all_kinds()) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            auto before = hash_dir(dir.path());
            {
                Env env;
                env.open("s", b.path);
                std::size_t rows = 0;
                for (auto& rel: env.catalog.relations())
                    if (rel->pattern_for({})) rows += read_all(*rel, {}).size();
                CHECK(rows > 0);
                // The narrower checks too.
                for (auto& r: env.sql("SELECT snapshot_id, ctr_id FROM containers")) {
                    env.sql("SELECT count(*) FROM checks WHERE store_id = 's' AND snapshot_id = " + q(r[0].to_display()));
                    env.sql("SELECT count(*) FROM checks WHERE store_id = 's' AND snapshot_id = " + q(r[0].to_display()) +
                            " AND ctr_id = " + q(r[1].to_display()));
                }
            }
            CHECK(hash_dir(dir.path()) == before);
        }
    }
}

// Branches are isolated: each head has its own branch's content.
TEST_CASE("store_relations.branch_heads_have_their_branch_content", "[datascope][store]") {
    for (auto k: {fx::Kind::swmr_cow, fx::Kind::swmr_cowlite}) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Env env;
            env.open("s", b.path);
            auto head = [&](const std::string& branch) {
                std::map<std::string, std::int64_t> out;
                for (auto& r: env.sql("SELECT c.ctr_id, c.size FROM branches b JOIN containers c ON c.store_id = b.store_id AND "
                                      "c.snapshot_id = b.head_snapshot_id WHERE b.store_id = 's' AND b.name = " + q(branch) +
                                      " AND c.system_kind IS NULL"))
                    out[r[0].to_display()] = *r[1].as_integer();
                return out;
            };
            auto a = store::to_text(fx::ctr_a()), bb = store::to_text(fx::ctr_b()), c = store::to_text(fx::ctr_c());
            CHECK(head("feature") == std::map<std::string, std::int64_t>{{a, 3600}, {bb, 10}, {c, 300}});
            CHECK(head("main") == std::map<std::string, std::int64_t>{{a, 3500}, {bb, 50}});
        }
    }
}

TEST_CASE("store_relations.datascope_session_shell_and_mcp", "[datascope][store]") {
    using namespace memoria::datascope;
    TempDir dir;
    auto cow = build(fx::Kind::swmr_cow, dir);
    auto mem = build(fx::Kind::memory, dir);

    Session s;
    REQUIRE(s.has_stores());
    s.open_store("c", cow.path.string());
    CHECK_THROWS(s.open_store("c", cow.path.string()));
    CHECK_THROWS(s.open_store("z", (dir / "missing").string()));
    CHECK_THROWS(s.open_store("bad name", cow.path.string()));

    std::istringstream in(
        ".open m " + mem.path.string() + "\n"
        ".stores\n"
        "SELECT store_id, count(*) AS n FROM snapshots GROUP BY store_id ORDER BY store_id;\n"
        ".close m\n"
        ".stores\n"
        ".open\n"
        ".close nope\n");
    std::ostringstream out, err;
    CHECK(run_shell(s, in, out, err) == 2);
    CHECK(out.str() ==
          "c=" + cow.path.string() + " (swmr-cow, CowProfile)\n"
          "m=" + mem.path.string() + " (memory, CowProfile)\n"
          "store_id  n\n--------  -\nc         7\nm         6\n(2 rows)\n"
          "c=" + cow.path.string() + " (swmr-cow, CowProfile)\n");
    CHECK(err.str().find(".open: expected") != std::string::npos);
    CHECK(err.str().find("no store named nope") != std::string::npos);

    McpServer server(s);
    JsonDoc doc;
    auto tool = [&](const std::string& name, const std::string& args) {
        auto r = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":")" + name + R"(","arguments":)" + args + "}}");
        REQUIRE(r);
        auto d = parse_json(*r);
        REQUIRE(d);
        doc = std::move(*d);
        auto res = *doc.root().get("result");
        return std::pair{std::string(*res.get("content")->at(0)->get("text")->as_str()), *res.get("isError")->as_bool()};
    };
    auto [opened, open_err] = tool("open_store", R"({"name":"m","path":")" + mem.path.string() + R"(","lock":true})");
    CHECK_FALSE(open_err);
    CHECK(opened.find(R"("kind":"memory")") != std::string::npos);
    auto [listed, list_err] = tool("list_stores", "{}");
    CHECK(listed.find(R"("name":"c")") != std::string::npos);
    CHECK(listed.find(R"("name":"m")") != std::string::npos);
    auto [checked, check_err] = tool("check", R"({"store":"c"})");
    CHECK_FALSE(check_err);
    CHECK(checked == R"({"store":"c","snapshot_id":null,"ctr_id":null,"findings":[],"count":0,"truncated":false})");
    auto head = s.db().run("SELECT head_snapshot_id FROM branches WHERE store_id = 'c' AND name = 'feature'")[0].rows[0][0].to_display();
    auto [one, one_err] = tool("check", R"({"store":"c","snapshot_id":")" + head + R"(","ctr_id":")" + store::to_text(fx::ctr_a()) + R"("})");
    CHECK_FALSE(one_err);
    CHECK(one.find(R"("count":0)") != std::string::npos);
    CHECK(tool("check", R"({"store":"nope"})").second);
    CHECK(tool("check", R"({"store":"c","ctr_id":"x"})").second);
    CHECK(tool("open_store", R"({"name":"q","path":")" + (dir / "missing").string() + R"("})").second);
    auto [closed, close_err] = tool("close_store", R"({"name":"m"})");
    CHECK_FALSE(close_err);
    CHECK(tool("close_store", R"({"name":"m"})").second);
    CHECK(tool("dump_block", R"({"store":"c","block_id":"1"})").second);
}

// An OLTP store (docs/oltp-store-design.md): one branch, the head and the
// consistency point before it (no history container), no block counters; the header slots say QUEUE and
// where the eviction queue is.
TEST_CASE("store_relations.oltp_store", "[datascope][store]") {
    TempDir dir;
    auto b = build(fx::Kind::oltp, dir);
    Env env;
    env.open("s", b.path);

    auto st = env.sql("SELECT kind, profile, block_size, clean, needs_recovery, has_block_counters FROM stores");
    REQUIRE(st.size() == 1);
    CHECK(st[0] == std::vector<Value>{Value("oltp"), Value("CowLiteProfile"), Value(4096), Value(1), Value(0), Value(0)});

    auto head = text(b.store.committed.back().id);
    // The head and the consistency point before it (CL2, docs/msqld-cluster-design.md:
    // the store can roll back to it; the store's own, made by its creation or a close,
    // when the fixture's commits made no other).
    const auto snaps = env.texts("SELECT snapshot_id FROM snapshots WHERE store_id = 's'");
    CHECK(snaps.size() == 2);
    CHECK(snaps.count(head) == 1);
    CHECK(env.sql("SELECT name, head_snapshot_id FROM branches WHERE store_id = 's'") == Rows{{Value("main"), Value(head)}});

    std::map<std::string, std::int64_t> sizes;
    for (auto& r: env.sql("SELECT ctr_id, size, error FROM containers WHERE store_id = 's' AND system_kind IS NULL")) {
        sizes[r[0].to_display()] = *r[1].as_integer();
        CHECK(r[2].is_null());
    }
    std::map<std::string, std::int64_t> expected;
    for (auto& [id, n]: b.store.committed.back().sizes) expected[store::to_text(id)] = static_cast<std::int64_t>(n);
    CHECK(sizes == expected);
    CHECK(env.one("SELECT count(*) FROM containers WHERE system_kind = 'history'").as_integer() == 0);

    auto hdr = env.sql("SELECT valid, status, reclamation, eviction_queue_size > 0, description FROM superblocks "
                       "WHERE role = 'header' ORDER BY cp_sequence_id DESC");
    REQUIRE(hdr.size() == 2);
    CHECK(hdr[0][0] == Value(1));
    CHECK(hdr[0][1] == Value("CLEAN"));
    CHECK(hdr[0][2] == Value("QUEUE"));
    // The commits before close() queued what they replaced.
    CHECK(hdr[0][3] == Value(1));
    CHECK(hdr[0][4].to_display().starts_with("MEMORIA OLTP MAPPED STORE"));

    // The nodes of the head read, and the store checks clean.
    CHECK(*env.one("SELECT count(*) FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(head)).as_integer() > 3);
    CHECK(env.sql("SELECT * FROM checks WHERE store_id = 's'").empty());
}
