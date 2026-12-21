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

// The node-level relations of Datascope (docs/datascope-design.md, step 4) over the
// fixture stores of every kind: nodes against direct tree walks and against the
// SWMR traverse(), the tree shape, recursive walks on the parent pattern,
// block_fields against the text dump and an independent recording handler,
// packed_structs inside their blocks, access pattern equivalence, the edges and
// objects levels, copy-on-write sharing, dump_block, and the files unchanged.

#include "store_fixture.hpp"

#include <memoria/introspect/sqlite.hpp>
#include <memoria/introspect/store/nodes.hpp>
#include <memoria/introspect/store/relations.hpp>

#include <memoria/datascope/json.hpp>
#include <memoria/datascope/mcp.hpp>
#include <memoria/datascope/session.hpp>

#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/core/tools/sha256.hpp>
#include <memoria/profiles/common/block_operations.hpp>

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
#include <tuple>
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
        path_ = fs::temp_directory_path() / ("memoria-nodes-" + std::to_string(rd()) + std::to_string(::getpid()));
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

std::string q(const std::string& s) { return "'" + s + "'"; }

struct Env {
    store::RegistryPtr reg = std::make_shared<store::Registry>();
    Catalog catalog = store::make_store_catalog(reg);
    sqlite::Database db{catalog};

    store::StorePtr open(const std::string& name, const fs::path& path) { return reg->open(name, path.string()); }

    Rows sql(const std::string& query) {
        INFO(query);
        auto r = db.run(query);
        REQUIRE(r.size() == 1);
        return r[0].rows;
    }

    Value one(const std::string& query) {
        auto rows = sql(query);
        REQUIRE(rows.size() == 1);
        REQUIRE(rows[0].size() == 1);
        return rows[0][0];
    }

    std::int64_t count(const std::string& query) { return *one(query).as_integer(); }

    std::string plan(const std::string& query) {
        auto p = db.run("EXPLAIN QUERY PLAN " + query);
        std::string text;
        for (auto& r: p[0].rows) text += r.back().to_display() + "\n";
        return text;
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

struct Built {
    fx::Kind kind;
    fs::path path;
    fx::Store store;
};

Built build(fx::Kind k, const TempDir& dir) {
    auto path = dir / file_name(k);
    return Built{k, path, fx::build(k, path.string())};
}

// A node as a direct walk over the CtrBlock API sees it.
struct DirectNode {
    std::string parent;      // empty for the root
    std::int64_t child_idx;  // -1 for the root
    std::int64_t level;
    bool leaf;
    std::int64_t size;
};

// The tree of one container through CtrBlock::children(), which reads every child.
std::map<std::string, DirectNode> direct_tree(const store::CtrRef& ctr) {
    std::map<std::string, DirectNode> out;
    struct Item { CtrBlockPtr<store::Profile> node; std::string parent; std::int64_t idx; };
    std::vector<Item> stack{{ctr->root_block(), "", -1}};
    while (!stack.empty()) {
        auto it = std::move(stack.back());
        stack.pop_back();
        auto id = store::to_text(it.node->block_id());
        out[id] = DirectNode{it.parent, it.idx, static_cast<std::int64_t>(it.node->level()), it.node->is_leaf(),
                             static_cast<std::int64_t>(it.node->size_bytes())};
        auto ch = it.node->children();
        for (std::size_t c = 0; c < ch.size(); c++) stack.push_back(Item{ch[c], id, static_cast<std::int64_t>(c)});
    }
    return out;
}

// Records the events an independent handler sees: one entry per value element
// (name), and the nesting events, in order. Mirrors no code of block_fields; the
// test compares the two.
class Recorder final: public IBlockDataEventHandler {
public:
    std::vector<std::string> events;   // "open <name>", "close", "value <name>", "array <name>"
    std::int64_t opens = 0;

    void push_open(const char* name) { events.push_back(std::string("open ") + (name ? name : "")); opens++; }
    void push_close() { events.push_back("close"); }
    template <typename T>
    void vals(const char* name, const T*, size_t count, size_t kind) {
        if (kind == BYTE_ARRAY) { events.push_back(std::string("array ") + name); return; }
        for (size_t c = 0; c < count; c++) events.push_back(std::string("value ") + name);
    }

    void startBlock(const char* name, const void*) override { push_open(name); }
    void endBlock() override { push_close(); }
    void startLine(const char* name) override { push_open(name); }
    void endLine() override { push_close(); }
    void startGroupWithAddr(const char* name, const void*) override { push_open(name); }
    void startGroup(const char* name, size_t) override { push_open(name); }
    void endGroup() override { push_close(); }
    void startStruct() override { push_open("struct"); }
    void endStruct() override { push_close(); }
    void startSlot(size_t) override { push_open("slot"); }
    void endSlot() override { push_close(); }

    void value(const char* n, const int8_t* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const uint8_t* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const int16_t* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const uint16_t* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const int32_t* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const uint32_t* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const int64_t* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const uint64_t* v, size_t c, size_t k) override { vals(n, v, c, k); }
#ifdef MMA_HAS_INT128
    void value(const char* n, const Int128T* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const UInt128T* v, size_t c, size_t k) override { vals(n, v, c, k); }
#endif
    void value(const char* n, const IDValue* v, size_t c, size_t k) override { vals(n, v, c, 0); }
    void value(const char* n, const float* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const double* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const UUID* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const UID64* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const UID256* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const UAcc64T* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const UAcc128T* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const UAcc192T* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const UAcc256T* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const CowBlockID<UID64>* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const CowBlockID<UID256>* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void value(const char* n, const CowBlockID<UUID>* v, size_t c, size_t k) override { vals(n, v, c, k); }
    void symbols(const char* n, const uint64_t*, size_t, size_t) override { events.push_back(std::string("array ") + n); }
    void symbols(const char* n, const uint8_t*, size_t, size_t) override { events.push_back(std::string("array ") + n); }
    void value(const char* n, const BlockDataValueProvider& p) override {
        for (size_t c = 0; c < p.size(); c++) events.push_back(std::string("value ") + n);
    }
    void as_uint8_array(const char* n, size_t, std::function<uint8_t(size_t)>) override { events.push_back(std::string("array ") + n); }
};

// The same sequence from block_fields rows (ordered by seq): kind, name, depth.
std::vector<std::string> events_of(const Rows& rows) {
    // columns: 0 seq, 1 parent_seq, 2 depth, 3 kind, 4 name
    std::vector<std::string> out;
    std::vector<std::int64_t> depths;
    for (auto& r: rows) {
        auto depth = *r[2].as_integer();
        while (static_cast<std::int64_t>(depths.size()) > depth) {
            out.push_back("close");
            depths.pop_back();
        }
        auto kind = r[3].to_display();
        auto name = r[4].is_null() ? std::string("struct") : r[4].to_display();
        if (kind == "value") out.push_back("value " + name);
        else if (kind == "array") out.push_back("array " + name);
        else {
            out.push_back("open " + name);
            depths.push_back(depth);
        }
    }
    while (!depths.empty()) {
        out.push_back("close");
        depths.pop_back();
    }
    return out;
}

std::vector<std::string> tokens(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c: s) {
        if (c == ' ' || c == '\n' || c == '\t' || c == ',' || c == ':') {
            if (!cur.empty()) out.push_back(std::move(cur));
            cur.clear();
        }
        else cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// True when `sub` is a subsequence of `seq`; on failure `at` is the first missing one.
bool subsequence(const std::vector<std::string>& sub, const std::vector<std::string>& seq, std::size_t& at) {
    std::size_t j = 0;
    for (at = 0; at < sub.size(); at++) {
        while (j < seq.size() && seq[j] != sub[at]) j++;
        if (j == seq.size()) return false;
        j++;
    }
    return true;
}

struct CtrInSnapshot {
    std::string snapshot_id;
    std::string ctr_id;
};

std::vector<CtrInSnapshot> all_containers(Env& env) {
    std::vector<CtrInSnapshot> out;
    for (auto& r: env.sql("SELECT snapshot_id, ctr_id FROM containers WHERE store_id = 's' AND ctr_id IS NOT NULL"))
        out.push_back(CtrInSnapshot{r[0].to_display(), r[1].to_display()});
    return out;
}

}


TEST_CASE("node_relations.nodes_equal_direct_walks_and_the_tree_shape", "[datascope][nodes]") {
    for (auto k: fx::all_kinds()) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Env env;
            auto st = env.open("s", b.path);
            auto ctrs = all_containers(env);
            REQUIRE(ctrs.size() >= 2);
            std::size_t multi_level = 0;
            for (auto& c: ctrs) {
                INFO(c.snapshot_id << " " << c.ctr_id);
                auto snp = st->open_snapshot(c.snapshot_id);
                auto entry = snp->container(c.ctr_id);
                REQUIRE(entry);
                auto direct = direct_tree(snp->find(entry->ctr_id));

                auto rows = env.sql(
                    "SELECT block_id, parent_block_id, child_idx, level, is_leaf, is_root, block_size, error, ctr_id FROM nodes "
                    "WHERE store_id = 's' AND snapshot_id = " + q(c.snapshot_id) + " AND ctr_id = " + q(c.ctr_id));
                REQUIRE(rows.size() == direct.size());
                std::set<std::string> seen;
                std::int64_t root_level = -1;
                for (auto& r: rows) {
                    auto id = r[0].to_display();
                    REQUIRE(direct.count(id) == 1);
                    seen.insert(id);
                    auto& d = direct.at(id);
                    CHECK(r[7].is_null());
                    CHECK(r[8] == Value(c.ctr_id));
                    CHECK(r[3] == Value(d.level));
                    CHECK(r[4] == Value(d.leaf ? 1 : 0));
                    CHECK(r[6] == Value(d.size));
                    CHECK((*r[3].as_integer() == 0) == d.leaf);
                    if (d.parent.empty()) {
                        CHECK(r[1].is_null());
                        CHECK(r[2].is_null());
                        CHECK(r[5] == Value(1));
                        root_level = d.level;
                    }
                    else {
                        CHECK(r[1] == Value(d.parent));
                        CHECK(r[2] == Value(d.child_idx));
                        CHECK(r[5] == Value(0));
                        CHECK(direct.at(d.parent).level == d.level + 1);
                    }
                }
                CHECK(seen.size() == direct.size());
                // Preorder: the root first.
                CHECK(rows.front()[1].is_null());

                // Height and node counts as the containers relation has them.
                auto cr = env.sql("SELECT height, branch_nodes + leaf_nodes, leaf_nodes FROM containers WHERE store_id = 's' AND snapshot_id = " +
                                  q(c.snapshot_id) + " AND ctr_id = " + q(c.ctr_id));
                REQUIRE(cr.size() == 1);
                CHECK(cr[0][0] == Value(root_level + 1));
                CHECK(cr[0][1] == Value(static_cast<std::int64_t>(rows.size())));
                CHECK(*cr[0][2].as_integer() == std::count_if(rows.begin(), rows.end(), [](const Row& r) { return r[4] == Value(1); }));
                if (root_level >= 1) multi_level++;

                // Leaves at level 0 only, each branch's children numbered 0..n-1.
                CHECK(env.count("SELECT count(*) FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(c.snapshot_id) + " AND ctr_id = " +
                                q(c.ctr_id) + " AND (is_leaf = 1) <> (level = 0)") == 0);
            }
            CHECK(multi_level > 0);

            // A whole snapshot is the union of its containers' trees.
            auto last = store::to_text(b.store.committed.back().id);
            CHECK(env.count("SELECT count(*) FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last)) ==
                  env.count("SELECT sum(branch_nodes + leaf_nodes) FROM containers WHERE store_id = 's' AND snapshot_id = " + q(last)));
            CHECK(env.count("SELECT count(*) FROM nodes WHERE error IS NOT NULL") == 0);
            CHECK(env.count("SELECT count(*) FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND parent_block_id IS NULL") ==
                  env.count("SELECT count(*) FROM containers WHERE store_id = 's' AND snapshot_id = " + q(last)));

            // refcount from the SWMR block counters, NULL elsewhere.
            if (is_swmr(k)) CHECK(env.count("SELECT count(*) FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND (refcount IS NULL OR refcount < 1)") == 0);
            else CHECK(env.count("SELECT count(*) FROM nodes WHERE refcount IS NOT NULL") == 0);
        }
    }
}

namespace {

// traverse(): per snapshot, the blocks it reports first (updated == false) and all
// it reports, by container.
struct TraverseRecord final: SWMRStoreGraphVisitor<CoreApiProfile> {
    std::string snapshot;
    std::string ctr;
    std::map<std::string, std::set<std::pair<std::string, std::string>>> fresh;   // snapshot -> (ctr, block)
    std::map<std::string, std::set<std::pair<std::string, std::string>>> all;

    void start_graph() override {}
    void end_graph() override {}
    void start_snapshot(const SnapshotID& id, const SequenceID&) override { snapshot = store::to_text(id); }
    void end_snapshot() override {}
    void start_ctr(CtrPtrT c, bool, CtrType) override { ctr = store::to_text(c->name()); }
    void end_ctr() override {}
    void start_block(BlockPtrT b, bool updated, uint64_t) override {
        auto id = store::to_text(b->block_id());
        all[snapshot].insert({ctr, id});
        if (!updated) fresh[snapshot].insert({ctr, id});
    }
    void end_block() override {}
};

}

TEST_CASE("node_relations.nodes_reach_what_traverse_reports", "[datascope][nodes]") {
    for (auto k: {fx::Kind::swmr_cow, fx::Kind::swmr_cowlite}) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            TraverseRecord rec;
            {
                auto s = k == fx::Kind::swmr_cow ? open_swmr_store(b.path.string(), SWMRParams().inspect())
                                                 : open_lite_swmr_store(b.path.string(), SWMRParams().inspect());
                s->traverse(rec);
                s->close();
            }
            Env env;
            env.open("s", b.path);
            REQUIRE(rec.all.size() == static_cast<std::size_t>(env.count("SELECT count(*) FROM snapshots")));
            std::set<std::string> traversed, reached;
            for (auto& [snp, blocks]: rec.all) {
                INFO(snp);
                std::set<std::pair<std::string, std::string>> nodes, unshared;
                for (auto& r: env.sql("SELECT ctr_id, block_id, shared FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(snp))) {
                    nodes.insert({r[0].to_display(), r[1].to_display()});
                    if (r[2] == Value(0)) unshared.insert({r[0].to_display(), r[1].to_display()});
                    reached.insert(r[1].to_display());
                }
                // Every block traverse() reports in a snapshot is a node of it, in the same container.
                for (auto& p: blocks) CHECK(nodes.count(p) == 1);
                // The blocks it reports first are those not in the parent snapshot.
                CHECK(rec.fresh[snp] == unshared);
                for (auto& p: blocks) traversed.insert(p.second);
            }
            CHECK(traversed == reached);
        }
    }
}

TEST_CASE("node_relations.recursive_walks_use_the_parent_pattern", "[datascope][nodes]") {
    for (auto k: fx::all_kinds()) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Env env;
            env.open("s", b.path);
            auto last = store::to_text(b.store.committed.back().id);
            auto a = store::to_text(fx::ctr_a());
            auto root = env.one("SELECT root_block_id FROM containers WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND ctr_id = " + q(a)).to_display();

            auto subtree = "WITH RECURSIVE t(id, depth) AS (SELECT " + q(root) + ", 0 UNION ALL SELECT n.block_id, t.depth + 1 FROM nodes n "
                           "JOIN t ON n.store_id = 's' AND n.snapshot_id = " + q(last) + " AND n.parent_block_id = t.id) ";
            auto rec = env.sql(subtree + "SELECT id, depth FROM t");
            auto direct = env.sql("SELECT block_id FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND ctr_id = " + q(a));
            std::set<std::string> r1, r2;
            for (auto& r: rec) r1.insert(r[0].to_display());
            for (auto& r: direct) r2.insert(r[0].to_display());
            CHECK(rec.size() == direct.size());
            CHECK(r1 == r2);
            auto plan = env.plan(subtree + "SELECT id FROM t");
            INFO(plan);
            CHECK(plan.find("store_id=,1:snapshot_id=,4:parent_block_id=") != std::string::npos);

            // depth + level = height - 1 on every node.
            auto height = env.count("SELECT height FROM containers WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND ctr_id = " + q(a));
            CHECK(height > 1);
            CHECK(env.count(subtree + "SELECT count(*) FROM t JOIN nodes n ON n.store_id = 's' AND n.snapshot_id = " + q(last) +
                            " AND n.block_id = t.id WHERE t.depth + n.level <> " + std::to_string(height - 1)) == 0);

            // From every leaf up to the root by point lookups.
            auto up = [&](const std::string& leaf) {
                return "WITH RECURSIVE p(id, n) AS (SELECT " + q(leaf) + ", 0 UNION ALL SELECT x.parent_block_id, p.n + 1 FROM nodes x "
                       "JOIN p ON x.store_id = 's' AND x.snapshot_id = " + q(last) + " AND x.block_id = p.id WHERE x.parent_block_id IS NOT NULL) "
                       "SELECT id FROM p ORDER BY n";
            };
            auto leaves = env.sql("SELECT block_id, parent_block_id FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last) +
                                  " AND ctr_id = " + q(a) + " AND is_leaf = 1");
            REQUIRE(leaves.size() > 1);
            std::map<std::string, std::string> parent;
            for (auto& r: env.sql("SELECT block_id, parent_block_id FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND ctr_id = " + q(a)))
                if (!r[1].is_null()) parent[r[0].to_display()] = r[1].to_display();
            for (auto& l: leaves) {
                std::vector<std::string> expected{l[0].to_display()};
                while (parent.count(expected.back())) expected.push_back(parent.at(expected.back()));
                std::vector<std::string> got;
                for (auto& r: env.sql(up(l[0].to_display()))) got.push_back(r[0].to_display());
                CHECK(got == expected);
                CHECK(got.back() == root);
            }
            CHECK(env.plan(up(leaves[0][0].to_display())).find("store_id=,1:snapshot_id=,3:block_id=") != std::string::npos);

            // Roots: parent_block_id IS NULL, one per container.
            CHECK(env.count("SELECT count(*) FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND parent_block_id IS NULL") ==
                  env.count("SELECT count(*) FROM containers WHERE store_id = 's' AND snapshot_id = " + q(last)));
        }
    }
}

namespace {

std::string without_references(const std::string& text) {
    std::istringstream in(text);
    std::string out, line;
    while (std::getline(in, line))
        if (line.find(" REFERENCES ") == std::string::npos) out += line + "\n";
    return out;
}

// Every node of a container by its id, through CtrBlock::children().
std::map<std::string, CtrBlockPtr<store::Profile>> direct_nodes(const store::CtrRef& ctr) {
    std::map<std::string, CtrBlockPtr<store::Profile>> out;
    std::vector<CtrBlockPtr<store::Profile>> stack{ctr->root_block()};
    while (!stack.empty()) {
        auto n = std::move(stack.back());
        stack.pop_back();
        for (auto& c: n->children()) stack.push_back(c);
        out[store::to_text(n->block_id())] = std::move(n);
    }
    return out;
}

}

TEST_CASE("node_relations.block_fields_reproduce_the_dump", "[datascope][nodes]") {
    for (auto k: fx::all_kinds()) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Env env;
            auto st = env.open("s", b.path);
            auto last = store::to_text(b.store.committed.back().id);
            auto snp = st->open_snapshot(last);
            std::size_t checked = 0, values = 0;
            for (auto& e: snp->containers()) {
                auto nodes = direct_nodes(snp->find(e.ctr_id));
                for (auto& [block, node]: nodes) {
                    INFO(e.ctr_id_text << " " << block);
                    auto where = " WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND block_id = " + q(block);
                    auto rows = env.sql("SELECT seq, parent_seq, depth, kind, name, path, text, type, idx, slot, error FROM block_fields" +
                                        where + " ORDER BY seq");
                    REQUIRE(!rows.empty());

                    // The tree: seq from 0, parents before their children, paths nest.
                    for (std::size_t i = 0; i < rows.size(); i++) {
                        auto& r = rows[i];
                        CHECK(r[0] == Value(static_cast<std::int64_t>(i)));
                        CHECK(r[10].is_null());
                        if (r[1].is_null()) {
                            CHECK(r[2] == Value(0));
                            continue;
                        }
                        auto& p = rows[static_cast<std::size_t>(*r[1].as_integer())];
                        CHECK(*p[0].as_integer() < *r[0].as_integer());
                        CHECK(*r[2].as_integer() == *p[2].as_integer() + 1);
                        CHECK(r[5].to_display().starts_with(p[5].to_display() + "/"));
                        auto pk = p[3].to_display();
                        CHECK((pk == "group" || pk == "line" || pk == "struct" || pk == "slot" || pk == "block"));
                        if (pk == "slot") CHECK(r[9] == p[8]);
                    }

                    // The same event sequence an independent handler records.
                    Recorder rec;
                    node->generate_data_events(rec);
                    // The memory store's REFERENCES counts open handles; block_fields leaves it out.
                    if (k == fx::Kind::memory) {
                        auto it = std::find(rec.events.begin(), rec.events.end(), "value REFERENCES");
                        REQUIRE(it != rec.events.end());
                        rec.events.erase(it);
                    }
                    CHECK(events_of(rows) == rec.events);

                    // node_dump is the node's text dump, and the names and values of the
                    // fields appear in it in stream order.
                    std::ostringstream dump;
                    node->describe(dump);
                    auto text = env.one("SELECT text FROM node_dump" + where).to_display();
                    // The memory store's node_dump writes block ids as its file does (the
                    // UIDs) and leaves out REFERENCES (memory_dumps_are_the_same_in_every_load).
                    if (k != fx::Kind::memory) CHECK(text == dump.str());
                    else CHECK(text.find(" REFERENCES ") == std::string::npos);
                    std::vector<std::string> expected;
                    for (auto& r: rows) {
                        auto kind = r[3].to_display();
                        if (kind == "group" || kind == "line" || kind == "block") {
                            auto t = tokens(r[4].to_display());
                            expected.insert(expected.end(), t.begin(), t.end());
                        }
                        else if (kind == "value") {
                            auto t = tokens(r[4].to_display());
                            if (r[8].is_null() || r[8] == Value(0)) expected.insert(expected.end(), t.begin(), t.end());
                            auto v = tokens(r[6].to_display());
                            expected.insert(expected.end(), v.begin(), v.end());
                            values++;
                        }
                    }
                    std::size_t at = 0;
                    bool ok = subsequence(expected, tokens(text), at);
                    INFO("first missing token: " << (at < expected.size() ? expected[at] : std::string()) << " at " << at);
                    CHECK(ok);
                    checked++;
                }
            }
            CHECK(checked == static_cast<std::size_t>(env.count("SELECT count(*) FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last))));
            CHECK(values > 0);

            // Values are typed: integers as integers.
            auto a = store::to_text(fx::ctr_a());
            CHECK(env.count("SELECT count(*) FROM block_fields WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND ctr_id = " +
                            q(a) + " AND name = 'LEVEL' AND typeof(value) = 'integer'") ==
                  env.count("SELECT count(*) FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND ctr_id = " + q(a)));
        }
    }
}

TEST_CASE("node_relations.packed_structs_fit_their_blocks", "[datascope][nodes]") {
    for (auto k: fx::all_kinds()) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Env env;
            env.open("s", b.path);
            auto rows = env.sql("SELECT p.block_id, p.slot, p.offset, p.size, n.block_size, p.struct_type, p.elements, p.error, p.snapshot_id "
                                "FROM nodes n JOIN packed_structs p ON p.store_id = n.store_id AND p.snapshot_id = n.snapshot_id AND p.block_id = n.block_id "
                                "WHERE n.store_id = 's' ORDER BY p.snapshot_id, p.block_id, p.slot");
            REQUIRE(rows.size() > 10);
            std::string prev_block;
            std::int64_t prev_end = 0;
            for (auto& r: rows) {
                INFO(r[0].to_display() << " slot " << r[1].to_display());
                CHECK(r[7].is_null());
                auto off = *r[2].as_integer(), size = *r[3].as_integer(), block_size = *r[4].as_integer();
                CHECK(off > 0);
                CHECK(size > 0);
                CHECK(off + size <= block_size);
                CHECK(!r[5].to_display().empty());
                auto key = r[8].to_display() + r[0].to_display();
                if (key == prev_block) CHECK(off >= prev_end);
                prev_block = key;
                prev_end = off + size;
            }
            // Every leaf has a stream (slot 5 and up); the slots are those block_fields has.
            CHECK(env.count("SELECT count(*) FROM nodes n WHERE n.store_id = 's' AND n.is_leaf = 1 AND NOT EXISTS (SELECT 1 FROM packed_structs p "
                            "WHERE p.store_id = 's' AND p.snapshot_id = n.snapshot_id AND p.block_id = n.block_id AND p.slot >= 5)") == 0);
            auto last = store::to_text(b.store.committed.back().id);
            for (auto& n: env.sql("SELECT block_id FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last))) {
                auto where = " WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND block_id = " + q(n[0].to_display());
                std::set<std::string> a, f;
                for (auto& r: env.sql("SELECT slot FROM packed_structs" + where)) a.insert(r[0].to_display());
                for (auto& r: env.sql("SELECT idx FROM block_fields" + where + " AND kind = 'slot'")) f.insert(r[0].to_display());
                CHECK(a == f);
            }
            // The root metadata slot is on the roots only.
            CHECK(env.count("SELECT count(*) FROM nodes n JOIN packed_structs p ON p.store_id = 's' AND p.snapshot_id = n.snapshot_id AND "
                            "p.block_id = n.block_id AND p.slot = 0 WHERE n.store_id = 's' AND n.is_root = 0") == 0);
        }
    }
}

TEST_CASE("node_relations.bound_reads_equal_filtered_scans", "[datascope][nodes]") {
    TempDir dir;
    auto cow = build(fx::Kind::swmr_cow, dir);
    auto mem = build(fx::Kind::memory, dir);
    auto lmdb = build(fx::Kind::lmdb, dir);
    Env env;
    env.open("cow", cow.path);
    env.open("mem", mem.path);
    env.open("lmdb", lmdb.path);

    std::size_t compared = 0;
    for (std::string name: {"nodes", "packed_structs", "node_dump", "block_fields"}) {
        DYNAMIC_SECTION(name) {
            auto rel = env.catalog.get(name);
            REQUIRE(rel);
            // The full rows: a scan, or for block_fields every container's rows.
            Rows full;
            if (rel->pattern_for({})) full = read_all(*rel, {});
            else {
                REQUIRE(rel->pattern_for(ColumnSet{0, 1, 2}));
                for (auto& c: env.sql("SELECT store_id, snapshot_id, ctr_id FROM containers WHERE ctr_id IS NOT NULL")) {
                    auto part = read_all(*rel, Bindings{{0, c[0]}, {1, Value::identifier(c[1].to_display())}, {2, Value::identifier(c[2].to_display())}});
                    full.insert(full.end(), part.begin(), part.end());
                }
            }
            REQUIRE(full.size() > 50);
            for (auto& p: rel->access_patterns()) {
                auto cols = p.bound.indices();
                if (cols.empty()) continue;
                std::set<Row> tuples;
                for (std::size_t i = 0; i < full.size(); i += std::max<std::size_t>(1, full.size() / 20)) {
                    Row t;
                    for (auto c: cols) t.push_back(full[i][c]);
                    tuples.insert(t);
                }
                Row none;
                for (auto c: cols) none.push_back(rel->columns()[c].type == ValueType::identifier ? Value::identifier("{1|no-such-id}") : Value("nope"));
                tuples.insert(none);
                for (auto& t: tuples) {
                    Bindings bb;
                    for (std::size_t i = 0; i < cols.size(); i++) bb.bind(cols[i], t[i]);
                    Rows expected;
                    for (auto& r: full) {
                        bool ok = true;
                        for (std::size_t i = 0; i < cols.size(); i++) ok = ok && r[cols[i]] == t[i];
                        if (ok) expected.push_back(r);
                    }
                    std::string what;
                    for (std::size_t i = 0; i < cols.size(); i++) what += rel->columns()[cols[i]].name + "=" + t[i].to_display() + " ";
                    INFO(name << ": " << what);
                    CHECK(sorted(read_all(*rel, bb)) == sorted(expected));
                    compared++;
                }
            }
        }
    }
    CHECK(compared > 0);
}

TEST_CASE("node_relations.edges_walk_from_containers_to_fields", "[datascope][nodes]") {
    for (auto k: {fx::Kind::swmr_cow, fx::Kind::memory}) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Env env;
            env.open("s", b.path);
            auto last = store::to_text(b.store.committed.back().id);
            auto bb = store::to_text(fx::ctr_b());
            auto b_ctr = store::container_object_id(last, bb);
            auto down = "WITH RECURSIVE w(kind, id, depth) AS (SELECT 'container', " + q(b_ctr) + ", 0 UNION ALL "
                        "SELECT e.child_kind, e.child_id, w.depth + 1 FROM w JOIN edges e ON e.store_id = 's' AND e.parent_kind = w.kind AND e.parent_id = w.id) ";
            auto where = " WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND ctr_id = " + q(bb);
            CHECK(env.count(down + "SELECT count(*) FROM w WHERE kind = 'node'") == env.count("SELECT count(*) FROM nodes" + where));
            CHECK(env.count(down + "SELECT count(*) FROM w WHERE kind = 'packed_struct'") == env.count("SELECT count(*) FROM packed_structs" + where));
            // Every field but the slot rows (those are the packed structs).
            CHECK(env.count(down + "SELECT count(*) FROM w WHERE kind = 'field'") ==
                  env.count("SELECT count(*) FROM block_fields" + where + " AND kind <> 'slot'"));
            // Each object of the walk has a label by a point lookup.
            CHECK(env.count(down + "SELECT count(*) FROM w JOIN objects o ON o.store_id = 's' AND o.kind = w.kind AND o.id = w.id") ==
                  env.count(down + "SELECT count(*) FROM w"));

            // Up from a leaf's last field to the store.
            auto leaf = env.one("SELECT block_id FROM nodes" + where + " AND is_leaf = 1 LIMIT 1").to_display();
            auto seq = env.count("SELECT max(seq) FROM block_fields WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND block_id = " + q(leaf));
            // Node-level object ids use the block UID on the memory store, the block id elsewhere.
            auto key = k == fx::Kind::memory
                ? env.one("SELECT block_uid FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND block_id = " + q(leaf)).to_display()
                : leaf;
            auto field = store::field_object_id(last, key, seq);
            auto up = env.sql("WITH RECURSIVE u(kind, id, n) AS (SELECT 'field', " + q(field) + ", 0 UNION ALL "
                              "SELECT e.parent_kind, e.parent_id, u.n + 1 FROM u JOIN edges e ON e.store_id = 's' AND e.child_kind = u.kind AND e.child_id = u.id) "
                              "SELECT kind, id FROM u ORDER BY n");
            REQUIRE(up.size() > 4);
            CHECK(up.back() == Row{Value("store"), Value("s")});
            std::vector<std::string> kinds;
            for (auto& r: up)
                if (kinds.empty() || kinds.back() != r[0].to_display()) kinds.push_back(r[0].to_display());
            CHECK(kinds.front() == "field");
            CHECK(std::find(kinds.begin(), kinds.end(), "packed_struct") != kinds.end());
            CHECK(std::find(kinds.begin(), kinds.end(), "container") != kinds.end());
        }
    }
}

TEST_CASE("node_relations.copy_on_write_sharing", "[datascope][nodes]") {
    for (auto k: fx::all_kinds()) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Env env;
            env.open("s", b.path);
            // A root snapshot shares nothing.
            CHECK(env.count("SELECT count(*) FROM nodes n JOIN snapshots s ON s.store_id = 's' AND s.snapshot_id = n.snapshot_id "
                            "WHERE n.store_id = 's' AND s.parent_id IS NULL AND n.shared <> 0") == 0);
            // shared = 1 exactly when the parent snapshot has the block.
            CHECK(env.count("SELECT count(*) FROM nodes n JOIN snapshots s ON s.store_id = 's' AND s.snapshot_id = n.snapshot_id "
                            "WHERE n.store_id = 's' AND s.parent_id IS NOT NULL AND n.shared <> EXISTS (SELECT 1 FROM nodes p WHERE p.store_id = 's' "
                            "AND p.snapshot_id = s.parent_id AND p.block_id = n.block_id)") == 0);
            if (k == fx::Kind::lmdb) continue;
            // A container a commit did not touch is the parent's tree: every node shared.
            // Memory store: s3 adds c to s2, so b is s2's. SWMR: the commit on feature
            // that grows c to 300 changes a and c, so b is the parent's.
            std::string snp_id;
            for (auto& c: b.store.committed) {
                bool pick = k == fx::Kind::memory ? c.branch == "master" && c.sizes.count(fx::ctr_c())
                                                  : c.branch == "feature" && c.sizes.count(fx::ctr_c()) && c.sizes.at(fx::ctr_c()) == 300;
                if (pick) snp_id = store::to_text(c.id);
            }
            REQUIRE(!snp_id.empty());
            auto bb = store::to_text(fx::ctr_b());
            auto where = " WHERE store_id = 's' AND snapshot_id = " + q(snp_id) + " AND ctr_id = " + q(bb);
            CHECK(env.count("SELECT count(*) FROM nodes" + where) > 0);
            CHECK(env.count("SELECT count(*) FROM nodes" + where + " AND shared = 1") == env.count("SELECT count(*) FROM nodes" + where));
            CHECK(env.count("SELECT count(*) FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(snp_id) + " AND ctr_id = " +
                            q(store::to_text(fx::ctr_c())) + " AND shared = 0") > 0);
            // The example query: the blocks two snapshots share.
            auto parent = env.one("SELECT parent_id FROM snapshots WHERE store_id = 's' AND snapshot_id = " + q(snp_id)).to_display();
            CHECK(env.count("SELECT count(*) FROM nodes x JOIN nodes y ON y.store_id = 's' AND y.snapshot_id = " + q(parent) +
                            " AND y.block_id = x.block_id WHERE x.store_id = 's' AND x.snapshot_id = " + q(snp_id)) ==
                  env.count("SELECT count(*) FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(snp_id) + " AND shared = 1"));
        }
    }
}

TEST_CASE("node_relations.dump_block", "[datascope][nodes]") {
    using namespace memoria::datascope;
    TempDir dir;
    auto mem = build(fx::Kind::memory, dir);
    Session s;
    s.open_store("m", mem.path.string());
    auto last = store::to_text(mem.store.committed.back().id);
    auto rows = s.db().run("SELECT block_id, ctr_id FROM nodes WHERE store_id = 'm' AND snapshot_id = " + q(last) + " AND is_leaf = 1 LIMIT 1")[0].rows;
    REQUIRE(rows.size() == 1);
    auto block = rows[0][0].to_display();
    auto d = s.dump_block("m", block, last);
    CHECK(d.snapshot_id == last);
    CHECK(d.ctr_id == rows[0][1].to_display());
    CHECK(d.text.find("LEAF") != std::string::npos);
    CHECK(d.text == s.db().run("SELECT text FROM node_dump WHERE store_id = 'm' AND snapshot_id = " + q(last) + " AND block_id = " + q(block))[0].rows[0][0].to_display());
    auto any = s.dump_block("m", block);   // the first snapshot that has it
    CHECK(any.block_id == block);
    CHECK_THROWS(s.dump_block("m", "{1|no-such-block}"));
    CHECK_THROWS(s.dump_block("x", block));

    McpServer server(s);
    JsonDoc doc;
    auto call = [&](const std::string& args) {
        auto r = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"dump_block","arguments":)" + args + "}}");
        REQUIRE(r);
        auto parsed = parse_json(*r);
        REQUIRE(parsed);
        doc = std::move(*parsed);
        auto res = *doc.root().get("result");
        return std::pair{std::string(*res.get("content")->at(0)->get("text")->as_str()), *res.get("isError")->as_bool()};
    };
    auto [text, err] = call(R"({"store":"m","block_id":")" + block + R"(","snapshot_id":")" + last + R"("})");
    CHECK_FALSE(err);
    CHECK(text == "block " + block + " (uid " + d.block_uid + ") in snapshot " + last + ", container " + d.ctr_id + "\n" + d.text);
    auto [missing, missing_err] = call(R"({"store":"m","block_id":"{1|nope}"})");
    CHECK(missing_err);
    CHECK(missing.find("has no node") != std::string::npos);
}

TEST_CASE("node_relations.reading_them_leaves_the_files_unchanged", "[datascope][nodes]") {
    for (auto k: fx::all_kinds()) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            auto before = hash_dir(dir.path());
            {
                Env env;
                env.open("s", b.path);
                CHECK(env.count("SELECT count(*) FROM nodes WHERE shared IS NOT NULL") > 0);
                CHECK(env.count("SELECT count(*) FROM packed_structs") > 0);
                CHECK(env.count("SELECT count(*) FROM containers c JOIN node_dump n ON n.store_id = c.store_id AND n.snapshot_id = c.snapshot_id "
                                "AND n.ctr_id = c.ctr_id WHERE c.store_id = 's'") > 0);
                CHECK(env.count("SELECT count(*) FROM containers c JOIN block_fields f ON f.store_id = c.store_id AND f.snapshot_id = c.snapshot_id "
                                "AND f.ctr_id = c.ctr_id WHERE c.store_id = 's'") > 0);
            }
            CHECK(hash_dir(dir.path()) == before);
        }
    }
}

TEST_CASE("node_relations.block_uids_by_store_kind", "[datascope][nodes]") {
    for (auto k: fx::all_kinds()) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Env env;
            env.open("s", b.path);
            CHECK(env.count("SELECT count(*) FROM nodes WHERE store_id = 's' AND block_uid IS NULL") == 0);
            // One version of a block per snapshot: the UID names one node of it.
            CHECK(env.count("SELECT count(*) FROM (SELECT snapshot_id, block_uid FROM nodes WHERE store_id = 's' "
                            "GROUP BY snapshot_id, block_uid HAVING count(*) > 1)") == 0);
            auto shared_uids = env.count("SELECT count(*) FROM (SELECT block_uid FROM nodes WHERE store_id = 's' "
                                         "GROUP BY block_uid HAVING count(DISTINCT block_id) > 1)");
            auto shared_ids = env.count("SELECT count(*) FROM (SELECT block_id FROM nodes WHERE store_id = 's' "
                                        "GROUP BY block_id HAVING count(DISTINCT block_uid) > 1)");
            CHECK(shared_ids == 0);
            if (is_swmr(k)) {
                // Copy-on-write copies the header: a block's versions share the UID.
                CHECK(shared_uids > 0);
            }
            else {
                // Memory store: a new UID for every version; LMDB: the UID is the id.
                CHECK(shared_uids == 0);
            }
            if (k == fx::Kind::lmdb) CHECK(env.count("SELECT count(*) FROM nodes WHERE store_id = 's' AND block_uid <> block_id") == 0);
            if (k != fx::Kind::lmdb)
                CHECK(env.count("SELECT count(*) FROM nodes n JOIN blocks b ON b.store_id = 's' AND b.snapshot_id = n.snapshot_id "
                                "AND b.block_id = n.block_id WHERE n.store_id = 's' AND b.block_uid IS NOT n.block_uid") == 0);

            // A point lookup by UID finds the node, in one snapshot and in all.
            auto last = store::to_text(b.store.committed.back().id);
            for (auto& r: env.sql("SELECT block_id, block_uid FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last))) {
                auto uid = r[1].to_display();
                CHECK(env.sql("SELECT block_id FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND block_uid = " + q(uid)) ==
                      Rows{{r[0]}});
                CHECK(env.count("SELECT count(*) FROM nodes WHERE store_id = 's' AND block_uid = " + q(uid)) ==
                      env.count("SELECT count(*) FROM nodes WHERE block_uid = " + q(uid)));
            }
            auto uid = env.one("SELECT block_uid FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last) + " LIMIT 1").to_display();
            CHECK(env.plan("SELECT * FROM nodes WHERE store_id = 's' AND snapshot_id = " + q(last) + " AND block_uid = " + q(uid))
                      .find("14:block_uid=") != std::string::npos);
        }
    }
}

namespace {

// The rows of a query without the columns that hold the session's block ids.
Rows strip(Rows rows, std::initializer_list<std::size_t> cols) {
    for (auto& r: rows)
        for (auto c: cols) r[c] = Value();
    return rows;
}

}

TEST_CASE("node_relations.memory_dumps_are_the_same_in_every_load", "[datascope][nodes]") {
    TempDir dir;
    auto b = build(fx::Kind::memory, dir);
    auto before = hash_dir(dir.path());
    // Two loads of the file: the block ids (addresses) differ, the UIDs do not.
    Env one, two;
    one.open("s", b.path);
    two.open("s", b.path);
    auto ids = [](Env& e) { std::set<std::string> out; for (auto& r: e.sql("SELECT block_id FROM nodes")) out.insert(r[0].to_display()); return out; };
    auto uids = [](Env& e) { std::set<std::string> out; for (auto& r: e.sql("SELECT block_uid FROM nodes")) out.insert(r[0].to_display()); return out; };
    auto i1 = ids(one), i2 = ids(two);
    std::vector<std::string> common;
    std::set_intersection(i1.begin(), i1.end(), i2.begin(), i2.end(), std::back_inserter(common));
    CHECK(common.empty());
    CHECK(uids(one) == uids(two));
    CHECK(uids(one).size() == i1.size());

    // The same nodes, fields and dumps by UID in both loads.
    const std::string cols = "SELECT snapshot_id, ctr_id, block_id, block_uid, level, is_leaf, is_root, block_size, shared, child_idx FROM nodes ";
    CHECK(sorted(strip(one.sql(cols + "WHERE store_id = 's'"), {2})) == sorted(strip(two.sql(cols + "WHERE store_id = 's'"), {2})));
    std::size_t checked = 0;
    for (auto& r: one.sql("SELECT snapshot_id, block_uid FROM nodes WHERE store_id = 's'")) {
        auto where = " WHERE store_id = 's' AND snapshot_id = " + q(r[0].to_display()) + " AND block_uid = " + q(r[1].to_display());
        INFO(where);
        auto d1 = one.one("SELECT text FROM node_dump" + where), d2 = two.one("SELECT text FROM node_dump" + where);
        CHECK(d1 == d2);
        const std::string f = "SELECT seq, parent_seq, path, kind, name, type, idx, value, text, slot FROM block_fields" + where + " ORDER BY seq";
        CHECK(one.sql(f) == two.sql(f));
        checked++;
    }
    CHECK(checked > 20);

    // Object ids of the node levels are the same too, so edges walk the same graph.
    const std::string walk =
        "WITH RECURSIVE w(kind, id) AS (SELECT 'store', 's' UNION ALL SELECT e.child_kind, e.child_id FROM w JOIN edges e "
        "ON e.store_id = 's' AND e.parent_kind = w.kind AND e.parent_id = w.id) SELECT kind, id FROM w WHERE kind IN ('node', 'packed_struct')";
    CHECK(sorted(one.sql(walk)) == sorted(two.sql(walk)));

    // dump_block by UID in a third session, after the other two.
    {
        datascope::Session s;
        s.open_store("m", b.path.string());
        auto r = one.sql("SELECT snapshot_id, block_uid, block_id FROM nodes WHERE store_id = 's' AND is_leaf = 1 LIMIT 1");
        REQUIRE(r.size() == 1);
        auto d = s.dump_block("m", r[0][1].to_display(), r[0][0].to_display());
        CHECK(d.block_uid == r[0][1].to_display());
        CHECK(d.block_id != r[0][2].to_display());
        CHECK(d.text == one.one("SELECT text FROM node_dump WHERE store_id = 's' AND snapshot_id = " + q(r[0][0].to_display()) +
                                " AND block_uid = " + q(r[0][1].to_display())).to_display());
        CHECK(d.text.find(" REFERENCES ") == std::string::npos);
        CHECK(s.dump_block("m", r[0][1].to_display()).block_uid == d.block_uid);
        // The form the dump prints ids in, without COW<...>.
        auto uid = r[0][1].to_display();
        REQUIRE(uid.starts_with("COW<"));
        CHECK(s.dump_block("m", uid.substr(4, uid.size() - 5), r[0][0].to_display()).text == d.text);
    }
    CHECK(hash_dir(dir.path()) == before);
}
