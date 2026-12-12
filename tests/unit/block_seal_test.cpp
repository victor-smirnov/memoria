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

// Block seals, stage 1 of docs/merkle-design.md: S1 (a seal is the hash of
// the block's canonical bytes), S2 (every node an SWMR store writes is sealed),
// S3 (a node whose bytes do not hash to its seal is CORRUPT_DATA when read).

#include <memoria/introspect/sqlite.hpp>
#include <memoria/introspect/store/relations.hpp>
#include <memoria/introspect/store/registry.hpp>

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/store/memory_cow/common/image_seal.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/tools/block_hash.hpp>
#include <memoria/profiles/common/metadata.hpp>
#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::introspect;

namespace fs = std::filesystem;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;

class TempDir {
    fs::path path_;
public:
    TempDir() {
        std::random_device rd;
        path_ = fs::temp_directory_path() / ("memoria-seal-" + std::to_string(rd()) + std::to_string(::getpid()));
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

CtrID map_id() {
    UID256 id(0x05ea100000000001ull, 0x05ea100000000001ull, 0x05ea100000000001ull, 0x05ea100000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

constexpr int64_t ENTRIES = 20000;

enum class Kind { COW, COW_LITE };

SharedPtr<ISWMRStore<CoreApiProfile>> open_kind(Kind kind, const fs::path& path) {
    return kind == Kind::COW ? open_swmr_store(path.string()) : open_lite_swmr_store(path.string());
}

void build_store(Kind kind, const fs::path& path) {
    store::init_memoria();
    auto st = kind == Kind::COW ? create_swmr_store(path.string(), SWMRParams(32))
                                : create_lite_swmr_store(path.string(), SWMRParams(32));
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), map_id());
        for (int64_t k = 0; k < ENTRIES; k++) {
            map->upsert_key(k, k);
        }
        snp.set_transient(false);
    }));
    st->close();
}

std::vector<uint8_t> read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write_at(const fs::path& path, uint64_t pos, const uint8_t* data, size_t size) {
    std::fstream out(path, std::ios::binary | std::ios::in | std::ios::out);
    out.seekp(static_cast<std::streamoff>(pos));
    out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    REQUIRE(out.good());
}

std::string str(const Value& v) {
    auto t = v.as_text();
    return t ? std::string(*t) : std::string();
}

// A leaf of the Map in the head: its file position and size.
std::pair<uint64_t, uint64_t> a_leaf(const fs::path& path) {
    auto reg = std::make_shared<store::Registry>();
    Catalog catalog = store::make_store_catalog(reg);
    sqlite::Database db{catalog};
    reg->open("s", path.string());
    auto r = db.run(
        "SELECT b.file_pos, n.block_size FROM nodes n "
        "JOIN blocks b ON b.store_id = n.store_id AND b.snapshot_id = n.snapshot_id AND b.block_id = n.block_id "
        "WHERE n.store_id = 's' AND n.ctr_id = '" + map_id().to_u8().to_std_string() + "' AND n.is_leaf = 1 "
        "ORDER BY b.file_pos");
    REQUIRE(r.size() == 1);
    REQUIRE(r[0].rows.size() > 2);
    auto& row = r[0].rows[1];
    return {static_cast<uint64_t>(*row[0].as_integer()), static_cast<uint64_t>(*row[1].as_integer())};
}

// The scan of the Map and the store's check: the error or the findings.
std::string read_all(Kind kind, const fs::path& path) {
    std::string out;
    try {
        auto st = open_kind(kind, path);
        {
            auto snp = st->open();
            auto map = find<MapT>(snp, map_id());
            auto ii = map->first_entry();
            while (is_valid_chunk(ii)) {
                ii = ii->next_chunk();
            }
        }
        st->check([&](CheckSeverity, const U8String& msg) { out += msg.to_std_string() + "\n"; });
        st->close();
    }
    catch (const ErrorException& ex) {
        out += to_string(ex.error());
    }
    return out;
}

bool contains(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }

template <typename Profile>
size_t check_every_node_sealed(const std::vector<uint8_t>& image) {
    using BlockType = ProfileBlockType<Profile>;
    size_t nodes = 0;
    for (uint64_t pos = 8192; pos + 4096 <= image.size(); pos += 4096) {
        const auto* block = reinterpret_cast<const BlockType*>(image.data() + pos);
        const uint64_t size = block->memory_block_size();
        if (size < 4096 || size % 4096 != 0 || pos + size > image.size() || (size & (size - 1)) != 0) {
            continue;
        }
        if (!validate_loaded_block<Profile>(block, size, block->id())) {
            continue;   // not a node (data of another kind, a free block)
        }
        INFO("node at " << pos);
        CHECK(block->seal_matches(size));
        nodes++;
    }
    return nodes;
}

}

TEST_CASE("block_hash: XXH3-128, holes hashed as zeros", "[seal]") {
    // XXH3-128 of no bytes (the reference implementation's value).
    auto empty = block_hash(std::span<const uint8_t>());
    CHECK(empty.hi == 0x99aa06d3014798d8ull);
    CHECK(empty.lo == 0x6001c324468d497full);

    std::vector<uint8_t> bytes(4096);
    for (size_t c = 0; c < bytes.size(); c++) {
        bytes[c] = static_cast<uint8_t>(c * 131 + 7);
    }
    const HashHole holes[] = {{4, 4}, {48, 8}, {4000, 16}};
    auto with_holes = block_hash(bytes, holes);
    auto zeroed = bytes;
    for (auto& h: holes) {
        std::memset(zeroed.data() + h.offset, 0, h.size);
    }
    CHECK(with_holes == block_hash(zeroed));
    CHECK(with_holes != block_hash(bytes));

    // A hole's bytes do not change the hash; any other byte does.
    auto other = bytes;
    other[50] ^= 1;
    CHECK(block_hash(other, holes) == with_holes);
    other[51 + 8] ^= 1;
    CHECK(block_hash(other, holes) != with_holes);
}

TEST_CASE("S2: every node an SWMR store wrote is sealed", "[seal]") {
    for (Kind kind: {Kind::COW, Kind::COW_LITE}) {
        INFO("kind " << static_cast<int>(kind));
        TempDir dir;
        auto path = dir / "store.mma";
        build_store(kind, path);
        auto image = read_file(path);
        const size_t nodes = kind == Kind::COW ? check_every_node_sealed<CowProfile>(image)
                                               : check_every_node_sealed<CowLiteProfile>(image);
        CHECK(nodes > 20);
    }
}

TEST_CASE("S3: a node whose bytes do not hash to its seal is CORRUPT_DATA when read", "[seal]") {
    for (Kind kind: {Kind::COW, Kind::COW_LITE}) {
        INFO("kind " << static_cast<int>(kind));
        TempDir dir;
        auto clean = dir / "clean.mma";
        build_store(kind, clean);
        auto [pos, size] = a_leaf(clean);
        auto image = read_file(clean);
        const std::vector<uint8_t> leaf(image.begin() + static_cast<long>(pos), image.begin() + static_cast<long>(pos + size));
        {
            auto what = read_all(kind, clean);
            INFO(what);
            CHECK(what.empty());
        }

        // A byte of the header, of the node's header, of its data, its last.
        for (size_t at: {size_t{8}, size_t{200}, size_t{size / 2}, size_t{size - 1}}) {
            INFO("byte " << at);
            auto damaged = dir / "damaged.mma";
            fs::copy_file(clean, damaged, fs::copy_options::overwrite_existing);
            auto bytes = leaf;
            bytes[at] ^= 0x10;
            write_at(damaged, pos, bytes.data(), bytes.size());
            auto what = read_all(kind, damaged);
            INFO(what);
            CHECK(contains(what, "its seal is"));
        }

        // The run-time reference counter is not hashed: a changed one reads.
        {
            auto damaged = dir / "refs.mma";
            fs::copy_file(clean, damaged, fs::copy_options::overwrite_existing);
            auto bytes = leaf;
            if (kind == Kind::COW) {
                reinterpret_cast<ProfileBlockType<CowProfile>*>(bytes.data())->set_references(12345);
            }
            else {
                reinterpret_cast<ProfileBlockType<CowLiteProfile>*>(bytes.data())->set_references(12345);
            }
            CHECK(bytes != leaf);
            write_at(damaged, pos, bytes.data(), bytes.size());
            auto what = read_all(kind, damaged);
            INFO(what);
            CHECK_FALSE(contains(what, "its seal is"));
        }
    }
}

namespace {

struct ParentChild {
    uint64_t parent_pos, parent_size, child_pos, child_size;
};

// A leaf of the Map and its parent branch, in the head.
ParentChild a_leaf_and_parent(const fs::path& path) {
    auto reg = std::make_shared<store::Registry>();
    Catalog catalog = store::make_store_catalog(reg);
    sqlite::Database db{catalog};
    reg->open("s", path.string());
    auto r = db.run(
        "SELECT pb.file_pos, p.block_size, b.file_pos, n.block_size FROM nodes n "
        "JOIN blocks b ON b.store_id = n.store_id AND b.snapshot_id = n.snapshot_id AND b.block_id = n.block_id "
        "JOIN nodes p ON p.store_id = n.store_id AND p.snapshot_id = n.snapshot_id AND p.block_id = n.parent_block_id "
        "JOIN blocks pb ON pb.store_id = p.store_id AND pb.snapshot_id = p.snapshot_id AND pb.block_id = p.block_id "
        "WHERE n.store_id = 's' AND n.ctr_id = '" + map_id().to_u8().to_std_string() + "' AND n.is_leaf = 1 "
        "ORDER BY b.file_pos");
    REQUIRE(r.size() == 1);
    REQUIRE(r[0].rows.size() > 2);
    auto& row = r[0].rows[1];
    auto u = [](const Value& v) { return static_cast<uint64_t>(*v.as_integer()); };
    return {u(row[0]), u(row[1]), u(row[2]), u(row[3])};
}

// The parent's bytes with the child's reference hash set to `hash`, sealed
// again (the parent is intact; its reference names another block).
template <typename Profile>
std::vector<uint8_t> with_ref_hash(std::vector<uint8_t> parent, const std::vector<uint8_t>& child, const Hash128& hash) {
    using BlockType = ProfileBlockType<Profile>;
    using BlockID = ProfileBlockID<Profile>;
    const auto* c = reinterpret_cast<const BlockType*>(child.data());
    const BlockID id = c->id();
    const auto* idb = reinterpret_cast<const uint8_t*>(&id);
    // A reference is the ID and then the hash (ChildRef).
    auto it = std::search(parent.begin() + static_cast<long>(sizeof(BlockType)), parent.end(), idb, idb + sizeof(BlockID));
    REQUIRE(it != parent.end());
    std::memcpy(&*it + sizeof(BlockID), &hash, sizeof(hash));
    reinterpret_cast<BlockType*>(parent.data())->seal_block(parent.size());
    return parent;
}

template <typename Profile>
Hash128 seal_of(const std::vector<uint8_t>& block) {
    return reinterpret_cast<const ProfileBlockType<Profile>*>(block.data())->seal();
}

}

TEST_CASE("E1: a child that is not the block its parent's reference hashes is CORRUPT_DATA", "[seal]") {
    for (Kind kind: {Kind::COW, Kind::COW_LITE}) {
        INFO("kind " << static_cast<int>(kind));
        TempDir dir;
        auto clean = dir / "clean.mma";
        build_store(kind, clean);
        auto [ppos, psize, cpos, csize] = a_leaf_and_parent(clean);
        auto image = read_file(clean);
        const std::vector<uint8_t> parent(image.begin() + static_cast<long>(ppos), image.begin() + static_cast<long>(ppos + psize));
        const std::vector<uint8_t> child(image.begin() + static_cast<long>(cpos), image.begin() + static_cast<long>(cpos + csize));

        auto try_hash = [&](const Hash128& hash) {
            auto damaged = dir / "ref.mma";
            fs::copy_file(clean, damaged, fs::copy_options::overwrite_existing);
            auto bytes = kind == Kind::COW ? with_ref_hash<CowProfile>(parent, child, hash)
                                           : with_ref_hash<CowLiteProfile>(parent, child, hash);
            write_at(damaged, ppos, bytes.data(), bytes.size());
            return read_all(kind, damaged);
        };

        // The child's own seal in the reference: it reads.
        const Hash128 seal = kind == Kind::COW ? seal_of<CowProfile>(child) : seal_of<CowLiteProfile>(child);
        CHECK_FALSE(seal.is_zero());
        {
            auto what = try_hash(seal);
            INFO(what);
            CHECK(what.empty());
        }
        // Another hash: the child is not the block the parent sealed.
        {
            auto what = try_hash(Hash128{seal.lo ^ 1, seal.hi});
            INFO(what);
            CHECK(contains(what, "is not the block its parent sealed"));
        }
    }
}

// Stage 3 of docs/merkle-design.md: M1 fills the references' hashes at the
// commit (R2, R3); E1 then refuses a stale block.

namespace {

std::vector<uint8_t> bytes_at(const std::vector<uint8_t>& image, uint64_t pos, uint64_t size) {
    return std::vector<uint8_t>(image.begin() + static_cast<long>(pos), image.begin() + static_cast<long>(pos + size));
}

// The hash the parent's reference to the child holds (the ID, then the hash).
template <typename Profile>
Hash128 ref_hash(const std::vector<uint8_t>& parent, const std::vector<uint8_t>& child) {
    using BlockType = ProfileBlockType<Profile>;
    using BlockID = ProfileBlockID<Profile>;
    const BlockID id = reinterpret_cast<const BlockType*>(child.data())->id();
    const auto* idb = reinterpret_cast<const uint8_t*>(&id);
    auto it = std::search(parent.begin() + static_cast<long>(sizeof(BlockType)), parent.end(), idb, idb + sizeof(BlockID));
    REQUIRE(it != parent.end());
    Hash128 hash;
    std::memcpy(&hash, &*it + sizeof(BlockID), sizeof(hash));
    return hash;
}

// The Map's leaves (file position, size) in the head snapshot (head = 1) or
// in the others (head = 0).
std::vector<std::pair<uint64_t, uint64_t>> map_leaves(const fs::path& path, int head) {
    auto reg = std::make_shared<store::Registry>();
    Catalog catalog = store::make_store_catalog(reg);
    sqlite::Database db{catalog};
    reg->open("s", path.string());
    auto r = db.run(
        "SELECT DISTINCT b.file_pos, n.block_size FROM nodes n "
        "JOIN blocks b ON b.store_id = n.store_id AND b.snapshot_id = n.snapshot_id AND b.block_id = n.block_id "
        "JOIN snapshots s ON s.store_id = n.store_id AND s.snapshot_id = n.snapshot_id "
        "WHERE n.store_id = 's' AND n.ctr_id = '" + map_id().to_u8().to_std_string() + "' AND n.is_leaf = 1 "
        "AND s.is_head = " + std::to_string(head) + " ORDER BY b.file_pos");
    REQUIRE(r.size() == 1);
    std::vector<std::pair<uint64_t, uint64_t>> out;
    for (auto& row: r[0].rows) {
        out.emplace_back(static_cast<uint64_t>(*row[0].as_integer()), static_cast<uint64_t>(*row[1].as_integer()));
    }
    return out;
}

// The seal of the Map's root in the head.
Hash128 map_root_seal(Kind kind, const fs::path& path) {
    auto reg = std::make_shared<store::Registry>();
    Catalog catalog = store::make_store_catalog(reg);
    sqlite::Database db{catalog};
    reg->open("s", path.string());
    auto r = db.run(
        "SELECT DISTINCT b.file_pos, n.block_size FROM nodes n "
        "JOIN blocks b ON b.store_id = n.store_id AND b.snapshot_id = n.snapshot_id AND b.block_id = n.block_id "
        "JOIN snapshots s ON s.store_id = n.store_id AND s.snapshot_id = n.snapshot_id "
        "WHERE n.store_id = 's' AND n.ctr_id = '" + map_id().to_u8().to_std_string() + "' "
        "AND n.parent_block_id IS NULL AND s.is_head = 1");
    REQUIRE(r.size() == 1);
    REQUIRE(r[0].rows.size() == 1);
    auto& row = r[0].rows[0];
    auto image = read_file(path);
    auto root = bytes_at(image, static_cast<uint64_t>(*row[0].as_integer()), static_cast<uint64_t>(*row[1].as_integer()));
    return kind == Kind::COW ? seal_of<CowProfile>(root) : seal_of<CowLiteProfile>(root);
}

}

TEST_CASE("M1: after the commit a parent's reference holds its child's seal (R2, R3)", "[seal]") {
    for (Kind kind: {Kind::COW, Kind::COW_LITE}) {
        INFO("kind " << static_cast<int>(kind));
        TempDir dir;
        auto path = dir / "s.mma";
        build_store(kind, path);
        auto [ppos, psize, cpos, csize] = a_leaf_and_parent(path);
        auto image = read_file(path);
        auto parent = bytes_at(image, ppos, psize);
        auto child = bytes_at(image, cpos, csize);
        const Hash128 seal = kind == Kind::COW ? seal_of<CowProfile>(child) : seal_of<CowLiteProfile>(child);
        const Hash128 ref = kind == Kind::COW ? ref_hash<CowProfile>(parent, child) : ref_hash<CowLiteProfile>(parent, child);
        CHECK_FALSE(ref.is_zero());
        CHECK(ref == seal);
    }
}

TEST_CASE("E1: an older snapshot's block written in place of the head's is CORRUPT_DATA", "[seal]") {
    for (Kind kind: {Kind::COW, Kind::COW_LITE}) {
        INFO("kind " << static_cast<int>(kind));
        TempDir dir;
        auto path = dir / "s.mma";
        build_store(kind, path);
        {
            // Every value changes: every leaf of the head is new.
            auto st = open_kind(kind, path);
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = find<MapT>(snp, map_id());
                for (int64_t k = 0; k < ENTRIES; k++) {
                    map->upsert_key(k, k + 1);
                }
                snp.set_transient(false);
            }));
            st->close();
        }
        CHECK(read_all(kind, path).empty());

        auto head = map_leaves(path, 1);
        auto older = map_leaves(path, 0);
        REQUIRE(head.size() > 2);
        REQUIRE(older.size() > 2);
        auto image = read_file(path);
        // The older version of a leaf: sealed, whole, of this store.
        auto [opos, osize] = older[1];
        auto [hpos, hsize] = head[1];
        REQUIRE(opos != hpos);
        REQUIRE(osize == hsize);
        auto stale = bytes_at(image, opos, osize);
        write_at(path, hpos, stale.data(), stale.size());

        auto what = read_all(kind, path);
        INFO(what);
        CHECK(contains(what, "is not the block its parent sealed"));
    }
}

// A header's IDs and snapshot ID are hashed (open point 4 of the design):
// equal trees in two stores hash differently. In one store a container that
// a snapshot did not change keeps its root, and so its hash.
TEST_CASE("M1: an unchanged container keeps its root hash, a changed value changes it", "[seal]") {
    for (Kind kind: {Kind::COW, Kind::COW_LITE}) {
        INFO("kind " << static_cast<int>(kind));
        TempDir dir;
        auto path = dir / "s.mma";
        build_store(kind, path);
        const Hash128 before = map_root_seal(kind, path);
        CHECK_FALSE(before.is_zero());

        auto commit = [&](auto&& fn) {
            auto st = open_kind(kind, path);
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                fn(snp);
                snp.set_transient(false);
            }));
            st->close();
        };

        UID256 other(0x05ea100000000002ull, 0x05ea100000000002ull, 0x05ea100000000002ull, 0x05ea100000000002ull);
        other.set_type(UID256::Type::TYPE1);
        commit([&](auto& snp) {
            auto map = create(snp, MapT(), other);
            map->upsert_key(1, 1);
        });
        CHECK(map_root_seal(kind, path) == before);

        commit([&](auto& snp) {
            auto map = find<MapT>(snp, map_id());
            map->upsert_key(ENTRIES / 2, -1);
        });
        CHECK(map_root_seal(kind, path) != before);
        CHECK(read_all(kind, path).empty());
    }
}

// W1-W3 (docs/merkle-design.md 2.5): a store larger than the cache. The
// leaves the snapshot wrote back before its commit are not read by the
// commit: their seals were recorded when they were written.
TEST_CASE("W1: a commit does not read back the blocks evicted before it", "[seal]") {
    for (Kind kind: {Kind::COW, Kind::COW_LITE}) {
        INFO("kind " << static_cast<int>(kind));
        TempDir dir;
        auto path = dir / "s.mma";
        store::init_memoria();
        const SWMRParams params = SWMRParams(64).cache_size(1ull << 20);
        constexpr int64_t N = 200000;
        {
            auto st = kind == Kind::COW ? create_swmr_store(path.string(), params)
                                        : create_lite_swmr_store(path.string(), params);
            decltype(st->cache_stats().value()) before{};
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = create(snp, MapT(), map_id());
                for (int64_t k = 0; k < N; k++) {
                    map->upsert_key(k, k);
                }
                snp.set_transient(false);
                before = st->cache_stats().value();
                REQUIRE(before.write_backs > 300);   // most leaves left the cache
            }));
            auto after = st->cache_stats().value();
            const uint64_t reads = after.misses - before.misses;
            const uint64_t rereads = after.m2_rereads - before.m2_rereads;
            INFO("write-backs " << before.write_backs << ", commit's reads " << reads
                 << ", M2 " << rereads << ", M1 " << after.m1_sealed - before.m1_sealed);
            // Only branches written before their children are read again,
            // and the system trees' blocks the commit needs.
            CHECK(rereads < before.write_backs / 20);
            CHECK(reads <= rereads + 64);
            st->close();
        }
        // Every reference holds its child's seal: the reopened store reads
        // whole (E1 on every load) and checks clean.
        CHECK(read_all(kind, path).empty());
    }
}

TEST_CASE("W3: a rollback after write-backs leaves no records behind", "[seal]") {
    for (Kind kind: {Kind::COW, Kind::COW_LITE}) {
        INFO("kind " << static_cast<int>(kind));
        TempDir dir;
        auto path = dir / "s.mma";
        store::init_memoria();
        const SWMRParams params = SWMRParams(64).cache_size(1ull << 20);
        {
            auto st = kind == Kind::COW ? create_swmr_store(path.string(), params)
                                        : create_lite_swmr_store(path.string(), params);
            {
                (void)(st->write([&](auto& snp) {
                    auto map = create(snp, MapT(), map_id());
                    for (int64_t k = 0; k < 100000; k++) {
                        map->upsert_key(k, k);
                    }
                    snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
                }));
            }
            {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    auto map = create(snp, MapT(), map_id());
                    for (int64_t k = 0; k < 100000; k++) {
                        map->upsert_key(k, -k);
                    }
                    snp.set_transient(false);
                }));
            }
            st->close();
        }
        CHECK(read_all(kind, path).empty());
    }
}

// Review MR-1: a block first loaded with no reference to check it against
// (ctr_type_name_for() loads a root by its ID) is in the cache; a later load
// through its parent's reference hits it and must still be checked (E1).

namespace {

constexpr int64_t ROOT_MARK = 0x7A3B5EA1C0DE0001ll;

// A small Map, its root a leaf holding ROOT_MARK; the root is changed and
// sealed again (S3 holds, E1 does not).
void build_tampered_root(Kind kind, const fs::path& path) {
    store::init_memoria();
    {
        auto st = kind == Kind::COW ? create_swmr_store(path.string(), SWMRParams(32))
                                    : create_lite_swmr_store(path.string(), SWMRParams(32));
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = create(snp, MapT(), map_id());
            for (int64_t k = 0; k < 10; k++) {
                map->upsert_key(k, k == 5 ? ROOT_MARK : k);
            }
            snp.set_transient(false);
        }));
        st->close();
    }
    auto reg = std::make_shared<store::Registry>();
    Catalog catalog = store::make_store_catalog(reg);
    sqlite::Database db{catalog};
    reg->open("s", path.string());
    auto r = db.run(
        "SELECT DISTINCT b.file_pos, n.block_size FROM nodes n "
        "JOIN blocks b ON b.store_id = n.store_id AND b.snapshot_id = n.snapshot_id AND b.block_id = n.block_id "
        "WHERE n.store_id = 's' AND n.ctr_id = '" + map_id().to_u8().to_std_string() + "' "
        "AND n.parent_block_id IS NULL");
    REQUIRE(r.size() == 1);
    REQUIRE(r[0].rows.size() == 1);
    const auto pos = static_cast<uint64_t>(*r[0].rows[0][0].as_integer());
    const auto size = static_cast<uint64_t>(*r[0].rows[0][1].as_integer());
    reg.reset();
    auto root = bytes_at(read_file(path), pos, size);
    const auto* m = reinterpret_cast<const uint8_t*>(&ROOT_MARK);
    auto it = std::search(root.begin(), root.end(), m, m + sizeof(ROOT_MARK));
    REQUIRE(it != root.end());
    *it ^= 0x01;
    if (kind == Kind::COW) {
        reinterpret_cast<ProfileBlockType<CowProfile>*>(root.data())->seal_block(size);
    }
    else {
        reinterpret_cast<ProfileBlockType<CowLiteProfile>*>(root.data())->seal_block(size);
    }
    write_at(path, pos, root.data(), root.size());
}

std::string read_root(Kind kind, const fs::path& path, bool type_first) {
    try {
        auto st = open_kind(kind, path);
        auto snp = st->open();
        if (type_first) {
            CHECK(snp->ctr_type_name_for(map_id()));
        }
        auto map = find<MapT>(snp, map_id());
        auto ii = map->find(5);
        return ii->current_value() == ROOT_MARK ? "whole" : "changed";
    }
    catch (const ErrorException& ex) {
        return to_string(ex.error());
    }
}

}

TEST_CASE("E1: a block loaded first by its ID is checked when got through its parent", "[seal]") {
    for (Kind kind: {Kind::COW, Kind::COW_LITE}) {
        INFO("kind " << static_cast<int>(kind));
        TempDir dir;
        auto path = dir / "s.mma";
        build_tampered_root(kind, path);
        {
            auto what = read_root(kind, path, false);
            INFO(what);
            CHECK(contains(what, "is not the block its parent sealed"));
        }
        {
            auto what = read_root(kind, path, true);
            INFO(what);
            CHECK(contains(what, "is not the block its parent sealed"));
        }
    }
}

// Stage 4 (docs/merkle-design.md 2.6): the memory store seals its blocks in
// their image form at the commit; its image's load verifies S3 and E1.

namespace {

constexpr int64_t MEM_MARK = 0x5EA15EA1C0DEF00Dll;

// A memory store image: a Map whose entry k = MEM_ENTRIES / 2 has MEM_MARK.
constexpr int64_t MEM_ENTRIES = 20000;

void build_memory_image(const fs::path& path) {
    auto store = create_memory_store();
    value_or_throw(store->write([&](auto& snp) {
        auto map = create(snp, MapT(), map_id());
        for (int64_t k = 0; k < MEM_ENTRIES; k++) {
            map->upsert_key(k, k == MEM_ENTRIES / 2 ? MEM_MARK : k);
        }
        snp.set_as_master();
    }));
    store->store(U8String(path.string()));
}

std::string load_error(const fs::path& path) {
    try {
        auto store = load_memory_store(U8String(path.string()));
        auto snp = store->master();
        auto map = find<MapT>(snp, map_id());
        CHECK(map->find(MEM_ENTRIES / 2)->current_value() == MEM_MARK);
        return {};
    }
    catch (const ErrorException& ex) {
        return to_string(ex.error());
    }
}

// The image without its CRC trailer (an image of before the trailer is
// loaded unverified by CRC): the blocks' own checks are what is left.
std::vector<uint8_t> without_crc(std::vector<uint8_t> image) {
    REQUIRE(image.size() > 40);
    REQUIRE(image[7] == 4);
    image[7] = 3;
    image.resize(image.size() - 24);
    return image;
}

// The data of the block record holding `pos`: [offset, size).
std::pair<size_t, size_t> block_record_at(const std::vector<uint8_t>& image, size_t pos) {
    using Seal = MemoryImageSeal<CowProfile>;
    for (size_t q = pos; q-- > 16 && pos - q < (1u << 20);) {
        if (image[q] != 3 || q + 25 > image.size()) {
            continue;
        }
        int32_t size;
        std::memcpy(&size, &image[q + 1], sizeof(size));
        const size_t data = q + 25;
        if (size <= 0 || data > pos || pos >= data + static_cast<size_t>(size) || data + size > image.size()
            || static_cast<size_t>(size) < Seal::HEADER_END) {
            continue;
        }
        std::span<const uint8_t> bytes(&image[data], static_cast<size_t>(size));
        if (!Seal::seal_in(bytes).is_zero() && Seal::seal_in(bytes) == Seal::hash(bytes)) {
            return {data, static_cast<size_t>(size)};
        }
    }
    FAIL("no block record holds the position");
    return {};
}

void write_file(const fs::path& path, const std::vector<uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(out.good());
}

size_t mark_at(const std::vector<uint8_t>& image) {
    const auto* m = reinterpret_cast<const uint8_t*>(&MEM_MARK);
    auto it = std::search(image.begin(), image.end(), m, m + sizeof(MEM_MARK));
    REQUIRE(it != image.end());
    return static_cast<size_t>(it - image.begin());
}

}

TEST_CASE("memory store: an image's blocks are sealed and load whole", "[seal]") {
    TempDir dir;
    auto path = dir / "m.mma";
    build_memory_image(path);
    CHECK(load_error(path).empty());
    // Without the CRC trailer the blocks' seals alone vouch for it.
    auto bare = dir / "bare.mma";
    write_file(bare, without_crc(read_file(path)));
    CHECK(load_error(bare).empty());
}

TEST_CASE("memory store: S3, a block whose image bytes do not hash to its seal is CORRUPT_DATA", "[seal]") {
    TempDir dir;
    auto path = dir / "m.mma";
    build_memory_image(path);
    auto image = without_crc(read_file(path));
    image[mark_at(image)] ^= 0x01;
    auto damaged = dir / "d.mma";
    write_file(damaged, image);
    auto what = load_error(damaged);
    INFO(what);
    CHECK(contains(what, "a block's bytes hash to"));
}

TEST_CASE("memory store: E1, a block sealed again over a change is not the one its parent sealed", "[seal]") {
    using Seal = MemoryImageSeal<CowProfile>;
    TempDir dir;
    auto path = dir / "m.mma";
    build_memory_image(path);
    auto image = without_crc(read_file(path));
    const size_t at = mark_at(image);
    auto [data, size] = block_record_at(image, at);
    image[at] ^= 0x01;
    const Hash128 seal = Seal::hash(std::span<const uint8_t>(&image[data], size));
    std::memcpy(&image[data + Seal::SEAL_OFFSET], &seal, sizeof(seal));
    auto damaged = dir / "d.mma";
    write_file(damaged, image);
    auto what = load_error(damaged);
    INFO(what);
    CHECK(contains(what, "is not the block its parent"));
}

TEST_CASE("memory store: a loaded image is changed, committed, saved and loaded again", "[seal]") {
    TempDir dir;
    auto path = dir / "m.mma";
    build_memory_image(path);
    auto path2 = dir / "m2.mma";
    {
        auto store = load_memory_store(U8String(path.string()));
        value_or_throw(store->write([&](auto& snp) {
            auto map = find<MapT>(snp, map_id());
            for (int64_t k = 0; k < MEM_ENTRIES; k += 7) {
                map->upsert_key(k, -k);
            }
            snp.set_as_master();
        }));
        store->store(U8String(path2.string()));
    }
    auto store = load_memory_store(U8String(path2.string()));
    auto master = store->master();
    auto map = find<MapT>(master, map_id());
    CHECK(map->find(7)->current_value() == -7);
    CHECK(map->find(8)->current_value() == 8);
    auto bare = dir / "bare.mma";
    write_file(bare, without_crc(read_file(path2)));
    CHECK(load_error(bare).empty());
}

// Review MR-2: an image of before the Merkle tree (byte 7 of its signature 0
// or 2) has another layout: refused with a message, not parsed.
// M-R20 (M-R9's open item): the reference counts were the image's, which the
// seal excludes. A leaf's count damaged to 0 in an unsealed image loaded; the
// next change of the leaf then took it as unshared and changed the loaded
// snapshot under its readers. The counts are recomputed at load.
TEST_CASE("M-R20: a memory image's damaged reference count is recomputed at load", "[seal][memoria-review]") {
    using Seal = MemoryImageSeal<CowProfile>;
    TempDir dir;
    auto path = dir / "m.mma";
    build_memory_image(path);
    auto image = without_crc(read_file(path));
    auto [data, size] = block_record_at(image, mark_at(image));
    int64_t refs;
    std::memcpy(&refs, &image[data + Seal::REFS_OFFSET], sizeof(refs));
    REQUIRE(refs == 1);
    refs = 0;
    std::memcpy(&image[data + Seal::REFS_OFFSET], &refs, sizeof(refs));
    auto damaged = dir / "d.mma";
    write_file(damaged, image);
    REQUIRE(load_error(damaged).empty());

    auto store = load_memory_store(U8String(damaged.string()));
    auto loaded = store->master();
    value_or_throw(store->write([&](auto& snp) {
        auto map = find<MapT>(snp, map_id());
        map->upsert_key(MEM_ENTRIES / 2, 7);
    }));
    auto map = find<MapT>(loaded, map_id());
    CHECK(map->find(MEM_ENTRIES / 2)->current_value() == MEM_MARK);
}

// M-R20 (M-R18's open item): a block's bytes were deserialized into the
// block unbounded: sizes the bytes gave (an allocator's block, layout and
// bitmap sizes) were written through. A forged block, sealed again (the seal
// is unkeyed), is refused or loaded, never written past.
TEST_CASE("M-R20: a memory image's forged block sizes do not write past the block", "[seal][memoria-review]") {
    using Seal = MemoryImageSeal<CowProfile>;
    TempDir dir;
    auto path = dir / "m.mma";
    build_memory_image(path);
    const auto clean = without_crc(read_file(path));
    const auto [data, size] = block_record_at(clean, mark_at(clean));
    auto forged = dir / "f.mma";
    size_t refused = 0, loaded = 0;
    for (size_t at = Seal::HEADER_END; at + 4 <= size && at < Seal::HEADER_END + 1024; at += 4) {
        for (uint32_t value: {0x7FFF'FFF0u, 0xFFFF'FFFFu, 0u, 8u, 0x100u}) {
            auto image = clean;
            std::memcpy(&image[data + at], &value, sizeof(value));
            const Hash128 seal = Seal::hash({&image[data], size});
            std::memcpy(&image[data + Seal::SEAL_OFFSET], &seal, sizeof(seal));
            write_file(forged, image);
            try {
                auto store = load_memory_store(U8String(forged.string()));
                loaded++;
                // What loads (a value changed, or a field load validation
                // accepts) reads without a fault, or fails with an error.
                auto snp = store->master();
                auto map = find<MapT>(snp, map_id());
                (void)map->find(MEM_ENTRIES / 2);
            }
            catch (const ErrorException&) {
                refused++;
            }
        }
    }
    INFO("refused " << refused << ", loaded " << loaded);
    CHECK(refused > 0);
}

TEST_CASE("memory store: an image of before the sealed blocks is refused by its format", "[seal]") {
    TempDir dir;
    auto path = dir / "m.mma";
    build_memory_image(path);
    for (uint8_t old_format: {uint8_t{0}, uint8_t{2}}) {
        INFO("format " << int(old_format));
        auto image = without_crc(read_file(path));
        image[7] = old_format;
        auto old = dir / "old.mma";
        write_file(old, image);
        auto what = load_error(old);
        INFO(what);
        CHECK(contains(what, "saved before its blocks were sealed"));
    }
}

// Review MR-3: a block of the open snapshot, written back and read again, is
// the one it wrote: the writer's record of its seal (W1) checks the reload.
// Here the evicted nodes' bytes are swapped on disk among nodes of one type
// and size: each is whole and sealed (S3 holds), none is the one written.

namespace {

template <typename Profile>
size_t swap_own_nodes(const fs::path& path, const ProfileSnapshotID<Profile>& snapshot_id) {
    using BlockType = ProfileBlockType<Profile>;
    auto image = read_file(path);
    std::map<std::pair<uint64_t, uint64_t>, std::vector<uint64_t>> groups;   // (type, size) -> positions
    for (uint64_t pos = 8192; pos + 4096 <= image.size(); pos += 4096) {
        const auto* block = reinterpret_cast<const BlockType*>(image.data() + pos);
        const uint64_t size = block->memory_block_size();
        if (size < 4096 || (size & (size - 1)) != 0 || pos % size != 0 || pos + size > image.size()) {
            continue;
        }
        if (block->snapshot_id() != snapshot_id || !block->seal_matches(size)) {
            continue;
        }
        groups[{block->block_type_hash(), size}].push_back(pos);
    }
    size_t swapped = 0;
    for (auto& [key, positions]: groups) {
        if (positions.size() < 2) {
            continue;
        }
        // Each node gets the next one's bytes.
        const uint64_t size = key.second;
        for (size_t c = 0; c < positions.size(); c++) {
            const uint64_t from = positions[(c + 1) % positions.size()];
            write_at(path, positions[c], image.data() + from, size);
            swapped++;
        }
    }
    return swapped;
}

}

TEST_CASE("W1: a block of the open snapshot read back is the one it wrote", "[seal]") {
    for (Kind kind: {Kind::COW, Kind::COW_LITE}) {
        INFO("kind " << static_cast<int>(kind));
        TempDir dir;
        auto path = dir / "s.mma";
        store::init_memoria();
        const SWMRParams params = SWMRParams(64).cache_size(1ull << 20);
        constexpr int64_t N = 200000;
        auto st = kind == Kind::COW ? create_swmr_store(path.string(), params)
                                    : create_lite_swmr_store(path.string(), params);
        (void)(st->write([&](auto& snp) {
            auto map = create(snp, MapT(), map_id());
            for (int64_t k = 0; k < N; k++) {
                map->upsert_key(k, k);
            }
            REQUIRE(st->cache_stats().value().write_backs > 300);
            const size_t swapped = kind == Kind::COW ? swap_own_nodes<CowProfile>(path, snp.snapshot_id())
                                                     : swap_own_nodes<CowLiteProfile>(path, snp.snapshot_id());
            REQUIRE(swapped > 100);

            std::string what;
            try {
                int64_t k = 0;
                auto ii = map->first_entry();
                while (is_valid_chunk(ii)) {
                    auto keys = ii->keys();
                    for (size_t c = 0; c < keys.size(); c++, k++) {
                        if (keys[c] != k) {
                            what = "a key out of place";
                        }
                    }
                    ii = ii->next_chunk();
                }
            }
            catch (const ErrorException& ex) {
                what = to_string(ex.error());
            }
            INFO(what);
            CHECK(contains(what, "is not the block this snapshot wrote"));
            snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
        }));
        st->close();
    }
}


// M-R12 (docs/memoria-review.md): the history names a snapshot's superblock
// by its position only; a lost write there that leaves another snapshot's
// superblock opened the snapshot as the other one, whose tree passes every
// check.
TEST_CASE("M-R12: a snapshot's superblock position holding another snapshot's superblock is CORRUPT_DATA", "[seal][memoria-review]") {
    for (Kind kind: {Kind::COW, Kind::COW_LITE}) {
        INFO("kind " << static_cast<int>(kind));
        TempDir dir;
        auto path = dir / "s.mma";
        build_store(kind, path);
        for (int round = 1; round <= 2; round++) {
            auto st = open_kind(kind, path);
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = find<MapT>(snp, map_id());
                map->upsert_key(round, 1000 + round);
                snp.set_transient(false);
            }));
            st->close();
        }
        REQUIRE(read_all(kind, path).empty());

        std::vector<uint64_t> positions;
        {
            auto reg = std::make_shared<store::Registry>();
            Catalog catalog = store::make_store_catalog(reg);
            sqlite::Database db{catalog};
            reg->open("s", path.string());
            auto r = db.run("SELECT superblock_pos FROM snapshots WHERE store_id = 's' AND system = 0 "
                            "AND superblock_pos IS NOT NULL ORDER BY sequence_id");
            REQUIRE(r.size() == 1);
            for (auto& row: r[0].rows) positions.push_back(static_cast<uint64_t>(*row[0].as_integer()));
        }
        INFO("positions " << positions.size());
        REQUIRE(positions.size() >= 3);
        std::sort(positions.begin(), positions.end());
        positions.erase(std::unique(positions.begin(), positions.end()), positions.end());
        REQUIRE(positions.size() >= 3);
        // Positions 0 and one block are the header's slots; the others are
        // the snapshots'.
        std::vector<uint64_t> own;
        for (auto p: positions) if (p >= 8192) own.push_back(p);
        REQUIRE(own.size() >= 2);
        auto image = read_file(path);
        auto other = bytes_at(image, own[0], 4096);
        write_at(path, own[1], other.data(), other.size());

        auto what = read_all(kind, path);
        INFO(what);
        CHECK(contains(what, "has the superblock of snapshot"));
    }
}

// M-R12: an import took the source's root by its ID only; the commit's M1
// then took the seal of whatever block was at its position. A stale root
// there (an older snapshot's, sealed and whole) was adopted, and the
// importer's directory vouched for it.
TEST_CASE("M-R12: an import of a container whose root is stale is CORRUPT_DATA", "[seal][memoria-review]") {
    for (Kind kind: {Kind::COW, Kind::COW_LITE}) {
        INFO("kind " << static_cast<int>(kind));
        TempDir dir;
        auto path = dir / "s.mma";
        build_store(kind, path);
        {
            auto st = open_kind(kind, path);
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = find<MapT>(snp, map_id());
                map->upsert_key(0, 999);
                snp.set_transient(false);
            }));
            st->close();
        }
        // The Map's root in each snapshot, older first.
        std::vector<std::tuple<std::string, uint64_t, uint64_t>> roots;
        {
            auto reg = std::make_shared<store::Registry>();
            Catalog catalog = store::make_store_catalog(reg);
            sqlite::Database db{catalog};
            reg->open("s", path.string());
            auto r = db.run(
                "SELECT DISTINCT n.snapshot_id, b.file_pos, n.block_size FROM nodes n "
                "JOIN blocks b ON b.store_id = n.store_id AND b.snapshot_id = n.snapshot_id AND b.block_id = n.block_id "
                "JOIN snapshots s ON s.store_id = n.store_id AND s.snapshot_id = n.snapshot_id "
                "WHERE n.store_id = 's' AND n.ctr_id = '" + map_id().to_u8().to_std_string() + "' AND n.is_root = 1 "
                "ORDER BY s.sequence_id");
            REQUIRE(r.size() == 1);
            for (auto& row: r[0].rows) {
                roots.emplace_back(str(row[0]), static_cast<uint64_t>(*row[1].as_integer()), static_cast<uint64_t>(*row[2].as_integer()));
            }
        }
        REQUIRE(roots.size() >= 2);
        auto [old_id, old_pos, old_size] = roots.front();
        auto [head_id, head_pos, head_size] = roots.back();
        REQUIRE(old_pos != head_pos);
        REQUIRE(old_size == head_size);
        auto image = read_file(path);
        auto stale = bytes_at(image, old_pos, old_size);
        write_at(path, head_pos, stale.data(), stale.size());

        std::string what = "(no error)";
        try {
            auto st = open_kind(kind, path);
            auto head = st->open();
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                // import_ctr_from() replaces the container (drop_ctr() would
                // load the root through the directory's hash first).
                snp.import_ctr_from(head, map_id());
            }));
            st->close();
        }
        catch (const ErrorException& ex) {
            what = to_string(ex.error());
        }
        catch (const std::exception& ex) {
            what = ex.what();
        }
        INFO(what);
        CHECK(contains(what, "is not the block its parent sealed"));
    }
}

// M-R12: copy_to() with compaction read the source's blocks by their IDs
// only (S3, not E1) and sealed the copies afresh: a stale leaf in the
// source, which the source itself refuses, came out of the copy under a
// parent hash that vouched for it.
TEST_CASE("M-R12: an OLTP copy_to() with compaction of a stale leaf is CORRUPT_DATA", "[seal][memoria-review]") {
    TempDir dir;
    auto path = dir / "s.oltp";
    store::init_memoria();
    {
        auto st = create_oltp_store(U8String(path.string()), SWMRParams(32));
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = create(snp, MapT(), map_id());
            for (int64_t k = 0; k < ENTRIES; k++) {
                map->upsert_key(k, k);
            }
        }));
        st->close();
    }
    auto older = map_leaves(path, 1);
    REQUIRE(older.size() > 2);
    auto old_image = read_file(path);
    {
        auto st = open_oltp_store(U8String(path.string()), SWMRParams(32));
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = find<MapT>(snp, map_id());
            for (int64_t k = 0; k < ENTRIES; k++) {
                map->upsert_key(k, k + 1);
            }
        }));
        st->close();
    }
    auto head = map_leaves(path, 1);
    REQUIRE(head.size() > 2);
    auto [opos, osize] = older[1];
    auto [hpos, hsize] = head[1];
    REQUIRE(opos != hpos);
    REQUIRE(osize == hsize);
    auto stale = bytes_at(old_image, opos, osize);
    write_at(path, hpos, stale.data(), stale.size());

    // M-R20 (M-R12's open item): the walks (statistics, the container
    // walk) load children by their references' hashes too.
    {
        std::string walk = "(no error)";
        try {
            auto st = open_oltp_store(U8String(path.string()), SWMRParams(32));
            {
                auto snp = st->open();
                auto map = find<MapT>(snp, map_id());
                (void)map->stats(true);
            }
            st->close();
        }
        catch (const ErrorException& ex) {
            walk = to_string(ex.error());
        }
        catch (const std::exception& ex) {
            walk = ex.what();
        }
        INFO(walk);
        CHECK(contains(walk, "is not the block its parent sealed"));
    }

    std::string what = "(no error)";
    try {
        auto st = open_oltp_store(U8String(path.string()), SWMRParams(32));
        st->copy_to(U8String((dir / "copy.oltp").string()), true);
        st->close();
    }
    catch (const ErrorException& ex) {
        what = to_string(ex.error());
    }
    catch (const std::exception& ex) {
        what = ex.what();
    }
    INFO(what);
    CHECK(contains(what, "is not the block its parent sealed"));
}
