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

// The B-tree's error contract with the stores (docs/error-model.md):
//
// - a block that fails load-time validation is CORRUPT_DATA when it is read,
//   and the store check reports it;
// - a mutation that fails halfway fails the snapshot: it can't be committed,
//   it can be rolled back, and the store is as it was before;
// - out of space is found by the reservation before a mutation changes
//   anything, so the snapshot stays usable.
//
// The container API still throws (ErrorException with the error), so the
// tests catch it and look at the error's code.

#include <memoria/introspect/sqlite.hpp>
#include <memoria/introspect/store/relations.hpp>
#include <memoria/introspect/store/registry.hpp>

#include <memoria/api/allocation_map/allocation_map_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <cstdint>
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
        path_ = fs::temp_directory_path() / ("memoria-failed-" + std::to_string(rd()) + std::to_string(::getpid()));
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
    UID256 id(0x0fa1000000000001ull, 0x0fa1000000000001ull, 0x0fa1000000000001ull, 0x0fa1000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

std::string q(const std::string& s) { return "'" + s + "'"; }

std::string str(const Value& v) {
    auto t = v.as_text();
    return t ? std::string(*t) : std::string();
}

constexpr int64_t ENTRIES = 20000;

void build_store(const fs::path& path) {
    store::init_memoria();
    auto st = create_swmr_store(path.string(), SWMRParams(32));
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

struct Leaf {
    int64_t file_pos;
    int64_t block_size;
};

// The Map's leaves in key order (the nodes relation is in preorder): the leaf
// with this many leaves before it.
Leaf find_leaf(const fs::path& path, size_t idx) {
    auto reg = std::make_shared<store::Registry>();
    Catalog catalog = store::make_store_catalog(reg);
    sqlite::Database db{catalog};
    reg->open("s", path.string());

    std::string ctr = map_id().to_u8().to_std_string();
    auto r = db.run(
        "SELECT b.file_pos, n.block_size FROM nodes n "
        "JOIN blocks b ON b.store_id = n.store_id AND b.snapshot_id = n.snapshot_id AND b.block_id = n.block_id "
        "WHERE n.store_id = 's' AND n.ctr_id = " + q(ctr) + " AND n.is_leaf = 1");
    REQUIRE(r.size() == 1);
    auto& rows = r[0].rows;
    REQUIRE(rows.size() > idx + 1);
    return Leaf{*rows[idx][0].as_integer(), *rows[idx][1].as_integer()};
}

// Halves the block size in the header of the leaf: load-time validation finds
// that the header and the allocation disagree.
void corrupt(const fs::path& path, const Leaf& leaf) {
    std::vector<uint8_t> block(static_cast<size_t>(leaf.block_size));
    {
        std::ifstream in(path, std::ios::binary);
        in.seekg(leaf.file_pos);
        in.read(reinterpret_cast<char*>(block.data()), static_cast<std::streamsize>(block.size()));
        REQUIRE(in.gcount() == static_cast<std::streamsize>(block.size()));
    }
    auto* header = reinterpret_cast<ProfileBlockType<CowProfile>*>(block.data());
    header->set_memory_block_size(header->memory_block_size() / 2);
    // Sealed over the damage (a writer's bug, past S3 of docs/merkle-design.md):
    // the parent's reference holds the old seal, so E1 finds it first (the
    // checks behind E1 are reached only by a parent sealed over it too).
    header->seal_block(block.size());
    std::fstream out(path, std::ios::binary | std::ios::in | std::ios::out);
    out.seekp(leaf.file_pos);
    out.write(reinterpret_cast<const char*>(block.data()), static_cast<std::streamsize>(block.size()));
    REQUIRE(out.good());
}

// The code of the error that fn() throws, as the container API throws it.
Optional<ErrorCode> error_of(const std::function<void ()>& fn, std::string* message = nullptr)
{
    try {
        fn();
    }
    catch (const ErrorException& ex) {
        if (message) {
            *message = to_string(ex.error());
        }
        return error_code(ex.error());
    }
    return Optional<ErrorCode>{};
}

bool has_code(const std::function<void ()>& fn, ErrorCode code) {
    std::string msg;
    auto ec = error_of(fn, &msg);
    INFO(msg);
    return ec && ec.value() == code;
}

std::vector<std::string> check_findings(const SharedPtr<ISWMRStore<CoreApiProfile>>& st) {
    std::vector<std::string> findings;
    st->check([&](CheckSeverity, const U8String& msg) {
        findings.push_back(msg.to_std_string());
    });
    return findings;
}

// The container's own check: the SWMR store check walks the blocks for its
// counters with code that still throws (store internals are the next step),
// so over a corrupt block it is the container check that reports.
template <typename CtrT>
std::vector<std::string> ctr_findings(CtrT& ctr) {
    std::vector<std::string> findings;
    ctr->check([&](CheckSeverity, const U8String& msg) {
        findings.push_back(msg.to_std_string());
    });
    return findings;
}

bool contains(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }

}

TEST_CASE("a block that fails load-time validation is CORRUPT_DATA when it is read", "[failed_mutation]") {
    TempDir dir;
    auto path = dir / "store.mma";
    build_store(path);
    corrupt(path, find_leaf(path, 3));

    auto st = open_swmr_store(path.string());
    auto snp = st->open();
    auto map = find<MapT>(snp, map_id());
    REQUIRE(map);

    // A scan reaches the corrupt leaf.
    std::string msg;
    auto ec = error_of([&] {
        auto ii = map->first_entry();
        while (is_valid_chunk(ii)) {
            ii = ii->next_chunk();
        }
    }, &msg);
    INFO(msg);
    REQUIRE(ec.has_value());
    CHECK((ec.value() == ErrorCode::CORRUPT_DATA));
    CHECK(contains(msg, "is not the block its parent sealed"));

    // The container check reports the leaf as a finding.
    auto findings = ctr_findings(map);
    REQUIRE(findings.size() == 1);
    CHECK(contains(findings[0], "is corrupt"));
    CHECK(contains(findings[0], "is not the block its parent sealed"));

    snp.reset();
    map.reset();
    st->close();
}

TEST_CASE("a read that fails halfway through a mutation fails the snapshot, and a rollback leaves the store as it was", "[failed_mutation]") {
    TempDir dir;
    auto path = dir / "store.mma";
    build_store(path);
    corrupt(path, find_leaf(path, 3));

    auto st = open_swmr_store(path.string());
    std::vector<std::string> findings_before;
    {
        auto snp = st->open();
        auto map = find<MapT>(snp, map_id());
        findings_before = ctr_findings(map);
        REQUIRE(findings_before.size() == 1);
    }

    {
        // The lambda returns: the commit of a failed snapshot is refused,
        // and write() rolls it back.
        auto r = st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = find<MapT>(snp, map_id());
            REQUIRE(map);

            // The last key of leaf 2: removing it reads the next leaf, the
            // corrupt one, to merge with it, after the entry is removed.
            auto ii = map->seek_entry(0);
            for (int c = 0; c < 2; c++) {
                ii = ii->next_chunk();
            }
            int64_t key = ii->keys()[ii->chunk_size() - 1];

            CHECK(!snp.is_failed());
            CHECK(has_code([&] { map->remove_key(key); }, ErrorCode::CORRUPT_DATA));
            CHECK(snp.is_failed());

            // Only a rollback is left.
            CHECK(error_of([&] { map->upsert_key(ENTRIES + 1, 1); }).has_value());
        });
        CHECK(!r.has_value());
    }

    // The store is as before: the same finding (the leaf corrupted on
    // purpose), and the keys are there.
    {
        auto snp = st->open();
        auto map = find<MapT>(snp, map_id());
        CHECK(ctr_findings(map) == findings_before);
        CHECK(map->size() == ENTRIES);
    }
    st->close();
}

TEST_CASE("running out of space halfway through a batch fails the snapshot, and a rollback leaves the store as it was", "[failed_mutation]") {
    TempDir dir;
    auto path = dir / "small.mma";
    store::init_memoria();

    {
        auto st = create_swmr_store(path.string(), SWMRParams(2).max_file_size(2));
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = create(snp, MapT(), map_id());
            for (int64_t k = 0; k < 1000; k++) {
                map->upsert_key(k, k);
            }
        }));
        st->close();
    }

    auto st = open_swmr_store(path.string(), SWMRParams().max_file_size(2));
    {
        // The lambda returns: the commit of a failed snapshot is refused,
        // and write() rolls it back.
        auto r = st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = find<MapT>(snp, map_id());

            // A batch larger than the store: the reservation covers a path of the
            // tree, the batch creates leaves until the space runs out.
            int64_t next = 1000;
            std::string msg;
            auto ec = error_of([&] {
                map->append([&](auto& buf) {
                    for (int c = 0; c < 10000; c++, next++) {
                        buf.keys().append(next);
                        buf.values().append(next);
                    }
                    return next >= 100'000'000;
                });
            }, &msg);
            INFO(msg);
            REQUIRE(ec.has_value());
            CHECK((ec.value() == ErrorCode::OUT_OF_SPACE));
            CHECK(snp.is_failed());
        });
        CHECK(!r.has_value());
    }
    st->close();

    // Reopened, the store checks clean and has the committed entries.
    auto st2 = open_swmr_store(path.string());
    CHECK(check_findings(st2).empty());
    {
        auto snp = st2->open();
        auto map = find<MapT>(snp, map_id());
        CHECK(map->size() == 1000);
    }
    st2->close();
}

TEST_CASE("out of space is found before the mutation changes anything", "[failed_mutation]") {
    TempDir dir;
    auto path = dir / "small.mma";
    store::init_memoria();

    int64_t committed = 0;
    {
        auto st = create_swmr_store(path.string(), SWMRParams(2).max_file_size(2));
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = create(snp, MapT(), map_id());

            // Fill the store; the first failure is out of space.
            std::string msg;
            Optional<ErrorCode> ec;
            int64_t k = 0;
            for (; k < 10'000'000; k++) {
                ec = error_of([&] { map->upsert_key(k, k); }, &msg);
                if (ec) {
                    break;
                }
            }
            INFO(msg);
            REQUIRE(ec.has_value());
            CHECK((ec.value() == ErrorCode::OUT_OF_SPACE));

            // The reservation failed before the upsert changed anything: the
            // snapshot is usable and commits what it has.
            CHECK(!snp.is_failed());
            committed = k;
        }));
        st->close();
    }

    auto st = open_swmr_store(path.string());
    CHECK(check_findings(st).empty());
    auto snp = st->open();
    auto map = find<MapT>(snp, map_id());
    CHECK(map->size() == committed);
    st->close();
}

TEST_CASE("a failed mutation fails a memory store snapshot", "[failed_mutation]") {
    using AlcMapT = AllocationMap;
    using ALCMeta = AllocationMetadata<CoreApiProfile>;

    auto store = create_memory_store();
    // The commit of a failed snapshot is refused; write() rolls it back
    // (drops it).
    ApiProfileCtrID<CoreApiProfile> name;
    auto r = store->write([&](auto& snp) {
        auto map = create(snp, AlcMapT());
        name = map->name();
        map->expand(1024);

        // The second allocation is outside of the map: the first leaf is
        // updated before the error.
        std::vector<ALCMeta> allocations{ALCMeta::from_ln(0, 1, 0), ALCMeta::from_ln(1'000'000, 1, 0)};

        CHECK(!snp.is_failed());
        CHECK(has_code([&] {
            map->setup_bits(Span<ALCMeta>(allocations.data(), allocations.size()), true, []{});
        }, ErrorCode::INVALID_ARGUMENT));
        CHECK(snp.is_failed());

        std::vector<ALCMeta> more{ALCMeta::from_ln(2, 1, 0)};
        CHECK(has_code([&] {
            map->setup_bits(Span<ALCMeta>(more.data(), more.size()), true, []{});
        }, ErrorCode::CONFLICT));
    });
    CHECK(!r.has_value());
    CHECK(!store->master()->find(name));
}

// T-R10 (docs/session-store-review.md): the leaf walks of the allocation map
// (setup_bits(), touch_bits()) call their listener between two leaves, where
// the tree is whole and the walk finds its next leaf anew. The SWMR stores
// refill their allocation pool there, which changes the map. The guard
// against changes from within an operation (E-R12) refused that: msqld's
// OLTP commit failed with CONFLICT ("changed by a function it called
// mid-operation") when its pool ran short in the middle of a walk.
TEST_CASE("the allocation map's leaf walks may change the map between leaves", "[failed_mutation]") {
    using AlcMapT = AllocationMap;
    using ALCMeta = AllocationMetadata<CoreApiProfile>;

    for (bool touch: {false, true}) {
        INFO("touch_bits " << touch);
        auto store = create_memory_store();
        auto r = store->write([&](auto& snp) {
            auto map = create(snp, AlcMapT());
            map->expand(1 << 20);

            // Far apart: in different leaves.
            std::vector<ALCMeta> allocations{ALCMeta::from_ln(0, 1, 0), ALCMeta::from_ln(900'000, 1, 0)};
            // What a refill does between the leaves: other blocks set.
            std::vector<ALCMeta> refill{ALCMeta::from_ln(500'000, 1, 0)};
            size_t leaves = 0;
            auto listener = [&] {
                if (leaves++ == 0) {
                    map->setup_bits(Span<ALCMeta>(refill.data(), refill.size()), true, []{});
                }
            };
            std::string msg;
            try {
                if (touch) map->touch_bits(Span<ALCMeta>(allocations.data(), allocations.size()), listener);
                else map->setup_bits(Span<ALCMeta>(allocations.data(), allocations.size()), true, listener);
            }
            catch (const std::exception& ex) {
                msg = ex.what();
            }
            CHECK(msg == "");
            CHECK(leaves == 2);
            CHECK(!snp.is_failed());
            const auto allocated = [&](int64_t at) {
                auto s = map->get_allocation_status(0, at);
                return s && s.value() != AllocationMapEntryStatus::FREE;
            };
            CHECK(allocated(500'000));
            CHECK(allocated(0) == !touch);
            CHECK(allocated(900'000) == !touch);

        });
        CHECK(r.has_value());
    }
}
