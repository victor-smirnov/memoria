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

// Readahead of a leaf walk (docs/io-stack-design.md, I3 R2): a scan of a map
// in a read-only snapshot of a reopened store (a cold cache) prefetches the
// next leaves of the parent it walks, and its reads find them loaded. The
// scan's result is the map's, with and without the thread's io_uring.

#include <memoria/store/internal/writer.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/core/io/io_ring.hpp>
#include <memoria/memoria.hpp>
#include <memoria/fibers/fibers.hpp>

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <filesystem>
#include <optional>
#include <random>
#include <string>

using namespace memoria;
namespace fs = std::filesystem;

namespace {

using MapT = Map<BigInt, BigInt>;
using StorePtr = SharedPtr<ISWMRStore<CoreApiProfile>>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;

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
        path_ = fs::temp_directory_path() / ("memoria-readahead-" + std::to_string(rd()) + "-" + std::to_string(::getpid()));
        fs::create_directories(path_);
    }
    ~TempDir() noexcept
    {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    const fs::path& path() const noexcept { return path_; }
};

constexpr int64_t ENTRIES = 60000;

struct Kind {
    const char* name;
    StorePtr (*create)(U8StringView, const SWMRParams&);
    StorePtr (*open)(U8StringView, const SWMRParams&);
};

void scan_cold(const Kind& kind, bool ringed)
{
    init_memoria();
    TempDir dir;
    U8String path = U8String((dir.path() / "store").string());
    CtrID ctr_id{CtrID::make_random()};

    {
        StorePtr store = kind.create(path, SWMRParams(64));
        value_or_throw(store->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::FULL);
            auto map = create(snp, MapT(), ctr_id);
            for (int64_t k = 0; k < ENTRIES; k++) {
                map->upsert_key(k, k * 3);
            }
        }));
        store->close();
    }

    std::unique_ptr<io::IoRing> ring;
    std::optional<io::IoRing::Binding> binding;
    if (ringed) {
        auto made = io::IoRing::make(64);
        REQUIRE(made);
        ring = std::move(*made);
        binding.emplace(*ring);
    }

    StorePtr store = kind.open(path, SWMRParams());
    {
        auto snp = store->open();
        auto map = find<MapT>(snp, ctr_id);
        int64_t count = 0, sum = 0;
        map->for_each([&](auto key, auto value) {
            REQUIRE(value == key * 3);
            count++;
            sum += key;
        });
        REQUIRE(count == ENTRIES);
        REQUIRE(sum == ENTRIES * (ENTRIES - 1) / 2);
    }
    auto st = store->cache_stats();
    REQUIRE(st.has_value());
    INFO(kind.name << (ringed ? " ring" : " sync") << ": prefetches " << st->prefetches << ", used "
         << st->prefetch_hits << ", misses " << st->misses);
    REQUIRE(st->prefetches > 20);
    // Every prefetched leaf is read by the scan.
    REQUIRE(st->prefetch_hits * 10 >= st->prefetches * 9);
    store->close();
    store.reset();
    if (ring) {
        REQUIRE(ring->in_flight() == 0);
    }
}

const Kind KINDS[] = {
    {"Cow", create_swmr_store, open_swmr_store},
    {"CowLite", create_lite_swmr_store, open_lite_swmr_store},
};

}

TEST_CASE("swmr readahead: a cold scan reads the leaves ahead", "[swmr][readahead]")
{
    for (const Kind& kind: KINDS) {
        SECTION(std::string(kind.name) + ", synchronous") {
            scan_cold(kind, false);
        }
        SECTION(std::string(kind.name) + ", on the thread's ring") {
            scan_cold(kind, true);
        }
    }
}

// A cache bound at readahead's smallest (128 blocks): the prefetched leaves
// are read before an eviction takes them (at 64 blocks a third of them was
// used: unused, they were the first a CLOCK sweep evicted).
TEST_CASE("swmr readahead: a cold scan under a cache of 128 blocks", "[swmr][readahead]")
{
    ::setenv("MEMORIA_SWMR_CACHE_BOUND", "524288", 1);
    for (const Kind& kind: KINDS) {
        SECTION(std::string(kind.name) + ", on the thread's ring") {
            scan_cold(kind, true);
        }
    }
    ::unsetenv("MEMORIA_SWMR_CACHE_BOUND");
}

// ER4: close() while a reader fiber waits for its block on the ring. The
// reader fails with an error (or finishes), the store closes, nothing panics
// or touches the freed cache.
TEST_CASE("swmr: close() while a reader's load is in flight", "[swmr][readahead]")
{
    for (const Kind& kind: KINDS) {
        INFO(kind.name);
        init_memoria();
        TempDir dir;
        U8String path = U8String((dir.path() / "store").string());
        CtrID ctr_id{CtrID::make_random()};
        {
            StorePtr store = kind.create(path, SWMRParams(64));
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::FULL);
                auto map = create(snp, MapT(), ctr_id);
                for (int64_t k = 0; k < ENTRIES; k++) {
                    map->upsert_key(k, k * 3);
                }
            }));
            store->close();
        }
        auto made = io::IoRing::make(64);
        REQUIRE(made);
        std::unique_ptr<io::IoRing> ring = std::move(*made);
        io::IoRing::Binding binding(*ring);

        StorePtr store = kind.open(path, SWMRParams());
        int running = 2;
        bool reader_started = false;
        int64_t count = 0;
        std::string reader_error;
        fibers::fiber reader([&] {
            try {
                auto snp = store->open();
                auto map = find<MapT>(snp, ctr_id);
                reader_started = true;
                map->for_each([&](auto, auto) { count++; });
            }
            catch (const std::exception& ex) {
                reader_error = ex.what();
            }
            running--;
        });
        fibers::fiber closer([&] {
            while (!reader_started) {
                fibers::this_fiber::yield();
            }
            fibers::this_fiber::yield();
            store->close();
            running--;
        });
        while (running) {
            fibers::this_fiber::yield();
            if (ring->in_flight()) {
                ring->reap(true);
            }
        }
        REQUIRE(reader.join());
        REQUIRE(closer.join());
        INFO("read " << count << ", error: " << reader_error);
        CHECK((count == ENTRIES || !reader_error.empty()));
        store.reset();
        REQUIRE(ring->in_flight() == 0);
    }
}

// B19: copy_to() without compaction while a writer fiber commits (the copy's
// first reads suspend on a cold cache): the copy is one head and its queue,
// and its first commits free nothing it reaches.
TEST_CASE("OLTP copy_to() while a writer commits", "[swmr][readahead]")
{
    init_memoria();
    TempDir dir;
    const std::string path = (dir.path() / "store").string(), copy = (dir.path() / "copy").string();
    CtrID ctr_id{CtrID::make_random()};
    {
        auto store = create_oltp_store(U8String(path), SWMRParams(64));
        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = create(snp, MapT(), ctr_id);
                for (int64_t k = 0; k < ENTRIES; k++) {
                    map->upsert_key(k, k * 3);
                }
            }));
        }
        for (int c = 0; c < 4; c++) {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(c % 2 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                auto map = find<MapT>(snp, ctr_id);
                for (int64_t k = c; k < ENTRIES; k += 7) {
                    map->upsert_key(k, k * 3);
                }
            }));
        }
        store->close();
    }
    auto made = io::IoRing::make(64);
    REQUIRE(made);
    std::unique_ptr<io::IoRing> ring = std::move(*made);
    {
        io::IoRing::Binding binding(*ring);
        auto store = open_oltp_store(U8String(path), SWMRParams());
        int running = 2;
        bool copying = false;
        std::string errors;
        fibers::fiber copier([&] {
            try {
                copying = true;
                store->copy_to(U8String(copy), false);
            }
            catch (const std::exception& ex) { errors += std::string("copy: ") + ex.what(); }
            running--;
        });
        fibers::fiber writer([&] {
            try {
                while (!copying) {
                    fibers::this_fiber::yield();
                }
                for (int c = 0; c < 3; c++) {
                    value_or_throw(store->write([&](auto& snp) {
                        snp.set_consistency_point(ConsistencyPoint::YES);
                        auto map = find<MapT>(snp, ctr_id);
                        for (int64_t k = c; k < ENTRIES; k += 5) {
                            map->upsert_key(k, k * 3);
                        }
                    }));
                }
            }
            catch (const std::exception& ex) { errors += std::string("writer: ") + ex.what(); }
            running--;
        });
        while (running) {
            fibers::this_fiber::yield();
            if (ring->in_flight()) {
                ring->reap(true);
            }
        }
        REQUIRE(copier.join());
        REQUIRE(writer.join());
        INFO(errors);
        REQUIRE(errors.empty());
        store->close();
    }
    // The copy: commits that rewrite every leaf (they free the queue's
    // blocks), then a check and a full read.
    auto st = open_oltp_store(U8String(copy), SWMRParams());
    for (int c = 0; c < 4; c++) {
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = find<MapT>(snp, ctr_id);
            for (int64_t k = c; k < ENTRIES; k += 3) {
                map->upsert_key(k, k * 3);
            }
        }));
    }
    int64_t count = 0;
    std::string bad;
    try {
        auto snp = st->open();
        auto map = find<MapT>(snp, ctr_id);
        map->for_each([&](auto key, auto value) {
            if (value != key * 3 && bad.empty()) bad = "key " + std::to_string(key);
            count++;
        });
    }
    catch (const std::exception& ex) { bad = ex.what(); }
    INFO(bad);
    CHECK(bad.empty());
    CHECK(count == ENTRIES);
    st->close();
}

// ST6: a reader fiber's open(id, true) does not wait for another fiber's
// write transaction (it took the writer's mutex, held from begin() to the
// commit).
TEST_CASE("open(id, true) beside another fiber's writer", "[swmr][readahead]")
{
    init_memoria();
    TempDir dir;
    auto run = [&](auto store)
    {
        CtrID ctr_id{CtrID::make_random()};
        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = create(snp, MapT(), ctr_id);
                for (int64_t k = 0; k < 1000; k++) {
                    map->upsert_key(k, k);
                }
            }));
        }
        const auto head = store->open()->snapshot_id();
        bool writing = false, read_before_commit = false, committed = false;
        int running = 2;
        std::string errors;
        fibers::fiber writer([&] {
            try {
                value_or_throw(store->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::NO);
                    writing = true;
                    for (int y = 0; y < 1000 && !read_before_commit; y++) {
                        fibers::this_fiber::yield();
                    }
                }));
                committed = true;
            }
            catch (const std::exception& ex) { errors += std::string("writer: ") + ex.what(); }
            running--;
        });
        fibers::fiber reader([&] {
            try {
                while (!writing) {
                    fibers::this_fiber::yield();
                }
                auto ro = store->open(head, true);
                read_before_commit = !committed;
            }
            catch (const std::exception& ex) { errors += std::string("reader: ") + ex.what(); }
            running--;
        });
        while (running) {
            fibers::this_fiber::yield();
        }
        REQUIRE(writer.join());
        REQUIRE(reader.join());
        INFO(errors);
        CHECK(errors.empty());
        CHECK(read_before_commit);
        store->close();
    };
    run(create_swmr_store(U8String((dir.path() / "cow").string()), SWMRParams(64)));
    run(create_lite_swmr_store(U8String((dir.path() / "lite").string()), SWMRParams(64)));
}

// R10-A: the thread's main context over a ring waits for the writer lock
// another fiber holds across a cold read: it must reap while it waits (it
// suspended on the mutex and nothing reaped the writer's read: a hang).
TEST_CASE("swmr: the main context's begin() behind a fiber's writer on a ring", "[swmr][readahead]")
{
    for (const Kind& kind: KINDS) {
        INFO(kind.name);
        init_memoria();
        TempDir dir;
        U8String path = U8String((dir.path() / "store").string());
        CtrID ctr_id{CtrID::make_random()};
        {
            StorePtr store = kind.create(path, SWMRParams(64));
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::FULL);
                auto map = create(snp, MapT(), ctr_id);
                for (int64_t k = 0; k < ENTRIES; k++) {
                    map->upsert_key(k, k * 3);
                }
            }));
            store->close();
        }
        auto made = io::IoRing::make(64);
        REQUIRE(made);
        std::unique_ptr<io::IoRing> ring = std::move(*made);
        io::IoRing::Binding binding(*ring);
        StorePtr store = kind.open(path, SWMRParams());
        bool writing = false;
        std::string errors;
        fibers::fiber writer([&] {
            try {
                value_or_throw(store->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::NO);
                    auto map = find<MapT>(snp, ctr_id);
                    writing = true;
                    for (int64_t k = 0; k < ENTRIES; k += 997) {
                        map->upsert_key(k, k);
                    }
                }));
            }
            catch (const std::exception& ex) { errors += std::string("writer: ") + ex.what(); }
        });
        while (!writing) {
            fibers::this_fiber::yield();
            if (ring->in_flight()) {
                ring->reap(true);
            }
        }
        {
            (void)(store->write([&](auto& snp) {
                snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
            }));
        }
        REQUIRE(writer.join());
        INFO(errors);
        CHECK(errors.empty());
        store->close();
        store.reset();
        REQUIRE(ring->in_flight() == 0);
    }
}

// ST1, R10-A: begin() waiting behind a writer while close() waits too: the
// store is closed when it gets the lock, CONFLICT (it built a writer on the
// closed store).
TEST_CASE("swmr: begin() queued behind close()", "[swmr][readahead]")
{
    init_memoria();
    for (const Kind& kind: KINDS) {
        INFO(kind.name);
        TempDir dir;
        U8String path = U8String((dir.path() / "store").string());
        StorePtr store = kind.create(path, SWMRParams(64));
        CtrID ctr_id{CtrID::make_random()};
        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                create(snp, MapT(), ctr_id)->upsert_key(1, 1);
            }));
        }
        int stage = 0;
        std::string begin_error = "accepted";
        fibers::fiber writer([&] {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::NO);
                stage = 1;
                for (int y = 0; y < 100; y++) {
                    fibers::this_fiber::yield();
                }
            }));
        });
        fibers::fiber closer([&] {
            while (stage < 1) {
                fibers::this_fiber::yield();
            }
            stage = 2;
            store->close();
        });
        fibers::fiber beginner([&] {
            while (stage < 2) {
                fibers::this_fiber::yield();
            }
            // A writer can't begin: write()'s error.
            auto r = store->write([&](auto&) {});
            if (!r) {
                begin_error = to_string(r.error());
            }
        });
        REQUIRE(writer.join());
        REQUIRE(closer.join());
        REQUIRE(beginner.join());
        INFO(begin_error);
        CHECK(begin_error != "accepted");
    }
}

// ST1, R10-A: a writer begun on one fiber and committed on another.
TEST_CASE("swmr: a writer committed by another fiber", "[swmr][readahead]")
{
    init_memoria();
    for (const Kind& kind: KINDS) {
        INFO(kind.name);
        TempDir dir;
        U8String path = U8String((dir.path() / "store").string());
        StorePtr store = kind.create(path, SWMRParams(64));
        CtrID ctr_id{CtrID::make_random()};
        SharedPtr<ISWMRStoreWritableSnapshot<CoreApiProfile>> snp;
        fibers::fiber beginner([&] {
            snp = ::memoria::store::internal::begin(*store);
            create(snp, MapT(), ctr_id)->upsert_key(1, 1);
        });
        REQUIRE(beginner.join());
        std::string res = "accepted";
        fibers::fiber committer([&] {
            try { ::memoria::store::internal::commit(snp, ConsistencyPoint::YES); }
            catch (const std::exception& ex) { res = ex.what(); }
            snp.reset();
        });
        REQUIRE(committer.join());
        INFO(res);
        CHECK(res == "accepted");
        (void)(store->write([&](auto& w) {
            w.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
        }));
        store->close();
    }
}

// M-R19 (docs/memoria-review.md): a rollback from another fiber while the
// commit was suspended in its I/O was accepted: it gave the commit's blocks
// back to the pool and released the writer lock, and the commit attached
// its head over them. A second operation is refused while one is running.
TEST_CASE("M-R19: a writer's rollback during its commit on another fiber", "[swmr][readahead][memoria-review]")
{
    init_memoria();
    for (const Kind& kind: KINDS) {
        INFO(kind.name);
        TempDir dir;
        U8String path = U8String((dir.path() / "store").string());
        // On the thread's ring: the commit's I/O suspends its fiber.
        auto made = io::IoRing::make(64);
        REQUIRE(made);
        std::unique_ptr<io::IoRing> ring = std::move(*made);
        io::IoRing::Binding binding(*ring);
        StorePtr store = kind.create(path, SWMRParams(64));
        CtrID ctr_id{CtrID::make_random()};
        // The internal writer handle: a commit and a rollback on two fibers
        // is what write() makes impossible (docs/write-transactions.md).
        auto snp = ::memoria::store::internal::begin(*store);
        {
            auto ctr = create(snp, MapT(), ctr_id);
            for (int64_t k = 0; k < 2000; k++) {
                ctr->upsert_key(k, k);
            }
        }
        std::string committed = "accepted", rolled_back = "accepted";
        fibers::fiber committer([&] {
            try { ::memoria::store::internal::commit(snp, ConsistencyPoint::YES); }
            catch (const std::exception& ex) { committed = ex.what(); }
        });
        fibers::fiber roller([&] {
            try { ::memoria::store::internal::rollback(snp); }
            catch (const std::exception& ex) { rolled_back = ex.what(); }
        });
        REQUIRE(committer.join());
        REQUIRE(roller.join());
        INFO(committed << " / " << rolled_back);
        CHECK(committed == "accepted");
        CHECK(rolled_back.find("in progress") != std::string::npos);
        snp.reset();
        auto r = store->open();
        auto ctr = find<MapT>(r, ctr_id);
        REQUIRE(ctr);
        CHECK(ctr->size() == 2000);
        r.reset();
        (void)(store->write([&](auto& w) {
            w.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
        }));
        store->close();
    }
}
