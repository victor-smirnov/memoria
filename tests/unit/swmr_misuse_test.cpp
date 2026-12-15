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

// Misuse of stores and snapshots: calls out of order, names that do not
// exist, objects used after their snapshot ended. Each fails with an error
// in the user's terms or does what it says; none crashes, and the store goes
// on: later commits, a clean check, a reopen.

#include <unistd.h>
#include <memoria/store/internal/writer.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>
#include <memoria/fibers/fibers.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <random>
#include <vector>
#include <string>

using namespace memoria;
using namespace memoria::store;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Entries = std::map<int64_t, int64_t>;
using StorePtr = SharedPtr<ISWMRStore<CoreApiProfile>>;

CtrID map_id(uint64_t n = 1) {
    UID256 id(0x0fb8000000000000ull + n, 0x0fb8000000000001ull, 0x0fb8000000000001ull, 0x0fb8000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

Entries read(const StorePtr& st)
{
    Entries out;
    auto map = find<MapT>(st->open(), map_id());
    REQUIRE(map);
    map->for_each([&](auto k, auto v) { out[k] = v; });
    return out;
}

// Equal, or a short account of the difference.
std::string diff(const Entries& got, const Entries& want)
{
    if (got == want) {
        return "";
    }
    std::string out = "got " + std::to_string(got.size()) + " entries, want " + std::to_string(want.size());
    for (const auto& [k, v]: want) {
        auto ii = got.find(k);
        if (ii == got.end() || ii->second != v) {
            out += "; first wrong key " + std::to_string(k);
            break;
        }
    }
    for (const auto& [k, v]: got) {
        if (!want.contains(k)) {
            out += "; first extra key " + std::to_string(k);
            break;
        }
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

struct Case {
    const char* name;
    // Runs the misuse; may throw. `model` is what the store must hold after.
    std::function<void (StorePtr&, Entries& model)> fn;
    bool closes{false};
};

void put(const SharedPtr<ISWMRStoreWritableSnapshot<CoreApiProfile>>& snp, Entries& m, int64_t from, int64_t n)
{
    auto map = find<MapT>(snp, map_id());
    for (int64_t k = from; k < from + n; k++) {
        map->upsert_key(k, k + 1);
        m[k] = k + 1;
    }
}

}

TEST_CASE("misuse of stores and snapshots fails in the user's terms, the store goes on", "[store][swmr]")
{
    introspect::store::init_memoria();

    using WPtr = SharedPtr<ISWMRStoreWritableSnapshot<CoreApiProfile>>;
    const Case cases[] = {
        {"commit twice", [](StorePtr& st, Entries& m) {
            auto snp = ::memoria::store::internal::begin(*st); Entries s = m; put(snp, s, 0, 100);
            ::memoria::store::internal::commit(snp); m = s;
            ::memoria::store::internal::commit(snp);
        }},
        {"rollback after commit", [](StorePtr& st, Entries& m) {
            auto snp = ::memoria::store::internal::begin(*st); Entries s = m; put(snp, s, 0, 100);
            ::memoria::store::internal::commit(snp); m = s;
            ::memoria::store::internal::rollback(snp);
        }},
        {"a container used after its snapshot's commit", [](StorePtr& st, Entries& m) {
            auto snp = ::memoria::store::internal::begin(*st); Entries s = m;
            auto map = find<MapT>(snp, map_id());
            map->upsert_key(-1, -1); s[-1] = -1;
            ::memoria::store::internal::commit(snp); m = s;
            map->upsert_key(-2, -2);
        }},
        {"a container used after its snapshot's rollback", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(snp, map_id());
            map->upsert_key(-1, -1);
            ::memoria::store::internal::rollback(snp);
            map->upsert_key(-2, -2);
        }},
        {"a container read after its snapshot's rollback", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(snp, map_id());
            map->upsert_key(-1, -1);
            ::memoria::store::internal::rollback(snp);
            int64_t n = 0;
            map->for_each([&](auto, auto) { n++; });
        }},
        {"prepare twice", [](StorePtr& st, Entries& m) {
            auto snp = ::memoria::store::internal::begin(*st); Entries s = m; put(snp, s, 0, 100);
            ::memoria::store::internal::prepare(snp, ConsistencyPoint::YES);
            try { ::memoria::store::internal::prepare(snp, ConsistencyPoint::YES); } catch (...) { ::memoria::store::internal::commit(snp); m = s; throw; }
            ::memoria::store::internal::commit(snp); m = s;
        }},
        {"a mutation after prepare", [](StorePtr& st, Entries& m) {
            auto snp = ::memoria::store::internal::begin(*st); Entries s = m; put(snp, s, 0, 100);
            ::memoria::store::internal::prepare(snp, ConsistencyPoint::YES);
            try { put(snp, s, 50000, 10); } catch (...) { ::memoria::store::internal::commit(snp); m = s; for (int64_t k = 50000; k < 50010; k++) m.erase(k); throw; }
            ::memoria::store::internal::commit(snp); m = s;
        }},
        {"remove the head snapshot", [](StorePtr& st, Entries& m) {
            auto head = st->open()->snapshot_id();
            auto snp = ::memoria::store::internal::begin(*st);
            try { snp->remove_snapshot(head); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
            ::memoria::store::internal::commit(snp);
            (void)m;
        }},
        {"remove the writer's own snapshot", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            try { snp->remove_snapshot(snp->snapshot_id()); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
            ::memoria::store::internal::rollback(snp);
        }},
        {"remove an unknown snapshot", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            bool r = false;
            try { r = snp->remove_snapshot(UID256::make_random()); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
            CHECK_FALSE(r);
            ::memoria::store::internal::commit(snp);
        }},
        {"remove branch main", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            try { snp->remove_branch("main"); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
            ::memoria::store::internal::commit(snp);
        }},
        {"remove the writer's own branch", [](StorePtr& st, Entries&) {
            { auto snp = ::memoria::store::internal::branch_from(*st, "main", "b1"); ::memoria::store::internal::commit(snp); }
            auto snp = ::memoria::store::internal::begin(*st, "b1");
            try { snp->remove_branch("b1"); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
            ::memoria::store::internal::commit(snp);
        }},
        {"remove an unknown branch", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            bool r = true;
            try { r = snp->remove_branch("no-such-branch"); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
            CHECK_FALSE(r);
            ::memoria::store::internal::commit(snp);
        }},
        {"begin on an unknown branch", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st, "no-such-branch");
            ::memoria::store::internal::rollback(snp);
        }},
        {"open an unknown branch", [](StorePtr& st, Entries&) {
            auto snp = st->open("no-such-branch");
            if (snp) { find<MapT>(snp, map_id()); }
        }},
        {"open an unknown snapshot", [](StorePtr& st, Entries&) {
            auto snp = st->open(UID256::make_random());
            if (snp) { find<MapT>(snp, map_id()); }
        }},
        {"branch from main to main", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::branch_from(*st, "main", "main");
            ::memoria::store::internal::rollback(snp);
        }},
        {"branch to an existing branch", [](StorePtr& st, Entries&) {
            { auto snp = ::memoria::store::internal::branch_from(*st, "main", "b1"); ::memoria::store::internal::commit(snp); }
            auto snp = ::memoria::store::internal::branch_from(*st, "main", "b1");
            ::memoria::store::internal::rollback(snp);
        }},
        {"branch from an unknown branch", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::branch_from(*st, "no-such-branch", "b2");
            ::memoria::store::internal::rollback(snp);
        }},
        {"create an existing container", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            try { create(snp, MapT(), map_id()); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
            ::memoria::store::internal::rollback(snp);
        }},
        {"drop a container twice, then find it", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id(2));
            CHECK(snp->drop_ctr(map_id(2)));
            CHECK_FALSE(snp->drop_ctr(map_id(2)));
            CHECK_FALSE(snp->find(map_id(2)));
            ::memoria::store::internal::commit(snp);
        }},
        {"a dropped container's object used", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = create(snp, MapT(), map_id(2));
            map->upsert_key(1, 1);
            snp->drop_ctr(map_id(2));
            try { map->upsert_key(2, 2); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
            ::memoria::store::internal::rollback(snp);
        }},
        {"a read-only snapshot dropped, then read", [](StorePtr& st, Entries&) {
            auto ro = st->open();
            auto map = find<MapT>(ro, map_id());
            ro->drop();
            int64_t n = 0;
            map->for_each([&](auto, auto) { n++; });
        }},
        {"a node size not a power of two", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(snp, map_id());
            try { map->set_new_block_size(3000); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
            ::memoria::store::internal::rollback(snp);
        }},
        {"a node size of 0", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(snp, map_id());
            try { map->set_new_block_size(0); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
            ::memoria::store::internal::rollback(snp);
        }},
        {"a node size of 1 GiB", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(snp, map_id());
            try { map->set_new_block_size(1 << 30); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
            ::memoria::store::internal::rollback(snp);
        }},
        {"a node size of 1K, then updates", [](StorePtr& st, Entries& m) {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(snp, map_id());
            Entries s = m;
            try { map->set_new_block_size(1024); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
            put(snp, s, 0, 3000);
            ::memoria::store::internal::commit(snp); m = s;
        }},
        {"thresholds of 0 and of the maximum", [](StorePtr& st, Entries& m) {
            st->set_cp_allocation_threshold(0);
            st->set_cp_snapshot_threshold(0);
            for (int c = 0; c < 3; c++) { auto snp = ::memoria::store::internal::begin(*st); put(snp, m, c * 50, 50); ::memoria::store::internal::commit(snp); }
            st->set_cp_allocation_threshold(~uint64_t{0});
            st->set_cp_snapshot_threshold(~uint64_t{0});
            for (int c = 0; c < 3; c++) { auto snp = ::memoria::store::internal::begin(*st); put(snp, m, c * 50, 50); ::memoria::store::internal::commit(snp); }
        }},
        {"refill limits of 0 and of the maximum", [](StorePtr& st, Entries& m) {
            st->set_pool_refill_limit(0);
            { auto snp = ::memoria::store::internal::begin(*st); put(snp, m, 0, 3000); ::memoria::store::internal::commit(snp); }
            st->set_pool_refill_limit(~uint64_t{0});
            { auto snp = ::memoria::store::internal::begin(*st); put(snp, m, 3000, 3000); ::memoria::store::internal::commit(snp); }
        }},
        {"trim with min_run of 0 and of the maximum", [](StorePtr& st, Entries&) {
            st->trim(0);
            st->trim(~uint64_t{0});
        }},
        {"flush with a writer active", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            try { st->flush(); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
            ::memoria::store::internal::rollback(snp);
        }},
        {"close with a writer active", [](StorePtr& st, Entries&) {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(snp, map_id());
            map->upsert_key(-5, -5);
            try { st->close(); } catch (...) { ::memoria::store::internal::rollback(snp); throw; }
        }, true},
        {"close with a reader active, the reader used after", [](StorePtr& st, Entries&) {
            auto ro = st->open();
            auto map = find<MapT>(ro, map_id());
            st->close();
            int64_t n = 0;
            map->for_each([&](auto, auto) { n++; });
        }, true},
        {"use after close", [](StorePtr& st, Entries&) {
            st->close();
            auto snp = ::memoria::store::internal::begin(*st);
        }, true},
    };

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    for (const Case& cs: cases)
    {
        INFO("kind " << static_cast<int>(kind) << ": " << cs.name);
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 2000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        std::string what = "(no error)";
        try {
            cs.fn(st, model);
        }
        catch (const std::exception& ex) {
            what = ex.what();
        }
        INFO(what);
        CHECK(!what.empty());

        try {
        if (!cs.closes) {
            CHECK(diff(read(st), model) == "");
            {
                auto snp = ::memoria::store::internal::begin(*st);
                put(snp, model, 10000, 100);
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            CHECK(diff(read(st), model) == "");
            const std::string errors = check(st);
            INFO(errors);
            CHECK(errors.empty());
            st->close();
        }
        else {
            try { st->close(); } catch (...) {}
        }
        st.reset();

        auto st2 = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        CHECK(diff(read(st2), model) == "");
        CHECK(check(st2).empty());
        st2->close();
        }
        catch (const std::exception& ex) {
            FAIL_CHECK("the store did not go on: " << ex.what());
        }
    }
}

// Imports of a container from another snapshot (import_new_ctr_from,
// import_ctr_from): from an older snapshot of the same store, into a
// snapshot that has the container or not, and from another store. Each
// either does what it says (the imported entries read, the store checks
// clean after its source snapshots are gone, and after a reopen) or fails
// with an error and leaves the snapshot usable.
TEST_CASE("container imports between snapshots and stores", "[store][swmr]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    for (int variant = 0; variant < 4; variant++)
    {
        // 0: import_ctr_from an older snapshot, the container present
        // 1: import_new_ctr_from an older snapshot, the container dropped
        // 2: import_new_ctr_from, the container present (refused)
        // 3: import_new_ctr_from another store (refused)
        INFO("kind " << static_cast<int>(kind) << ", variant " << variant);
        AlignedBuffer region(64ull << 20), region2(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        StorePtr other = create_device_swmr_store(std::make_unique<RamDevice>(region2.span(), 4ull << 20), kind);
        Entries old_model, model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, old_model, 0, 3000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        {
            auto snp = ::memoria::store::internal::begin(*other);
            create(snp, MapT(), map_id());
            Entries m;
            put(snp, m, 0, 3000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto old_snp = st->open();
        model = old_model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            if (variant == 1 || variant == 3) {
                snp->drop_ctr(map_id());
                model.clear();
            }
            else {
                put(snp, model, 1000, 3000);
            }
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }

        std::string what = "(no error)";
        Entries expected = model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            try {
                if (variant == 0) { snp->import_ctr_from(old_snp, map_id()); }
                else if (variant == 3) { snp->import_new_ctr_from(other->open(), map_id()); }
                else { snp->import_new_ctr_from(old_snp, map_id()); }
                if (variant == 0 || variant == 1) {
                    expected = old_model;
                }

            }
            catch (const std::exception& ex) {
                what = ex.what();
            }
            INFO(what);
            REQUIRE_FALSE(snp->is_failed());
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        INFO(what);
        // The container present, another store: refused.
        CHECK((what != "(no error)") == (variant >= 2));
        model = expected;
        old_snp.reset();
        other->close();

        // The source snapshots evicted: more commits.
        for (int c = 0; c < 4; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            if (!model.empty() || snp->find(map_id())) {
                put(snp, model, 20000 + c * 100, 100);
            }
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        try {
            if (variant == 3) {
                CHECK_FALSE(st->open()->find(map_id()));
            }
            else {
                CHECK(diff(read(st), model) == "");
            }
        }
        catch (const std::exception& ex) {
            FAIL_CHECK("read: " << ex.what());
        }
        const std::string errors = check(st);
        INFO(errors);
        CHECK(errors.empty());
        st->close();
    }
}

// Persistent snapshots kept and removed at random, the head's among them
// refused or not: every kept snapshot reads what it was committed with,
// before and after a reopen; a removed one does not open; the store checks
// clean.
TEST_CASE("persistent snapshots removed at random", "[store][swmr]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        std::map<UID256, Entries> kept;
        std::vector<UID256> order;
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 2000);
            snp->set_transient(false);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            kept[snp->snapshot_id()] = model;
            order.push_back(snp->snapshot_id());
        }
        std::mt19937_64 rng(41);
        for (int c = 0; c < 60; c++)
        {
            INFO("step " << c);
            auto snp = ::memoria::store::internal::begin(*st);
            if (order.size() > 2 && rng() % 3 == 0) {
                // Not the head: the last one.
                const size_t i = rng() % (order.size() - 1);
                const UID256 victim = order[i];
                REQUIRE(snp->remove_snapshot(victim));
                kept.erase(victim);
                order.erase(order.begin() + static_cast<ptrdiff_t>(i));
            }
            put(snp, model, static_cast<int64_t>(rng() % 5000), 300);
            const bool persistent = rng() % 2 == 0;
            snp->set_transient(!persistent);
            ::memoria::store::internal::commit(snp, rng() % 3 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
            if (persistent) {
                kept[snp->snapshot_id()] = model;
                order.push_back(snp->snapshot_id());
            }

            for (const auto& [id, m]: kept) {
                auto ro = st->open(id);
                REQUIRE(ro);
                auto map = find<MapT>(ro, map_id());
                Entries got;
                map->for_each([&](auto k, auto v) { got[k] = v; });
                REQUIRE(diff(got, m) == "");
            }
            const std::string errors = check(st);
            INFO(errors);
            REQUIRE(errors.empty());
        }
        // The head is persistent at the end.
        {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 0, 10);
            snp->set_transient(false);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            kept[snp->snapshot_id()] = model;
        }
        st->close();

        auto st2 = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        for (const auto& [id, m]: kept) {
            auto ro = st2->open(id);
            REQUIRE(ro);
            auto map = find<MapT>(ro, map_id());
            Entries got;
            map->for_each([&](auto k, auto v) { got[k] = v; });
            CHECK(diff(got, m) == "");
        }
        CHECK(check(st2).empty());
        st2->close();
    }
}

// File stores misused: opened twice (the lock), a path that does not exist,
// a file that is not a store, an empty one, one cut short, a directory.
// Each open fails with an error, and a store opened before goes on.
TEST_CASE("file stores: wrong files and second opens fail with errors", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-files-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);

    for (bool lite: {false, true})
    {
        INFO("lite " << lite);
        auto create_fn = [&](const fs::path& p) {
            return lite ? create_lite_swmr_store(p.string(), SWMRParams(16)) : create_swmr_store(p.string(), SWMRParams(16));
        };
        auto open_fn = [&](const fs::path& p) {
            return lite ? open_lite_swmr_store(p.string()) : open_swmr_store(p.string());
        };
        auto fails = [&](const char* what, auto fn) {
            INFO(what);
            std::string msg = "(no error)";
            try {
                auto s = fn();
                if (s) { s->close(); }
            }
            catch (const std::exception& ex) {
                msg = ex.what();
            }
            INFO(msg);
            CHECK(msg != "(no error)");
        };

        const fs::path store = dir / (lite ? "lite.mma" : "cow.mma");
        Entries model;
        StorePtr st = create_fn(store);
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 3000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }

        fails("opened twice", [&] { return open_fn(store); });
        fails("created over an open store", [&] { return create_fn(store); });
        fails("no such path", [&] { return open_fn(dir / "nope" / "x.mma"); });
        {
            std::ofstream f(dir / "text.mma");
            for (int i = 0; i < 100000; i++) { f << "not a store "; }
        }
        fails("not a store", [&] { return open_fn(dir / "text.mma"); });
        { std::ofstream f(dir / "empty.mma"); }
        fails("empty", [&] { return open_fn(dir / "empty.mma"); });
        fails("a directory", [&] { return open_fn(dir); });

        // The open store goes on.
        {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 5000, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        CHECK(diff(read(st), model) == "");
        st->close();

        // Cut short: a copy truncated to a half and to two blocks.
        for (uint64_t keep: {fs::file_size(store) / 2 / 4096 * 4096, uint64_t{8192}}) {
            const fs::path cut = dir / "cut.mma";
            fs::copy_file(store, cut, fs::copy_options::overwrite_existing);
            fs::resize_file(cut, keep);
            fails("cut short", [&] { return open_fn(cut); });
        }

        auto st2 = open_fn(store);
        CHECK(diff(read(st2), model) == "");
        CHECK(check(st2).empty());
        st2->close();
    }
    fs::remove_all(dir);
}

// Inspection (what datascope reads) with arguments out of range: levels past
// the allocation map's, a level range that ends before it starts, a
// container that does not exist; on a writer's store, on an inspected one,
// and with the store closed under the cursor. Records or an error; no crash.
TEST_CASE("inspection with arguments out of range", "[store][swmr]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    for (bool inspect: {false, true})
    {
        INFO("kind " << static_cast<int>(kind) << ", inspect " << inspect);
        AlignedBuffer region(64ull << 20);
        {
            StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            Entries m;
            put(snp, m, 0, 5000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            st->close();
        }
        StorePtr st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind, inspect);
        auto ro = st->open();


        auto run = [&](const char* what, auto fn) {
            INFO(what);
            try { fn(); }
            catch (const std::exception& ex) { INFO(ex.what()); SUCCEED(); }
        };
        run("allocation map levels 0..100", [&] {
            auto c = ro->inspect_allocation_map(0, 100); SWMRAllocationRun r{}; size_t n = 0;
            while (n < 1000000 && c->next(r)) n++;
        });
        run("allocation map levels 50..60", [&] {
            auto c = ro->inspect_allocation_map(50, 60); SWMRAllocationRun r{}; size_t n = 0;
            while (n < 1000000 && c->next(r)) n++;
        });
        run("allocation map levels 5..2", [&] {
            auto c = ro->inspect_allocation_map(5, 2); SWMRAllocationRun r{}; size_t n = 0;
            while (n < 1000000 && c->next(r)) n++;
        });
        run("allocation map levels max", [&] {
            auto c = ro->inspect_allocation_map(~uint64_t{0} - 1, ~uint64_t{0}); SWMRAllocationRun r{}; size_t n = 0;
            while (n < 1000000 && c->next(r)) n++;
        });
        run("blocks of no container", [&] {
            auto c = ro->inspect_blocks(map_id(77)); InspectBlockInfo<CoreApiProfile> r{}; size_t n = 0;
            while (n < 1000000 && c->next(r)) n++;
            CHECK(n == 0);
        });
        run("block map", [&] {
            auto c = ro->inspect_block_map(); SWMRBlockMapEntry r{}; size_t n = 0;
            while (n < 1000000 && c->next(r)) n++;
        });
        run("pool", [&] { ro->inspect_allocation_pool(); });
        run("blocks, the store closed under the cursor", [&] {
            auto c = ro->inspect_blocks(Optional<CtrID>{}); InspectBlockInfo<CoreApiProfile> r{}; size_t n = 0;
            c->next(r);
            st->close();
            while (n < 1000000 && c->next(r)) n++;
        });
        ro.reset();
        try { st->close(); } catch (...) {}
    }
}

// The room of removals in file stores (FileDevice, its ring): a store bound
// by max_file_size refused upserts, commits, removes a range, and goes on.
TEST_CASE("file stores bound by max_file_size: refused, committed, removed", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-bound-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);

    for (bool lite: {false, true})
    {
        INFO("lite " << lite);
        const fs::path path = dir / "s.mma";
        fs::remove(path);
        StorePtr st = lite ? create_lite_swmr_store(path.string(), SWMRParams(2).max_file_size(24))
                           : create_swmr_store(path.string(), SWMRParams(2).max_file_size(24));
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        int refused = 0;
        int64_t next = 0;
        for (int c = 0; c < 2000 && refused < 4; c++)
        {
            INFO("commit " << c);
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(snp, map_id());
            Entries s = model;
            bool was = false;
            for (int k = 0; k < 8000; k++) {
                try {
                    map->upsert_key(next, next);
                }
                catch (const std::exception& ex) {
                    INFO(ex.what());
                    REQUIRE_FALSE(snp->is_failed());
                    was = true;
                    break;
                }
                s[next] = next;
                next++;
            }
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            model = std::move(s);
            if (was) {
                refused++;
                auto snp2 = ::memoria::store::internal::begin(*st);
                auto map2 = find<MapT>(snp2, map_id());
                const auto size = map2->size();
                try {
                    map2->remove_from(size - size / 3);
                }
                catch (const std::exception& ex) {
                    FAIL("the removal after a refusal: " << ex.what());
                }
                model.erase(std::next(model.begin(), size - size / 3), model.end());
                ::memoria::store::internal::commit(snp2, ConsistencyPoint::YES);
                next = model.empty() ? 0 : model.rbegin()->first + 1;
            }
        }
        CHECK(refused > 0);
        CHECK(diff(read(st), model) == "");
        CHECK(check(st).empty());
        st->close();

        StorePtr st2 = lite ? open_lite_swmr_store(path.string(), SWMRParams().max_file_size(24))
                            : open_swmr_store(path.string(), SWMRParams().max_file_size(24));
        CHECK(diff(read(st2), model) == "");
        CHECK(check(st2).empty());
        st2->close();
    }
    fs::remove_all(dir);
}

// Two stores in one process opened from copies of one image (the same IDs,
// the same Cow ID base): changed apart, interleaved, each reads its own and
// checks clean; with a small cache, so blocks come and go.
TEST_CASE("two stores from copies of one image, changed apart", "[store][swmr]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer a(64ull << 20), b(64ull << 20);
        Entries base;
        {
            StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(a.span(), 4ull << 20), kind);
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, base, 0, 20000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            st->close();
        }
        std::memcpy(b.span().data(), a.span().data(), a.span().size());

        ::setenv("MEMORIA_SWMR_CACHE_BOUND", "65536", 1);
        StorePtr sa = open_device_swmr_store(std::make_unique<RamDevice>(a.span()), kind);
        StorePtr sb = open_device_swmr_store(std::make_unique<RamDevice>(b.span()), kind);
        ::unsetenv("MEMORIA_SWMR_CACHE_BOUND");
        Entries ma = base, mb = base;
        std::mt19937_64 rng(3);
        for (int c = 0; c < 20; c++) {
            for (int which = 0; which < 2; which++) {
                StorePtr& st = which ? sb : sa;
                Entries& m = which ? mb : ma;
                auto snp = ::memoria::store::internal::begin(*st);
                auto map = find<MapT>(snp, map_id());
                for (int k = 0; k < 300; k++) {
                    const int64_t key = static_cast<int64_t>(rng() % 30000);
                    if (rng() % 3 == 0) { map->remove_key(key); m.erase(key); }
                    else { map->upsert_key(key, key * (which + 2) + c); m[key] = key * (which + 2) + c; }
                }
                ::memoria::store::internal::commit(snp, c % 3 ? ConsistencyPoint::NO : ConsistencyPoint::YES);
            }
            REQUIRE(diff(read(sa), ma) == "");
            REQUIRE(diff(read(sb), mb) == "");
        }
        CHECK(check(sa).empty());
        CHECK(check(sb).empty());
        sa->close();
        sb->close();
        sa = open_device_swmr_store(std::make_unique<RamDevice>(a.span()), kind);
        sb = open_device_swmr_store(std::make_unique<RamDevice>(b.span()), kind);
        CHECK(diff(read(sa), ma) == "");
        CHECK(diff(read(sb), mb) == "");
        sa->close();
        sb->close();
    }
}

// The process's own record of locked files: a store dropped without close()
// and a failed open release their files, and a later file that gets the same
// descriptor number (or, on tmpfs, the same inode) is not taken for locked.
TEST_CASE("file stores: dropped and failed opens leave no file locked", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-locks-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);

    for (bool lite: {false, true})
    {
        INFO("lite " << lite);
        for (int i = 0; i < 6; i++) {
            INFO("round " << i);
            const fs::path p = dir / ("store-" + std::to_string(i));
            const fs::path junk = dir / ("junk-" + std::to_string(i));
            {
                std::ofstream out(junk, std::ios::binary);
                // Of a size no store has: the open fails while the store
                // is being made, the file locked.
                std::vector<char> bytes(1000 + i, 'x');
                out.write(bytes.data(), bytes.size());
            }
            try {
                auto s = lite ? open_lite_swmr_store(junk.string()) : open_swmr_store(junk.string());
                FAIL("a junk file opened");
            }
            catch (const std::exception&) {}
            fs::remove(junk);

            try {
                auto s = lite ? create_lite_swmr_store(p.string(), SWMRParams(16)) : create_swmr_store(p.string(), SWMRParams(16));
                auto w = ::memoria::store::internal::begin(*s);
                ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
                // Dropped open, without close().
            }
            catch (const std::exception& ex) {
                FAIL_CHECK("create: " << ex.what());
            }
            fs::remove(p);
        }
        // Two readers of one file in one process.
        const fs::path p = dir / "shared";
        {
            auto s = lite ? create_lite_swmr_store(p.string(), SWMRParams(16)) : create_swmr_store(p.string(), SWMRParams(16));
            value_or_throw(s->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            s->close();
        }
        fs::remove(p);
    }
    fs::remove_all(dir);
}

// A file cut shorter than its header records (copied in part, truncated by
// hand): the open fails with an error, and the file is not grown back over
// the lost blocks.
TEST_CASE("file stores: a truncated file does not open", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-truncated-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);

    for (bool lite: {false, true})
    {
        INFO("lite " << lite);
        const fs::path p = dir / (lite ? "lite" : "cow");
        Entries model;
        {
            auto s = lite ? create_lite_swmr_store(p.string(), SWMRParams(4)) : create_swmr_store(p.string(), SWMRParams(4));
            auto w = ::memoria::store::internal::begin(*s);
            create(w, MapT(), map_id());
            // Entries that grow the file past its first size.
            put(w, model, 0, 1000000);
            ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
            s->close();
        }
        const uint64_t size = fs::file_size(p);
        REQUIRE(size > (8ull << 20));
        const std::vector<char> image = [&] {
            std::ifstream in(p, std::ios::binary);
            return std::vector<char>(std::istreambuf_iterator<char>(in), {});
        }();
        for (uint64_t cut: std::vector<uint64_t>{size / 2, size * 3 / 4, size - (4ull << 20), size - (1ull << 20), size - 4096})
        {
            INFO("cut to " << cut << " of " << size);
            {
                std::ofstream out(p, std::ios::binary | std::ios::trunc);
                out.write(image.data(), cut);
            }
            std::string msg = "(no error)";
            try {
                auto s = lite ? open_lite_swmr_store(p.string()) : open_swmr_store(p.string());
                s->close();
            }
            catch (const std::exception& ex) {
                msg = ex.what();
            }
            INFO(msg);
            CHECK(msg.find("file") != std::string::npos);
            CHECK(fs::file_size(p) == cut);
        }
    }
    fs::remove_all(dir);
}

TEST_CASE("file stores: a size below one allocation step is rounded up", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-small-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    for (bool lite: {false, true})
    {
        INFO("lite " << lite);
        const fs::path p = dir / (lite ? "lite" : "cow");
        try {
            auto s = lite ? create_lite_swmr_store(p.string(), SWMRParams(1)) : create_swmr_store(p.string(), SWMRParams(1));
            auto w = ::memoria::store::internal::begin(*s);
            Entries model;
            create(w, MapT(), map_id());
            put(w, model, 1, 10);
            ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
            s->close();
            auto s2 = lite ? open_lite_swmr_store(p.string()) : open_swmr_store(p.string());
            CHECK(read(s2) == model);
            s2->close();
        }
        catch (const std::exception& ex) {
            FAIL_CHECK(ex.what());
        }
        // Rounded up to one allocation-map step.
        CHECK(fs::file_size(p) >= (1ull << 20));
    }
    fs::remove_all(dir);
}

// A store grows up to its max_file_size: a growth that the bound clamps is
// not refused for a counters run sized for the unclamped step.
TEST_CASE("file stores fill up to max_file_size", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-fill-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    for (bool lite: {false, true})
    for (auto [init_mb, bound_mb]: std::vector<std::pair<uint64_t, uint64_t>>{
            {16, 20}, {16, 26}, {16, 30}, {16, 34}, {16, 40}, {16, 48}, {16, 70},
            {2, 4}, {2, 6}, {2, 8}, {2, 10}})
    {
        INFO("lite " << lite << ", size " << init_mb << " MB, bound " << bound_mb << " MB");
        const fs::path p = dir / "store";
        fs::remove(p);
        auto s = lite ? create_lite_swmr_store(p.string(), SWMRParams(init_mb).max_file_size(bound_mb))
                      : create_swmr_store(p.string(), SWMRParams(init_mb).max_file_size(bound_mb));
        Entries model;
        {
            auto w = ::memoria::store::internal::begin(*s);
            create(w, MapT(), map_id());
            ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
        }
        std::string msg;
        for (int64_t from = 0;; from += 5000) {
            auto w = ::memoria::store::internal::begin(*s);
            Entries scratch = model;
            try {
                put(w, scratch, from, 5000);
                ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
                model = std::move(scratch);
            }
            catch (const std::exception& ex) {
                msg = ex.what();
                ::memoria::store::internal::rollback(w);
                break;
            }
        }
        INFO(msg);
        const uint64_t size = fs::file_size(p);
        INFO("file " << size);
        CHECK(size <= bound_mb << 20);
        // Within a growth step of the bound (the last one may not fit).
        CHECK(size + (4ull << 20) >= bound_mb << 20);
        CHECK(read(s) == model);
        s->close();
    }
    fs::remove_all(dir);
}

// A max_file_size past what bytes can count is no bound (it wrapped: 2^44 MB
// + 1 bounded the store at 1 MB).
TEST_CASE("file stores: a huge max_file_size is no bound", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-huge-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    for (bool lite: {false, true})
    {
        INFO("lite " << lite);
        const fs::path p = dir / "store";
        fs::remove(p);
        auto s = lite ? create_lite_swmr_store(p.string(), SWMRParams(2).max_file_size((1ull << 44) + 1))
                      : create_swmr_store(p.string(), SWMRParams(2).max_file_size((1ull << 44) + 1));
        Entries model;
        try {
            auto w = ::memoria::store::internal::begin(*s);
            create(w, MapT(), map_id());
            put(w, model, 0, 300000);
            ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
        }
        catch (const std::exception& ex) {
            FAIL_CHECK(ex.what());
        }
        CHECK(fs::file_size(p) > (2ull << 20));
        s->close();
    }
    fs::remove_all(dir);
}

namespace {
Entries read_snapshot(const SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>>& snp)
{
    Entries out;
    auto map = find<MapT>(snp, map_id());
    map->for_each([&](auto k, auto v) { out[k] = v; });
    return out;
}
}

// A writer removes its own branch: the branch is gone after the commit, and
// after a reopen.
TEST_CASE("history: a writer removing its own branch", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        { auto snp = ::memoria::store::internal::branch_from(*st, "main", "b1"); ::memoria::store::internal::commit(snp); }
        {
            auto snp = ::memoria::store::internal::begin(*st, "b1");
            Entries scratch = model;
            put(snp, scratch, 1000, 100);
            std::string msg = "(no error)";
            try {
                snp->remove_branch("b1");
            }
            catch (const std::exception& ex) {
                msg = ex.what();
            }
            CHECK(msg.find("the writer's own") != std::string::npos);
            ::memoria::store::internal::rollback(snp);
        }
        {
            // From another branch.
            auto snp = ::memoria::store::internal::begin(*st);
            CHECK(snp->remove_branch("b1"));
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto has_b1 = [](StorePtr& s) {
            for (auto& b: s->branches()) { if (b == "b1") return true; }
            return false;
        };
        CHECK_FALSE(has_b1(st));
        st->close();
        st.reset();
        StorePtr st2 = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        CHECK_FALSE(has_b1(st2));
        CHECK(read(st2) == model);
        const std::string errors = check(st2);
        INFO(errors);
        CHECK(errors.empty());
        st2->close();
    }
}

// A reader opens a transient snapshot that waits for eviction: either the open
// is refused, or the snapshot stays readable while the reader holds it.
TEST_CASE("history: a reader of a snapshot waiting for eviction", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    for (bool removed: {false, true})
    {
        // OLTP: no history, every snapshot but the head is waiting.
        const bool oltp = kind == SWMRProfileKind::OLTP;
        if (oltp && removed) {
            continue;
        }
        INFO("kind " << static_cast<int>(kind) << ", removed " << removed);
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 3000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        UID256 victim;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 0, 3000);   // new values: k + 1 again, new blocks
            if (!oltp) {
                snp->set_transient(!removed);
            }
            victim = snp->snapshot_id();
            ::memoria::store::internal::commit(snp, ConsistencyPoint::NO);
        }
        const Entries at_victim = model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            if (removed) {
                REQUIRE(snp->remove_snapshot(victim));
            }
            ::memoria::store::internal::commit(snp, ConsistencyPoint::NO);
        }
        SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>> r;
        try {
            r = st->open(victim, true);
        }
        catch (const std::exception& ex) {
            // Refused: fine.
            UNSCOPED_INFO("refused: " << ex.what());
        }
        // Commits that would evict the victim and reuse its blocks.
        for (int c = 0; c < 6; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(snp, map_id());
            for (int64_t k = 0; k < 3000; k++) {
                map->upsert_key(k, k * 7 + c);
                model[k] = k * 7 + c;
            }
            ::memoria::store::internal::commit(snp, c % 2 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
        }
        if (r) {
            Entries got;
            try {
                got = read_snapshot(r);
            }
            catch (const std::exception& ex) {
                FAIL_CHECK("the reader: " << ex.what());
            }
            CHECK(diff(got, at_victim) == "");
            r.reset();
        }
        CHECK(read(st) == model);
        const std::string errors = check(st);
        INFO(errors);
        CHECK(errors.empty());
        st->close();
    }
}

// A snapshot of an earlier session, removed: its blocks are freed in this
// session, not only by the next reopen.
TEST_CASE("history: snapshots loaded at open are reclaimed when removed", "[store][swmr]")
{
    introspect::store::init_memoria();
    auto allocated = [](StorePtr& st) {
        auto ro = st->open();
        auto c = ro->inspect_allocation_map(0, 1);
        SWMRAllocationRun r{};
        uint64_t n = 0;
        while (c->next(r)) {
            if (r.allocated) n += r.size;
        }
        return n;
    };
    auto rewrite = [](StorePtr& st, Entries& model, int64_t salt, bool persistent) {
        auto snp = ::memoria::store::internal::begin(*st);
        auto map = find<MapT>(snp, map_id());
        for (int64_t k = 0; k < 20000; k++) {
            map->upsert_key(k, k * 3 + salt);
            model[k] = k * 3 + salt;
        }
        snp->set_transient(!persistent);
        auto id = snp->snapshot_id();
        ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        return id;
    };
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(128ull << 20);
        Entries model;
        UID256 old;
        {
            StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
            {
                auto snp = ::memoria::store::internal::begin(*st);
                create(snp, MapT(), map_id());
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            old = rewrite(st, model, 1, true);
            rewrite(st, model, 2, false);
            rewrite(st, model, 3, false);
            st->close();
        }
        uint64_t in_session{}, after_reopen{};
        {
            StorePtr st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
            {
                auto snp = ::memoria::store::internal::begin(*st);
                REQUIRE(snp->remove_snapshot(old));
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            for (int c = 0; c < 3; c++) {
                auto snp = ::memoria::store::internal::begin(*st);
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            in_session = allocated(st);
            st->close();
        }
        {
            StorePtr st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
            for (int c = 0; c < 4; c++) {
                auto snp = ::memoria::store::internal::begin(*st);
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            after_reopen = allocated(st);
            CHECK(read(st) == model);
            st->close();
        }
        INFO("allocated in the session " << in_session << ", after a reopen " << after_reopen);
        CHECK(in_session <= after_reopen + 64);
    }
}

// A container imported from a writable snapshot that was rolled back: its
// blocks were given back (refused), or the store stays whole.
TEST_CASE("container imports from a rolled-back writer", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    for (bool replace: {false, true})
    {
        INFO("kind " << static_cast<int>(kind) << ", replace " << replace);
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto w1 = ::memoria::store::internal::begin(*st);
        {
            Entries m;
            if (!replace) {
                w1->drop_ctr(map_id());
                create(w1, MapT(), map_id());
            }
            put(w1, m, 5000, 3000);
        }
        ::memoria::store::internal::rollback(w1);

        std::string what = "(no error)";
        {
            auto w2 = ::memoria::store::internal::begin(*st);
            try {
                if (replace) {
                    w2->import_ctr_from(w1, map_id());
                }
                else {
                    w2->drop_ctr(map_id());
                    w2->import_new_ctr_from(w1, map_id());
                }
            }
            catch (const std::exception& ex) {
                what = ex.what();
            }
            if (what == "(no error)") {
                ::memoria::store::internal::commit(w2, ConsistencyPoint::YES);
            }
            else {
                ::memoria::store::internal::rollback(w2);
            }
        }
        INFO(what);
        CHECK(what != "(no error)");
        CHECK(read(st) == model);
        const std::string errors = check(st);
        INFO(errors);
        CHECK(errors.empty());
        w1.reset();
        st->close();
    }
}

// A prepare that is rolled back marks the eviction queue: a snapshot opened
// after it (open(id, true)) and held across the next commit keeps its place
// in the history, and the store reopens.
TEST_CASE("history: a rolled-back prepare, then a reader of a queued snapshot", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        std::vector<UID256> ids;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>> r1;
        for (int c = 0; c < 3; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 1000 * (c + 1), 100);
            ids.push_back(snp->snapshot_id());
            ::memoria::store::internal::commit(snp, ConsistencyPoint::NO);
            if (c == 0) {
                r1 = st->open(ids[0], true);
            }
        }
        // The queue: S2 (the head moved past it), then S1 (its reader gone).
        r1.reset();
        {
            auto w4 = ::memoria::store::internal::begin(*st);
            Entries scratch = model;
            put(w4, scratch, 20000, 10);
            ::memoria::store::internal::prepare(w4, ConsistencyPoint::YES);
            ::memoria::store::internal::rollback(w4);
        }
        SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>> r2;
        try {
            r2 = st->open(ids[1], true);
        }
        catch (const std::exception&) {}
        {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 30000, 10);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        std::vector<uint8_t> image(region.span().begin(), region.span().end());
        st->close();
        r2.reset();
        st.reset();
        for (int copy = 0; copy < 2; copy++)
        {
            INFO((copy ? "after close()" : "a crash before close()"));
            AlignedBuffer region2(64ull << 20);
            if (copy == 0) {
                std::copy(image.begin(), image.end(), region2.span().begin());
            }
            else {
                std::copy(region.span().begin(), region.span().end(), region2.span().begin());
            }
            try {
                StorePtr st2 = open_device_swmr_store(std::make_unique<RamDevice>(region2.span()), kind);
                CHECK(read(st2) == model);
                const std::string errors = check(st2);
                INFO(errors);
                CHECK(errors.empty());
                st2->close();
            }
            catch (const std::exception& ex) {
                FAIL_CHECK(ex.what());
            }
        }
    }
}

// branch_from(): an OLTP store has one branch (UNSUPPORTED); a branch name
// that exists is refused (it left two heads for one branch, and a reopen
// chose one of them).
TEST_CASE("branch_from: OLTP, and an existing branch name", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        if (kind == SWMRProfileKind::OLTP) {
            std::string what = "(no error)";
            try {
                auto snp = ::memoria::store::internal::branch_from(*st, "main", "b");
                ::memoria::store::internal::rollback(snp);
            }
            catch (const std::exception& ex) {
                what = ex.what();
            }
            CHECK(what != "(no error)");
        }
        else {
            Entries feature = model;
            {
                auto snp = ::memoria::store::internal::branch_from(*st, "main", "feature");
                put(snp, feature, 500, 10);
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            std::string what = "(no error)";
            try {
                auto snp = ::memoria::store::internal::branch_from(*st, "main", "feature");
                ::memoria::store::internal::rollback(snp);
            }
            catch (const std::exception& ex) {
                what = ex.what();
            }
            INFO(what);
            CHECK(what.find("feature") != std::string::npos);
            CHECK(read_snapshot(st->open("feature")) == feature);
        }
        CHECK(read(st) == model);
        st->close();
    }
}

// OLTP: a writable snapshot kept after its commit reads as a reader would
// (flush()'s snapshot too): its blocks are not released under it.
TEST_CASE("OLTP: a committed writer kept as a reader", "[store][swmr]")
{
    introspect::store::init_memoria();
    // A device that can't grow much: released positions are reused.
    AlignedBuffer region(12ull << 20);
    // A small cache: the kept writer's reads load from the device.
    ::setenv("MEMORIA_SWMR_CACHE_BOUND", "65536", 1);
    StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), SWMRProfileKind::OLTP);
    ::unsetenv("MEMORIA_SWMR_CACHE_BOUND");
    Entries model;
    {
        auto snp = ::memoria::store::internal::begin(*st);
        create(snp, MapT(), map_id());
        put(snp, model, 0, 3000);
        ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
    }
    auto kept = ::memoria::store::internal::begin(*st);
    {
        auto map = find<MapT>(kept, map_id());
        for (int64_t k = 0; k < 3000; k++) {
            map->upsert_key(k, k + 5);
            model[k] = k + 5;
        }
    }
    ::memoria::store::internal::commit(kept, ConsistencyPoint::YES);
    const Entries at_kept = model;
    // Enough commits that the pool refills from the released extents (6
    // did not: the kept writer's blocks were released, not yet reused).
    for (int c = 0; c < 80; c++) {
        auto snp = ::memoria::store::internal::begin(*st);
        auto map = find<MapT>(snp, map_id());
        for (int64_t k = 0; k < 3000; k++) {
            map->upsert_key(k, k * 11 + c);
            model[k] = k * 11 + c;
        }
        ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
    }
    Entries got;
    try {
        auto map = find<MapT>(kept, map_id());
        map->for_each([&](auto k, auto v) { got[k] = v; });
    }
    catch (const std::exception& ex) {
        FAIL_CHECK(ex.what());
    }
    CHECK(diff(got, at_kept) == "");
    kept.reset();
    CHECK(read(st) == model);
    st->close();
}

// M-R20 (M-R17's open item): a container got in a write() outlives it; the
// committed writer is a reader of its snapshot while it lives (RC1), so
// QUEUE reclamation keeps the blocks it reaches.
TEST_CASE("OLTP: a container that outlives its write() reads its snapshot", "[store][swmr]")
{
    introspect::store::init_memoria();
    AlignedBuffer region(12ull << 20);
    ::setenv("MEMORIA_SWMR_CACHE_BOUND", "65536", 1);
    StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), SWMRProfileKind::OLTP);
    ::unsetenv("MEMORIA_SWMR_CACHE_BOUND");
    Entries model;
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), map_id());
        for (int64_t k = 0; k < 3000; k++) {
            map->upsert_key(k, k);
            model[k] = k;
        }
    }));
    decltype(find<MapT>(std::declval<StorePtr&>()->open(), map_id())) kept;
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = find<MapT>(snp, map_id());
        kept = map;
        for (int64_t k = 0; k < 3000; k++) {
            map->upsert_key(k, k + 5);
            model[k] = k + 5;
        }
    }));
    const Entries at_kept = model;
    for (int c = 0; c < 80; c++) {
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = find<MapT>(snp, map_id());
            for (int64_t k = 0; k < 3000; k++) {
                map->upsert_key(k, k * 11 + c);
                model[k] = k * 11 + c;
            }
        }));
    }
    Entries got;
    try {
        kept->for_each([&](auto k, auto v) { got[k] = v; });
    }
    catch (const std::exception& ex) {
        FAIL_CHECK(ex.what());
    }
    CHECK(diff(got, at_kept) == "");
    kept.reset();
    CHECK(read(st) == model);
    st->close();
}

// Device stores of sizes that are not whole allocation-map steps, and below
// one: a store that grows and checks clean, or an error in the user's terms.
TEST_CASE("device stores of odd sizes", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    for (uint64_t initial: {64ull << 10, 1ull << 20, (1ull << 20) + (512ull << 10), (2ull << 20) + 4096, (3ull << 20) + (256ull << 10)})
    {
        INFO("kind " << static_cast<int>(kind) << ", initial " << initial);
        AlignedBuffer region(64ull << 20);
        StorePtr st;
        try {
            st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), initial), kind);
        }
        catch (const std::exception& ex) {
            INFO(ex.what());
            CHECK(std::string(ex.what()).find("small") != std::string::npos);
            continue;
        }
        Entries model;
        try {
            {
                auto snp = ::memoria::store::internal::begin(*st);
                create(snp, MapT(), map_id());
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            for (int c = 0; c < 12; c++) {
                auto snp = ::memoria::store::internal::begin(*st);
                put(snp, model, c * 20000, 20000);
                ::memoria::store::internal::commit(snp, c % 3 ? ConsistencyPoint::NO : ConsistencyPoint::YES);
            }
        }
        catch (const std::exception& ex) {
            FAIL_CHECK(ex.what());
        }
        CHECK(read(st) == model);
        const std::string errors = check(st);
        INFO(errors);
        CHECK(errors.empty());
        st->close();
        st.reset();
        StorePtr st2 = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        CHECK(read(st2) == model);
        st2->close();
    }
}

// A writer prepared (its consistency point's header written), the store
// closed under it, then the writer rolled back: an error or nothing, no
// crash; the store reopens.
TEST_CASE("a prepared writer rolled back after close()", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto w = ::memoria::store::internal::begin(*st);
        Entries scratch = model;
        put(w, scratch, 1000, 100);
        ::memoria::store::internal::prepare(w, ConsistencyPoint::YES);
        try { st->close(); } catch (const std::exception&) {}
        try { ::memoria::store::internal::rollback(w); } catch (const std::exception&) {}
        w.reset();
        st.reset();
        StorePtr st2 = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        const Entries got = read(st2);
        CHECK((got == model || got == scratch));
        st2->close();
    }
}

// open(id, true) between a writer's prepare() and commit(): the prepare
// evicted the snapshot (freed its blocks); the open is refused, or the
// snapshot stays readable while held.
TEST_CASE("history: a snapshot opened between prepare and commit", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 3000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        UID256 s1;
        Entries at_s1;
        for (int c = 0; c < 2; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(snp, map_id());
            for (int64_t k = 0; k < 3000; k++) {
                map->upsert_key(k, k * 3 + c);
                model[k] = k * 3 + c;
            }
            if (c == 0) {
                s1 = snp->snapshot_id();
                at_s1 = model;
            }
            ::memoria::store::internal::commit(snp, ConsistencyPoint::NO);
        }
        SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>> r;
        {
            auto w = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(w, map_id());
            for (int64_t k = 0; k < 3000; k++) {
                map->upsert_key(k, k * 5);
                model[k] = k * 5;
            }
            ::memoria::store::internal::prepare(w, ConsistencyPoint::YES);
            try {
                r = st->open(s1, true);
            }
            catch (const std::exception&) {}
            ::memoria::store::internal::commit(w);
        }
        for (int c = 0; c < 6; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(snp, map_id());
            for (int64_t k = 0; k < 3000; k++) {
                map->upsert_key(k, k * 7 + c);
                model[k] = k * 7 + c;
            }
            ::memoria::store::internal::commit(snp, c % 2 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
        }
        if (r) {
            Entries got;
            try {
                got = read_snapshot(r);
            }
            catch (const std::exception& ex) {
                FAIL_CHECK("the reader: " << ex.what());
            }
            CHECK(diff(got, at_s1) == "");
            r.reset();
        }
        CHECK(read(st) == model);
        st->close();
    }
}

// RS1 with the Cow dead-ID sweep on every commit: a writer refused for space
// (its upserts filling a bounded file) still commits what it did.
TEST_CASE("a refused writer commits with dead-ID sweeps due", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-sweep-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    ::setenv("MEMORIA_COW_DEAD_IDS_MIN", "1", 1);
    ::setenv("MEMORIA_COW_DEAD_IDS_SHARE", "1000", 1);
    for (auto [init_mb, bound_mb]: std::vector<std::pair<uint64_t, uint64_t>>{{2, 4}, {2, 6}, {4, 8}, {16, 20}})
    {
        INFO("size " << init_mb << " MB, bound " << bound_mb << " MB");
        const fs::path p = dir / "store";
        fs::remove(p);
        auto s = create_swmr_store(p.string(), SWMRParams(init_mb).max_file_size(bound_mb));
        Entries model;
        {
            auto w = ::memoria::store::internal::begin(*s);
            create(w, MapT(), map_id());
            ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
        }
        bool refused = false;
        std::string failure;
        for (int round = 0; round < 400 && !refused && failure.empty(); round++) {
            auto w = ::memoria::store::internal::begin(*s);
            auto map = find<MapT>(w, map_id());
            Entries scratch = model;
            try {
                // Overwrites (dead IDs) and new keys.
                for (int64_t k = 0; k < 3000; k++) {
                    const int64_t key = (k % 2) ? round * 3000 + k : k;
                    map->upsert_key(key, round);
                    scratch[key] = round;
                }
            }
            catch (const std::exception& ex) {
                refused = true;
                INFO("refused: " << ex.what());
            }
            try {
                ::memoria::store::internal::commit(w, round % 2 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                if (!refused) {
                    model = std::move(scratch);
                }
                else {
                    model.clear();
                    model = read(s);
                }
            }
            catch (const std::exception& ex) {
                failure = ex.what();
                try { ::memoria::store::internal::rollback(w); } catch (...) {}
            }
        }
        INFO("commit failed: " << failure);
        CHECK(refused);
        CHECK(failure.empty());
        const std::string errors = check(s);
        INFO(errors);
        CHECK(errors.empty());
        s->close();
    }
    ::unsetenv("MEMORIA_COW_DEAD_IDS_MIN");
    ::unsetenv("MEMORIA_COW_DEAD_IDS_SHARE");
    fs::remove_all(dir);
}

namespace {
// Whether a snapshot is still in the store's history (open(id, true) finds it).
bool in_history(StorePtr& st, const UID256& id)
{
    try {
        st->open(id, true);
        return true;
    }
    catch (const std::exception& ex) {
        return std::string(ex.what()).find("Can't find snapshot") == std::string::npos;
    }
}
}

// Two branches removed that share a fork point (c forked from b's middle):
// every snapshot of both is evicted, none stays in the history.
TEST_CASE("history: removing two branches that share a fork point", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    for (bool same_writer: {true, false})
    for (bool c_first: {true, false})
    {
        INFO("kind " << static_cast<int>(kind) << ", same writer " << same_writer << ", c first " << c_first);
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        std::vector<UID256> removed;
        auto persistent_commit = [&](SharedPtr<ISWMRStoreWritableSnapshot<CoreApiProfile>>& snp, int64_t from) {
            Entries scratch = model;
            put(snp, scratch, from, 50);
            snp->set_transient(false);
            removed.push_back(snp->snapshot_id());
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        };
        { auto snp = ::memoria::store::internal::branch_from(*st, "main", "b"); persistent_commit(snp, 1000); }
        UID256 b2;
        { auto snp = ::memoria::store::internal::begin(*st, "b"); persistent_commit(snp, 2000); b2 = removed.back(); }
        { auto snp = ::memoria::store::internal::begin(*st, "b"); persistent_commit(snp, 3000); }
        { auto snp = ::memoria::store::internal::branch_from(*st, b2, "c"); persistent_commit(snp, 4000); }
        const std::string first = c_first ? "c" : "b", second = c_first ? "b" : "c";
        {
            auto snp = ::memoria::store::internal::begin(*st);
            CHECK(snp->remove_branch(first));
            if (same_writer) {
                CHECK(snp->remove_branch(second));
            }
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        if (!same_writer) {
            auto snp = ::memoria::store::internal::begin(*st);
            CHECK(snp->remove_branch(second));
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        for (int c = 0; c < 4; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 10000 + c * 100, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        for (const auto& id: removed) {
            CHECK_FALSE(in_history(st, id));
        }
        st->close();
        st.reset();
        StorePtr st2 = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        for (int c = 0; c < 3; c++) {
            auto snp = ::memoria::store::internal::begin(*st2);
            put(snp, model, 20000 + c * 100, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        for (const auto& id: removed) {
            CHECK_FALSE(in_history(st2, id));
        }
        CHECK(read(st2) == model);
        st2->close();
    }
}

// remove_snapshot() of the first snapshot (no parent): refused, or evicted.
TEST_CASE("history: removing the root snapshot", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        for (int c = 0; c < 3; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            if (c == 0) create(snp, MapT(), map_id());
            put(snp, model, c * 100, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto snaps = st->snapshots("main");
        REQUIRE((snaps && !snaps->empty()));
        UID256 root = snaps->back();    // head first
        INFO("root " << root.to_u8().to_std_string());
        bool removed = false;
        std::string refusal;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            try {
                removed = snp->remove_snapshot(root);
            }
            catch (const std::exception& ex) {
                refusal = ex.what();
            }
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        INFO(refusal);
        CHECK(refusal.find("the history's root") != std::string::npos);
        for (int c = 0; c < 4; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 1000 + c * 100, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        if (removed) {
            CHECK_FALSE(in_history(st, root));
        }
        CHECK(read(st) == model);
        st->close();
    }
}

// ST2: a writer past ACTIVE (prepared, committed, rolled back) takes no
// history changes: they would be lost (prepared: the history entry is
// written) or act on a snapshot already handed to the history.
TEST_CASE("history changes of a writer that is not active", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        UID256 older;
        for (int c = 0; c < 3; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            if (c == 0) create(snp, MapT(), map_id());
            put(snp, model, c * 100, 50);
            snp->set_transient(false);
            if (c == 1) older = snp->snapshot_id();
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        { auto snp = ::memoria::store::internal::branch_from(*st, "main", "b"); ::memoria::store::internal::commit(snp); }
        auto refused = [](auto&& fn) {
            try { fn(); }
            catch (const std::exception& ex) {
                return std::string(ex.what()).find("can't be updated") != std::string::npos;
            }
            return false;
        };
        {
            auto w = ::memoria::store::internal::begin(*st);
            put(w, model, 1000, 50);
            ::memoria::store::internal::prepare(w, ConsistencyPoint::YES);
            CHECK(refused([&] { w->set_transient(false); }));
            CHECK(refused([&] { w->remove_snapshot(older); }));
            CHECK(refused([&] { w->remove_branch("b"); }));
            ::memoria::store::internal::commit(w);
            CHECK(refused([&] { w->set_transient(true); }));
            CHECK(refused([&] { w->remove_snapshot(older); }));
        }
        {
            auto w = ::memoria::store::internal::begin(*st);
            ::memoria::store::internal::rollback(w);
            CHECK(refused([&] { w->remove_branch("b"); }));
        }
        CHECK(in_history(st, older));
        CHECK(read(st) == model);
        st->close();
    }
}

// A branch name the superblock can't hold: INVALID_ARGUMENT before anything
// is allocated, and the store goes on.
TEST_CASE("branch names too long for the superblock", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        const U8String name(4000, 'x');
        uint64_t code = 0;
        std::string msg;
        try {
            auto snp = ::memoria::store::internal::branch_from(*st, "main", name);
            ::memoria::store::internal::commit(snp);
        }
        catch (const ErrorException& ex) {
            code = static_cast<uint64_t>(error_code(ex.error()));
            msg = ex.what();
        }
        catch (const std::exception& ex) {
            msg = ex.what();
        }
        INFO(msg);
        CHECK(code == static_cast<uint64_t>(ErrorCode::INVALID_ARGUMENT));
        CHECK(msg.find("a branch name is") != std::string::npos);
        {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 100, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        CHECK(read(st) == model);
        st->close();
    }
}

// The system containers' IDs are the store's: create() and imports with them
// are INVALID_ARGUMENT (a CowLite BlockMap root, a QUEUE history, a directory
// replaced under the writer's own handle).
TEST_CASE("containers with the system containers' IDs", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto source = st->open();
        for (const auto& id: {swmr::DirectoryCtrID, swmr::AllocationMapCtrID, swmr::HistoryCtrID, swmr::BlockMapCtrID})
        {
            INFO("kind " << static_cast<int>(kind) << ", id " << id.to_u8().to_std_string());
            auto outcome = [](auto&& fn) -> std::string {
                try { fn(); }
                catch (const ErrorException& ex) {
                    return error_code(ex.error()) == ErrorCode::INVALID_ARGUMENT ? "refused" : ex.what();
                }
                catch (const std::exception& ex) {
                    return ex.what();
                }
                return "accepted";
            };
            auto w = ::memoria::store::internal::begin(*st);
            CHECK(outcome([&] { create(w, MapT(), id); }) == "refused");
            CHECK(outcome([&] { w->import_ctr_from(source, id); }) == "refused");
            CHECK(outcome([&] { w->import_new_ctr_from(source, id); }) == "refused");
            put(w, model, 1000, 10);
            ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
            model = read(st);
        }
        source.reset();
        CHECK(check(st).empty());
        st->close();
        st.reset();
        StorePtr st2 = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        CHECK(read(st2) == model);
        st2->close();
    }
}

// HS5/HS6: copy_to() without compaction writes a header that names the
// head's consistency point; the copy's first consistency point goes to the
// other slot, the copy's header stays as written (it was rewritten in place:
// a torn write lost the copy).
TEST_CASE("OLTP copy_to(): the copy's first consistency point keeps its header", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-copy-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path src = dir / "store", copy = dir / "copy";
    Entries model;
    {
        auto st = create_oltp_store(src.string(), SWMRParams(8));
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        for (int c = 0; c < 6; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, (c % 3) * 1000, 800);
            ::memoria::store::internal::commit(snp, c % 2 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
        }
        st->copy_to(U8String(copy.string()), false);
        st->close();
    }
    auto slot_bytes = [&](uint64_t slot) {
        std::vector<char> bytes(4096);
        std::ifstream in(copy, std::ios::binary);
        in.seekg(slot * 4096);
        in.read(bytes.data(), 4096);
        return bytes;
    };
    uint64_t valid_slot;
    {
        auto dev = FileDevice::open(copy, {.read_only = true, .direct = false});
        REQUIRE(dev);
        auto ro = open_device_swmr_store(std::move(*dev), SWMRProfileKind::OLTP, true);
        auto a = ro->superblock_info(0);
        auto b = ro->superblock_info(4096);
        REQUIRE((a && b));
        valid_slot = a->cp_sequence_id > b->cp_sequence_id ? 0 : 1;
        INFO("slots: " << a->cp_sequence_id << ", " << b->cp_sequence_id);
        ro->close();
    }
    const auto before = slot_bytes(valid_slot);
    {
        auto st = open_oltp_store(copy.string());
        CHECK(read_snapshot(st->open()) == model);
        auto snp = ::memoria::store::internal::begin(*st);
        put(snp, model, 5000, 10);
        ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        CHECK(slot_bytes(valid_slot) == before);
        st->close();
    }
    {
        auto st = open_oltp_store(copy.string());
        CHECK(read_snapshot(st->open()) == model);
        st->close();
    }
    fs::remove_all(dir);
}

// check() with the fiber's own writer open (active or prepared): refused, or
// clean; no findings that are not there.
TEST_CASE("check() under the fiber's own writer", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    for (bool prepared: {false, true})
    {
        INFO("kind " << static_cast<int>(kind) << ", prepared " << prepared);
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 3000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        for (int c = 0; c < 3; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, c * 500, 2000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::NO);
        }
        auto w = ::memoria::store::internal::begin(*st);
        put(w, model, 100, 2000);
        if (prepared) {
            ::memoria::store::internal::prepare(w, ConsistencyPoint::YES);
        }
        std::string errors, refusal;
        try {
            errors = check(st);
        }
        catch (const std::exception& ex) {
            refusal = ex.what();
        }
        INFO("refusal: " << refusal);
        INFO("findings: " << errors);
        CHECK(errors.empty());
        ::memoria::store::internal::commit(w);
        CHECK(check(st).empty());
        CHECK(read(st) == model);
        st->close();
    }
}

// RS1 when the refused writer's prepare evicts many snapshots (their history
// entries removed, allocation-map leaves copied): it still commits.
TEST_CASE("a refused writer commits while evicting many snapshots", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    for (uint64_t region_mb: {48ull, 64ull})
    {
        INFO("kind " << static_cast<int>(kind) << ", region " << region_mb << " MB");
        AlignedBuffer region(region_mb << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 2ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        std::vector<UID256> snaps;
        for (int c = 0; c < 400; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, (c % 50) * 10, 10);
            snp->set_transient(false);
            snaps.push_back(snp->snapshot_id());
            ::memoria::store::internal::commit(snp, c % 50 == 49 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
        }
        {
            auto snp = ::memoria::store::internal::begin(*st);
            for (size_t c = 0; c + 1 < snaps.size(); c++) {
                snp->remove_snapshot(snaps[c]);
            }
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto w = ::memoria::store::internal::begin(*st);
        auto map = find<MapT>(w, map_id());
        bool refused = false;
        for (int64_t k = 100000; k < 100000 + 2000000 && !refused; k++) {
            try {
                map->upsert_key(k, k);
                model[k] = k;
            }
            catch (const std::exception& ex) {
                refused = true;
            }
        }
        CHECK(refused);
        std::string failure;
        try {
            ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
        }
        catch (const std::exception& ex) {
            failure = ex.what();
            try { ::memoria::store::internal::rollback(w); } catch (...) {}
        }
        INFO(failure);
        CHECK(failure.empty());
        CHECK(check(st).empty());
        st->close();
    }
}

namespace {
// The code of an ErrorException `fn` throws, "accepted" when none, or the
// message of another exception.
std::string outcome_of(const std::function<void ()>& fn)
{
    try { fn(); }
    catch (const ErrorException& ex) {
        return std::to_string(static_cast<uint64_t>(error_code(ex.error()))) + ": " + ex.what();
    }
    catch (const std::exception& ex) {
        return std::string("other: ") + ex.what();
    }
    return "accepted";
}
bool is_code(const std::string& outcome, ErrorCode code) {
    return outcome.rfind(std::to_string(static_cast<uint64_t>(code)) + ":", 0) == 0;
}
}

// A container the snapshot does not have: ctr_type_name_for() is empty, and
// find_or_create() creates it.
TEST_CASE("containers a snapshot does not have", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        const CtrID other = CtrID::make_random();
        {
            auto ro = st->open();
            std::string got = "none";
            std::string res = outcome_of([&] { auto n = ro->ctr_type_name_for(other); if (n) got = "some"; });
            CHECK(res == "accepted");
            CHECK(got == "none");
        }
        {
            auto w = ::memoria::store::internal::begin(*st);
            std::string res = outcome_of([&] { auto n = w->ctr_type_name_for(other); CHECK_FALSE(n); });
            CHECK(res == "accepted");
            res = outcome_of([&] { find_or_create(w, MapT(), other)->upsert_key(1, 2); });
            CHECK(res == "accepted");
            ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
        }
        CHECK(check(st).empty());
        st->close();
    }
}

// drop_ctr() and find() of the system containers' IDs: INVALID_ARGUMENT, the
// writer usable (drop_ctr(directory) failed the snapshot).
TEST_CASE("drop and find of the system containers", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        for (const auto& id: {swmr::DirectoryCtrID, swmr::AllocationMapCtrID, swmr::HistoryCtrID, swmr::BlockMapCtrID})
        {
            INFO("kind " << static_cast<int>(kind) << ", id " << id.to_u8().to_std_string());
            auto w = ::memoria::store::internal::begin(*st);
            std::string res = outcome_of([&] { w->drop_ctr(id); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::INVALID_ARGUMENT));
            res = outcome_of([&] { find<MapT>(w, id); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::INVALID_ARGUMENT));
            put(w, model, 1000, 10);
            ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
        }
        CHECK(read(st) == model);
        CHECK(check(st).empty());
        st->close();
    }
}

// A container that references itself, or two that reference each other:
// drop_ctr() drops them, no endless recursion.
TEST_CASE("containers referencing each other are dropped", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    for (bool self: {true, false})
    {
        INFO("kind " << static_cast<int>(kind) << ", self " << self);
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        const CtrID a = CtrID::make_random(), b = CtrID::make_random();
        {
            auto snp = ::memoria::store::internal::begin(*st);
            auto ca = create(snp, MapT(), a);
            ca->upsert_key(1, 1);
            if (self) {
                ca->set_ctr_reference("me", a);
            }
            else {
                auto cb = create(snp, MapT(), b);
                cb->upsert_key(2, 2);
                ca->set_ctr_reference("b", b);
                cb->set_ctr_reference("a", a);
            }
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        {
            auto snp = ::memoria::store::internal::begin(*st);
            std::string res = outcome_of([&] { snp->drop_ctr(a); });
            INFO(res);
            CHECK(res == "accepted");
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        CHECK(check(st).empty());
        st->close();
    }
}

// A container property larger than the largest node: INVALID_ARGUMENT before
// the mutation, the writer usable, the store not grown.
TEST_CASE("a container property larger than the largest node", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto w = ::memoria::store::internal::begin(*st);
        auto map = find<MapT>(w, map_id());
        std::string res = outcome_of([&] { map->set_ctr_property("big", U8String(3ull << 20, 'x')); });
        INFO(res);
        CHECK(is_code(res, ErrorCode::INVALID_ARGUMENT));
        put(w, model, 1000, 10);
        ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
        CHECK(read(st) == model);
        CHECK(check(st).empty());
        st->close();
    }
}

// BC13: a rolled-back writer's blocks are not written later: a range trim()
// discarded after the rollback stays discarded through the next consistency
// point (the dirty blocks were written back to free positions).
TEST_CASE("a rolled-back writer's blocks are not written later", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 32ull << 20), kind);
        st->set_trim(SWMRTrimPolicy{.mode = SWMRTrimMode::OFF});
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        {
            auto w = ::memoria::store::internal::begin(*st);
            Entries scratch = model;
            put(w, scratch, 1000, 200000);
            ::memoria::store::internal::rollback(w);
        }
        st->trim(0);
        auto discarded_pages = [&] {
            size_t n = 0;
            const uint8_t* b = region.data();
            for (size_t p = 0; p < (32ull << 20) / 4096; p++) {
                bool all = true;
                for (size_t c = 0; c < 4096; c += 64) {
                    if (b[p * 4096 + c] != DISCARDED_BYTE) { all = false; break; }
                }
                n += all;
            }
            return n;
        };
        const size_t before = discarded_pages();
        INFO("discarded pages after trim: " << before);
        REQUIRE(before > 1000);
        {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 10, 5);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        const size_t after = discarded_pages();
        INFO("after the next consistency point: " << after);
        CHECK(after + 200 >= before);
        CHECK(read(st) == model);
        st->close();
    }
}

// TR: a range trim() discarded, filled by commits, then freed again, is
// discarded by a later trim() (it was remembered as trimmed for good).
TEST_CASE("trim() discards a range again after it was reused", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 32ull << 20), kind);
        st->set_trim(SWMRTrimPolicy{.mode = SWMRTrimMode::OFF});
        const CtrID big = CtrID::make_random();
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto discarded_pages = [&] {
            size_t n = 0;
            const uint8_t* b = region.data();
            for (size_t p = 0; p < (32ull << 20) / 4096; p++) {
                bool all = true;
                for (size_t c = 0; c < 4096; c += 64) {
                    if (b[p * 4096 + c] != DISCARDED_BYTE) { all = false; break; }
                }
                n += all;
            }
            return n;
        };
        st->trim(0);
        const size_t first = discarded_pages();
        {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = create(snp, MapT(), big);
            for (int64_t k = 0; k < 300000; k++) map->upsert_key(k, k);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        const size_t filled = discarded_pages();
        {
            auto snp = ::memoria::store::internal::begin(*st);
            snp->drop_ctr(big);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        for (int c = 0; c < 3; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 10 + c, 1);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        st->trim(0);
        const size_t again = discarded_pages();
        INFO("discarded: first " << first << ", filled " << filled << ", again " << again);
        REQUIRE(filled + 1000 < first);
        CHECK(again + 300 >= first);
        CHECK(read(st) == model);
        st->close();
    }
}

// ER1, ST4, B2, EQ1: the error codes the laws name.
TEST_CASE("error codes of misuse and damage", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 10);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        {
            auto w = ::memoria::store::internal::begin(*st);
            std::string res = outcome_of([&] { ::memoria::store::internal::begin(*st); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::CONFLICT));
            ::memoria::store::internal::rollback(w);
        }
        if (kind == SWMRProfileKind::OLTP) {
            std::string res = outcome_of([&] { ::memoria::store::internal::begin(*st, "x"); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::UNSUPPORTED));
        }
        st->close();
        {
            std::string res = outcome_of([&] { ::memoria::store::internal::begin(*st); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::CONFLICT));
            res = outcome_of([&] { st->open(); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::CONFLICT));
        }
        st.reset();
        std::memset(region.data(), 0, 8192);
        std::string res = outcome_of([&] { open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind); });
        INFO(res);
        CHECK(is_code(res, ErrorCode::CORRUPT_DATA));
    }
}

// LY5: a store cut short opens with CORRUPT_DATA "truncated", wherever the
// cut is (below a snapshot superblock it was the device's INVALID_ARGUMENT).
TEST_CASE("a store cut short at any size", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        AlignedBuffer region(64ull << 20);
        Entries model;
        {
            StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
            {
                auto snp = ::memoria::store::internal::begin(*st);
                create(snp, MapT(), map_id());
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            for (int c = 0; c < 12; c++) {
                auto snp = ::memoria::store::internal::begin(*st);
                put(snp, model, c * 20000, 20000);
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            st->close();
        }
        for (uint64_t mb: {1ull, 2ull, 3ull, 4ull, 6ull, 8ull})
        {
            INFO("kind " << static_cast<int>(kind) << ", cut at " << mb << " MB");
            std::string res = outcome_of([&] {
                AlignedBuffer copy(mb << 20);
                std::memcpy(copy.data(), region.data(), mb << 20);
                auto st = open_device_swmr_store(std::make_unique<RamDevice>(copy.span()), kind);
                st->close();
            });
            INFO(res);
            if (res != "accepted") {
                CHECK(is_code(res, ErrorCode::CORRUPT_DATA));
                CHECK(res.find("truncated") != std::string::npos);
            }
        }
    }
}

// B20: check() reports damage as findings; it does not throw (a damaged node
// threw CORRUPT_DATA out of it).
TEST_CASE("check() over damaged blocks reports findings", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        AlignedBuffer region(16ull << 20);
        Entries model;
        uint64_t used = 0;
        {
            StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
            {
                auto snp = ::memoria::store::internal::begin(*st);
                create(snp, MapT(), map_id());
                put(snp, model, 0, 30000);
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            st->close();
        }
        used = 4ull << 20;
        std::mt19937_64 rng(7);
        int thrown = 0, opened = 0, found = 0;
        std::string first_throw;
        for (int round = 0; round < 60; round++)
        {
            AlignedBuffer copy(region.size());
            std::memcpy(copy.data(), region.data(), region.size());
            const uint64_t block = 4 + rng() % (used / 4096 - 4);
            for (int c = 0; c < 16; c++) {
                copy.data()[block * 4096 + 256 + c * 13] ^= 0x5A;
            }
            StorePtr st;
            try {
                st = open_device_swmr_store(std::make_unique<RamDevice>(copy.span()), kind);
            }
            catch (const std::exception&) {
                continue;
            }
            opened++;
            try {
                if (!check(st).empty()) found++;
            }
            catch (const std::exception& ex) {
                if (!thrown++) first_throw = ex.what();
            }
            try { st->close(); } catch (...) {}
        }
        INFO("kind " << static_cast<int>(kind) << ": opened " << opened << ", with findings " << found
             << ", check() threw " << thrown << ": " << first_throw);
        CHECK(thrown == 0);
    }
}

// E55: a reader's scan stepped leaf by leaf after close() fails with an
// error (readahead dereferenced the detached cache: SIGSEGV).
TEST_CASE("a reader scanning after close()", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 8ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 200000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto ro = st->open();
        auto map = find<MapT>(ro, map_id());
        auto ii = map->first_entry();
        st->close();
        std::string res = outcome_of([&] {
            for (int c = 0; c < 200 && is_valid_chunk(ii); c++) {
                ii = ii->next_chunk();
            }
        });
        INFO(res);
        CHECK(res != "accepted");
    }
}

// E53: a prepared writer's commit after close() is refused (it reported a
// commit a reopen does not have).
TEST_CASE("a prepared writer committed after close()", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto w = ::memoria::store::internal::begin(*st);
        Entries scratch = model;
        put(w, scratch, 1000, 100);
        ::memoria::store::internal::prepare(w, ConsistencyPoint::NO);
        st->close();
        std::string res = outcome_of([&] { ::memoria::store::internal::commit(w); });
        INFO(res);
        CHECK(is_code(res, ErrorCode::CONFLICT));
    }
}

// TR: blocks a rolled-back writer wrote back (a small cache) land on ranges
// trim() discarded; the next trim() discards them again.
TEST_CASE("trim() after a rollback that wrote back", "[store][swmr]")
{
    introspect::store::init_memoria();
    ::setenv("MEMORIA_SWMR_CACHE_BOUND", "262144", 1);
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 32ull << 20), kind);
        st->set_trim(SWMRTrimPolicy{.mode = SWMRTrimMode::OFF});
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto discarded_pages = [&] {
            size_t n = 0;
            const uint8_t* b = region.data();
            for (size_t p = 0; p < (32ull << 20) / 4096; p++) {
                bool all = true;
                for (size_t c = 0; c < 4096; c += 64) {
                    if (b[p * 4096 + c] != DISCARDED_BYTE) { all = false; break; }
                }
                n += all;
            }
            return n;
        };
        st->trim(0);
        const size_t first = discarded_pages();
        {
            auto w = ::memoria::store::internal::begin(*st);
            Entries scratch = model;
            put(w, scratch, 1000, 200000);
            ::memoria::store::internal::rollback(w);
        }
        const size_t written = discarded_pages();
        st->trim(0);
        const size_t again = discarded_pages();
        INFO("discarded: first " << first << ", after the rollback " << written << ", again " << again);
        REQUIRE(written + 500 < first);
        CHECK(again + 300 >= first);
        CHECK(read(st) == model);
        st->close();
    }
    ::unsetenv("MEMORIA_SWMR_CACHE_BOUND");
}

// B14: the CP timeout of a store just opened counts from the open (the
// loaded consistency point had no start time: every first AUTO commit after
// an open made a consistency point).
TEST_CASE("the first AUTO commit after an open", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        Entries model;
        auto cp_sequence = [&](StorePtr& st) {
            auto a = st->superblock_info(0);
            auto b = st->superblock_info(4096);
            REQUIRE(a.has_value());
            REQUIRE(b.has_value());
            return std::max(a->cp_sequence_id, b->cp_sequence_id);
        };
        {
            StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            st->close();
        }
        StorePtr st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        const auto before = cp_sequence(st);
        {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 1000, 10);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::AUTO);
        }
        CHECK(cp_sequence(st) == before);
        CHECK(read(st) == model);
        st->close();
    }
}

// B20: check() over a history of several snapshots with one block damaged:
// a snapshot that does not even open (its BlockMap or directory root) is a
// finding too.
TEST_CASE("check() over damaged blocks of older snapshots", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        AlignedBuffer region(16ull << 20);
        Entries model;
        {
            StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
            {
                auto snp = ::memoria::store::internal::begin(*st);
                create(snp, MapT(), map_id());
                put(snp, model, 0, 20000);
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            for (int c = 0; c < 4; c++) {
                auto snp = ::memoria::store::internal::begin(*st);
                put(snp, model, 100000 + c * 1000, 1000);
                ::memoria::store::internal::commit(snp, c == 3 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
            }
            st->close();
        }
        int thrown = 0, opened = 0;
        std::string first_throw;
        for (uint64_t block = 3; block < (4ull << 20) / 4096; block++)
        {
            AlignedBuffer copy(region.size());
            std::memcpy(copy.data(), region.data(), region.size());
            std::memset(copy.data() + block * 4096, 0x5A, 4096);
            StorePtr st;
            try {
                st = open_device_swmr_store(std::make_unique<RamDevice>(copy.span()), kind);
            }
            catch (const std::exception&) {
                continue;
            }
            opened++;
            try {
                st->check([](CheckSeverity, const U8String&) {});
            }
            catch (const std::exception& ex) {
                if (!thrown++) first_throw = std::to_string(block) + ": " + ex.what();
            }
            try { st->close(); } catch (...) {}
        }
        INFO("kind " << static_cast<int>(kind) << ": opened " << opened << ", check() threw " << thrown << ": " << first_throw);
        CHECK(thrown == 0);
    }
}

// PC3: a damaged older snapshot does not change what the head reads: the
// placements its walk resolved (check() walks it) stay its own.
TEST_CASE("the head reads the same after check() walked a damaged older snapshot", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
    INFO("kind " << static_cast<int>(kind));
    AlignedBuffer region(16ull << 20);
    Entries model;
    {
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 20000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        for (int c = 0; c < 4; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 100000 + c * 1000, 1000);
            ::memoria::store::internal::commit(snp, c == 3 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
        }
        st->close();
    }
    int poisoned = 0, tried = 0;
    std::string where;
    std::mt19937_64 rng(11);
    for (int round = 0; round < 4000; round++)
    {
        const uint64_t block = 3 + rng() % ((4ull << 20) / 4096 - 3);
        AlignedBuffer copy(region.size());
        std::memcpy(copy.data(), region.data(), region.size());
        copy.data()[block * 4096 + 256 + rng() % (4096 - 256)] ^= static_cast<uint8_t>(1u << (rng() % 8));
        StorePtr st;
        try {
            st = open_device_swmr_store(std::make_unique<RamDevice>(copy.span()), kind);
            if (read(st) != model) { st->close(); continue; }
        }
        catch (const std::exception&) {
            continue;
        }
        tried++;
        st->check([](CheckSeverity, const U8String&) {});
        std::string res = outcome_of([&] { if (read(st) != model) throw std::runtime_error("different data"); });
        if (res != "accepted") {
            if (!poisoned++) where = std::to_string(block) + ": " + res;
        }
        try { st->close(); } catch (...) {}
    }
    INFO("tried " << tried << ", the head changed after check() " << poisoned << ": " << where);
    CHECK(poisoned == 0);
    }
}

// FG3, E9: a store grows to its bound when the bound needs no new counters
// run (the run was planned for the unclamped step: the last growth was
// refused, 2 MB below the bound).
TEST_CASE("growth up to a small max_file_size", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-bound-small-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    for (bool lite: {false, true})
    {
        for (uint64_t bound: {4ull, 6ull, 8ull})
        {
            INFO("lite " << lite << ", bound " << bound << " MB");
            const fs::path path = dir / "s.mma";
            fs::remove(path);
            StorePtr st = lite ? create_lite_swmr_store(path.string(), SWMRParams(2).max_file_size(bound))
                               : create_swmr_store(path.string(), SWMRParams(2).max_file_size(bound));
            {
                auto snp = ::memoria::store::internal::begin(*st);
                create(snp, MapT(), map_id());
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            int64_t next = 0;
            bool full = false;
            for (int c = 0; c < 400 && !full; c++) {
                auto snp = ::memoria::store::internal::begin(*st);
                auto map = find<MapT>(snp, map_id());
                for (int k = 0; k < 2000; k++) {
                    try {
                        map->upsert_key(next, next);
                        next++;
                    }
                    catch (const std::exception&) {
                        full = true;
                        break;
                    }
                }
                if (snp->is_failed()) { ::memoria::store::internal::rollback(snp); break; }
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            st->close();
            const uint64_t size = fs::file_size(path);
            INFO("file " << size << ", entries " << next);
            CHECK(full);
            CHECK(size == bound << 20);
        }
    }
    fs::remove_all(dir);
}

// B19: a copy that fails (a damaged block of the source) leaves no file at
// its path: a retry is not refused by it. Both copies.
TEST_CASE("OLTP copy_to() that fails leaves nothing", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-copy-fail-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path src = dir / "store", copy = dir / "copy";
    Entries model;
    {
        auto st = create_oltp_store(src.string(), SWMRParams(8));
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 60000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        st->close();
    }
    std::vector<char> image(fs::file_size(src));
    {
        std::ifstream in(src, std::ios::binary);
        in.read(image.data(), static_cast<std::streamsize>(image.size()));
    }
    int failed_copies = 0;
    for (bool compaction: {false, true})
    {
        for (uint64_t block = 16; block < image.size() / 4096 && failed_copies < (compaction ? 6 : 3); block += 7)
        {
            auto damaged = image;
            std::memset(damaged.data() + block * 4096, 0x5A, 4096);
            {
                std::ofstream out(src, std::ios::binary | std::ios::trunc);
                out.write(damaged.data(), static_cast<std::streamsize>(damaged.size()));
            }
            SharedPtr<IOLTPStore<CoreApiProfile>> st;
            try {
                st = open_oltp_store(src.string(), SWMRParams());
            }
            catch (const std::exception&) {
                continue;
            }
            std::string first = outcome_of([&] { st->copy_to(U8String(copy.string()), compaction); });
            if (first == "accepted") {
                fs::remove(copy);
                st->close();
                continue;
            }
            failed_copies++;
            INFO("compaction " << compaction << ", block " << block << ": " << first);
            CHECK_FALSE(fs::exists(copy));
            std::string again = outcome_of([&] { st->copy_to(U8String(copy.string()), compaction); });
            INFO(again);
            CHECK(again.find("already exists") == std::string::npos);
            fs::remove(copy);
            st->close();
        }
    }
    CHECK(failed_copies >= 6);
    fs::remove_all(dir);
}

// BC4, B19: a compacting copy of a container larger than the cache (it held
// every copied block until the end): the copies are evicted between its two
// passes, got again and resolved; the copy reads as the source.
TEST_CASE("OLTP copy_to(compaction) within the cache bound", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-copy-bound-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path src = dir / "store", copy = dir / "copy";
    Entries model;
    ::setenv("MEMORIA_SWMR_CACHE_BOUND", "1048576", 1);
    {
        auto st = create_oltp_store(src.string(), SWMRParams(8));
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 400000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        st->copy_to(U8String(copy.string()), true);
        st->close();
    }
    ::unsetenv("MEMORIA_SWMR_CACHE_BOUND");
    // The copy reads as the source.
    auto st = open_oltp_store(copy.string(), SWMRParams());
    auto ro = st->open();
    auto map = find<MapT>(ro, map_id());
    REQUIRE(map);
    Entries got;
    map->for_each([&](auto k, auto v) { got[k] = v; });
    CHECK(got == model);
    st->close();
    fs::remove_all(dir);
}

// FG3: a store is not created larger than its max_file_size.
TEST_CASE("create() with file_size above max_file_size", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-create-bound-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    for (bool lite: {false, true})
    {
        INFO("lite " << lite);
        const fs::path path = dir / "s.mma";
        std::string res = outcome_of([&] {
            auto st = lite ? create_lite_swmr_store(path.string(), SWMRParams(32).max_file_size(16))
                           : create_swmr_store(path.string(), SWMRParams(32).max_file_size(16));
            st->close();
        });
        INFO(res);
        CHECK(is_code(res, ErrorCode::INVALID_ARGUMENT));
        CHECK_FALSE(fs::exists(path));
    }
    fs::remove_all(dir);
}

// SB1, SB3, SB7: snapshot superblocks. Every snapshot's ID is its own and
// unique in the history; its superblock is a level-0 block of its own inside
// the store; a snapshot's sequence is its parent's + 1 and its CP sequence
// its parent's (+ 1 when it is a consistency point).
TEST_CASE("snapshot superblocks: IDs, positions, sequences", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 8ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        std::set<uint64_t> cps;   // sequences of the consistency points
        for (int c = 0; c < 24; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, c * 500, 300);
            snp->set_transient(false);
            const bool cp = c % 3 == 0;
            ::memoria::store::internal::commit(snp, cp ? ConsistencyPoint::YES : ConsistencyPoint::NO);
        }
        const auto history = st->history_info();
        REQUIRE(history.size() >= 20);
        std::set<std::string> ids;
        std::set<uint64_t> positions;
        const uint64_t size = st->inspect_buffer_size();
        for (const auto& h: history) {
            const std::string id = format_u8("{}", h.snapshot_id).to_std_string();
            CHECK(ids.insert(id).second);                       // SB7
            CHECK(positions.insert(h.superblock_pos).second);   // SB3
            CHECK(h.superblock_pos % 4096 == 0);
            CHECK(h.superblock_pos >= 8192);
            CHECK(h.superblock_pos + 4096 <= size);
            auto sb = st->superblock_info(h.superblock_pos);
            REQUIRE(sb.has_value());
            CHECK(sb->file_pos == h.superblock_pos);
            CHECK(sb->snapshot_id == h.snapshot_id);
        }
        // SB1: a snapshot takes the head's sequence + 1 and its CP sequence
        // (+ 1 for a consistency point); evicted snapshots leave gaps.
        std::vector<std::pair<uint64_t, uint64_t>> seqs;
        for (const auto& h: history) {
            seqs.emplace_back(h.sequence_id, h.cp_sequence_id);
        }
        std::sort(seqs.begin(), seqs.end());
        for (size_t c = 1; c < seqs.size(); c++) {
            INFO("sequence " << seqs[c].first << " cp " << seqs[c].second << " after " << seqs[c - 1].first
                 << " cp " << seqs[c - 1].second);
            CHECK(seqs[c].first > seqs[c - 1].first);
            CHECK(seqs[c].second >= seqs[c - 1].second);
            if (seqs[c].first == seqs[c - 1].first + 1) {
                CHECK(seqs[c].second <= seqs[c - 1].second + 1);
            }
        }
        CHECK(check(st) == "");
        st->close();
    }
}

// DR3: an import does not replace a container open in the snapshot (an
// object holding its root): CONFLICT, and the snapshot goes on.
TEST_CASE("an import over a container open in the snapshot", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 1000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto old_snp = st->open();
        Entries later = model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, later, 5000, 1000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(snp, map_id());
            REQUIRE(map);
            std::string res = outcome_of([&] { snp->import_ctr_from(old_snp, map_id()); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::CONFLICT));
            REQUIRE_FALSE(snp->is_failed());
            map->upsert_key(99999, 1);
            later[99999] = 1;
            map.reset();
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        old_snp.reset();
        CHECK(read(st) == later);
        CHECK(check(st) == "");
        st->close();
    }
}

// A removed branch's name used again: the old branch's fork point is still
// freed when the branches that started from it are removed (the walk took
// the new branch's head as the old one's: the fork point stayed for good).
TEST_CASE("history: a removed branch's name used again", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        std::vector<UID256> removed;
        auto persistent_commit = [&](SharedPtr<ISWMRStoreWritableSnapshot<CoreApiProfile>>& snp, int64_t from) {
            Entries scratch = model;
            put(snp, scratch, from, 50);
            snp->set_transient(false);
            removed.push_back(snp->snapshot_id());
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        };
        { auto snp = ::memoria::store::internal::branch_from(*st, "main", "b"); persistent_commit(snp, 1000); }
        const UID256 b1 = removed.back();
        { auto snp = ::memoria::store::internal::begin(*st, "b"); persistent_commit(snp, 2000); }
        { auto snp = ::memoria::store::internal::branch_from(*st, b1, "c"); persistent_commit(snp, 3000); }
        { auto snp = ::memoria::store::internal::branch_from(*st, b1, "d"); persistent_commit(snp, 4000); }
        {
            auto snp = ::memoria::store::internal::begin(*st);
            CHECK(snp->remove_branch("b"));
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        {
            // "b" again, from main's head.
            auto snp = ::memoria::store::internal::begin(*st, "b");
            Entries scratch = model;
            put(snp, scratch, 5000, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        {
            auto snp = ::memoria::store::internal::begin(*st);
            CHECK(snp->remove_branch("c"));
            CHECK(snp->remove_branch("d"));
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        for (int c = 0; c < 4; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 10000 + c * 100, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        for (const auto& id: removed) {
            INFO("snapshot " << id);
            CHECK_FALSE(in_history(st, id));
        }
        CHECK(read(st) == model);
        st->close();
    }
}

// remove_snapshot() of another branch's head (B13): refused with CONFLICT
// (it was marked transient and never evicted: the branch holds its head).
TEST_CASE("history: removing another branch's head", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        UID256 b1, b2;
        { auto snp = ::memoria::store::internal::branch_from(*st, "main", "b"); snp->set_transient(false); b1 = snp->snapshot_id(); Entries s = model; put(snp, s, 1000, 50); ::memoria::store::internal::commit(snp, ConsistencyPoint::YES); }
        { auto snp = ::memoria::store::internal::begin(*st, "b"); snp->set_transient(false); b2 = snp->snapshot_id(); Entries s = model; put(snp, s, 2000, 50); ::memoria::store::internal::commit(snp, ConsistencyPoint::YES); }
        {
            auto snp = ::memoria::store::internal::begin(*st);
            std::string what;
            try {
                snp->remove_snapshot(b2);
            }
            catch (const ErrorException& e) {
                CHECK(error_code(e.error()) == ErrorCode::CONFLICT);
                what = e.what();
            }
            INFO(what);
            CHECK(what.find("head of branch 'b'") != std::string::npos);
            // Its parent is not a head: removed.
            CHECK(snp->remove_snapshot(b1));
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        for (int c = 0; c < 4; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 10000 + c * 100, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        CHECK_FALSE(in_history(st, b1));
        auto head = st->open("b");
        CHECK(head->snapshot_id() == b2);
        head.reset();
        st->close();
    }
}

// ER1: the codes of misuse in the user's terms (they were INTERNAL, or a
// bare std::bad_optional_access): what is not there is NOT_FOUND, a call in
// the wrong state CONFLICT, a missing argument INVALID_ARGUMENT.
TEST_CASE("error codes of misuse, round 7", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-codes7-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    {
        const fs::path p = dir / "nosize";
        for (int kind = 0; kind < 3; kind++) {
            INFO("kind " << kind);
            std::string res = outcome_of([&] {
                if (kind == 0) create_swmr_store(p.string(), SWMRParams())->close();
                else if (kind == 1) create_lite_swmr_store(p.string(), SWMRParams())->close();
                else create_oltp_store(p.string(), SWMRParams())->close();
            });
            INFO(res);
            CHECK(is_code(res, ErrorCode::INVALID_ARGUMENT));
            CHECK_FALSE(fs::exists(p));
        }
    }
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        std::string res = outcome_of([&] { st->open(UID256::make_random()); });
        INFO(res);
        CHECK(is_code(res, ErrorCode::NOT_FOUND));
        res = outcome_of([&] { st->open(U8String("no-such-branch")); });
        INFO(res);
        CHECK(is_code(res, ErrorCode::NOT_FOUND));
        res = outcome_of([&] { ::memoria::store::internal::rollback(::memoria::store::internal::branch_from(*st, UID256::make_random(), "x")); });
        INFO(res);
        CHECK(is_code(res, ErrorCode::NOT_FOUND));
        {
            auto w = ::memoria::store::internal::begin(*st);
            ::memoria::store::internal::commit(w, ConsistencyPoint::NO);
            res = outcome_of([&] { ::memoria::store::internal::commit(w, ConsistencyPoint::NO); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::CONFLICT));
        }
        {
            auto w = ::memoria::store::internal::begin(*st);
            ::memoria::store::internal::rollback(w);
            res = outcome_of([&] { ::memoria::store::internal::commit(w, ConsistencyPoint::NO); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::CONFLICT));
        }
        {
            auto w = ::memoria::store::internal::begin(*st);
            res = outcome_of([&] { st->trim(); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::CONFLICT));
            ::memoria::store::internal::rollback(w);
        }
        {
            auto w = ::memoria::store::internal::branch_from(*st, "main", "b");
            res = outcome_of([&] { w->remove_branch("main"); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::CONFLICT));
            ::memoria::store::internal::rollback(w);
        }
        st->close();
    }
    {
        // A second writable open of one file: CONFLICT (ER1).
        const fs::path p = dir / "locked";
        auto s = create_lite_swmr_store(p.string(), SWMRParams(16));
        std::string res = outcome_of([&] { open_lite_swmr_store(p.string()); });
        INFO(res);
        CHECK(is_code(res, ErrorCode::CONFLICT));
        s->close();
    }
    fs::remove_all(dir);
}

// open_oltp_store() of a counters store: refused, the store unchanged (it
// was opened writable and closed: a consistency point added).
TEST_CASE("open_oltp_store() of a counters store changes nothing", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-oltp-refused-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path p = dir / "lite";
    {
        auto s = create_lite_swmr_store(p.string(), SWMRParams(16));
        Entries model;
        auto w = ::memoria::store::internal::begin(*s);
        create(w, MapT(), map_id());
        put(w, model, 0, 50);
        ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
        auto w2 = ::memoria::store::internal::begin(*s);
        put(w2, model, 100, 50);
        ::memoria::store::internal::commit(w2, ConsistencyPoint::NO);
        s->flush();
        // Dropped without close(): the header stays as flush() left it.
    }
    auto bytes = [&] {
        std::ifstream in(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const std::string before = bytes();
    std::string res = outcome_of([&] { open_oltp_store(p.string())->close(); });
    INFO(res);
    CHECK(res != "accepted");
    CHECK(bytes() == before);
    fs::remove_all(dir);
}

// create over a device that holds a store, too small for the new one: refused
// before anything is written (the old store's header slots were overwritten).
TEST_CASE("a create refused for its size keeps the device", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(8ull << 20);
        {
            StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
            value_or_throw(st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            st->close();
        }
        std::string res = outcome_of([&] {
            create_device_swmr_store(std::make_unique<RamDevice>(region.span().subspan(0, 64 * 1024)), kind)->close();
        });
        INFO(res);
        CHECK(res != "accepted");
        res = outcome_of([&] { open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind)->close(); });
        INFO(res);
        CHECK(res == "accepted");
    }
}

// B3: begin(branch) continues the branch or starts it from main, as the
// history is when it gets the writer's mutex (decided before, a branch made
// meanwhile by another fiber's writer failed it with CONFLICT).
TEST_CASE("begin(branch) waiting for another fiber's writer", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto w = ::memoria::store::internal::begin(*st);
        UID256 b_head;
        std::string res3, res2;
        fibers::fiber f3([&] {
            res3 = outcome_of([&] {
                auto b = ::memoria::store::internal::branch_from(*st, "main", "b");
                b_head = b->snapshot_id();
                ::memoria::store::internal::commit(b, ConsistencyPoint::NO);
            });
        });
        fibers::fiber f2([&] {
            fibers::this_fiber::yield();
            res2 = outcome_of([&] {
                auto b = ::memoria::store::internal::begin(*st, "b");
                ::memoria::store::internal::commit(b, ConsistencyPoint::NO);
            });
        });
        for (int y = 0; y < 10; y++) {
            fibers::this_fiber::yield();
        }
        ::memoria::store::internal::commit(w, ConsistencyPoint::NO);
        f3.join();
        f2.join();
        INFO(res3 << " / " << res2);
        CHECK(res3 == "accepted");
        CHECK(res2 == "accepted");
        st->close();
    }
}

// superblock_info() of a position near 2^64: empty (its bound check wrapped:
// the device's INVALID_ARGUMENT was thrown).
TEST_CASE("superblock_info() past the end of the address space", "[store][swmr]")
{
    introspect::store::init_memoria();
    AlignedBuffer region(64ull << 20);
    StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), SWMRProfileKind::COW_LITE);
    value_or_throw(st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
    for (uint64_t pos: {~uint64_t{0} - 4095, ~uint64_t{0} - 8191, uint64_t{1} << 63}) {
        INFO("pos " << pos);
        std::string res = outcome_of([&] { CHECK_FALSE(st->superblock_info(pos).has_value()); });
        CHECK(res == "accepted");
    }
    st->close();
}

// A branch name of exactly MAX_BRANCH_NAME_BYTES: accepted, kept by a reopen.
TEST_CASE("a branch name of the largest size", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        const std::string name(1024, 'n');
        {
            StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
            value_or_throw(st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            std::string res = outcome_of([&] { ::memoria::store::internal::commit(::memoria::store::internal::branch_from(*st, "main", U8String(name)), ConsistencyPoint::YES); });
            INFO(res);
            CHECK(res == "accepted");
            st->close();
        }
        StorePtr st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        std::string res = outcome_of([&] { st->open(U8String(name)); });
        INFO(res);
        CHECK(res == "accepted");
        st->close();
    }
}

// OUT_OF_SPACE of a container whose new nodes are larger than its root: the
// reservation counts them at the new size, the snapshot stays ACTIVE (it
// reserved 4K blocks; the 1 MiB allocation failed the snapshot).
TEST_CASE("a full store and a container's larger new nodes", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-big-nodes-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    for (bool lite: {false, true})
    {
        INFO("lite " << lite);
        const fs::path p = dir / "s";
        fs::remove(p);
        auto st = lite ? create_lite_swmr_store(p.string(), SWMRParams(2).max_file_size(4))
                       : create_swmr_store(p.string(), SWMRParams(2).max_file_size(4));
        {
            auto w = ::memoria::store::internal::begin(*st);
            create(w, MapT(), map_id());
            ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
        }
        auto w = ::memoria::store::internal::begin(*st);
        auto map = find<MapT>(w, map_id());
        map->set_new_block_size(1 << 20);
        std::string res;
        int64_t k = 0;
        for (; k < 10000000; k++) {
            res = outcome_of([&] { map->upsert_key(k, k); });
            if (res != "accepted") {
                break;
            }
        }
        INFO(res << " at " << k);
        CHECK(is_code(res, ErrorCode::OUT_OF_SPACE));
        res = outcome_of([&] { ::memoria::store::internal::commit(w, ConsistencyPoint::YES); });
        INFO(res);
        CHECK(res == "accepted");
        st->close();
    }
    fs::remove_all(dir);
}

// ST4: a container of a rolled-back writer: reads refused with CONFLICT
// (they read through to positions the rollback freed: another writer's
// nodes, or a reload marked dirty and written back to free space).
TEST_CASE("a rolled-back writer's container", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        ::setenv("MEMORIA_SWMR_CACHE_BOUND", "65536", 1);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        ::unsetenv("MEMORIA_SWMR_CACHE_BOUND");
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 3000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto w1 = ::memoria::store::internal::begin(*st);
        auto m1 = find<MapT>(w1, map_id());
        for (int64_t k = 0; k < 5000; k++) {
            m1->upsert_key(k, k + 1);
        }
        ::memoria::store::internal::rollback(w1);
        {
            auto w2 = ::memoria::store::internal::begin(*st);
            auto m2 = find<MapT>(w2, map_id());
            for (int64_t k = 0; k < 5000; k++) {
                m2->upsert_key(k, k * 3);
                model[k] = k * 3;
            }
            ::memoria::store::internal::commit(w2, ConsistencyPoint::NO);
        }
        std::string res = outcome_of([&] {
            Entries got;
            m1->for_each([&](auto k, auto v) { got[k] = v; });
        });
        INFO(res);
        CHECK(is_code(res, ErrorCode::CONFLICT));
        m1.reset();
        w1.reset();
        CHECK(read(st) == model);
        CHECK(check(st).empty());
        st->close();
    }
}

// B5 Pre: a container used after drop_ctr(): NOT_FOUND, the snapshot ACTIVE
// (it failed the snapshot with an INTERNAL "BlockId is null").
TEST_CASE("a container used after drop_ctr()", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto snp = ::memoria::store::internal::begin(*st);
        auto m = find<MapT>(snp, map_id());
        snp->drop_ctr(map_id());
        std::string res = outcome_of([&] { m->upsert_key(1, 1); });
        INFO(res);
        CHECK(is_code(res, ErrorCode::NOT_FOUND));
        res = outcome_of([&] { ::memoria::store::internal::commit(snp, ConsistencyPoint::YES); });
        INFO(res);
        CHECK(res == "accepted");
        st->close();
    }
}

// ER1: create() of a container ID this snapshot has open: CONFLICT.
TEST_CASE("create() of a container open in the snapshot", "[store][swmr]")
{
    introspect::store::init_memoria();
    AlignedBuffer region(64ull << 20);
    StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), SWMRProfileKind::COW_LITE);
    Entries model;
    {
        auto snp = ::memoria::store::internal::begin(*st);
        create(snp, MapT(), map_id());
        put(snp, model, 0, 100);
        ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
    }
    auto snp = ::memoria::store::internal::begin(*st);
    auto m = find<MapT>(snp, map_id());
    std::string res = outcome_of([&] { create(snp, MapT(), map_id()); });
    INFO(res);
    CHECK(is_code(res, ErrorCode::CONFLICT));
    ::memoria::store::internal::rollback(snp);
    st->close();
}

namespace {
// A writer whose store is full: X filled until an upsert is refused.
void fill_until_refused(const SharedPtr<ISWMRStoreWritableSnapshot<CoreApiProfile>>& w, const CtrID& id)
{
    auto map = find<MapT>(w, id);
    std::string res;
    for (int64_t k = 0; k < 10000000; k++) {
        res = outcome_of([&] { map->upsert_key(k, k); });
        if (res != "accepted") {
            break;
        }
    }
    INFO(res);
    REQUIRE(is_code(res, ErrorCode::OUT_OF_SPACE));
    REQUIRE_FALSE(w->is_failed());
}
}

// B18/RS1: imports into a full store: refused with OUT_OF_SPACE, the writer
// ACTIVE, the commit goes through and the counters agree.
TEST_CASE("imports into a full store", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(32ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            create(snp, MapT(), map_id(2));
            for (uint64_t i = 10; i < 2010; i++) {
                create(snp, MapT(), map_id(i));
            }
            put(snp, model, 0, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto old = st->open();
        {
            auto snp = ::memoria::store::internal::begin(*st);
            for (uint64_t i = 10; i < 2010; i++) {
                snp->drop_ctr(map_id(i));
            }
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto w = ::memoria::store::internal::begin(*st);
        fill_until_refused(w, map_id(2));
        std::string res;
        for (uint64_t i = 10; i < 2010; i++) {
            res = outcome_of([&] { w->import_new_ctr_from(old, map_id(i)); });
            if (res != "accepted") {
                break;
            }
        }
        INFO(res);
        CHECK(is_code(res, ErrorCode::OUT_OF_SPACE));
        CHECK_FALSE(w->is_failed());
        res = outcome_of([&] { ::memoria::store::internal::commit(w, ConsistencyPoint::YES); });
        INFO(res);
        CHECK(res == "accepted");
        res = outcome_of([&] { w.reset(); });
        CHECK(res == "accepted");
        res = outcome_of([&] { old.reset(); });
        CHECK(res == "accepted");
        res = outcome_of([&] { CHECK(check(st) == ""); });
        CHECK(res == "accepted");
        st->close();
    }
}

// B5 step 2: a container property that grows the root in a full store:
// refused before any change, the writer ACTIVE.
TEST_CASE("a large container property in a full store", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(8ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            create(snp, MapT(), map_id(2));
            put(snp, model, 0, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto w = ::memoria::store::internal::begin(*st);
        fill_until_refused(w, map_id(2));
        auto map = find<MapT>(w, map_id());
        std::string res = outcome_of([&] { map->set_ctr_property("k", U8String(200000, 'x')); });
        INFO(res);
        CHECK(is_code(res, ErrorCode::OUT_OF_SPACE));
        CHECK_FALSE(w->is_failed());
        res = outcome_of([&] { ::memoria::store::internal::commit(w, ConsistencyPoint::YES); });
        INFO(res);
        CHECK(res == "accepted");
        w.reset();
        CHECK(check(st) == "");
        st->close();
    }
}

// B5 Fail: drop_ctr() in a full store: done or refused, the writer ACTIVE.
TEST_CASE("drop_ctr() in a full store", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(8ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            for (uint64_t i = 1; i < 300; i++) {
                create(snp, MapT(), map_id(i));
            }
            put(snp, model, 0, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto w = ::memoria::store::internal::begin(*st);
        std::string res;
        for (uint64_t i = 1000; i < 200000; i++) {
            res = outcome_of([&] { create(w, MapT(), map_id(i)); });
            if (res != "accepted") {
                break;
            }
        }
        INFO(res);
        REQUIRE(is_code(res, ErrorCode::OUT_OF_SPACE));
        REQUIRE_FALSE(w->is_failed());
        for (uint64_t i = 2; i < 300; i++) {
            res = outcome_of([&] { w->drop_ctr(map_id(i)); });
            if (res != "accepted") {
                break;
            }
        }
        INFO(res);
        CHECK((res == "accepted" || is_code(res, ErrorCode::OUT_OF_SPACE)));
        CHECK_FALSE(w->is_failed());
        res = outcome_of([&] { ::memoria::store::internal::commit(w, ConsistencyPoint::YES); });
        INFO(res);
        CHECK(res == "accepted");
        w.reset();
        CHECK(check(st) == "");
        st->close();
    }
}

// ER1: drop_ctr() of a prepared or committed writer: CONFLICT; clone_ctr()
// of a container the snapshot does not have: NOT_FOUND.
TEST_CASE("error codes at the store/container boundary, round 9", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        {
            auto w = ::memoria::store::internal::begin(*st);
            ::memoria::store::internal::prepare(w, ConsistencyPoint::YES);
            std::string res = outcome_of([&] { w->drop_ctr(map_id()); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::CONFLICT));
            ::memoria::store::internal::commit(w, ConsistencyPoint::YES);
            res = outcome_of([&] { w->drop_ctr(map_id()); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::CONFLICT));
        }
        if (kind != SWMRProfileKind::OLTP) {
            auto w = ::memoria::store::internal::begin(*st);
            std::string res = outcome_of([&] { w->clone_ctr(CtrID::make_random()); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::NOT_FOUND));
            CHECK_FALSE(w->is_failed());
            ::memoria::store::internal::rollback(w);
        }
        CHECK(read(st) == model);
        CHECK(check(st) == "");
        st->close();
    }
}

// B5 Pre: properties that overflow the largest root only together: refused
// with the snapshot ACTIVE.
TEST_CASE("container properties that together overflow the root", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    for (bool refs: {false, true})
    {
        INFO("kind " << static_cast<int>(kind) << ", references " << refs);
        AlignedBuffer region(128ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto w = ::memoria::store::internal::begin(*st);
        auto map = find<MapT>(w, map_id());
        std::string res = "accepted";
        if (refs) {
            const size_t key_size = 64 << 10;
            for (int i = 0; i < 100000 && res == "accepted"; i++) {
                std::string key = std::to_string(i) + std::string(key_size, 'r');
                res = outcome_of([&] { map->set_ctr_reference(key, CtrID::make_random()); });
            }
        }
        else {
            const size_t size = 200 << 10;
            for (int i = 0; i < 100 && res == "accepted"; i++) {
                res = outcome_of([&] { map->set_ctr_property(std::to_string(i), U8String(size, 'x')); });
            }
        }
        INFO(res);
        CHECK(res != "accepted");
        CHECK_FALSE(w->is_failed());
        res = outcome_of([&] { ::memoria::store::internal::commit(w, ConsistencyPoint::YES); });
        INFO(res);
        CHECK(res == "accepted");
        w.reset();
        map.reset();
        CHECK(read(st) == model);
        CHECK(check(st) == "");
        st->close();
    }
}

// A reference to a system container: refused when it is set (drop() of the
// container dropped what it referenced, then failed on it, for good).
TEST_CASE("a container reference to a system container", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        const CtrID a = CtrID::make_random(), b = CtrID::make_random();
        {
            auto snp = ::memoria::store::internal::begin(*st);
            auto ca = create(snp, MapT(), a);
            auto cb = create(snp, MapT(), b);
            cb->upsert_key(2, 2);
            ca->set_ctr_reference("a", b);
            std::string res = outcome_of([&] { ca->set_ctr_reference("b", swmr::DirectoryCtrID); });
            INFO(res);
            CHECK(is_code(res, ErrorCode::INVALID_ARGUMENT));
            CHECK_FALSE(snp->is_failed());
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        {
            auto snp = ::memoria::store::internal::begin(*st);
            std::string res = outcome_of([&] { snp->drop_ctr(a); });
            INFO(res);
            CHECK(res == "accepted");
            CHECK_FALSE(snp->is_failed());
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        CHECK(check(st).empty());
        st->close();
    }
}

// cleanup() of a container whose root grew for its properties: an empty
// container that keeps them (it panicked: the new root was of the size for
// new nodes).
TEST_CASE("cleanup() of a container with a large root", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 3000);
            auto map = find<MapT>(snp, map_id());
            map->set_ctr_property("k", U8String(6000, 'x'));
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        {
            auto snp = ::memoria::store::internal::begin(*st);
            auto map = find<MapT>(snp, map_id());
            std::string res = outcome_of([&] { map->cleanup(); });
            INFO(res);
            CHECK(res == "accepted");
            auto p = map->get_ctr_property("k");
            CHECK((p && p->size() == 6000));
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        CHECK(read(st).empty());
        CHECK(check(st).empty());
        st->close();
    }
}

// A Cow file store with QUEUE reclamation: UNSUPPORTED (it was created; its
// BlockMap's dead IDs were forgotten at every reopen).
TEST_CASE("a Cow store with QUEUE reclamation", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-misuse-cow-queue-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    std::string res = outcome_of([&] {
        auto st = create_swmr_store((dir / "s").string(), SWMRParams(2).reclamation(SWMRReclamation::QUEUE));
        st->close();
    });
    INFO(res);
    CHECK(is_code(res, ErrorCode::UNSUPPORTED));
    fs::remove_all(dir);
}

// B13: a removed branch's fork point with one other branch on it stays, for
// it (the walk counted the branch it came from as gone and the other one as
// its own child: the fork point was evicted, the other branch reparented).
TEST_CASE("history: a removed branch's fork point of one other branch", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    for (bool fork_at_head: {false, true})
    {
        INFO("kind " << static_cast<int>(kind) << ", fork at head " << fork_at_head);
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 100);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto persistent_commit = [&](SharedPtr<ISWMRStoreWritableSnapshot<CoreApiProfile>> snp, int64_t from) {
            Entries scratch = model;
            put(snp, scratch, from, 50);
            snp->set_transient(false);
            const UID256 id = snp->snapshot_id();
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            return id;
        };
        const UID256 b1 = persistent_commit(::memoria::store::internal::branch_from(*st, "main", "b"), 1000);
        if (!fork_at_head) {
            persistent_commit(::memoria::store::internal::begin(*st, "b"), 2000);
        }
        const UID256 c1 = persistent_commit(::memoria::store::internal::branch_from(*st, b1, "c"), 3000);
        {
            auto snp = ::memoria::store::internal::begin(*st);
            CHECK(snp->remove_branch("b"));
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        for (int c = 0; c < 3; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 10000 + c * 100, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        CHECK(in_history(st, b1));
        bool found = false;
        for (const auto& info: st->history_info()) {
            if (info.snapshot_id == c1) {
                found = true;
                CHECK((info.parent_id && *info.parent_id == b1));
            }
        }
        CHECK(found);
        CHECK(check(st).empty());
        st->close();
    }
}

// A long persistent history torn down on a fiber: 20,000 snapshots, the
// store dropped on a fiber of the default 1 MiB stack (a descriptor released
// its parent from its destructor, recursively, as deep as the chain: the
// stack overflowed).
TEST_CASE("history: a long persistent history closed on a fiber", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    for (bool reopen: {false, true})
    {
        INFO("kind " << static_cast<int>(kind) << ", reopen " << reopen);
        AlignedBuffer region(2ull << 30);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        for (int c = 0; c < 20000; c++) {
            auto snp = ::memoria::store::internal::begin(*st);
            find<MapT>(snp, map_id())->upsert_key(c, c);
            snp->set_transient(false);
            ::memoria::store::internal::commit(snp, c % 1000 == 999 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
        }
        st->close();
        if (reopen) {
            st.reset();
            st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
            st->close();
        }
        fibers::fiber f(fibers::attributes{.name = "teardown"}, [&] {
            st.reset();
        });
        REQUIRE(f.join());
    }
}

// ST4: a reader's container whose blocks are all pinned (one leaf, the
// root) read after close(): CONFLICT (it read the pinned root on).
TEST_CASE("a reader of a one-node container after close()", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 8ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 20);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto ro = st->open();
        auto map = find<MapT>(ro, map_id());
        st->close();
        std::string res = outcome_of([&] {
            Entries got;
            map->for_each([&](auto k, auto v) { got[k] = v; });
        });
        INFO(res);
        CHECK(is_code(res, ErrorCode::CONFLICT));
        res = outcome_of([&] { (void)map->find(5); });
        INFO(res);
        CHECK(is_code(res, ErrorCode::CONFLICT));
    }
}

// A user function that changes the container it was called from, mid-
// operation: with_value()'s function upserts other keys (its iterator went
// stale: the update landed by the old position); a batch producer upserts.
// Refused with CONFLICT; the snapshot stays usable, the store checks clean.
TEST_CASE("a user function changing its own container", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 8ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 3000);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        auto w = ::memoria::store::internal::begin(*st);
        auto map = find<MapT>(w, map_id());
        std::string res = outcome_of([&] {
            map->with_value(1500, [&](auto v) {
                for (int64_t k = 0; k < 1000; k++) {
                    map->upsert_key(-1 - k, k);
                }
                return v;
            });
        });
        INFO(res);
        CHECK(is_code(res, ErrorCode::CONFLICT));
        CHECK_FALSE(w->is_failed());
        int64_t next = 100000;
        res = outcome_of([&] {
            map->append([&](auto& buf) {
                for (int c = 0; c < 1000; c++, next++) {
                    buf.keys().append(next);
                    buf.values().append(next);
                }
                if (next >= 103000) {
                    map->upsert_key(-5000, 1);
                }
                return next >= 106000;
            });
        });
        INFO(res);
        CHECK(is_code(res, ErrorCode::CONFLICT));
        CHECK_FALSE(w->is_failed());
        ::memoria::store::internal::rollback(w);
        CHECK(read(st) == model);
        CHECK(check(st).empty());
        st->close();
    }
}

// history_info() of snapshots committed after the last consistency point:
// their entries are read from the head's history container (CP1's lacked
// them: has_metadata false).
TEST_CASE("history_info() past the last consistency point", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 8ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 20);
            snp->set_transient(false);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        UID256 late;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            put(snp, model, 100, 20);
            snp->set_transient(false);
            late = snp->snapshot_id();
            ::memoria::store::internal::commit(snp, ConsistencyPoint::NO);
        }
        bool found = false;
        for (const auto& info: st->history_info()) {
            if (info.snapshot_id == late) {
                found = true;
                CHECK(info.has_metadata);
                CHECK_FALSE(info.transient);
            }
        }
        CHECK(found);
        st->close();
    }
}

// M-R17 (docs/memoria-review.md): a read-only snapshot's find() of a system
// container returned the snapshot's own handle, detached from it (it does
// not keep the snapshot): used after the snapshot went, a use-after-free.
// The handle is an instance of its own now, and keeps the snapshot.
TEST_CASE("M-R17: a reader's system container outlives the reader's handle", "[store][swmr][memoria-review]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        AlignedBuffer region(64ull << 20);
        StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            auto snp = ::memoria::store::internal::begin(*st);
            create(snp, MapT(), map_id());
            put(snp, model, 0, 50);
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        size_t found = 0;
        for (const auto& id: {swmr::DirectoryCtrID, swmr::AllocationMapCtrID, swmr::HistoryCtrID, swmr::BlockMapCtrID})
        {
            INFO("kind " << static_cast<int>(kind) << ", id " << id.to_u8().to_std_string());
            CtrSharedPtr<CtrReferenceable<CoreApiProfile>> h;
            {
                auto r = st->open();
                h = r->find(id);
                // A check() initialises the snapshot's own allocation map:
                // it detached a user's handle on it.
                (void)check(st);
            }
            if (!h) {
                continue;
            }
            found++;
            auto block = h->root_block();
            CHECK(block);
            CHECK(!h->describe_datatype().to_std_string().empty());
        }
        CHECK(found >= 2);
        CHECK(read(st) == model);
        st->close();
    }
}

// M-R17: the block counters' cursor iterated the store's live map: close()
// cleared it, a commit rehashed it, and the cursor read freed buckets.
TEST_CASE("M-R17: the block counters' cursor outlives commits and close()", "[store][swmr][memoria-review]")
{
    introspect::store::init_memoria();
    AlignedBuffer region(64ull << 20);
    StorePtr st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), SWMRProfileKind::COW);
    Entries model;
    {
        auto snp = ::memoria::store::internal::begin(*st);
        create(snp, MapT(), map_id());
        put(snp, model, 0, 200);
        ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
    }
    auto count = [](auto& cursor) {
        size_t n = 0;
        SWMRBlockCounter c;
        while (cursor->next(c)) {
            CHECK(c.refcount > 0);
            n++;
        }
        return n;
    };
    size_t expected = 0;
    {
        auto c = st->inspect_block_counters();
        expected = count(c);
    }
    REQUIRE(expected > 0);

    auto during_commits = st->inspect_block_counters();
    SWMRBlockCounter first;
    REQUIRE(during_commits->next(first));
    for (int i = 0; i < 20; i++) {
        auto snp = ::memoria::store::internal::begin(*st);
        put(snp, model, 10000 + i * 500, 500);
        ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
    }
    CHECK(count(during_commits) + 1 == expected);

    auto at_close = st->inspect_block_counters();
    size_t now = 0;
    {
        auto c = st->inspect_block_counters();
        now = count(c);
    }
    st->close();
    CHECK(count(at_close) == now);
}
