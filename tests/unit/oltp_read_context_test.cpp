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

// P3.1 (docs/msqld-parallelism-design.md): an OLTP store's read contexts on
// other threads. The laws: a context reads the published consistency points
// only, each whole (a snapshot's values are one commit's); the heads it
// opens do not go back; a snapshot it keeps open reads the same values while
// the writer commits, frees and reuses blocks; once its snapshots are
// released the writer reuses what only they reached.

#include <memoria/store/internal/writer.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/core/io/io_ring.hpp>
#include <memoria/memoria.hpp>
#include <memoria/store/swmr/common/oltp_reader_hub.hpp>

#include "read_context_pin_law.hpp"

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

using namespace memoria;
namespace fs = std::filesystem;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using ContextPtr = SharedPtr<IOLTPReadContext<CoreApiProfile>>;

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
        path_ = fs::temp_directory_path() / ("memoria-read-context-" + std::to_string(rd()) + "-" + std::to_string(::getpid()));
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
        if (version < 0) {
            version = v;
        }
        // One commit's values: the snapshot is whole (thrown: Catch2's
        // assertions are not for other threads).
        if (v != version) throw std::runtime_error("a snapshot of two commits");
        count++;
    });
    if (count != ENTRIES) throw std::runtime_error("entries missing");
    return version;
}

void write_version(IOLTPStore<CoreApiProfile>& store, const CtrID& id, int64_t version, bool cp)
{
    value_or_throw(store.write([&](auto& snp) {
        snp.set_consistency_point(cp ? ConsistencyPoint::YES : ConsistencyPoint::NO);
        auto map = find<MapT>(snp, id);
        for (int64_t k = 0; k < ENTRIES; k++) {
            map->upsert_key(k, k * 1000 + version);
        }
    }));
}

}

TEST_CASE("oltp read context: published heads on another thread (P3.1)", "[oltp][read-context]")
{
    init_memoria();
    TempDir dir;
    const U8String path = U8String((dir.path() / "store").string());
    const CtrID id{CtrID::make_random()};

    // A file bounded below what the commits write (~0.7 MiB each): the
    // writer reuses the positions it frees, the context's cache has had
    // blocks there (the freed log drops them).
    auto store = create_oltp_store(path, SWMRParams(4).max_file_size(16));
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), id);
        for (int64_t k = 0; k < ENTRIES; k++) {
            map->upsert_key(k, k * 1000);
        }
    }));
    auto hub = store->reader_hub();

    for (const bool ringed: {false, true}) {
        INFO((ringed ? "the reader on its thread's ring" : "the reader synchronous"));
        // A commit without a consistency point is not published: the reader
        // opens the last consistency point.
        const int64_t base = ringed ? 100 : 0;
        write_version(*store, id, base + 1, true);
        write_version(*store, id, base + 2, false);

        std::atomic<int64_t> stage{0};
        std::atomic<int64_t> written{base + 2};
        std::atomic<bool> done{false};
        std::atomic<int64_t> reads{0};
        std::string failure;

        std::thread reader([&] {
            try {
                std::unique_ptr<io::IoRing> ring;
                std::optional<io::IoRing::Binding> binding;
                if (ringed) {
                    auto made = io::IoRing::make(64);
                    if (!made) throw std::runtime_error("no ring");
                    ring = std::move(*made);
                    binding.emplace(*ring);
                }
                ContextPtr ctx = open_oltp_read_context(hub, SWMRParams(64));
                {
                    auto first = ctx->open();
                    if (version_of(first, id) != base + 1) throw std::runtime_error("not the last consistency point");
                }
                stage = 1;
                int64_t last = base + 1;
                while (!done.load()) {
                    auto snp = ctx->open();
                    const int64_t v = version_of(snp, id);
                    if (v < last) throw std::runtime_error("a head went back");
                    if (v > written.load()) throw std::runtime_error("a version not written");
                    last = v;
                    reads++;
                }
                ctx->release();
                stage = 2;
                while (stage.load() != 3) std::this_thread::yield();
                // The heads published since: the last one.
                auto snp = ctx->open();
                if (version_of(snp, id) != written.load()) throw std::runtime_error("not the last head");
                snp = {};
                ctx->release();
                auto st = ctx->cache_stats();
                if (!st || st->hits == 0) throw std::runtime_error("no cache hits");
            }
            catch (const std::exception& e) {
                failure = e.what();
                stage = 2;
            }
        });

        while (stage.load() == 0) std::this_thread::yield();
        // The writer: commits, every second one a consistency point; each
        // rewrites every leaf, so the blocks freed are reused soon.
        for (int64_t v = base + 3; v < base + 60 && failure.empty(); v++) {
            written = v;
            write_version(*store, id, v, v % 2 == 1);
        }
        written = base + 61;
        write_version(*store, id, base + 61, true);
        done = true;
        while (stage.load() != 2) std::this_thread::yield();
        // The reader's snapshots released: the writer reuses their blocks.
        for (int64_t v = base + 62; v < base + 66; v++) {
            written = v;
            write_version(*store, id, v, true);
        }
        stage = 3;
        reader.join();
        INFO(failure);
        REQUIRE(failure.empty());
        REQUIRE(reads.load() > 0);
        write_version(*store, id, base + 66, true);
        write_version(*store, id, base + 67, true);
        // Two versions' blocks (about 180 each): the last consistency
        // point's predecessor and the one before (CL2: CP2 is kept).
        CHECK(store->eviction_queue_blocks() < 400);
        // The freed log is kept back to the slowest context only.
        CHECK(hub->freed_entries() <= 50);
    }
    store->close();
}

TEST_CASE("oltp read context: a context keeps the blocks its snapshots reach (P3.1)", "[oltp][read-context]")
{
    init_memoria();
    // The caches keep nothing unpinned: the kept snapshot's second read
    // reads the device, where a block reused too early would show.
    ::setenv("MEMORIA_SWMR_CACHE_BOUND", "0", 1);
    struct Unset {
        ~Unset() { ::unsetenv("MEMORIA_SWMR_CACHE_BOUND"); }
    } unset;
    TempDir dir;
    const U8String path = U8String((dir.path() / "store").string());
    const CtrID id{CtrID::make_random()};

    auto store = create_oltp_store(path, SWMRParams(64));
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), id);
        for (int64_t k = 0; k < ENTRIES; k++) {
            map->upsert_key(k, k * 1000);
        }
    }));
    auto hub = store->reader_hub();

    // The context on its thread, its snapshot kept; the writer's queue
    // holds what it reaches until it is released.
    std::atomic<int> stage{0};
    std::string failure;
    std::thread reader([&] {
        try {
            ContextPtr ctx = open_oltp_read_context(hub);
            auto kept = ctx->open();
            if (version_of(kept, id) != 0) throw std::runtime_error("not the head");
            stage = 1;
            while (stage.load() != 2) std::this_thread::yield();
            if (version_of(kept, id) != 0) throw std::runtime_error("the kept snapshot changed");
            kept = {};
            ctx->release();
            stage = 3;
            while (stage.load() != 4) std::this_thread::yield();
        }
        catch (const std::exception& e) {
            failure = e.what();
            stage = 3;
        }
    });
    while (stage.load() != 1) std::this_thread::yield();
    for (int64_t v = 1; v <= 6; v++) {
        write_version(*store, id, v, true);
    }
    const uint64_t held = store->eviction_queue_blocks();
    stage = 2;
    while (stage.load() != 3) std::this_thread::yield();
    write_version(*store, id, 7, true);
    write_version(*store, id, 8, true);
    const uint64_t released = store->eviction_queue_blocks();
    stage = 4;
    reader.join();
    INFO(failure);
    REQUIRE(failure.empty());
    INFO("held " << held << ", after the release " << released);
    // Six commits each rewrote every leaf: all six versions held while the
    // snapshot was open (two versions' when nothing is: what the last
    // consistency point and the one before it no longer reach, CL2).
    CHECK(held >= 2 * released + released / 2);
    store->close();
}

TEST_CASE("oltp read context: a domain's cache shared by readers (P3.3)", "[oltp][read-context][domain-cache]")
{
    // Readers on three threads, their own caches all but empty, the domain's
    // cache their second level, over a writer reusing the positions it frees
    // (a bounded file): every snapshot one commit's (the writer drops what
    // it gives back from the domain's cache before it writes there again),
    // and the domain's cache serves the misses.
    init_memoria();
    TempDir dir;
    const U8String path = U8String((dir.path() / "store").string());
    const CtrID id{CtrID::make_random()};
    auto store = create_oltp_store(path, SWMRParams(4).max_file_size(16));
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), id);
        for (int64_t k = 0; k < ENTRIES; k++) {
            map->upsert_key(k, k * 1000);
        }
    }));
    auto hub = store->reader_hub();

    std::atomic<int64_t> written{0};
    std::atomic<bool> done{false};
    std::atomic<int64_t> reads{0};
    std::atomic<uint64_t> domain_hits{0};
    std::mutex fm;
    std::string failure;
    std::vector<std::thread> readers;
    for (int t = 0; t < 3; t++) {
        readers.emplace_back([&] {
            try {
                // 64 KiB of its own: nearly every block is a miss.
                ContextPtr ctx = open_oltp_read_context(hub, SWMRParams(64).cache_size(64 << 10).domain_cache_size(64ull << 20));
                int64_t last = 0;
                while (!done.load()) {
                    auto snp = ctx->open();
                    const int64_t v = version_of(snp, id);
                    if (v < last) throw std::runtime_error("a head went back");
                    if (v > written.load()) throw std::runtime_error("a version not written");
                    last = v;
                    reads++;
                }
                ctx->release();
                auto st = ctx->cache_stats();
                if (st) domain_hits += st->domain_hits;
            }
            catch (const std::exception& e) {
                std::lock_guard lk(fm);
                if (failure.empty()) failure = e.what();
            }
        });
    }
    for (int64_t v = 1; v < 60; v++) {
        {
            std::lock_guard lk(fm);
            if (!failure.empty()) break;
        }
        written = v;
        write_version(*store, id, v, true);
        // The readers along (each commit is read some).
        const int64_t r0 = reads.load();
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (reads.load() < r0 + 2 && std::chrono::steady_clock::now() < until) std::this_thread::yield();
    }
    done = true;
    for (auto& t: readers) t.join();
    INFO(failure);
    REQUIRE(failure.empty());
    CHECK(reads.load() >= 60);
    CHECK(domain_hits.load() > 0);
    store->close();
}

TEST_CASE("oltp read context: a thread moved to another domain takes its cache (P3.4)", "[oltp][read-context][domain-cache]")
{
    init_memoria();
    TempDir dir;
    const U8String path = U8String((dir.path() / "store").string());
    const CtrID id{CtrID::make_random()};
    auto store = create_oltp_store(path, SWMRParams(4));
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), id);
        for (int64_t k = 0; k < ENTRIES; k++) map->upsert_key(k, k * 1000);
    }));
    auto hub = store->reader_hub();
    std::string failure;
    std::thread reader([&] {
        try {
            store::set_current_domain(5);
            ContextPtr ctx = open_oltp_read_context(hub, SWMRParams(64).cache_size(64 << 10).domain_cache_size(16ull << 20));
            if (version_of(ctx->open(), id) != 0) throw std::runtime_error("version");
            auto five = hub->domain_stats(5);
            if (!five || five->puts == 0) throw std::runtime_error("domain 5's cache not used");
            // Moved (msqld's change of the domains): the next open takes
            // domain 6's; domain 5's, used by no context, is gone.
            store::set_current_domain(6);
            if (version_of(ctx->open(), id) != 0) throw std::runtime_error("version");
            if (hub->domain_stats(5)) throw std::runtime_error("domain 5's cache kept");
            auto six = hub->domain_stats(6);
            if (!six || six->puts == 0) throw std::runtime_error("domain 6's cache not used");
            store::set_current_domain(-1);
        }
        catch (const std::exception& e) {
            failure = e.what();
        }
    });
    reader.join();
    INFO(failure);
    CHECK(failure.empty());
    CHECK_FALSE(hub->domain_stats(6));   // its context closed
    store->close();
}

TEST_CASE("oltp read context: the store's cache bounds and device reads (budget C2, C3)", "[oltp][read-context][domain-cache]")
{
    // docs/msqld-cache-budget-design.md: set_cache_bounds() bounds the
    // store's own cache at once, the domains' at once, a context's first
    // level at its next apply_cache_bounds() (or open()); device_reads()
    // counts the store's misses and those the contexts reported.
    init_memoria();
    TempDir dir;
    const U8String path = U8String((dir.path() / "store").string());
    const CtrID id{CtrID::make_random()};
    auto store = create_oltp_store(path, SWMRParams(4));
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), id);
        for (int64_t k = 0; k < ENTRIES; k++) map->upsert_key(k, k * 1000);
    }));
    auto hub = store->reader_hub();
    store->set_cache_bounds(OLTPCacheBounds{.writer = 2ull << 20, .domain = 0, .reader = 0});
    auto own = store->cache_stats();
    REQUIRE(own.has_value());
    CHECK(own->bound == (2ull << 20));
    CHECK(own->resident_bytes <= own->bound);
    const uint64_t before = store->device_reads();
    std::string failure;
    std::thread reader([&] {
        try {
            store::set_current_domain(3);
            ContextPtr ctx = open_oltp_read_context(hub, SWMRParams(64).cache_size(8ull << 20).domain_cache_size(16ull << 20));
            if (version_of(ctx->open(), id) != 0) throw std::runtime_error("version");
            auto st = ctx->cache_stats();
            if (!st || st->bound != (8ull << 20)) throw std::runtime_error("the context's own bound not its parameters'");
            const uint64_t misses = st->misses;
            if (misses == 0) throw std::runtime_error("no misses");
            // Set from the store's thread (here: any, the test's), applied
            // by the context on its own: the domain's now, its own at the call.
            store->set_cache_bounds(OLTPCacheBounds{.writer = 0, .domain = 64 << 10, .reader = 64 << 10});
            auto d = hub->domain_stats(3);
            if (!d || d->bound != (64 << 10) || d->resident_bytes > (64 << 10)) throw std::runtime_error("the domain's bound not set at once");
            if (ctx->cache_stats()->bound != (8ull << 20)) throw std::runtime_error("the context's bound set off its thread");
            ctx->apply_cache_bounds();
            st = ctx->cache_stats();
            if (st->bound != (64 << 10)) throw std::runtime_error("the context's bound not applied");
            if (st->resident_bytes > st->bound) throw std::runtime_error("the context above its bound");
            if (hub->device_reads() < misses) throw std::runtime_error("the context's reads not reported");
            // Still reads every value under the small bounds.
            if (version_of(ctx->open(), id) != 0) throw std::runtime_error("version");
            store::set_current_domain(-1);
        }
        catch (const std::exception& e) {
            failure = e.what();
        }
    });
    reader.join();
    INFO(failure);
    REQUIRE(failure.empty());
    CHECK(store->device_reads() > before);
    // A domain made after the call takes the set bound.
    std::thread late([&] {
        store::set_current_domain(4);
        ContextPtr ctx = open_oltp_read_context(hub, SWMRParams(64).cache_size(8ull << 20).domain_cache_size(16ull << 20));
        (void)ctx->open();
        auto d = hub->domain_stats(4);
        if (!d || d->bound != (64 << 10)) failure = "a new domain's bound not the set one";
        store::set_current_domain(-1);
    });
    late.join();
    INFO(failure);
    CHECK(failure.empty());
    store->close();
}

TEST_CASE("oltp read context: bounds changed under readers and inside a write (budget B-R4)", "[oltp][read-context][domain-cache]")
{
    // A server divides its budget while the store writes and its contexts
    // read: the store's own cache shrunk inside a write (its dirty blocks
    // written back before the commit), the domains' and the contexts' while
    // they read. Every snapshot stays one commit's, every commit whole.
    init_memoria();
    TempDir dir;
    const U8String path = U8String((dir.path() / "store").string());
    const CtrID id{CtrID::make_random()};
    auto store = create_oltp_store(path, SWMRParams(4).max_file_size(32));
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), id);
        for (int64_t k = 0; k < ENTRIES; k++) map->upsert_key(k, k * 1000);
    }));
    auto hub = store->reader_hub();
    std::atomic<int64_t> written{0};
    std::atomic<bool> done{false};
    std::atomic<int64_t> reads{0};
    std::mutex fm;
    std::string failure;
    std::vector<std::thread> readers;
    for (int t = 0; t < 3; t++) {
        readers.emplace_back([&, t] {
            try {
                store::set_current_domain(t % 2);
                ContextPtr ctx = open_oltp_read_context(hub, SWMRParams(64).cache_size(4ull << 20).domain_cache_size(8ull << 20));
                int64_t last = 0;
                while (!done.load()) {
                    auto snp = ctx->open();
                    const int64_t v = version_of(snp, id);
                    if (v < last) throw std::runtime_error("a head went back");
                    if (v > written.load()) throw std::runtime_error("a version not written");
                    last = v;
                    ctx->apply_cache_bounds();
                    if (version_of(snp, id) != v) throw std::runtime_error("a snapshot changed under a new bound");
                    reads++;
                }
                ctx->release();
                store::set_current_domain(-1);
            }
            catch (const std::exception& e) {
                std::lock_guard lk(fm);
                if (failure.empty()) failure = e.what();
            }
        });
    }
    std::mt19937_64 rng(20261213);
    const uint64_t sizes[] = {0, 64 << 10, 256 << 10, 1 << 20, 8 << 20};
    for (int64_t v = 1; v < 50; v++) {
        {
            std::lock_guard lk(fm);
            if (!failure.empty()) break;
        }
        // The highest version a reader may see: this one's commit is
        // published to the hub inside write(), before it returns (a reader
        // saw it before `written` was raised after: "a version not written",
        // once under a full ctest's load).
        written = v;
        value_or_throw(store->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = find<MapT>(snp, id);
            for (int64_t k = 0; k < ENTRIES; k++) {
                map->upsert_key(k, k * 1000 + v);
                if (k == ENTRIES / 2) {
                    // Mid-write: the store's own cache down to almost nothing.
                    store->set_cache_bounds(OLTPCacheBounds{.writer = (64 << 10) + rng() % (1 << 20), .domain = 0, .reader = 0});
                }
            }
        }));
        store->set_cache_bounds(OLTPCacheBounds{.writer = sizes[rng() % 5] + (1 << 20),
                                                .domain = sizes[rng() % 5] + 4096, .reader = sizes[rng() % 5] + 4096});
        const int64_t r0 = reads.load();
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (reads.load() < r0 + 2 && std::chrono::steady_clock::now() < until) std::this_thread::yield();
    }
    done = true;
    for (auto& t: readers) t.join();
    INFO(failure);
    REQUIRE(failure.empty());
    CHECK(reads.load() >= 50);
    // The last commit whole, read by the store itself under a tiny bound.
    store->set_cache_bounds(OLTPCacheBounds{.writer = 64 << 10, .domain = 0, .reader = 0});
    ContextPtr last = open_oltp_read_context(hub, SWMRParams(64).cache_size(64 << 10).domain_cache_size(0));
    CHECK(version_of(last->open(), id) == written.load());
    last.reset();
    store->close();
}

TEST_CASE("oltp read context: misuse (P3.1)", "[oltp][read-context]")
{
    init_memoria();
    TempDir dir;
    const U8String path = U8String((dir.path() / "store").string());
    auto store = create_lite_swmr_store(path, SWMRParams(64));
    store->close();
    // An SWMR store with block counters has no read contexts: an OLTP
    // store's are of its QUEUE reclamation.
    auto oltp = create_oltp_store(U8String((dir.path() / "oltp").string()), SWMRParams(64));
    auto hub = oltp->reader_hub();
    CHECK(hub->path() == (dir.path() / "oltp").string());
    CHECK(hub == oltp->reader_hub());
    oltp->close();
}

// Read contexts opened while the writer makes consistency points: the open
// reads the file's header, and the eviction queue's chain in its slot's
// counters area is rewritten by the consistency point two after it. The
// open read it, and failed with "a lost write" when the writer had rewritten
// it (the queue is the writer's; an inspection does not load it).
TEST_CASE("oltp read context: opened while the writer commits", "[oltp][read-context]")
{
    init_memoria();
    TempDir dir;
    const U8String path = U8String((dir.path() / "store").string());
    const CtrID id{CtrID::make_random()};
    auto store = create_oltp_store(path, SWMRParams(64));
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), id);
        for (int64_t k = 0; k < 64; k++) map->upsert_key(k, k);
    }));
    auto hub = store->reader_hub();

    std::atomic<bool> done{false};
    std::atomic<int64_t> opens{0};
    std::mutex fm;
    std::string failure;
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; t++) {
        readers.emplace_back([&] {
            while (!done.load()) {
                try {
                    ContextPtr ctx = open_oltp_read_context(hub, SWMRParams(64));
                    (void)ctx->open();
                    opens++;
                }
                catch (const std::exception& e) {
                    std::lock_guard lk(fm);
                    if (failure.empty()) failure = e.what();
                    return;
                }
            }
        });
    }
    // Small commits, each a consistency point, until the readers opened
    // enough contexts (or failed).
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    for (int64_t v = 0; opens.load() < 400 && std::chrono::steady_clock::now() < until; v++) {
        value_or_throw(store->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = find<MapT>(snp, id);
            map->upsert_key(v % 64, v);
        }));
        {
            std::lock_guard lk(fm);
            if (!failure.empty()) break;
        }
    }
    done = true;
    for (auto& t: readers) t.join();
    INFO(failure);
    CHECK(failure.empty());
    CHECK(opens.load() >= 400);
    store->close();
}

TEST_CASE("oltp read context: a pinned point opened by another thread's context (X2)", "[oltp][read-context]")
{
    init_memoria();
    // No unpinned blocks cached: a block reused too early is read from the device.
    ::setenv("MEMORIA_SWMR_CACHE_BOUND", "0", 1);
    struct Unset {
        ~Unset() { ::unsetenv("MEMORIA_SWMR_CACHE_BOUND"); }
    } unset;
    TempDir dir;
    const U8String path = U8String((dir.path() / "store").string());
    const CtrID id{CtrID::make_random()};
    // A bounded file: the writer reuses what it frees.
    auto store = create_oltp_store(path, SWMRParams(4).max_file_size(32));
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), id);
        for (int64_t k = 0; k < ENTRIES; k++) {
            map->upsert_key(k, k * 1000);
        }
    }));
    auto hub = store->reader_hub();
    for (uint64_t seed: {1u, 2u, 3u}) {
        CAPTURE(seed);
        const auto failure = test::pinned_point_law(
            hub, [&](int64_t v, bool cp) { write_version(*store, id, 1000 * int64_t(seed) + v, cp); },
            [](test::PinContext& c) { return c->open(); },
            [&](const test::PinSnapshot& s) {
                const int64_t v = version_of(s, id);
                return v == 0 ? int64_t(0) : v - 1000 * int64_t(seed);
            },
            seed);
        INFO(failure);
        REQUIRE(failure.empty());
        // A point of the seed: the law's "published" starts at 0 again.
        write_version(*store, id, 1000 * int64_t(seed + 1), true);
    }
    // Nothing pinned or kept: the writer reuses what they held.
    write_version(*store, id, 9000, true);
    write_version(*store, id, 9001, true);
    CHECK(store->eviction_queue_blocks() < 400);
    store->close();
}
