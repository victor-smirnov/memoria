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

// The block-level relations of Datascope (docs/datascope-design.md, step 5) over the
// fixture stores: blocks against traverse() and the containers, block_map against
// blocks, the allocation map against the blocks and the store's system areas, the
// allocation pool, the block counters, raw bytes against block headers, access
// pattern equivalence, and the files unchanged.

#include "store_fixture.hpp"

#include <memoria/introspect/sqlite.hpp>
#include <memoria/introspect/store/relations.hpp>

#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/core/tools/sha256.hpp>

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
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
        path_ = fs::temp_directory_path() / ("memoria-blocks-" + std::to_string(rd()) + std::to_string(::getpid()));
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

Sha256::Digest hash_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    Sha256 sha;
    std::vector<char> buf(1 << 20);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        sha.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(buf.data()), static_cast<std::size_t>(in.gcount())));
    }
    return sha.finish();
}

std::string file_name(fx::Kind k) {
    switch (k) {
        case fx::Kind::swmr_cow: return "cow.mma";
        case fx::Kind::swmr_cowlite: return "cowlite.mma";
        case fx::Kind::lmdb: return "store.lmdb";
        case fx::Kind::memory: return "store.mms";
    }
    return "store";
}

bool is_swmr(fx::Kind k) { return k == fx::Kind::swmr_cow || k == fx::Kind::swmr_cowlite; }

std::string q(const std::string& s) { return "'" + s + "'"; }

std::int64_t I(const Value& v) {
    auto i = v.as_integer();
    REQUIRE(i);
    return *i;
}

std::string T(const Value& v) { return v.to_display(); }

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

    std::vector<std::string> snapshots(const std::string& store = "s") {
        std::vector<std::string> out;
        for (auto& r: sql("SELECT snapshot_id FROM snapshots WHERE store_id = " + q(store) + " ORDER BY sequence_id")) out.push_back(T(r[0]));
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

struct Built {
    fx::Kind kind;
    fs::path path;
};

Built build(fx::Kind k, const TempDir& dir) {
    auto path = dir / file_name(k);
    fx::build(k, path.string());
    return Built{k, path};
}

SharedPtr<ISWMRStore<CoreApiProfile>> open_inspect(fx::Kind k, const fs::path& path) {
    return k == fx::Kind::swmr_cow ? open_swmr_store(path.string(), SWMRParams().inspect())
                                   : open_lite_swmr_store(path.string(), SWMRParams().inspect());
}

// traverse() as a block graph: the children of every block, the blocks each
// snapshot reports, and the counters traverse() passes.
struct Traversed : SWMRStoreGraphVisitor<CoreApiProfile> {
    std::map<std::string, std::vector<std::string>> children;
    std::map<std::string, std::uint64_t> counters;
    std::vector<std::string> stack;

    void start_graph() override {}
    void end_graph() override {}
    void start_snapshot(const SnapshotID&, const SequenceID&) override {}
    void end_snapshot() override {}
    void start_ctr(CtrPtrT, bool, CtrType) override {}
    void end_ctr() override {}

    void start_block(BlockPtrT block, bool updated, uint64_t counter) override {
        auto id = block->block_id().to_u8().to_std_string();
        if (!stack.empty() && !updated) children[stack.back()].push_back(id);
        if (!stack.empty() && updated) {
            // A shared child: the parent was expanded once, here.
            auto& c = children[stack.back()];
            if (std::find(c.begin(), c.end(), id) == c.end()) c.push_back(id);
        }
        children.try_emplace(id);
        counters[id] = counter;
        stack.push_back(updated ? std::string() : id);
    }
    void end_block() override { stack.pop_back(); }

    std::set<std::string> closure(const std::vector<std::string>& roots) const {
        std::set<std::string> out;
        std::vector<std::string> todo = roots;
        while (!todo.empty()) {
            auto id = todo.back();
            todo.pop_back();
            if (!out.insert(id).second) continue;
            if (auto it = children.find(id); it != children.end())
                for (auto& c: it->second) todo.push_back(c);
        }
        return out;
    }
};

// A set of basic blocks as sorted disjoint [begin, end) intervals.
using Extents = std::map<std::int64_t, std::int64_t>;

Extents merged(std::vector<std::pair<std::int64_t, std::int64_t>> v) {
    std::sort(v.begin(), v.end());
    Extents out;
    std::int64_t b = -1, e = -1;
    for (auto& [x, y]: v) {
        if (b < 0) { b = x; e = y; continue; }
        if (x <= e) e = std::max(e, y);
        else { out[b] = e; b = x; e = y; }
    }
    if (b >= 0) out[b] = e;
    return out;
}

bool covered(const Extents& ex, std::int64_t b, std::int64_t e) {
    auto it = ex.upper_bound(b);
    if (it == ex.begin()) return false;
    --it;
    return it->first <= b && e <= it->second;
}

bool overlaps(const Extents& ex, std::int64_t b, std::int64_t e) {
    auto it = ex.lower_bound(e);
    if (it == ex.begin()) return false;
    --it;
    return it->second > b;
}

std::uint64_t le(const introspect::Bytes& b, std::size_t off, std::size_t n) {
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < n; i++) v |= std::uint64_t{b[off + i]} << (8 * i);
    return v;
}

// The bytes of a raw_bytes range, the rows joined.
introspect::Bytes raw(Env& env, const std::string& store, std::int64_t pos, std::int64_t len) {
    introspect::Bytes out;
    for (auto& r: env.sql("SELECT bytes, error FROM raw_bytes WHERE store_id = " + q(store) + " AND file_pos = " + std::to_string(pos) +
                          " AND length = " + std::to_string(len) + " ORDER BY offset")) {
        REQUIRE(r[1].is_null());
        auto* b = r[0].if_bytes();
        REQUIRE(b);
        out.insert(out.end(), b->begin(), b->end());
    }
    return out;
}

const std::vector<std::string> block_relations = {"blocks", "block_map", "allocation_map", "allocation_pool", "block_counters", "raw_bytes"};

}


TEST_CASE("block_relations.blocks_equal_traverse_and_containers", "[datascope][blocks]") {
    for (auto k: {fx::Kind::swmr_cow, fx::Kind::swmr_cowlite}) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Traversed tr;
            std::map<std::string, std::uint64_t> refs;
            {
                auto s = open_inspect(k, b.path);
                REQUIRE(s->has_block_counters());
                s->traverse(tr);
                for (auto& [id, n]: tr.counters) refs[id] = n;
                s->close();
            }

            Env env;
            env.open("s", b.path);
            auto file_size = static_cast<std::int64_t>(fs::file_size(b.path));
            CHECK(env.one("SELECT count(*) FROM blocks WHERE error IS NOT NULL").as_integer() == 0);

            std::set<std::string> all;
            auto snapshot_list = env.snapshots();
            std::set<std::string> history(snapshot_list.begin(), snapshot_list.end());
            for (auto& snp: env.snapshots()) {
                INFO("snapshot " << snp);
                auto rows = env.sql("SELECT block_id, file_pos, alloc_level, size, refcount, header_snapshot_id FROM blocks "
                                    "WHERE store_id = 's' AND snapshot_id = " + q(snp));
                std::set<std::string> ids;
                for (auto& r: rows) {
                    CHECK(ids.insert(T(r[0])).second);   // each block once
                    auto pos = I(r[1]), level = I(r[2]), size = I(r[3]);
                    CHECK(pos % 4096 == 0);
                    CHECK(pos >= 8192);
                    CHECK(pos + (4096 << level) <= file_size);
                    CHECK(size > 0);
                    CHECK(size <= (4096 << level));
                    CHECK(static_cast<std::uint64_t>(I(r[4])) == refs.at(T(r[0])));
                    CHECK(history.count(T(r[5])) == 1);
                }

                // The blocks reachable from the snapshot's container roots in traverse()'s graph.
                std::vector<std::string> roots;
                for (auto& r: env.sql("SELECT root_block_id FROM containers WHERE store_id = 's' AND snapshot_id = " + q(snp))) roots.push_back(T(r[0]));
                CHECK(ids == tr.closure(roots));
                all.insert(ids.begin(), ids.end());

                // Each container's blocks are its nodes; the root is one of them.
                for (auto& c: env.sql("SELECT ctr_id, branch_nodes + leaf_nodes, bytes, root_block_id, type_hash FROM containers "
                                      "WHERE store_id = 's' AND snapshot_id = " + q(snp))) {
                    INFO("container " << T(c[0]));
                    auto n = env.sql("SELECT count(*), sum(size), sum(block_id = " + q(T(c[3])) + "), sum(ctr_type_hash <> " + q(T(c[4])) +
                                     ") FROM blocks WHERE store_id = 's' AND snapshot_id = " + q(snp) + " AND ctr_id = " + q(T(c[0])));
                    CHECK(n[0][0] == c[1]);
                    CHECK(n[0][1] == c[2]);
                    CHECK(n[0][2] == Value(1));
                    CHECK(n[0][3] == Value(0));
                }
            }
            std::set<std::string> traversed;
            for (auto& [id, n]: refs) traversed.insert(id);
            CHECK(all == traversed);

            // Header snapshots: a block was written by its snapshot or an ancestor.
            CHECK(env.one("WITH RECURSIVE anc(snp, id) AS (SELECT snapshot_id, snapshot_id FROM snapshots WHERE store_id = 's' "
                          "UNION ALL SELECT anc.snp, s.parent_id FROM anc JOIN snapshots s ON s.store_id = 's' AND s.snapshot_id = anc.id "
                          "WHERE s.parent_id IS NOT NULL) "
                          "SELECT count(*) FROM blocks b WHERE b.store_id = 's' AND NOT EXISTS "
                          "(SELECT 1 FROM anc WHERE anc.snp = b.snapshot_id AND anc.id = b.header_snapshot_id)").as_integer() == 0);

            // block_counters: exactly the traversed blocks, with traverse()'s counters.
            std::map<std::string, std::uint64_t> counters;
            for (auto& r: env.sql("SELECT block_id, refcount FROM block_counters WHERE store_id = 's'"))
                counters[T(r[0])] = static_cast<std::uint64_t>(I(r[1]));
            CHECK(counters == refs);
            CHECK(env.one("SELECT count(*) FROM blocks b JOIN block_counters c ON c.store_id = b.store_id AND c.block_id = b.block_id "
                          "WHERE b.refcount <> c.refcount").as_integer() == 0);

            // A block shared by n snapshots and referenced by no parent: its counter counts
            // the snapshots it is a root of, at least.
            CHECK(env.one("SELECT count(*) FROM (SELECT block_id, count(*) AS n, max(refcount) AS r FROM blocks WHERE store_id = 's' "
                          "GROUP BY block_id) WHERE r < 1").as_integer() == 0);
        }
    }
}

TEST_CASE("block_relations.block_map_agrees_with_blocks", "[datascope][blocks]") {
    TempDir dir;
    auto cow = build(fx::Kind::swmr_cow, dir);
    auto lite = build(fx::Kind::swmr_cowlite, dir);
    Env env;
    env.open("c", cow.path);
    env.open("l", lite.path);

    CHECK(env.one("SELECT count(*) FROM block_map WHERE store_id = 'l'").as_integer() == 0);
    CHECK(env.one("SELECT count(*) FROM block_map WHERE error IS NOT NULL").as_integer() == 0);
    for (auto& snp: env.snapshots("c")) {
        INFO("snapshot " << snp);
        auto map = env.sql("SELECT block_id, file_pos, alloc_level FROM block_map WHERE store_id = 'c' AND snapshot_id = " + q(snp));
        REQUIRE(!map.empty());
        // Every block of the snapshot is in its map at the same place, but the block
        // map's own blocks: their ids hold their positions.
        CHECK(env.one("SELECT count(*) FROM blocks b LEFT JOIN block_map m ON m.store_id = 'c' AND m.snapshot_id = b.snapshot_id "
                      "AND m.block_id = b.block_id WHERE b.store_id = 'c' AND b.snapshot_id = " + q(snp) +
                      " AND b.system_kind IS NOT 'blockmap' AND (b.file_pos IS NOT m.file_pos OR b.alloc_level IS NOT m.alloc_level)").as_integer() == 0);
        CHECK(env.one("SELECT count(*) FROM blocks b JOIN block_map m ON m.store_id = 'c' AND m.snapshot_id = b.snapshot_id "
                      "AND m.block_id = b.block_id WHERE b.store_id = 'c' AND b.snapshot_id = " + q(snp) +
                      " AND b.system_kind = 'blockmap'").as_integer() == 0);
    }
    // The writer carries one block map forward across branches, so a snapshot's map
    // also holds blocks of snapshots committed before it on other branches. Every
    // entry is a block of some snapshot, at the place blocks gives for it.
    CHECK(env.one("SELECT count(*) FROM block_map m WHERE m.store_id = 'c' AND NOT EXISTS (SELECT 1 FROM blocks b WHERE b.store_id = 'c' "
                  "AND b.block_id = m.block_id AND b.file_pos = m.file_pos AND b.alloc_level = m.alloc_level)").as_integer() == 0);
    CHECK(env.one("SELECT count(*) FROM block_map m WHERE m.store_id = 'c' AND NOT EXISTS (SELECT 1 FROM blocks b WHERE b.store_id = 'c' "
                  "AND b.snapshot_id = m.snapshot_id AND b.block_id = m.block_id)").as_integer() > 0);
}

TEST_CASE("block_relations.allocation_map_runs_partition_the_file", "[datascope][blocks]") {
    for (auto k: {fx::Kind::swmr_cow, fx::Kind::swmr_cowlite}) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Env env;
            env.open("s", b.path);
            auto blocks_in_file = static_cast<std::int64_t>(fs::file_size(b.path)) / 4096;
            CHECK(env.one("SELECT count(*) FROM allocation_map WHERE error IS NOT NULL").as_integer() == 0);

            for (auto& snp: env.snapshots()) {
                INFO("snapshot " << snp);
                std::vector<std::vector<std::pair<std::int64_t, bool>>> unit_status(9);   // per level: unit start, allocated
                for (std::int64_t level = 0; level < 9; level++) {
                    INFO("level " << level);
                    auto runs = env.sql("SELECT position, size, status FROM allocation_map WHERE store_id = 's' AND snapshot_id = " + q(snp) +
                                        " AND level = " + std::to_string(level));
                    REQUIRE(!runs.empty());
                    // Sorted, contiguous from 0, alternating, covering the whole file.
                    std::int64_t pos = 0;
                    std::string prev;
                    for (auto& r: runs) {
                        CHECK(I(r[0]) == pos);
                        CHECK(I(r[1]) > 0);
                        CHECK(T(r[2]) != prev);
                        if (I(r[1]) < blocks_in_file) CHECK((I(r[0]) % (std::int64_t{1} << level)) == 0);
                        prev = T(r[2]);
                        pos += I(r[1]);
                    }
                    CHECK(pos == blocks_in_file);
                }
                // Level L is the OR of level 0 over each unit of 2^L blocks.
                Extents alloc0;
                std::vector<std::pair<std::int64_t, std::int64_t>> v;
                for (auto& r: env.sql("SELECT position, position + size FROM allocation_map WHERE store_id = 's' AND snapshot_id = " + q(snp) +
                                      " AND level = 0 AND status = 'allocated'"))
                    v.emplace_back(I(r[0]), I(r[1]));
                alloc0 = merged(v);
                for (std::int64_t level = 1; level < 9; level++)
                    for (auto& r: env.sql("SELECT position, position + size, status FROM allocation_map WHERE store_id = 's' AND snapshot_id = " + q(snp) +
                                          " AND level = " + std::to_string(level))) {
                        auto unit = std::int64_t{1} << level;
                        for (auto u = I(r[0]); u < I(r[1]); u += unit)
                            CHECK(overlaps(alloc0, u, std::min(u + unit, I(r[1]))) == (T(r[2]) == "allocated"));
                    }

                // Every block of the snapshot lies in an allocated run of its map.
                for (auto& r: env.sql("SELECT file_pos / 4096, alloc_level FROM blocks WHERE store_id = 's' AND snapshot_id = " + q(snp)))
                    CHECK(covered(alloc0, I(r[0]), I(r[0]) + (std::int64_t{1} << I(r[1]))));

                // The pool: allocated in the map, used by no block of the snapshot.
                Extents blocks;
                v.clear();
                for (auto& r: env.sql("SELECT file_pos / 4096, alloc_level FROM blocks WHERE store_id = 's' AND snapshot_id = " + q(snp)))
                    v.emplace_back(I(r[0]), I(r[0]) + (std::int64_t{1} << I(r[1])));
                blocks = merged(v);
                for (auto& r: env.sql("SELECT position, size, level, error FROM allocation_pool WHERE store_id = 's' AND snapshot_id = " + q(snp))) {
                    REQUIRE(r[3].is_null());
                    CHECK(I(r[1]) % (std::int64_t{1} << I(r[2])) == 0);
                    CHECK(covered(alloc0, I(r[0]), I(r[0]) + I(r[1])));
                    CHECK_FALSE(overlaps(blocks, I(r[0]), I(r[0]) + I(r[1])));
                }
            }
            CHECK(*env.one("SELECT count(*) FROM allocation_pool").as_integer() > 0);
        }
    }
}

// The store's own check (SWMRStoreBase::do_check_allocations) as a query: the last
// snapshot's map has allocated exactly the blocks of every snapshot, every
// snapshot's superblock, the two header blocks, the counters area of the current
// header and the last snapshot's pool.
TEST_CASE("block_relations.allocated_space_is_blocks_superblocks_counters_and_pool", "[datascope][blocks]") {
    for (auto k: {fx::Kind::swmr_cow, fx::Kind::swmr_cowlite}) {
        DYNAMIC_SECTION(fx::kind_name(k)) {
            TempDir dir;
            auto b = build(k, dir);
            Env env;
            env.open("s", b.path);
            auto last = env.snapshots().back();

            std::vector<std::pair<std::int64_t, std::int64_t>> used{{0, 2}};
            for (auto& r: env.sql("SELECT DISTINCT file_pos / 4096, alloc_level FROM blocks WHERE store_id = 's'"))
                used.emplace_back(I(r[0]), I(r[0]) + (std::int64_t{1} << I(r[1])));
            for (auto& r: env.sql("SELECT superblock_pos / 4096 FROM snapshots WHERE store_id = 's'")) used.emplace_back(I(r[0]), I(r[0]) + 1);
            auto cnt = env.sql("SELECT counters_pos / 4096, counters_blocks FROM superblocks WHERE store_id = 's' AND role = 'header' "
                               "ORDER BY cp_sequence_id DESC LIMIT 1");
            REQUIRE(cnt.size() == 1);
            if (I(cnt[0][1]) > 0) used.emplace_back(I(cnt[0][0]), I(cnt[0][0]) + I(cnt[0][1]));
            for (auto& r: env.sql("SELECT position, position + size FROM allocation_pool WHERE store_id = 's' AND snapshot_id = " + q(last)))
                used.emplace_back(I(r[0]), I(r[1]));

            std::vector<std::pair<std::int64_t, std::int64_t>> alloc;
            for (auto& r: env.sql("SELECT position, position + size FROM allocation_map WHERE store_id = 's' AND snapshot_id = " + q(last) +
                                  " AND level = 0 AND status = 'allocated'"))
                alloc.emplace_back(I(r[0]), I(r[1]));
            CHECK(merged(used) == merged(alloc));

            // The writer takes the unused space into the pool: the pool and the free
            // runs together are what no block, superblock or counter uses.
            auto unused = I(env.one("SELECT (SELECT coalesce(sum(size), 0) FROM allocation_map WHERE store_id = 's' AND snapshot_id = " + q(last) +
                                    " AND level = 0 AND status = 'free') + (SELECT sum(size) FROM allocation_pool WHERE store_id = 's' AND snapshot_id = " +
                                    q(last) + ")"));
            std::int64_t in_use = 0;
            for (auto& [x, y]: merged(used)) in_use += y - x;
            std::int64_t pool = 0;
            for (auto& r: env.sql("SELECT size FROM allocation_pool WHERE store_id = 's' AND snapshot_id = " + q(last))) pool += I(r[0]);
            CHECK(unused > 0);
            CHECK(in_use - pool + unused == static_cast<std::int64_t>(fs::file_size(b.path)) / 4096);
        }
    }
}

TEST_CASE("block_relations.raw_bytes_reproduce_headers", "[datascope][blocks]") {
    TempDir dir;
    auto cow = build(fx::Kind::swmr_cow, dir);
    auto lite = build(fx::Kind::swmr_cowlite, dir);
    auto mem = build(fx::Kind::memory, dir);
    auto lmdb = build(fx::Kind::lmdb, dir);
    Env env;
    env.open("c", cow.path);
    env.open("l", lite.path);
    env.open("m", mem.path);
    env.open("d", lmdb.path);

    for (std::string st: {"c", "l"}) {
        INFO("store " << st);
        auto snp = env.snapshots(st).back();
        auto rows = env.sql("SELECT file_pos, size, ctr_type_hash, block_type_hash FROM blocks WHERE store_id = " + q(st) +
                            " AND snapshot_id = " + q(snp));
        REQUIRE(rows.size() > 10);
        for (std::size_t i = 0; i < rows.size(); i += 7) {
            auto bytes = raw(env, st, I(rows[i][0]), 24);
            REQUIRE(bytes.size() == 24);
            CHECK(static_cast<std::int64_t>(le(bytes, 0, 4)) == I(rows[i][1]));
            CHECK(std::to_string(le(bytes, 8, 8)) == T(rows[i][2]));
            CHECK(std::to_string(le(bytes, 16, 8)) == T(rows[i][3]));
        }

        // The superblock's description, 16 bytes a row.
        auto desc = env.one("SELECT description FROM superblocks WHERE store_id = " + q(st) + " AND file_pos = 0");
        auto sb = raw(env, st, 0, 4096);
        REQUIRE(sb.size() == 4096);
        auto text = T(desc);
        CHECK(std::search(sb.begin(), sb.end(), text.begin(), text.end()) != sb.end());
        auto r = env.sql("SELECT offset, length(bytes), hex, ascii FROM raw_bytes WHERE store_id = " + q(st) + " AND file_pos = 4096 AND length = 40 ORDER BY offset");
        REQUIRE(r.size() == 3);
        CHECK(r[0][0] == Value(0));
        CHECK(r[2][0] == Value(32));
        CHECK(r[2][1] == Value(8));
        CHECK(T(r[0][2]).size() == 16 * 3 - 1);
        CHECK(T(r[0][3]).size() == 16);
    }

    // Other kinds: the file itself.
    auto m = raw(env, "m", 0, 16);
    CHECK(std::string(m.begin(), m.begin() + 7) == "MEMORIA");
    // The LMDB meta page's magic follows the page header: 16 bytes in LMDB
    // 0.9, 24 in 1.0.
    auto d = raw(env, "d", 16, 12);
    REQUIRE(d.size() == 12);
    CHECK((le(d, 0, 4) == 0xBEEFC0DEull || le(d, 8, 4) == 0xBEEFC0DEull));

    // Bounds: a range past the end gives the bytes up to the end and an error row.
    auto size = static_cast<std::int64_t>(fs::file_size(cow.path));
    auto tail = env.sql("SELECT offset, error FROM raw_bytes WHERE store_id = 'c' AND file_pos = " + std::to_string(size - 20) + " AND length = 40");
    REQUIRE(tail.size() == 3);
    CHECK(tail[1][0] == Value(16));
    CHECK(tail[2][0].is_null());
    CHECK(T(tail[2][1]).find("past the end") != std::string::npos);
    auto past = env.sql("SELECT offset, error FROM raw_bytes WHERE store_id = 'c' AND file_pos = " + std::to_string(size + 1) + " AND length = 1");
    REQUIRE(past.size() == 1);
    CHECK(past[0][0].is_null());
    CHECK(!past[0][1].is_null());
    CHECK(env.sql("SELECT error FROM raw_bytes WHERE store_id = 'c' AND file_pos = 0 AND length = 100000000")[0][0].to_display().find("limit") != std::string::npos);
    // Without file_pos and length bound there is no plan.
    CHECK_THROWS(env.db.run("SELECT count(*) FROM raw_bytes"));
    CHECK_THROWS(env.db.run("SELECT count(*) FROM raw_bytes WHERE file_pos = 0"));
    // Every store at once.
    CHECK(env.one("SELECT count(DISTINCT store_id) FROM raw_bytes WHERE file_pos = 0 AND length = 16").as_integer() == 4);
}

TEST_CASE("block_relations.memory_store_blocks", "[datascope][blocks]") {
    TempDir dir;
    auto mem = build(fx::Kind::memory, dir);
    auto lmdb = build(fx::Kind::lmdb, dir);
    Env env;
    env.open("m", mem.path);
    env.open("d", lmdb.path);

    CHECK(env.one("SELECT count(*) FROM blocks WHERE error IS NOT NULL").as_integer() == 0);
    CHECK(env.one("SELECT count(*) FROM blocks WHERE file_pos IS NOT NULL OR alloc_level IS NOT NULL").as_integer() == 0);
    CHECK(env.one("SELECT count(*) FROM blocks WHERE refcount IS NULL OR refcount < 1").as_integer() == 0);
    // LMDB and the memory store have none of the SWMR structures.
    for (auto& rel: {"block_map", "allocation_map", "allocation_pool", "block_counters"})
        CHECK(env.one(std::string("SELECT count(*) FROM ") + rel).as_integer() == 0);
    CHECK(env.one("SELECT count(*) FROM blocks WHERE store_id = 'd'").as_integer() == 0);

    auto snapshots = env.snapshots("m");
    REQUIRE(snapshots.size() == 6);
    std::set<std::string> history(snapshots.begin(), snapshots.end());
    for (auto& snp: snapshots) {
        INFO("snapshot " << snp);
        auto rows = env.sql("SELECT block_id, ctr_id, system_kind, size, header_snapshot_id FROM blocks WHERE store_id = 'm' AND snapshot_id = " + q(snp));
        std::set<std::string> ids;
        std::size_t root_map = 0;
        for (auto& r: rows) {
            CHECK(ids.insert(T(r[0])).second);
            CHECK(I(r[3]) > 0);
            CHECK(history.count(T(r[4])) == 1);
            if (r[1].is_null()) {
                CHECK(r[2] == Value("directory"));
                root_map++;
            }
        }
        CHECK(root_map >= 1);
        for (auto& c: env.sql("SELECT ctr_id, branch_nodes + leaf_nodes, bytes, root_block_id FROM containers WHERE store_id = 'm' AND snapshot_id = " + q(snp))) {
            INFO("container " << T(c[0]));
            auto n = env.sql("SELECT count(*), sum(size), sum(block_id = " + q(T(c[3])) + ") FROM blocks WHERE store_id = 'm' AND snapshot_id = " +
                             q(snp) + " AND ctr_id = " + q(T(c[0])));
            CHECK(n[0][0] == c[1]);
            CHECK(n[0][1] == c[2]);
            CHECK(n[0][2] == Value(1));
        }
    }
    // Snapshots share blocks: the copy-on-write tree.
    CHECK(*env.one("SELECT count(*) FROM (SELECT block_id FROM blocks WHERE store_id = 'm' GROUP BY block_id HAVING count(*) > 1)").as_integer() > 0);
    // A child snapshot's new blocks: written by it.
    for (auto& r: env.sql("SELECT snapshot_id, parent_id FROM snapshots WHERE store_id = 'm' AND parent_id IS NOT NULL")) {
        auto fresh = env.one("SELECT count(*) FROM blocks b WHERE b.store_id = 'm' AND b.snapshot_id = " + q(T(r[0])) +
                             " AND NOT EXISTS (SELECT 1 FROM blocks p WHERE p.store_id = 'm' AND p.snapshot_id = " + q(T(r[1])) +
                             " AND p.block_id = b.block_id) AND b.header_snapshot_id <> b.snapshot_id");
        CHECK(fresh.as_integer() == 0);
    }
}

TEST_CASE("block_relations.bound_reads_equal_filtered_scans", "[datascope][blocks]") {
    TempDir dir;
    auto cow = build(fx::Kind::swmr_cow, dir);
    auto lite = build(fx::Kind::swmr_cowlite, dir);
    auto mem = build(fx::Kind::memory, dir);
    Env env;
    env.open("c", cow.path);
    env.open("l", lite.path);
    env.open("m", mem.path);

    for (auto& name: block_relations) {
        if (name == "raw_bytes") continue;
        auto rel = env.catalog.get(name);
        REQUIRE(rel);
        DYNAMIC_SECTION(name) {
            std::size_t compared = 0;
            auto full = read_all(*rel, {});
            REQUIRE((name == "block_map" || !full.empty()));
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
                for (auto c: cols) {
                    auto t = rel->columns()[c].type;
                    none.push_back(t == ValueType::integer ? Value(-12345) : t == ValueType::identifier ? Value::identifier("{1|no-such-id}") : Value("nope"));
                }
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
                    CHECK(sorted(read_all(*rel, bb)) == sorted(expected));
                    compared++;
                }
            }
            CHECK(compared > 3);
        }
    }

    // raw_bytes: the store-free pattern filtered on store_id is the store pattern.
    auto rawrel = env.catalog.get("raw_bytes");
    auto all = read_all(*rawrel, Bindings{{1, Value(4000)}, {2, Value(200)}});
    for (std::string st: {"c", "l", "m"}) {
        Rows expected;
        for (auto& r: all)
            if (r[0] == Value(st)) expected.push_back(r);
        REQUIRE(!expected.empty());
        CHECK(read_all(*rawrel, Bindings{{0, Value(st)}, {1, Value(4000)}, {2, Value(200)}}) == expected);
    }
}

TEST_CASE("block_relations.reading_everything_leaves_the_files_unchanged", "[datascope][blocks]") {
    TempDir dir;
    std::vector<Built> built;
    for (auto k: fx::all_kinds()) built.push_back(build(k, dir));
    std::map<std::string, Sha256::Digest> before;
    for (auto& b: built) before[b.path.string()] = hash_file(b.path);
    {
        Env env;
        for (auto& b: built) env.open(std::string(fx::kind_name(b.kind)).substr(0, 3) + std::to_string(static_cast<int>(b.kind)), b.path);
        std::size_t rows = 0;
        for (auto& name: block_relations) {
            if (name == "raw_bytes") continue;
            rows += read_all(*env.catalog.get(name), {}).size();
        }
        CHECK(rows > 1000);
        // Point lookups build the snapshot indexes.
        for (auto& r: env.sql("SELECT store_id, snapshot_id, block_id FROM blocks WHERE block_id IS NOT NULL LIMIT 50"))
            env.sql("SELECT count(*) FROM blocks WHERE store_id = " + q(T(r[0])) + " AND snapshot_id = " + q(T(r[1])) + " AND block_id = " + q(T(r[2])));
        // Every byte of every file.
        for (auto& b: built) {
            auto size = static_cast<std::int64_t>(fs::file_size(b.path));
            for (std::int64_t pos = 0; pos < size; pos += 16 << 20)
                env.sql("SELECT count(*), sum(length(bytes)) FROM raw_bytes WHERE file_pos = " + std::to_string(pos) + " AND length = " + std::to_string(16 << 20));
        }
    }
    for (auto& b: built) CHECK(hash_file(b.path) == before[b.path.string()]);
}
