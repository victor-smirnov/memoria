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

// The Cow store's BlockMap keeps the IDs of live blocks and the dead IDs the
// store knows (docs/cow-block-ids.md, B6): commits remove the dead ones in
// sweeps, a rolled-back commit's sweep is forgotten, a reader of an old
// snapshot reads it through its own BlockMap while sweeps run, and an open
// (clean, or from a crash image) finds the dead IDs again. check() holds the
// law after every step.

#include <memoria/store/internal/writer.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace memoria;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Entries = std::map<int64_t, int64_t>;
using StorePtr = SharedPtr<ISWMRStore<CoreApiProfile>>;

CtrID map_id() {
    UID256 id(0x0fb3000000000001ull, 0x0fb3000000000001ull, 0x0fb3000000000001ull, 0x0fb3000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

Entries read(const SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>>& snp)
{
    Entries out;
    auto map = find<MapT>(snp, map_id());
    REQUIRE(map);
    map->for_each([&](auto k, auto v) {
        out[k] = v;
    });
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

template <typename Snp>
void change(Snp& snp, std::mt19937_64& rng,
            int c, Entries& model)
{
    auto map = find<MapT>(snp, map_id());
    for (int k = 0; k < 150; k++) {
        int64_t key = static_cast<int64_t>(rng() % 30000);
        if (rng() % 4 == 0) {
            map->remove_key(key);
            model.erase(key);
        }
        else {
            map->upsert_key(key, key * 7 + c);
            model[key] = key * 7 + c;
        }
    }
}

constexpr uint64_t REGION = 64ull << 20;
constexpr uint64_t STORE = 4ull << 20;

}

TEST_CASE("cow: the BlockMap's dead IDs are removed in sweeps", "[store][cow]")
{
    introspect::store::init_memoria();

    store::AlignedBuffer region(REGION);
    std::vector<uint8_t> crash_image;
    Entries model, crash_model;
    std::mt19937_64 rng(11);
    {
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE),
                                           SWMRProfileKind::COW);
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = create(snp, MapT(), map_id());
                for (int64_t k = 0; k < 20000; k++) {
                    map->upsert_key(k, k);
                    model[k] = k;
                }
            }));
        }

        SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>> reader;
        Entries reader_model;
        for (int c = 0; c < 400; c++)
        {
            // A prepared commit rolled back: its sweep and its frees are
            // forgotten, the store's dead IDs are as before.
            if (c % 37 == 5) {
                auto snp = ::memoria::store::internal::begin(*st);
                Entries scratch = model;
                change(snp, rng, c, scratch);
                ::memoria::store::internal::prepare(snp, ConsistencyPoint::NO);
                ::memoria::store::internal::rollback(snp);
                REQUIRE(check(st).empty());
            }

            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(c % 10 == 0 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                change(snp, rng, c, model);
            }));

            // A reader of an old snapshot across sweeps.
            if (c == 50) {
                reader = st->open();
                reader_model = model;
            }
            if (c == 300) {
                CHECK(read(reader) == reader_model);
                reader.reset();
            }

            if (c % 25 == 24) {
                REQUIRE(read(st->open()) == model);
                REQUIRE(check(st).empty());
            }

            // The image a crash after this consistency point leaves, with
            // some commits after it.
            if (c == 330) {
                crash_model = model;
            }
            if (c == 335) {
                crash_image.assign(region.span().data(), region.span().data() + REGION);
            }
        }
        st->close();
    }

    // Opened clean: the dead IDs found again.
    {
        auto st = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()),
                                         SWMRProfileKind::COW);
        CHECK(read(st->open()) == model);
        CHECK(check(st).empty());
        for (int c = 0; c < 60; c++) {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::NO);
                change(snp, rng, 1000 + c, model);
            }));
        }
        CHECK(read(st->open()) == model);
        CHECK(check(st).empty());
        st->close();
    }

    // From the crash image: the last consistency point, and the dead IDs
    // of a recovery.
    {
        std::memcpy(region.span().data(), crash_image.data(), REGION);
        auto st = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()),
                                         SWMRProfileKind::COW);
        CHECK(read(st->open()) == crash_model);
        CHECK(check(st).empty());
        for (int c = 0; c < 60; c++) {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::NO);
                change(snp, rng, 2000 + c, crash_model);
            }));
        }
        CHECK(read(st->open()) == crash_model);
        CHECK(check(st).empty());
        st->close();
    }
}

// B9 (docs/cow-block-ids.md): commits that each free more IDs than a sweep's
// minimum (512). The sweeps keep up: the BlockMap stays within a bound of
// the blocks it maps (B6 removed 512 a commit, and the dead IDs grew without
// one: this test's BlockMap reached 17,394 entries for 1,078 blocks).
TEST_CASE("cow: the sweeps keep up with commits that free many IDs", "[store][cow]")
{
    introspect::store::init_memoria();

    store::AlignedBuffer region(REGION);
    auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE),
                                       SWMRProfileKind::COW);
    constexpr int64_t KEYS = 200000;
    Entries model;
    {
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = create(snp, MapT(), map_id());
            int64_t next = 0;
            map->append([&](auto& buf) {
                for (int c = 0; c < 10000 && next < KEYS; c++, next++) {
                    buf.keys().append(next);
                    buf.values().append(next);
                    model[next] = next;
                }
                return next >= KEYS;
            });
        }));
    }

    auto blockmap_entries = [&]() {
        size_t n = 0;
        SWMRBlockMapEntry e;
        auto cursor = st->open()->inspect_block_map();
        while (cursor->next(e)) {
            n++;
        }
        return n;
    };
    auto mapped_blocks = [&]() {
        size_t n = 0;
        InspectBlockInfo<CoreApiProfile> b;
        auto cursor = st->open()->inspect_blocks({});
        while (cursor->next(b)) {
            n++;
        }
        return n;
    };

    std::mt19937_64 rng(5);
    for (int c = 0; c < 40; c++)
    {
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = find<MapT>(snp, map_id());
            for (int k = 0; k < 4000; k++) {
                int64_t key = static_cast<int64_t>(rng() % KEYS);
                map->upsert_key(key, key + c);
                model[key] = key + c;
            }
        }));
    }

    REQUIRE(read(st->open()) == model);
    REQUIRE(check(st).empty());
    // Live IDs, the dead quarter, and what a commit adds before its sweep.
    const size_t blocks = mapped_blocks();
    CHECK(blockmap_entries() <= 2 * blocks + 4096);
    st->close();
}

// B3, B7, B8: a rolled-back snapshot's IDs are given again by the next one,
// at other positions. The store's placement cache holds committed IDs only,
// so the next snapshot's blocks resolve to their own positions; a reader of
// an older snapshot reads through all of it.
TEST_CASE("cow: IDs given again after rollbacks resolve to their new blocks", "[store][cow]")
{
    introspect::store::init_memoria();

    store::AlignedBuffer region(REGION);
    auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE),
                                       SWMRProfileKind::COW);
    Entries model;
    {
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = create(snp, MapT(), map_id());
            for (int64_t k = 0; k < 20000; k++) {
                map->upsert_key(k, k);
                model[k] = k;
            }
        }));
    }

    auto reader = st->open();
    const Entries reader_model = model;

    std::mt19937_64 rng(17);
    for (int c = 0; c < 60; c++)
    {
        auto snp = ::memoria::store::internal::begin(*st);
        Entries scratch = model;
        // Enough changes for a refill and a sweep in most commits.
        for (int r = 0; r < 8; r++) {
            change(snp, rng, c, scratch);
        }
        switch (c % 4) {
            case 0:
                ::memoria::store::internal::rollback(snp);
                break;
            case 1:
                ::memoria::store::internal::prepare(snp, c % 8 == 1 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                ::memoria::store::internal::rollback(snp);
                break;
            default:
                ::memoria::store::internal::commit(snp, c % 3 == 0 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                model = std::move(scratch);
        }

        REQUIRE(read(st->open()) == model);
        if (c % 10 == 9) {
            REQUIRE(read(reader) == reader_model);
            REQUIRE(check(st).empty());
        }
    }

    reader.reset();
    REQUIRE(check(st).empty());
    st->close();

    auto st2 = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()), SWMRProfileKind::COW);
    CHECK(read(st2->open()) == model);
    CHECK(check(st2).empty());
    st2->close();
}

// B8, B9: running out of space while the new IDs are appended or a sweep
// rewrites the BlockMap fails the snapshot; a rollback leaves the store as
// its last commit made it, and it goes on.
TEST_CASE("cow: out of space in the BlockMap's batches fails the snapshot, a rollback keeps the store", "[store][cow]")
{
    introspect::store::init_memoria();

    constexpr uint64_t SMALL = 8ull << 20;
    store::AlignedBuffer region(SMALL);
    auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE),
                                       SWMRProfileKind::COW);
    Entries model;
    {
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            create(snp, MapT(), map_id());
        }));
    }

    std::mt19937_64 rng(23);
    int failures = 0;
    int64_t next = 0;
    for (int c = 0; c < 400 && failures < 6; c++)
    {
        Entries scratch = model;
        bool failed = false;
        // A failed mutation throws out of write(), a failed commit is its
        // error; write() rolls back either way.
        try {
            auto r = st->write([&](auto& snp) {
                snp.set_consistency_point(c % 5 == 0 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                auto map = find<MapT>(snp, map_id());
                // Grow until the space runs out, then rewrite what is there.
                if (failures == 0) {
                    for (int k = 0; k < 2000; k++, next++) {
                        map->upsert_key(next, next);
                        scratch[next] = next;
                    }
                }
                else {
                    for (int k = 0; k < 3000; k++) {
                        int64_t key = static_cast<int64_t>(rng() % static_cast<uint64_t>(next));
                        map->upsert_key(key, key + c);
                        scratch[key] = key + c;
                    }
                }
            });
            failed = !r.has_value();
        }
        catch (...) {
            failed = true;
        }

        if (failed) {
            failures++;
            // Make room: remove the largest fifth of the keys, a range (a
            // removal scattered over the tree copies all of it, and a full
            // copy-on-write store has no room for that). An upsert refused
            // for space leaves the room of removals: a range's removal
            // reserves two paths, an upsert one and one more for removals.
            Entries room = model;
            try {
                value_or_throw(st->write([&](auto& snp2) {
                    snp2.set_consistency_point(ConsistencyPoint::YES);
                    auto map = find<MapT>(snp2, map_id());
                    const auto size = map->size();
                    map->remove_from(size - size / 5);
                    for (int64_t r = 0; r < size / 5; r++) {
                        room.erase(std::prev(room.end()));
                    }
                }));
                model = std::move(room);
                next = model.empty() ? 0 : model.rbegin()->first + 1;
            }
            catch (const std::exception& ex) {
                FAIL("removing keys of a full store: " << ex.what() << "; failure " << failures << ", commit " << c);
            }
        }
        else {
            model = std::move(scratch);
        }

        REQUIRE(read(st->open()) == model);
        REQUIRE(check(st).empty());
    }
    CHECK(failures > 0);
    st->close();

    auto st2 = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()), SWMRProfileKind::COW);
    CHECK(read(st2->open()) == model);
    CHECK(check(st2).empty());
    st2->close();
}

// docs/error-model.md: OUT_OF_SPACE from a reservation leaves the snapshot
// usable, so what it did before commits. A store in a RAM region filled to
// its end, every kind: each snapshot upserts until a mutation is refused,
// then commits; the store checks clean and reopens with the model.
TEST_CASE("stores: a snapshot refused a mutation for space commits what it did", "[store]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        constexpr uint64_t SMALL = 8ull << 20;
        store::AlignedBuffer region(SMALL);
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE), kind);
        Entries model;
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                create(snp, MapT(), map_id());
            }));
        }

        std::mt19937_64 rng(31);
        int64_t next = 0;
        int refused = 0;
        for (int c = 0; c < 200 && refused < 8; c++)
        {
            Entries scratch = model;
            bool was_refused = false;
            auto committed = st->write([&](auto& snp) {
                snp.set_consistency_point(c % 3 == 0 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                auto map = find<MapT>(snp, map_id());
                for (int k = 0; k < 3000; k++) {
                    // New keys until the first refusal, then updates of old ones.
                    int64_t key = refused == 0 ? next : static_cast<int64_t>(rng() % static_cast<uint64_t>(next));
                    try {
                        map->upsert_key(key, key + c);
                    }
                    catch (const std::exception& ex) {
                        INFO(ex.what());
                        REQUIRE_FALSE(snp.is_failed());
                        was_refused = true;
                        break;
                    }
                    scratch[key] = key + c;
                    if (refused == 0) {
                        next++;
                    }
                }
            });
            if (!committed) {
                FAIL("the commit after " << (was_refused ? "a refusal" : "no refusal") << " failed: "
                     << to_string(committed.error()) << "; commit " << c);
            }
            model = std::move(scratch);
            refused += was_refused;

            REQUIRE(read(st->open()) == model);
            if (c % 5 == 0 || was_refused) {
                const std::string errors = check(st);
                INFO(errors);
                REQUIRE(errors.empty());
            }
        }
        CHECK(refused > 0);
        st->close();

        auto st2 = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()), kind);
        CHECK(read(st2->open()) == model);
        CHECK(check(st2).empty());
        st2->close();
    }
}

// The room of removals: a store refused an insert for space removes a range
// (remove_from() reserves two paths) and commits, over and over, with nodes of
// 4K and of 64K, in every kind.
TEST_CASE("stores: a store refused an insert for space removes", "[store]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    for (int32_t block_size: {4096, 65536})
    {
        INFO("kind " << static_cast<int>(kind) << ", block size " << block_size);
        constexpr uint64_t SMALL = 8ull << 20;
        store::AlignedBuffer region(SMALL);
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE), kind);
        Entries model;
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = create(snp, MapT(), map_id());
                map->set_new_block_size(block_size);
            }));
        }

        int64_t next = 0;
        int refused = 0;
        for (int c = 0; c < 400 && refused < 6; c++)
        {
            INFO("commit " << c << ", refused " << refused);
            Entries scratch = model;
            bool was_refused = false;
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(c % 2 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                auto map = find<MapT>(snp, map_id());
                for (int k = 0; k < 5000; k++) {
                    try {
                        map->upsert_key(next, next + c);
                    }
                    catch (const std::exception& ex) {
                        INFO(ex.what());
                        REQUIRE_FALSE(snp.is_failed());
                        was_refused = true;
                        break;
                    }
                    scratch[next] = next + c;
                    next++;
                }
            }));
            model = std::move(scratch);

            if (was_refused) {
                refused++;
                value_or_throw(st->write([&](auto& snp2) {
                    snp2.set_consistency_point(ConsistencyPoint::YES);
                    auto map2 = find<MapT>(snp2, map_id());
                    const auto size = map2->size();
                    try {
                        map2->remove_from(size - size / 4);
                    }
                    catch (const std::exception& ex) {
                        FAIL("the removal after a refusal: " << ex.what());
                    }
                    model.erase(std::next(model.begin(), size - size / 4), model.end());
                }));
                next = model.empty() ? 0 : model.rbegin()->first + 1;
                const std::string errors = check(st);
                INFO(errors);
                REQUIRE(errors.empty());
            }
            REQUIRE(read(st->open()) == model);
        }
        CHECK(refused > 0);
        st->close();

        auto st2 = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()), kind);
        CHECK(read(st2->open()) == model);
        CHECK(check(st2).empty());
        st2->close();
    }
}

// The same with values of varying size (Map<BigInt, Varchar>, values up to
// 1.5K): updates that grow and shrink entries, refusals, commits, removals.
TEST_CASE("stores: varchar values in a store refused for space", "[store]")
{
    introspect::store::init_memoria();
    using VMapT = Map<BigInt, Varchar>;
    using VEntries = std::map<int64_t, std::string>;

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        constexpr uint64_t SMALL = 8ull << 20;
        store::AlignedBuffer region(SMALL);
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE), kind);
        VEntries model;
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                create(snp, VMapT(), map_id());
            }));
        }
        auto read_v = [&](auto snp) {
            VEntries out;
            auto map = find<VMapT>(snp, map_id());
            map->for_each([&](int64_t k, const auto& v) { out[k] = std::string(v); });
            return out;
        };

        std::mt19937_64 rng(7);
        int refused = 0;
        int64_t next = 0;
        for (int c = 0; c < 300 && refused < 6; c++)
        {
            INFO("commit " << c << ", refused " << refused);
            VEntries scratch = model;
            bool was_refused = false;
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(c % 2 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                auto map = find<VMapT>(snp, map_id());
                for (int k = 0; k < 400; k++) {
                    const bool update = !scratch.empty() && rng() % 3 == 0;
                    const int64_t key = update ? static_cast<int64_t>(rng() % static_cast<uint64_t>(next)) : next;
                    const std::string value(static_cast<size_t>(rng() % 1500), static_cast<char>('a' + rng() % 26));
                    try {
                        map->upsert_key(key, value);
                    }
                    catch (const std::exception& ex) {
                        INFO(ex.what());
                        REQUIRE_FALSE(snp.is_failed());
                        was_refused = true;
                        break;
                    }
                    scratch[key] = value;
                    if (!update) {
                        next++;
                    }
                }
            }));
            model = std::move(scratch);

            if (was_refused) {
                refused++;
                value_or_throw(st->write([&](auto& snp2) {
                    snp2.set_consistency_point(ConsistencyPoint::YES);
                    auto map2 = find<VMapT>(snp2, map_id());
                    const auto size = map2->size();
                    try {
                        map2->remove_from(size - size / 3);
                    }
                    catch (const std::exception& ex) {
                        FAIL("the removal after a refusal: " << ex.what());
                    }
                    model.erase(std::next(model.begin(), size - size / 3), model.end());
                }));
                next = model.empty() ? 0 : model.rbegin()->first + 1;
                const std::string errors = check(st);
                INFO(errors);
                REQUIRE(errors.empty());
            }
            REQUIRE((read_v(st->open()) == model));
        }
        CHECK(refused > 0);
        st->close();

        auto st2 = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()), kind);
        CHECK((read_v(st2->open()) == model));
        CHECK(check(st2).empty());
        st2->close();
    }
}

// A batch (append) that runs out of the device's space in the middle: the
// snapshot fails (docs/error-model.md: a batch reserves a path), a rollback
// keeps the store, which commits on, checks clean and reopens.
TEST_CASE("stores: a batch out of space fails the snapshot, a rollback keeps the store", "[store]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        constexpr uint64_t SMALL = 8ull << 20;
        store::AlignedBuffer region(SMALL);
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE), kind);
        Entries model;
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = create(snp, MapT(), map_id());
                for (int64_t k = 0; k < 20000; k++) {
                    map->upsert_key(k, k);
                    model[k] = k;
                }
            }));
        }

        bool failed = false;
        {
            int64_t next = 20000;
            // A failed mutation throws out of write(), a failed commit is its
            // error; write() rolls back either way.
            try {
                auto r = st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    auto map = find<MapT>(snp, map_id());
                    map->append([&](auto& buf) {
                        for (int c = 0; c < 4096; c++, next++) {
                            buf.keys().append(next);
                            buf.values().append(next);
                        }
                        return next >= 20000 + 4'000'000;
                    });
                });
                failed = !r.has_value();
            }
            catch (const std::exception& ex) {
                INFO(ex.what());
                failed = true;
            }
        }
        CHECK(failed);

        REQUIRE(read(st->open()) == model);
        for (int c = 0; c < 3; c++) {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = find<MapT>(snp, map_id());
                for (int64_t k = 0; k < 500; k++) {
                    map->upsert_key(k * 13 % 20000, c);
                    model[k * 13 % 20000] = c;
                }
            }));
        }
        REQUIRE(read(st->open()) == model);
        const std::string errors = check(st);
        INFO(errors);
        CHECK(errors.empty());
        st->close();

        auto st2 = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()), kind);
        CHECK(read(st2->open()) == model);
        CHECK(check(st2).empty());
        st2->close();
    }
}

// Containers made and dropped, in one snapshot and across commits,
// rollbacks among them: the store checks clean after each commit and after
// a reopen, and the survivors read back.
TEST_CASE("stores: containers created and dropped", "[store][cow]")
{
    introspect::store::init_memoria();

    auto id_of = [](uint64_t n) {
        UID256 id(0x0fb4000000000000ull + n, 0x0fb4000000000001ull, 0x0fb4000000000001ull, 0x0fb4000000000001ull);
        id.set_type(UID256::Type::TYPE1);
        return CtrID(id);
    };

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        // Map does not clone (ctr_clone: "not supported for this container").
        const bool clones = false;
        store::AlignedBuffer region(REGION);
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE), kind);
        std::map<uint64_t, Entries> model;
        std::mt19937_64 rng(11);
        uint64_t next_id = 1;

        auto fill = [&](auto& map, Entries& m, int64_t base, int64_t n) {
            for (int64_t k = 0; k < n; k++) {
                map->upsert_key(base + k, k);
                m[base + k] = k;
            }
        };

        for (int c = 0; c < 30; c++)
        {
            INFO("commit " << c);
            auto scratch = model;
            bool rolled_back = false;
            auto r = st->write([&](auto& snp) {
                const int ops = 1 + static_cast<int>(rng() % 4);
                for (int o = 0; o < ops; o++) {
                    const uint64_t what = rng() % 5;
                    if (what <= 1 || scratch.empty()) {
                        const uint64_t n = next_id++;
                        auto map = create(snp, MapT(), id_of(n));
                        fill(map, scratch[n], 0, static_cast<int64_t>(rng() % 3000));
                    }
                    else if (what == 2 && clones) {
                        auto from = std::next(scratch.begin(), static_cast<ptrdiff_t>(rng() % scratch.size()));
                        const uint64_t n = next_id++;
                        snp.clone_ctr(id_of(from->first), id_of(n));
                        scratch[n] = from->second;
                        // The clone and its source change apart.
                        auto map = find<MapT>(snp, id_of(n));
                        fill(map, scratch[n], 5000, 200);
                    }
                    else if (what == 3) {
                        auto victim = std::next(scratch.begin(), static_cast<ptrdiff_t>(rng() % scratch.size()));
                        REQUIRE(snp.drop_ctr(id_of(victim->first)));
                        scratch.erase(victim);
                    }
                    else {
                        auto victim = std::next(scratch.begin(), static_cast<ptrdiff_t>(rng() % scratch.size()));
                        auto map = find<MapT>(snp, id_of(victim->first));
                        fill(map, victim->second, static_cast<int64_t>(rng() % 4000), 300);
                    }
                }
                if (rng() % 5 == 0) {
                    rolled_back = true;
                    snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
                    return;
                }
                snp.set_consistency_point(rng() % 2 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
            });
            if (!rolled_back) {
                value_or_throw(std::move(r));
                model = std::move(scratch);
            }

            auto ro = st->open();
            for (const auto& [n, m]: model) {
                auto map = find<MapT>(ro, id_of(n));
                REQUIRE(map);
                Entries got;
                map->for_each([&](auto k, auto v) { got[k] = v; });
                REQUIRE(got == m);
            }
            const std::string errors = check(st);
            INFO(errors);
            REQUIRE(errors.empty());
        }
        st->close();

        auto st2 = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()), kind);
        auto ro = st2->open();
        for (const auto& [n, m]: model) {
            auto map = find<MapT>(ro, id_of(n));
            REQUIRE(map);
            Entries got;
            map->for_each([&](auto k, auto v) { got[k] = v; });
            CHECK(got == m);
        }
        CHECK(check(st2).empty());
        st2->close();
    }
}

// Nodes of several sizes (allocations at levels above 0) on several
// branches, snapshots and branches removed, in a store that stays small:
// each commit checks clean, and so does a reopen.
TEST_CASE("stores: large nodes on branches, removed", "[store][cow]")
{
    introspect::store::init_memoria();

    auto id_of = [](uint64_t n) {
        UID256 id(0x0fb6000000000000ull + n, 0x0fb6000000000001ull, 0x0fb6000000000001ull, 0x0fb6000000000001ull);
        id.set_type(UID256::Type::TYPE1);
        return CtrID(id);
    };

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        store::AlignedBuffer region(REGION);
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE), kind);
        // branch -> container -> entries
        std::map<std::string, std::map<uint64_t, Entries>> model;
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                const int32_t sizes[] = {4096, 16384, 65536};
                for (uint64_t n = 0; n < 3; n++) {
                    auto map = create(snp, MapT(), id_of(n));
                    map->set_new_block_size(sizes[n]);
                    for (int64_t k = 0; k < 4000; k++) {
                        map->upsert_key(k, k);
                        model["main"][n][k] = k;
                    }
                }
            }));
        }

        std::mt19937_64 rng(5);
        int branch_no = 0;
        for (int c = 0; c < 60; c++)
        {
            INFO("commit " << c);
            const uint64_t what = rng() % 6;
            if (what == 0 && model.size() < 4) {
                const std::string from = std::next(model.begin(), static_cast<ptrdiff_t>(rng() % model.size()))->first;
                const std::string name = "b" + std::to_string(branch_no++);
                value_or_throw(st->write_branch_from(U8String(from), U8String(name), [&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                }));
                model[name] = model[from];
            }
            else if (what == 1 && model.size() > 1) {
                auto victim = std::next(model.begin(), static_cast<ptrdiff_t>(rng() % model.size()));
                if (victim->first != "main") {
                    value_or_throw(st->write([&](auto& snp) {
                        snp.set_consistency_point(ConsistencyPoint::YES);
                        REQUIRE(snp.remove_branch(U8String(victim->first)));
                    }));
                    model.erase(victim);
                }
            }
            else {
                auto br = std::next(model.begin(), static_cast<ptrdiff_t>(rng() % model.size()));
                value_or_throw(st->write(U8String(br->first), [&](auto& snp) {
                    snp.set_consistency_point(rng() % 3 ? ConsistencyPoint::NO : ConsistencyPoint::YES);
                    for (auto& [n, m]: br->second) {
                        auto map = find<MapT>(snp, id_of(n));
                        for (int k = 0; k < 200; k++) {
                            const int64_t key = static_cast<int64_t>(rng() % 12000);
                            if (rng() % 3 == 0) {
                                map->remove_key(key);
                                m.erase(key);
                            }
                            else {
                                map->upsert_key(key, key + c);
                                m[key] = key + c;
                            }
                        }
                    }
                }));
            }

            for (const auto& [b, ctrs]: model) {
                auto ro = st->open(U8String(b));
                for (const auto& [n, m]: ctrs) {
                    auto map = find<MapT>(ro, id_of(n));
                    REQUIRE(map);
                    Entries got;
                    map->for_each([&](auto k, auto v) { got[k] = v; });
                    REQUIRE(got == m);
                }
            }
            const std::string errors = check(st);
            INFO(errors);
            REQUIRE(errors.empty());
        }
        st->close();

        auto st2 = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()), kind);
        for (const auto& [b, ctrs]: model) {
            auto ro = st2->open(U8String(b));
            for (const auto& [n, m]: ctrs) {
                auto map = find<MapT>(ro, id_of(n));
                REQUIRE(map);
                Entries got;
                map->for_each([&](auto k, auto v) { got[k] = v; });
                CHECK(got == m);
            }
        }
        CHECK(check(st2).empty());
        st2->close();
    }
}

// Two phases: prepare() and then a rollback instead of the commit, or the
// snapshot dropped, in every kind, with and without a consistency point. The store goes on as if the
// snapshot never was: later commits, a check, and a reopen.
TEST_CASE("stores: a prepared snapshot rolled back", "[store][cow]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    for (ConsistencyPoint cp: {ConsistencyPoint::YES, ConsistencyPoint::NO})
    {
        INFO("kind " << static_cast<int>(kind) << ", cp " << static_cast<int>(cp));
        store::AlignedBuffer region(REGION);
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE), kind);
        std::mt19937_64 rng(23);
        Entries model;
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = create(snp, MapT(), map_id());
                for (int64_t k = 0; k < 10000; k++) {
                    map->upsert_key(k, k);
                    model[k] = k;
                }
            }));
        }
        for (int c = 0; c < 40; c++)
        {
            INFO("commit " << c);
            auto snp = ::memoria::store::internal::begin(*st);
            Entries scratch = model;
            change(snp, rng, c, scratch);
            if (c % 3 == 1) {
                ::memoria::store::internal::prepare(snp, cp);
                ::memoria::store::internal::rollback(snp);
            }
            else if (c % 6 == 2) {
                // Dropped without a rollback: the destructor rolls back (it
                // called a virtual of the destroyed derived class: abort).
                ::memoria::store::internal::prepare(snp, cp);
                snp.reset();
            }
            else {
                ::memoria::store::internal::commit(snp, c % 2 ? cp : ConsistencyPoint::YES);
                model = std::move(scratch);
            }
            REQUIRE(read(st->open()) == model);
            const std::string errors = check(st);
            INFO(errors);
            REQUIRE(errors.empty());
        }
        st->close();
        auto st2 = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()), kind);
        CHECK(read(st2->open()) == model);
        CHECK(check(st2).empty());
        st2->close();
    }
}

// B6: a store opened for inspection (read-only) knows its dead IDs too, so
// that check() does not take the BlockMap's dead entries for lost ones.
TEST_CASE("cow: an inspected store checks clean with dead IDs in its BlockMap", "[store][cow]")
{
    introspect::store::init_memoria();

    store::AlignedBuffer region(REGION);
    std::mt19937_64 rng(3);
    Entries model;
    {
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE),
                                           SWMRProfileKind::COW);
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = create(snp, MapT(), map_id());
                for (int64_t k = 0; k < 20000; k++) {
                    map->upsert_key(k, k);
                    model[k] = k;
                }
            }));
        }
        // A few commits: dead IDs, fewer than a sweep's trigger.
        for (int c = 0; c < 4; c++) {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                change(snp, rng, c, model);
            }));
        }
        st->close();
    }

    auto st = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()), SWMRProfileKind::COW, true);
    CHECK(read(st->open()) == model);
    const std::string errors = check(st);
    INFO(errors);
    CHECK(errors.empty());
}

// R6 (docs/raw-device-design.md): the blocks prepare() frees are forgotten
// by the cache at commit(), not at prepare(). A rollback after prepare()
// keeps the snapshots that prepare() evicted and the head's blocks it freed,
// and their bytes may be in the cache only (a forgotten dirty block was
// never written: the store read garbage, and crashed in check()).
TEST_CASE("stores: a rollback after prepare() keeps what prepare() freed", "[store]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        DYNAMIC_SECTION(static_cast<int>(kind)) {
            store::AlignedBuffer region(REGION);
            Entries model;
            std::mt19937_64 rng(5);
            auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE), kind);
            {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    auto map = create(snp, MapT(), map_id());
                    for (int64_t k = 0; k < 20000; k++) {
                        map->upsert_key(k, k);
                        model[k] = k;
                    }
                }));
            }
            for (int c = 0; c < 80; c++)
            {
                if (c % 3 == 1) {
                    auto snp = ::memoria::store::internal::begin(*st);
                    Entries scratch = model;
                    change(snp, rng, c, scratch);
                    ::memoria::store::internal::prepare(snp, c % 2 ? ConsistencyPoint::NO : ConsistencyPoint::YES);
                    ::memoria::store::internal::rollback(snp);
                    REQUIRE(read(st->open()) == model);
                    REQUIRE(check(st).empty());
                }
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(c % 5 == 0 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                    change(snp, rng, c, model);
                }));
            }
            CHECK(read(st->open()) == model);
            CHECK(check(st).empty());
            st->close();

            auto st2 = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()), kind);
            CHECK(read(st2->open()) == model);
            CHECK(check(st2).empty());
            st2->close();
        }
    }
}

// A rollback after prepare(YES): the consistency point is on disk, and the
// process forgets it ("only this process forgets the snapshot"). A crash
// before the next consistency point would open the store at it, whose
// blocks the commits after the rollback reuse: the rollback makes its header
// slot unusable, and the store opens at the consistency point before.
TEST_CASE("stores: a crash after a rolled-back consistency point", "[store]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        DYNAMIC_SECTION(static_cast<int>(kind)) {
            store::AlignedBuffer region(REGION);
            Entries model, prepared, base;
            std::mt19937_64 rng(9);
            std::vector<uint8_t> image;
            {
                auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE), kind);
                {
                    value_or_throw(st->write([&](auto& snp) {
                        snp.set_consistency_point(ConsistencyPoint::YES);
                        auto map = create(snp, MapT(), map_id());
                        for (int64_t k = 0; k < 20000; k++) {
                            map->upsert_key(k, k);
                            model[k] = k;
                        }
                    }));
                }
                base = model;
                {
                    auto snp = ::memoria::store::internal::begin(*st);
                    prepared = model;
                    change(snp, rng, 1, prepared);
                    ::memoria::store::internal::prepare(snp, ConsistencyPoint::YES);
                    ::memoria::store::internal::rollback(snp);
                }
                for (int c = 0; c < 30; c++) {
                    value_or_throw(st->write([&](auto& snp) {
                        snp.set_consistency_point(ConsistencyPoint::NO);
                        change(snp, rng, 100 + c, model);
                    }));
                }
                image.assign(region.span().data(), region.span().data() + REGION);
                st->close();
            }
            std::memcpy(region.span().data(), image.data(), REGION);
            auto st = open_device_swmr_store(std::make_unique<store::RamDevice>(region.span()), kind);
            auto content = read(st->open());
            CHECK(content == base);
            CHECK(check(st).empty());
            st->close();
        }
    }
}

// The same with file stores and a small cache: the commits after the
// rollback write blocks to the file before any header (evictions), so the
// image of a crash has their writes.
TEST_CASE("stores: a crash after a rolled-back consistency point, small cache", "[store]")
{
    introspect::store::init_memoria();
    using Basic = SharedPtr<IBasicSWMRStore<CoreApiProfile>>;
    struct Kind {
        const char* name;
        std::function<Basic(const std::string&, const SWMRParams&)> create, open;
    };
    const Kind kinds[] = {
        {"Cow", [](auto& p, auto& pr) -> Basic { return create_swmr_store(p, pr); },
                [](auto& p, auto& pr) -> Basic { return open_swmr_store(p, pr); }},
        {"CowLite", [](auto& p, auto& pr) -> Basic { return create_lite_swmr_store(p, pr); },
                    [](auto& p, auto& pr) -> Basic { return open_lite_swmr_store(p, pr); }},
        {"OLTP", [](auto& p, auto& pr) -> Basic { return create_oltp_store(p, pr); },
                 [](auto& p, auto& pr) -> Basic { return open_oltp_store(p, pr); }},
    };
    const char* tmp = std::getenv("TMPDIR");
    const std::filesystem::path dir = tmp ? tmp : "/tmp";
    for (const Kind& kind: kinds)
    {
        DYNAMIC_SECTION(kind.name) {
            const std::string path = (dir / (std::string("cow_blockmap_small_cache_") + kind.name + ".mma")).string();
            const std::string crash = path + ".crash";
            std::filesystem::remove(path);
            std::filesystem::remove(crash);
            const SWMRParams params = SWMRParams(16).cache_size(1ull << 20);

            Entries base, prepared;
            std::mt19937_64 rng(13);
            {
                auto st = kind.create(path, params);
                {
                    value_or_throw(st->write([&](auto& snp) {
                        snp.set_consistency_point(ConsistencyPoint::YES);
                        auto map = create(snp, MapT(), map_id());
                        for (int64_t k = 0; k < 20000; k++) {
                            map->upsert_key(k, k);
                            base[k] = k;
                        }
                    }));
                }
                {
                    auto snp = ::memoria::store::internal::begin(*st);
                    prepared = base;
                    change(snp, rng, 1, prepared);
                    ::memoria::store::internal::prepare(snp, ConsistencyPoint::YES);
                    ::memoria::store::internal::rollback(snp);
                }
                Entries model = base;
                for (int c = 0; c < 40; c++) {
                    value_or_throw(st->write([&](auto& snp) {
                        snp.set_consistency_point(ConsistencyPoint::NO);
                        change(snp, rng, 100 + c, model);
                    }));
                }
                std::filesystem::copy_file(path, crash);
            }
            auto st = kind.open(crash, SWMRParams());
            auto content = read(st->open());
            // The rolled-back consistency point's slot is unusable: the one
            // before it opens.
            CHECK(content == base);
            std::string errors;
            st->check([&](CheckSeverity sev, const U8String& msg) {
                if (sev == CheckSeverity::ERROR) {
                    errors += msg.to_std_string() + "; ";
                }
            });
            CHECK(errors.empty());
            st.reset();
            std::filesystem::remove(path);
            std::filesystem::remove(crash);
        }
    }
}

