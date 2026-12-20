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

// A store of branches (SWMR's block counters) as an OLTP store: its read
// contexts on other threads (docs/sql-branches-design.md 5.0). The laws:
// RC-L1 a block a context's announced snapshot reaches is not reused while
// it is announced; RC-L2 a context reads only a published (durable) head,
// of the branch it names; RC-L3 the writer evicts every snapshot neither
// held, announced nor published (a context on an old branch does not stop
// the eviction of the others').

#include <memoria/store/internal/writer.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/memoria.hpp>
#include <memoria/store/swmr/common/oltp_reader_hub.hpp>

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>

#include "read_context_pin_law.hpp"

using namespace memoria;
namespace fs = std::filesystem;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using ContextPtr = SharedPtr<IOLTPReadContext<CoreApiProfile>>;
using StorePtr = SharedPtr<ISWMRStore<CoreApiProfile>>;

void init_memoria()
{
    static bool done = [] {
        InitMemoriaExplicit();
        return true;
    }();
    (void)done;
}

class TempDir {
    fs::path path_;
public:
    TempDir()
    {
        std::random_device rd;
        path_ = fs::temp_directory_path() / ("memoria-swmr-context-" + std::to_string(rd()) + "-" + std::to_string(::getpid()));
        fs::create_directories(path_);
    }
    ~TempDir() noexcept
    {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    const fs::path& path() const noexcept { return path_; }
};

constexpr int64_t ENTRIES = 20000;

// Every value of a snapshot: key * 1000 + its commit's version.
int64_t version_of(const SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>>& snp, const CtrID& id)
{
    auto map = find<MapT>(snp, id);
    int64_t version = -1, count = 0;
    map->for_each([&](auto key, auto value) {
        const int64_t v = value - key * 1000;
        if (version < 0) version = v;
        if (v != version) throw std::runtime_error("a snapshot of two commits");
        count++;
    });
    if (count != ENTRIES) throw std::runtime_error("entries missing");
    return version;
}

void fill(auto& snp, const CtrID& id, int64_t version)
{
    auto map = find<MapT>(snp, id);
    for (int64_t k = 0; k < ENTRIES; k++) {
        map->upsert_key(k, k * 1000 + version);
    }
}

void write_version(ISWMRStore<CoreApiProfile>& store, std::string_view branch, const CtrID& id, int64_t version, bool cp)
{
    value_or_throw(store.write(U8StringView(branch), [&](auto& snp) {
        snp.set_consistency_point(cp ? ConsistencyPoint::YES : ConsistencyPoint::NO);
        fill(snp, id, version);
    }));
}

StorePtr make_store(const U8String& path, const CtrID& id, uint64_t max_mb = 0)
{
    auto store = create_lite_swmr_store(path, max_mb ? SWMRParams(4).max_file_size(max_mb) : SWMRParams(64));
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), id);
        for (int64_t k = 0; k < ENTRIES; k++) {
            map->upsert_key(k, k * 1000);
        }
    }));
    return store;
}

}

TEST_CASE("swmr read context: published heads of a branch on another thread (RC-L1, RC-L2)", "[swmr][read-context]")
{
    init_memoria();
    TempDir dir;
    const U8String path = U8String((dir.path() / "store").string());
    const CtrID id{CtrID::make_random()};

    // A file bounded below what the commits write: the writer reuses the
    // positions eviction frees, the context's cache had blocks there.
    auto store = make_store(path, id, 32);
    auto hub = store->reader_hub();
    write_version(*store, "main", id, 1, true);
    write_version(*store, "main", id, 2, false);

    std::atomic<int> stage{0};
    std::atomic<int64_t> written{2};
    std::atomic<bool> done{false};
    std::atomic<int64_t> reads{0};
    std::string failure;

    std::thread reader([&] {
        try {
            ContextPtr ctx = open_oltp_read_context(hub, SWMRParams(64));
            {
                // RC-L2: the commit without a consistency point is not read.
                auto first = ctx->open(U8StringView("main"));
                if (version_of(first, id) != 1) throw std::runtime_error("not the last consistency point");
            }
            stage = 1;
            int64_t last = 1;
            while (!done.load()) {
                auto snp = ctx->open(U8StringView("main"));
                const int64_t v = version_of(snp, id);
                if (v < last) throw std::runtime_error("a head went back");
                if (v > written.load()) throw std::runtime_error("a version not written");
                last = v;
                reads++;
            }
            ctx->release();
            stage = 2;
        }
        catch (const std::exception& e) {
            failure = e.what();
            stage = 2;
        }
    });

    while (stage.load() == 0) std::this_thread::yield();
    for (int64_t v = 3; v < 60 && failure.empty(); v++) {
        written = v;
        write_version(*store, "main", id, v, v % 2 == 1);
    }
    written = 61;
    write_version(*store, "main", id, 61, true);
    done = true;
    while (stage.load() != 2) std::this_thread::yield();
    reader.join();
    INFO(failure);
    REQUIRE(failure.empty());
    REQUIRE(reads.load() > 0);
    store->close();
}

TEST_CASE("swmr read context: a kept snapshot's blocks stay, the rest is evicted (RC-L1, RC-L3)", "[swmr][read-context]")
{
    init_memoria();
    // No unpinned blocks cached: a kept snapshot's second read reads the
    // device, where a block reused too early would show.
    ::setenv("MEMORIA_SWMR_CACHE_BOUND", "0", 1);
    struct Unset {
        ~Unset() { ::unsetenv("MEMORIA_SWMR_CACHE_BOUND"); }
    } unset;
    TempDir dir;
    const U8String path = U8String((dir.path() / "store").string());
    const CtrID id{CtrID::make_random()};
    auto store = make_store(path, id, 32);
    // A branch made at version 0 and left: its head is old.
    value_or_throw(store->write_branch_from(U8StringView("main"), U8StringView("old"), [&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        fill(snp, id, 500);
    }));
    auto hub = store->reader_hub();

    std::atomic<int> stage{0};
    std::string failure;
    std::thread reader([&] {
        try {
            ContextPtr ctx = open_oltp_read_context(hub);
            auto kept = ctx->open(U8StringView("main"));
            auto old = ctx->open(U8StringView("old"));
            if (version_of(kept, id) != 0) throw std::runtime_error("not main's head");
            if (version_of(old, id) != 500) throw std::runtime_error("not old's head");
            stage = 1;
            while (stage.load() < 2) std::this_thread::yield();
            // RC-L1: main's head of then, read again after 40 commits in a
            // file of 32 MiB (each commit rewrites every leaf).
            if (version_of(kept, id) != 0) throw std::runtime_error("the kept snapshot changed");
            kept = {};
            ctx->release();
            stage = 3;
            while (stage.load() != 4) std::this_thread::yield();
            if (version_of(old, id) != 500) throw std::runtime_error("the old branch's snapshot changed");
        }
        catch (const std::exception& e) {
            failure = e.what();
            stage = 3;
        }
    });
    // The reader's failure sets 3: no stage waited for forever.
    while (stage.load() < 1) std::this_thread::yield();
    for (int64_t v = 1; v <= 40 && failure.empty(); v++) {
        write_version(*store, "main", id, v, true);
    }
    if (stage.load() < 2) stage = 2;
    while (stage.load() < 3) std::this_thread::yield();
    // RC-L3: the old branch's snapshot still read; main's commits evicted
    // all the same (the history keeps a few: the heads, the two points).
    for (int64_t v = 41; v <= 80 && failure.empty(); v++) {
        write_version(*store, "main", id, v, true);
    }
    const auto history = store->history_info().size();
    stage = 4;
    reader.join();
    INFO(failure);
    REQUIRE(failure.empty());
    INFO("snapshots in the history: " << history);
    CHECK(history < 10);
    store->close();
}

TEST_CASE("swmr read context: branches and their misuse (RC-L2)", "[swmr][read-context]")
{
    init_memoria();
    TempDir dir;
    const U8String path = U8String((dir.path() / "store").string());
    const CtrID id{CtrID::make_random()};
    auto store = make_store(path, id);
    auto hub = store->reader_hub();
    value_or_throw(store->write_branch_from(U8StringView("main"), U8StringView("b"), [&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        fill(snp, id, 7);
    }));
    write_version(*store, "main", id, 3, true);
    // A branch made without a consistency point: none published yet.
    value_or_throw(store->write_branch_from(U8StringView("main"), U8StringView("c"), [&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::NO);
        fill(snp, id, 9);
    }));
    std::string failure;
    std::thread reader([&] {
        try {
            ContextPtr ctx = open_oltp_read_context(hub);
            if (version_of(ctx->open(U8StringView("b")), id) != 7) throw std::runtime_error("b");
            if (version_of(ctx->open(U8StringView("main")), id) != 3) throw std::runtime_error("main");
            if (version_of(ctx->open(U8StringView("b")), id) != 7) throw std::runtime_error("b again");
            bool refused = false;
            try { (void)ctx->open(U8StringView("c")); }
            catch (const std::exception&) { refused = true; }
            if (!refused) throw std::runtime_error("c is not durable, yet opened");
            refused = false;
            try { (void)ctx->open(U8StringView("none")); }
            catch (const std::exception&) { refused = true; }
            if (!refused) throw std::runtime_error("no such branch, yet opened");
        }
        catch (const std::exception& e) {
            failure = e.what();
        }
    });
    reader.join();
    INFO(failure);
    CHECK(failure.empty());
    // After a point, c is published too.
    store->flush();
    std::thread reader2([&] {
        try {
            ContextPtr ctx = open_oltp_read_context(hub);
            if (version_of(ctx->open(U8StringView("c")), id) != 9) throw std::runtime_error("c after the point");
        }
        catch (const std::exception& e) {
            failure = e.what();
        }
    });
    reader2.join();
    INFO(failure);
    CHECK(failure.empty());
    store->close();
}

TEST_CASE("swmr read context: a pinned point opened by another thread's context (X2)", "[swmr][read-context]")
{
    init_memoria();
    ::setenv("MEMORIA_SWMR_CACHE_BOUND", "0", 1);
    struct Unset {
        ~Unset() { ::unsetenv("MEMORIA_SWMR_CACHE_BOUND"); }
    } unset;
    TempDir dir;
    const U8String path = U8String((dir.path() / "store").string());
    const CtrID id{CtrID::make_random()};
    auto store = make_store(path, id, 32);
    auto hub = store->reader_hub();
    for (uint64_t seed: {1u, 2u, 3u}) {
        CAPTURE(seed);
        const auto failure = test::pinned_point_law(
            hub, [&](int64_t v, bool cp) { write_version(*store, "main", id, 1000 * int64_t(seed) + v, cp); },
            [](test::PinContext& c) { return c->open(U8StringView("main")); },
            [&](const test::PinSnapshot& s) {
                const int64_t v = version_of(s, id);
                return v == 0 ? int64_t(0) : v - 1000 * int64_t(seed);
            },
            seed);
        INFO(failure);
        REQUIRE(failure.empty());
        write_version(*store, "main", id, 1000 * int64_t(seed + 1), true);
    }
    store->close();
}
