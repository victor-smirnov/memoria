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

// A store's trim passes (docs/raw-device-design.md, R3) over a RAM device,
// which reads a discarded block as DISCARDED_BYTE: a pass discards free
// space and nothing a snapshot reaches (the content reads back and the store
// checks clean after every pass), a second pass finds nothing new, a pass
// with a writer active is refused in the user's terms, and the store opens
// again from its image with its content. The policy's passes at consistency
// points too; a partition's AUTO policy trims, a file's does not.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include "test_partition.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <vector>
#include <map>
#include <random>
#include <string>

#include <sys/stat.h>
#include <unistd.h>

using namespace memoria;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Entries = std::map<int64_t, int64_t>;
using StorePtr = SharedPtr<ISWMRStore<CoreApiProfile>>;

CtrID map_id(uint64_t n) {
    UID256 id(0x0fa3000000000000ull + n, 0x0fa3000000000001ull, 0x0fa3000000000001ull, 0x0fa3000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

struct Kind {
    const char* name;
    SWMRProfileKind kind;
};

constexpr Kind KINDS[] = {{"Cow", SWMRProfileKind::COW}, {"CowLite", SWMRProfileKind::COW_LITE},
                          {"OLTP", SWMRProfileKind::OLTP}};

std::map<uint64_t, Entries> read_all(const StorePtr& st, const std::map<uint64_t, Entries>& expected)
{
    std::map<uint64_t, Entries> out;
    auto snp = st->open();
    for (const auto& [n, _]: expected) {
        auto map = find<MapT>(snp, map_id(n));
        REQUIRE(map);
        auto& e = out[n];
        map->for_each([&](auto k, auto v) {
            e[k] = v;
        });
    }
    return out;
}

std::string check(const StorePtr& st)
{
    std::string errors;
    st->check([&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR) {
            errors += msg.to_std_string() + "; ";
        }
    });
    return errors;
}

void fill(const StorePtr& st, uint64_t n, int64_t entries, std::map<uint64_t, Entries>& model)
{
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), map_id(n));
        for (int64_t k = 0; k < entries; k++) {
            map->upsert_key(k, k * 3 + static_cast<int64_t>(n));
            model[n][k] = k * 3 + static_cast<int64_t>(n);
        }
    }));
}

}

TEST_CASE("trim: explicit passes discard free space only", "[store][discard]")
{
    introspect::store::init_memoria();
    for (const Kind& kind: KINDS)
    {
        DYNAMIC_SECTION(kind.name) {
            store::AlignedBuffer region(64ull << 20);
            std::map<uint64_t, Entries> model;
            {
                auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), 16ull << 20), kind.kind);
                st->set_trim(SWMRTrimPolicy{.mode = SWMRTrimMode::OFF});
                fill(st, 1, 30000, model);
                fill(st, 2, 30000, model);

                // The free space and the pool's: discarded; the content reads.
                const uint64_t first = st->trim(4096);
                CHECK(first > 0);
                CHECK(read_all(st, model) == model);
                CHECK(check(st).empty());
                CHECK(st->trim(4096) == 0);

                // With a writer active: refused, in the user's terms.
                {
                    (void)(st->write([&](auto& w) {
                        try {
                            st->trim(4096);
                            FAIL("trim() with an active writer");
                        }
                        catch (const std::exception& ex) {
                            CHECK(std::string(ex.what()).find("between transactions") != std::string::npos);
                        }
                        w.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
                    }));
                }

                // A container dropped: its blocks are freed, and discarded.
                {
                    value_or_throw(st->write([&](auto& snp) {
                        snp.set_consistency_point(ConsistencyPoint::YES);
                        snp.drop_ctr(map_id(2));
                        model.erase(2);
                    }));
                }
                for (int c = 0; c < 3; c++) {
                    value_or_throw(st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
                }
                CHECK(st->trim(4096) > 0);
                CHECK(read_all(st, model) == model);
                CHECK(check(st).empty());
                st->close();
            }
            // Opened again from the image: the content, a clean check, and a
            // first pass discards again (its record is not kept).
            auto st = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), 16ull << 20), kind.kind);
            CHECK(read_all(st, model) == model);
            CHECK(check(st).empty());
            CHECK(st->trim(4096) > 0);
            CHECK(read_all(st, model) == model);
            st->close();
        }
    }
}

TEST_CASE("trim: the policy's passes at consistency points", "[store][discard]")
{
    introspect::store::init_memoria();
    for (const Kind& kind: KINDS)
    {
        DYNAMIC_SECTION(kind.name) {
            store::AlignedBuffer region(64ull << 20);
            std::map<uint64_t, Entries> model;
            std::mt19937_64 rng(3);
            {
                auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), 16ull << 20), kind.kind);
                st->set_trim(SWMRTrimPolicy{.mode = SWMRTrimMode::ON, .min_run = 4096, .after = 0});
                fill(st, 1, 20000, model);
                for (int c = 0; c < 60; c++) {
                    value_or_throw(st->write([&](auto& snp) {
                        snp.set_consistency_point(c % 4 == 0 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                        auto map = find<MapT>(snp, map_id(1));
                        for (int k = 0; k < 300; k++) {
                            int64_t key = static_cast<int64_t>(rng() % 40000);
                            if (rng() % 3 == 0) {
                                map->remove_key(key);
                                model[1].erase(key);
                            }
                            else {
                                map->upsert_key(key, key + c);
                                model[1][key] = key + c;
                            }
                        }
                    }));
                    if (c % 10 == 9) {
                        REQUIRE(read_all(st, model) == model);
                        REQUIRE(check(st).empty());
                    }
                }
                // The passes have run: nothing larger than a block is left.
                value_or_throw(st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
                CHECK(st->trim(4096) == 0);
                st->close();
            }
            auto st = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), 16ull << 20), kind.kind);
            CHECK(read_all(st, model) == model);
            CHECK(check(st).empty());
            st->close();
        }
    }
}

// AUTO: a file does not trim (a hole costs ext4 an extent conversion), a
// partition does.
TEST_CASE("trim: AUTO trims a partition, not a file", "[store][discard][partition]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const std::string file = (fs::temp_directory_path() / ("memoria-trim-auto-" + std::to_string(::getpid()))).string();
    std::error_code ec;
    fs::remove(file, ec);
    {
        auto st = create_lite_swmr_store(file, SWMRParams(16));
        std::map<uint64_t, Entries> model;
        fill(st, 1, 20000, model);
        st->close();
        // No holes: the file's allocated blocks are its size.
        struct stat sb{};
        REQUIRE(::stat(file.c_str(), &sb) == 0);
        CHECK(static_cast<uint64_t>(sb.st_blocks) * 512 >= static_cast<uint64_t>(sb.st_size));
    }
    fs::remove(file, ec);

    const std::string part = tests::test_partition();
    if (part.empty()) {
        return;
    }
    tests::PartitionLease lease;
    {
        auto dev = store::FileDevice::open(part, {.create = true, .overwrite = true});
        REQUIRE(dev);
        store::AlignedBuffer zero(68 << 10);
        REQUIRE((*dev)->write(0, zero.span()));
        REQUIRE((*dev)->barrier());
    }
    // A store on a partition starts at its initial size, not the partition's
    // (R1): its free space is within those 16 MiB.
    {
        auto st = create_lite_swmr_store(part, SWMRParams(16).trim(SWMRTrimPolicy{.mode = SWMRTrimMode::OFF}));
        const uint64_t first = st->trim(4096);
        CHECK(first > 0);
        CHECK(first < (16ull << 20));
        st->close();
    }
    auto st = create_lite_swmr_store(part, SWMRParams(16).trim(SWMRTrimPolicy{.min_run = 4096, .after = 0}));
    std::map<uint64_t, Entries> model;
    fill(st, 1, 20000, model);
    value_or_throw(st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
    // The passes at the consistency points have discarded everything free.
    CHECK(st->trim(4096) == 0);
    CHECK(read_all(st, model) == model);
    st->close();
}

// R6: a freed block's cached bytes are dropped. In a store far larger than
// its data, commits write to new positions, so without it the cache grows
// with every commit by the dead copies; with it, it stays near the live data
// (a few MiB: Cow's block map of random IDs grows a little).
TEST_CASE("cache: freed blocks are forgotten", "[store][cache]")
{
    introspect::store::init_memoria();
    for (const Kind& kind: KINDS)
    {
        DYNAMIC_SECTION(kind.name) {
            store::AlignedBuffer region(256ull << 20);
            std::map<uint64_t, Entries> model;
            auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), 256ull << 20), kind.kind);
            fill(st, 1, 20000, model);
            std::mt19937_64 rng(5);
            uint64_t resident_at_100{};
            for (int c = 0; c < 300; c++) {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(c % 10 == 9 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                    auto map = find<MapT>(snp, map_id(1));
                    for (int k = 0; k < 50; k++) {
                        int64_t key = static_cast<int64_t>(rng() % 20000);
                        map->upsert_key(key, key + c);
                        model[1][key] = key + c;
                    }
                }));
                if (c == 99) {
                    resident_at_100 = st->cache_stats()->resident_bytes;
                }
            }
            const uint64_t resident = st->cache_stats()->resident_bytes;
            INFO("resident after 100 commits " << resident_at_100 << ", after 300 " << resident);
            // The live data is a few MiB; the dead copies were 60-120 MiB
            // by commit 300 (and 20-35 by commit 100).
            CHECK(resident < (16ull << 20));
            CHECK(read_all(st, model) == model);
            CHECK(check(st).empty());
            st->close();
        }
    }
}

// O7 (docs/oltp-store-design.md) through ISWMRStore over QUEUE reclamation:
// a snapshot between the consistency point and the head opens by its id while
// a reader holds it; once a later commit releases its blocks it is refused. The released blocks read as discarded nowhere: the head and
// the check are clean.
TEST_CASE("QUEUE: young blocks are released before the next consistency point", "[store][oltp]")
{
    introspect::store::init_memoria();
    store::AlignedBuffer region(64ull << 20);
    std::map<uint64_t, Entries> model;
    auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), 16ull << 20), SWMRProfileKind::OLTP);
    fill(st, 1, 20000, model);

    auto upsert = [&](int c) {
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::NO);
            auto map = find<MapT>(snp, map_id(1));
            for (int k = 0; k < 20; k++) {
                int64_t key = (c * 977 + k * 131) % 20000;
                map->upsert_key(key, key + c);
                model[1][key] = key + c;
            }
        }));
    };
    for (int c = 0; c < 5; c++) {
        upsert(c);
    }
    auto old_id = st->open()->snapshot_id();
    {
        auto held = st->open(old_id, true);
        upsert(5);
        upsert(6);
        CHECK_NOTHROW(st->open(old_id, true));
    }
    for (int c = 7; c < 10; c++) {
        upsert(c);
    }
    try {
        st->open(old_id, true);
        FAIL("a snapshot whose blocks were released opened");
    }
    catch (const std::exception& ex) {
        // Refused: the store has dropped the snapshot, or still knows it and
        // says why.
        const std::string what = ex.what();
        INFO(what);
        CHECK((what.find("no longer readable") != std::string::npos ||
               what.find("Can't find snapshot") != std::string::npos));
    }
    CHECK(read_all(st, model) == model);
    CHECK(check(st).empty());
    st->close();
}

// Trims among commits with and without consistency points, readers that hold
// old snapshots, a small cache and the policy's own passes: a discarded block
// reads as DISCARDED_BYTE, so a discard of anything a reader, the head or
// the last consistency point reaches shows. Each step reads every held
// snapshot; the image taken without a close (a crash) opens to the last
// consistency point.
TEST_CASE("trim: discards among readers, transient commits and a small cache", "[store][discard]")
{
    introspect::store::init_memoria();
    for (const Kind& kind: KINDS)
    for (bool small_cache: {false, true})
    for (bool policy: {false, true})
    {
        INFO(kind.name << ", small cache " << small_cache << ", policy " << policy);
        store::AlignedBuffer region(64ull << 20);
        if (small_cache) {
            ::setenv("MEMORIA_SWMR_CACHE_BOUND", "65536", 1);
        }
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), 8ull << 20), kind.kind);
        ::unsetenv("MEMORIA_SWMR_CACHE_BOUND");
        st->set_trim(policy ? SWMRTrimPolicy{.mode = SWMRTrimMode::ON, .min_run = 4096, .after = 0}
                            : SWMRTrimPolicy{.mode = SWMRTrimMode::OFF});

        std::map<uint64_t, Entries> model;
        fill(st, 1, 20000, model);
        std::map<uint64_t, Entries> durable = model;

        struct Held {
            SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>> snp;
            Entries entries;
        };
        std::vector<Held> held;
        std::mt19937_64 rng(17);
        uint64_t discarded = 0;

        for (int c = 0; c < 80; c++)
        {
            INFO("step " << c);
            const uint64_t what = rng() % 8;
            if (what == 0) {
                discarded += st->trim(4096);
            }
            else if (what == 1 && held.size() < 3) {
                held.push_back(Held{st->open(), model[1]});
            }
            else if (what == 2 && !held.empty()) {
                held.erase(held.begin() + static_cast<ptrdiff_t>(rng() % held.size()));
            }
            else {
                bool cp = false;
                value_or_throw(st->write([&](auto& snp) {
                    auto map = find<MapT>(snp, map_id(1));
                    const int64_t base = static_cast<int64_t>(rng() % 20000);
                    if (rng() % 3 == 0) {
                        const int64_t n = std::min<int64_t>(static_cast<int64_t>(model[1].size()), 3000);
                        const int64_t from = static_cast<int64_t>(rng() % static_cast<uint64_t>(model[1].size() - n + 1));
                        map->remove(from, from + n);
                        model[1].erase(std::next(model[1].begin(), from), std::next(model[1].begin(), from + n));
                    }
                    for (int64_t k = 0; k < 1500; k++) {
                        map->upsert_key(base + k, k + c);
                        model[1][base + k] = k + c;
                    }
                    cp = rng() % 3 == 0 || kind.kind == SWMRProfileKind::OLTP;
                    snp.set_consistency_point(cp ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                }));
                if (cp) {
                    durable = model;
                }
            }

            for (const auto& h: held) {
                auto map = find<MapT>(h.snp, map_id(1));
                REQUIRE(map);
                Entries got;
                map->for_each([&](auto k, auto v) { got[k] = v; });
                REQUIRE(got == h.entries);
            }
            REQUIRE(read_all(st, model) == model);
        }
        CHECK((discarded > 0 || policy));
        held.clear();
        const std::string errors = check(st);
        INFO(errors);
        CHECK(errors.empty());

        // A crash: the image as it is, without a close.
        std::vector<uint8_t> image(region.span().begin(), region.span().end());
        st->close();

        store::AlignedBuffer region2(64ull << 20);
        std::copy(image.begin(), image.end(), region2.span().begin());
        auto st2 = open_device_swmr_store(std::make_unique<store::RamDevice>(region2.span()), kind.kind);
        CHECK(read_all(st2, durable) == durable);
        CHECK(check(st2).empty());
        st2->close();

        auto st3 = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()), kind.kind);
        CHECK(read_all(st3, model) == model);
        CHECK(check(st3).empty());
        st3->close();
    }
}
