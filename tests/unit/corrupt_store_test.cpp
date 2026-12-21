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

// Datascope over a store with a corrupt node. Container code asserts its
// invariants with MEMORIA_ASSERT, which terminates the process by default. The
// tree check validates every node before it reads it (load-time validation,
// docs/error-model.md), so a corrupt node is a checks row with the validation
// error; the introspection layer still reads inside an AssertionScope, as a
// fallback for what validation does not cover. The process, the other
// containers and the MCP server must go on.
//
// The store: an SWMR (Cow) file with a Multimap<BigInt, UTinyInt> and a
// Set<Varchar>, one snapshot. The test copies it and, in the copy, drops the last
// key of a branch node of the Multimap below its root (the tree has three
// levels), with N children: the key buffer
// (PackedDataTypeOptBuffer) gets its bitmap and its array one entry shorter.
// The buffer's check() passes, but the bitmap's runs still hold all N
// symbols. Without validation the tree check read the key of the last child
// and failed "ASSERT FAILURE: pos < size" in PkdSSRLESeqSO::do_access(), the
// assertion of the Multimap failure that f65b27397 fixed; before the scope
// existed this terminated datascope. Validation now reports the bitmap:
// "PkdSSRLESeq: the runs hold N symbols, the size is N - 1".
//
// An inspection validates each block it loads (docs/store-spec.md ST5, review
// Q-R20): the containers' code gets CORRUPT_DATA for the corrupt node, the node
// relations (InspectRawReads) show it as it is. The node is not the root: a
// container whose root is corrupt does not open, and shows as a containers row
// with the error.

#include <memoria/introspect/sqlite.hpp>
#include <memoria/introspect/store/relations.hpp>
#include <memoria/introspect/store/registry.hpp>

#include <memoria/datascope/mcp.hpp>
#include <memoria/datascope/session.hpp>

#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/core/packed/tools/packed_allocator.hpp>
#include <memoria/core/tools/assert.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::introspect;

namespace fs = std::filesystem;

namespace {

using Row = std::vector<Value>;
using Rows = std::vector<Row>;
using MapT = Multimap<BigInt, UTinyInt>;
using SetT = Set<Varchar>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;

class TempDir {
    fs::path path_;
public:
    TempDir() {
        std::random_device rd;
        path_ = fs::temp_directory_path() / ("memoria-corrupt-" + std::to_string(rd()) + std::to_string(::getpid()));
        fs::create_directories(path_);
    }
    ~TempDir() noexcept {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    fs::path operator/(const std::string& name) const { return path_ / name; }
};

CtrID fixed_id(std::uint64_t k) {
    UID256 id(0x0bad000000000000ull + k, 0x0bad000000000000ull + k, 0x0bad000000000000ull + k, 0x0bad000000000000ull + k);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

CtrID map_id() { return fixed_id(1); }
CtrID set_id() { return fixed_id(2); }

std::string text(const CtrID& id) { return id.to_u8().to_std_string(); }
std::string q(const std::string& s) { return "'" + s + "'"; }

constexpr std::int64_t MapKeys = 60000;

// One committed snapshot: the Multimap (MapKeys keys, 1 to 7 values each) and
// the Set (300 entries).
void build_store(const fs::path& path) {
    store::init_memoria();
    auto st = create_swmr_store(path.string(), SWMRParams(32));
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), map_id());
        for (std::int64_t k = 0; k < MapKeys; k++) {
            std::vector<std::uint8_t> values(static_cast<std::size_t>(k % 7 + 1), static_cast<std::uint8_t>(k));
            map->upsert(k, Span<const std::uint8_t>(values.data(), values.size()));
        }
        auto set = create(snp, SetT(), set_id());
        for (int c = 0; c < 300; c++) set->upsert("entry " + std::to_string(c));
        snp.set_transient(false);
    }));
    st->close();
}

struct Env {
    store::RegistryPtr reg = std::make_shared<store::Registry>();
    Catalog catalog = store::make_store_catalog(reg);
    sqlite::Database db{catalog};

    Rows sql(const std::string& query) {
        INFO(query);
        auto r = db.run(query);
        REQUIRE(r.size() == 1);
        return r[0].rows;
    }
};

std::string str(const Value& v) {
    auto t = v.as_text();
    return t ? std::string(*t) : std::string();
}

// The node to corrupt: a branch node of the Multimap below its root, its file position, size, and the offset of its key buffer.
struct Target {
    std::string snapshot_id;
    std::string block_id;
    std::int64_t file_pos;
    std::int64_t buffer_offset;
    std::int64_t block_size;
};

Target find_target(const fs::path& path) {
    Env env;
    env.reg->open("s", path.string());
    auto rows = env.sql(
        "SELECT n.snapshot_id, n.block_id, b.file_pos, p.offset, n.block_size FROM nodes n "
        "JOIN blocks b ON b.store_id = n.store_id AND b.snapshot_id = n.snapshot_id AND b.block_id = n.block_id "
        "JOIN packed_structs p ON p.store_id = n.store_id AND p.snapshot_id = n.snapshot_id AND p.block_id = n.block_id "
        "WHERE n.store_id = 's' AND n.ctr_id = " + q(text(map_id())) + " AND n.is_root = 0 AND n.is_leaf = 0 "
        "AND p.struct_type LIKE 'PackedDataTypeOptBuffer%' ORDER BY n.block_id");
    // The first such node; close() leaves the store clean by a system
    // snapshot of its own, which shares it.
    REQUIRE(rows.size() >= 1);
    for (const auto& row: rows) {
        if (str(row[1]) == str(rows[0][1])) REQUIRE(*row[2].as_integer() == *rows[0][2].as_integer());
    }
    return Target{str(rows[0][0]), str(rows[0][1]), *rows[0][2].as_integer(), *rows[0][3].as_integer(), *rows[0][4].as_integer()};
}

// Lowers by `delta`, in the file, the size of the key buffer's bitmap: the first
// field of the Metadata (element 0) of the PkdSSRLESeq that is element 0
// (BITMAP) of the PackedDataTypeOptBuffer's allocator.
// Returns the bitmap's size before (the root's children).
std::uint64_t corrupt(const fs::path& path, const Target& t, std::uint64_t delta) {
    std::vector<std::uint8_t> block(static_cast<std::size_t>(t.block_size));
    {
        std::ifstream in(path, std::ios::binary);
        in.seekg(t.file_pos);
        in.read(reinterpret_cast<char*>(block.data()), static_cast<std::streamsize>(block.size()));
        REQUIRE(in.gcount() == static_cast<std::streamsize>(block.size()));
    }
    auto* buffer = reinterpret_cast<PackedAllocator*>(block.data() + t.buffer_offset);
    auto* bitmap = buffer->template get<PackedAllocator>(0);
    auto* size = bitmap->template get<std::uint64_t>(0);
    REQUIRE(*size > delta);
    const std::uint64_t children = *size;
    *size -= delta;
    auto* array = buffer->template get<PackedAllocator>(1);
    auto* array_size = array->template get<std::uint32_t>(0);
    REQUIRE(*array_size > delta);
    *array_size -= static_cast<std::uint32_t>(delta);
    // Sealed over the damage (a writer's bug, past S3 of docs/merkle-design.md):
    // the validation behind the seal finds it.
    reinterpret_cast<ProfileBlockType<CowProfile>*>(block.data())->seal_block(block.size());
    std::fstream out(path, std::ios::binary | std::ios::in | std::ios::out);
    out.seekp(t.file_pos);
    out.write(reinterpret_cast<const char*>(block.data()), static_cast<std::streamsize>(block.size()));
    REQUIRE(out.good());
    return children;
}

}

namespace {

// The clean store and its corrupt copy, built once for all test cases.
struct Stores {
    TempDir dir;
    fs::path clean = dir / "clean.mma";
    fs::path corrupt = dir / "corrupt.mma";
    Target target;
    std::uint64_t children{};

    Stores() {
        build_store(clean);
        target = find_target(clean);
        fs::copy_file(clean, corrupt);
        children = ::corrupt(corrupt, target, 1);
    }

    // The validation's message for the shortened bitmap.
    std::string finding() const {
        return "PkdSSRLESeq: the runs hold " + std::to_string(children) + " symbols, the size is " +
               std::to_string(children - 1);
    }
};

const Stores& stores() {
    static Stores s;
    return s;
}

bool contains(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }

}

TEST_CASE("checks over a corrupt node reports the validation failure and goes on", "[corrupt]") {
    auto& s = stores();
    Env env;
    env.reg->open("c", s.corrupt.string());
    env.reg->open("ok", s.clean.string());
    REQUIRE(!assertions_throw());

    // The whole-store check, then the Multimap alone: each time the node and the
    // validation error (once per snapshot that has the node: close() leaves the
    // store clean by a system snapshot of its own, and the inserts may have
    // checkpointed).
    for (auto where: {std::string("store_id = 'c'"),
                      "store_id = 'c' AND snapshot_id = " + q(s.target.snapshot_id) + " AND ctr_id = " + q(text(map_id()))}) {
        auto rows = env.sql("SELECT ctr_id, severity, message FROM checks WHERE " + where);
        INFO(where);
        std::string all;
        for (auto& r: rows) all += str(r[0]) + " | " + str(r[2]) + "\n";
        INFO(all);
        // The store-wide check walks the snapshots' blocks too and stops at
        // the node (its scope a snapshot or the store); the Multimap's own
        // check reports it.
        REQUIRE(rows.size() >= 1);
        const bool map_only = where != "store_id = 'c'";
        bool found = false;
        for (auto& row: rows) {
            CHECK(str(row[1]) == "ERROR");
            if (map_only) CHECK(str(row[0]) == text(map_id()));
            auto msg = str(row[2]);
            if (contains(msg, "is corrupt") && contains(msg, "PackedDataTypeOptBuffer: the bitmap") &&
                contains(msg, s.finding())) {
                found = true;
            }
            // The Multimap's own check gets the node through its parent's
            // reference, which holds the seal of the node before the damage:
            // E1 refuses it first (docs/merkle-design.md, review MR-1). The
            // store-wide walk loads it by its ID and reports the validation.
            if (map_only && contains(msg, "is corrupt") && contains(msg, "is not the block its parent sealed")) {
                found = true;
            }
        }
        CHECK(found);
    }
    // The mode is back to terminating outside the relations.
    CHECK(!assertions_throw());

    // The Set in the same snapshot and the clean store check clean.
    CHECK(env.sql("SELECT * FROM checks WHERE store_id = 'c' AND snapshot_id = " + q(s.target.snapshot_id) +
                  " AND ctr_id = " + q(text(set_id()))).empty());
    CHECK(env.sql("SELECT * FROM checks WHERE store_id = 'ok'").empty());

    // Both containers and their nodes still read.
    auto ctrs = env.sql("SELECT ctr_id, size, error FROM containers WHERE store_id = 'c' AND snapshot_id = " +
                        q(s.target.snapshot_id) + " AND system_kind IS NULL ORDER BY ctr_id");
    REQUIRE(ctrs.size() == 2);
    CHECK(str(ctrs[0][0]) == text(map_id()));
    CHECK(*ctrs[0][1].as_integer() == MapKeys);
    CHECK(ctrs[0][2].is_null());
    CHECK(*ctrs[1][1].as_integer() == 300);
    CHECK(ctrs[1][2].is_null());
    auto nodes = env.sql("SELECT count(*), count(error) FROM nodes WHERE store_id = 'c' AND snapshot_id = " +
                         q(s.target.snapshot_id) + " AND ctr_id = " + q(text(set_id())));
    CHECK(*nodes[0][0].as_integer() > 1);
    CHECK(*nodes[0][1].as_integer() == 0);
}

TEST_CASE("node relations read the corrupt node", "[corrupt]") {
    auto& s = stores();
    Env env;
    env.reg->open("c", s.corrupt.string());
    auto snp = q(s.target.snapshot_id);
    auto blk = q(s.target.block_id);

    auto node = env.sql("SELECT level, is_leaf, error, validation FROM nodes WHERE store_id = 'c' AND snapshot_id = " + snp +
                        " AND block_id = " + blk);
    REQUIRE(node.size() == 1);
    CHECK(*node[0][0].as_integer() == 1);
    CHECK(node[0][2].is_null());
    CHECK(contains(str(node[0][3]), s.finding()));

    // The slot of the key buffer carries the same finding; the other slots pass.
    auto slots = env.sql("SELECT struct_type, validation FROM packed_structs WHERE store_id = 'c' AND snapshot_id = " + snp +
                         " AND block_id = " + blk + " ORDER BY slot");
    REQUIRE(!slots.empty());
    size_t invalid = 0;
    for (auto& row: slots) {
        if (!row[1].is_null()) {
            invalid++;
            CHECK(contains(str(row[0]), "PackedDataTypeOptBuffer"));
            CHECK(contains(str(row[1]), s.finding()));
        }
    }
    CHECK(invalid == 1);

    // The clean nodes of the Set validate.
    auto set_nodes = env.sql("SELECT count(*), count(validation) FROM nodes WHERE store_id = 'c' AND snapshot_id = " + snp +
                             " AND ctr_id = " + q(text(set_id())));
    CHECK(*set_nodes[0][0].as_integer() > 1);
    CHECK(*set_nodes[0][1].as_integer() == 0);

    // The node's fields are not decoded: a node that fails its validation
    // may send the decoding outside the block (Q-R20: a crash); the dump and
    // the fields have the validation error.
    auto dump = env.sql("SELECT text, error FROM node_dump WHERE store_id = 'c' AND snapshot_id = " + snp +
                        " AND block_id = " + blk);
    REQUIRE(dump.size() == 1);
    CHECK(contains(str(dump[0][1]), s.finding()));

    auto fields = env.sql("SELECT count(*), count(error) FROM block_fields WHERE store_id = 'c' AND snapshot_id = " + snp +
                          " AND block_id = " + blk);
    CHECK(*fields[0][0].as_integer() == 1);
    CHECK(*fields[0][1].as_integer() == 1);

    // All the children are listed and read.
    auto children = env.sql("SELECT count(*), count(error) FROM nodes WHERE store_id = 'c' AND snapshot_id = " + snp +
                            " AND parent_block_id = " + blk);
    CHECK(*children[0][0].as_integer() == static_cast<std::int64_t>(s.children));
    CHECK(*children[0][1].as_integer() == 0);
}

TEST_CASE("the MCP server answers after a check found a corrupt node", "[corrupt]") {
    auto& s = stores();
    datascope::Session session;
    datascope::McpServer server(session);
    auto call = [&](int id, const std::string& tool, const std::string& args) {
        auto r = server.handle(R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                               R"(,"method":"tools/call","params":{"name":")" + tool + R"(","arguments":)" + args + "}}");
        REQUIRE(r);
        return *r;
    };

    auto opened = call(1, "open_store", R"({"name":"c","path":")" + s.corrupt.string() + R"("})");
    CHECK(contains(opened, R"("isError":false)"));

    auto check = call(2, "check", R"({"store":"c"})");
    INFO(check);
    CHECK(contains(check, R"("id":2)"));
    CHECK(contains(check, R"("isError":false)"));
    CHECK(contains(check, s.finding()));
    CHECK(!contains(check, R"(\"count\":0)"));

    auto ping = server.handle(R"({"jsonrpc":"2.0","id":3,"method":"ping"})");
    REQUIRE(ping);
    CHECK(*ping == R"({"jsonrpc":"2.0","id":3,"result":{}})");

    auto query = call(4, "query", R"({"sql":"SELECT size FROM containers WHERE store_id = 'c' AND ctr_id = ')" +
                                  text(set_id()) + R"('"})");
    INFO(query);
    CHECK(contains(query, R"(\"rows\":[[300])"));
    CHECK(!assertions_throw());
}
