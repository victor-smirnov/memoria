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

// The block cache's laws (stores/include/memoria/store/device/block_cache.hpp,
// docs/swmr-aio-design.md A3, A4): a random single-threaded run against a
// model, and readers in threads pinning while a writer creates and a tiny
// bound evicts.

#include <memoria/store/device/block_cache.hpp>
#include <memoria/fibers/fibers.hpp>

#include "fiber_device_driver.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstring>
#include <map>
#include <random>
#include <vector>

using namespace memoria;
using namespace memoria::store;

namespace {

constexpr size_t B = DEVICE_ALIGNMENT;

// A block's bytes: its position and a version, then a fill derived from both.
void stamp(std::span<uint8_t> bytes, uint64_t pos, uint64_t version)
{
    std::memcpy(bytes.data(), &pos, 8);
    std::memcpy(bytes.data() + 8, &version, 8);
    for (size_t c = 16; c < bytes.size(); c++) {
        bytes[c] = static_cast<uint8_t>(pos / B * 31 + version * 7 + c);
    }
}

// The version a block's bytes carry, or -1 when they are not stamp()'s.
int64_t version_of(std::span<const uint8_t> bytes, uint64_t pos)
{
    uint64_t p, v;
    std::memcpy(&p, bytes.data(), 8);
    std::memcpy(&v, bytes.data() + 8, 8);
    if (p != pos) {
        return -1;
    }
    for (size_t c = 16; c < bytes.size(); c++) {
        if (bytes[c] != static_cast<uint8_t>(pos / B * 31 + v * 7 + c)) {
            return -1;
        }
    }
    return static_cast<int64_t>(v);
}

}

TEST_CASE("block cache: a random run against a model", "[cache]")
{
    constexpr size_t BLOCKS = 64;
    RamDevice dev(BLOCKS * B);
    // version per block: 0 = never stamped (zero bytes)
    std::map<uint64_t, uint64_t> model;
    // With the write-back controller off, and on (W2: its writes end before
    // the evictions'; C2, C3 hold over them).
    for (bool controller: {false, true})
    for (size_t bound: {size_t{0}, 3 * B, 16 * B, BLOCKS * B}) {
        BlockCache cache(dev, bound);
        if (controller) {
            cache.set_dirty_thresholds(bound / 8, bound / 4);
        }
        else {
            cache.set_dirty_thresholds(0, 0);
        }
        std::mt19937_64 rng(bound + 1 + controller);
        for (int step = 0; step < 4000; step++) {
            uint64_t pos = rng() % BLOCKS * B;
            switch (rng() % 8) {
            case 0: case 1: {   // C1, C2: get and check
                auto pin = cache.get(pos, B);
                REQUIRE(pin);
                auto it = model.find(pos);
                if (it == model.end()) {
                    REQUIRE(std::all_of(pin->data(), pin->data() + B, [](uint8_t x) { return x == 0; }));
                }
                else {
                    REQUIRE(version_of(pin->span(), pos) == static_cast<int64_t>(it->second));
                }
                break;
            }
            case 2: case 3: {   // create, stamp, keep pinned for a while (C1)
                auto pin = cache.create(pos, B);
                REQUIRE(pin);
                REQUIRE(pin->dirty());
                uint64_t v = step + 1;
                stamp(pin->span(), pos, v);
                model[pos] = v;
                auto again = cache.get(pos, B);
                REQUIRE(again);
                REQUIRE(again->data() == pin->data());
                break;
            }
            case 4: {           // change a loaded block in place
                auto pin = cache.get(pos, B);
                REQUIRE(pin);
                uint64_t v = step + 1;
                stamp(pin->span(), pos, v);
                cache.mark_dirty(*pin);
                model[pos] = v;
                break;
            }
            case 5: {           // C3
                REQUIRE(cache.flush());
                REQUIRE(cache.dirty_count() == 0);
                AlignedBuffer got(B);
                for (auto [p, v]: model) {
                    REQUIRE(dev.read(p, got.span()));
                    REQUIRE(version_of(got.span(), p) == static_cast<int64_t>(v));
                }
                break;
            }
            case 6: {           // discard: the device's bytes stand
                if (!cache.resident(pos)) {
                    break;
                }
                AlignedBuffer on_device(B);
                REQUIRE(dev.read(pos, on_device.span()));
                cache.discard(pos);
                REQUIRE_FALSE(cache.resident(pos));
                int64_t v = version_of(on_device.span(), pos);
                if (v < 0) {
                    model.erase(pos);
                    REQUIRE(std::all_of(on_device.data(), on_device.data() + B, [](uint8_t x) { return x == 0; }));
                }
                else {
                    model[pos] = static_cast<uint64_t>(v);
                }
                break;
            }
            case 7:             // C4
                REQUIRE(cache.shrink());
                REQUIRE(cache.resident_bytes() <= bound);
                break;
            }
            // Nothing is pinned between steps; get and create shrank around their pin.
            REQUIRE(cache.resident_bytes() <= std::max(bound, B));
        }
        REQUIRE(cache.flush());
        auto st = cache.stats();
        if (bound < BLOCKS * B) {
            REQUIRE(st.evictions > 0);
            REQUIRE(st.write_backs + st.background > 0);
        }
        else {
            REQUIRE(st.evictions == 0);
        }
        if (controller && bound >= 16 * B) {
            REQUIRE(st.background > 0);
        }
        if (!controller) {
            REQUIRE(st.background == 0);
        }
    }
}

TEST_CASE("block cache: a larger block replaces the ones it covers", "[cache]")
{
    RamDevice dev(8 * B);
    BlockCache cache(dev, 8 * B);
    {
        auto a = cache.create(B, B);
        auto b = cache.create(2 * B, B);
        REQUIRE(a);
        REQUIRE(b);
    }
    auto big = cache.create(0, 4 * B);
    REQUIRE(big);
    REQUIRE(big->size() == 4 * B);
    REQUIRE_FALSE(cache.resident(B));
    REQUIRE_FALSE(cache.resident(2 * B));
    REQUIRE(cache.dirty_count() == 1);
}

// W3 (docs/io-stack-design.md): a shrink goes below the bound by the slack,
// min(bound / 32, WRITE_BACK_BATCH blocks), so blocks created past the bound
// are written back in plugs of about the slack, not one by one, and every
// one reads back as last written.
TEST_CASE("block cache: eviction writes back in batches (W3)", "[cache]")
{
    constexpr size_t BLOCKS = 4096;
    constexpr size_t BOUND = 1024 * B;
    constexpr size_t SLACK = BOUND / 32;
    RamDevice dev(BLOCKS * B);
    BlockCache cache(dev, BOUND);
    for (uint64_t c = 0; c < BLOCKS; c++) {
        auto pin = cache.create(c * B, B);
        REQUIRE(pin);
        stamp(pin->span(), c * B, 3);
        REQUIRE(cache.resident_bytes() <= BOUND + B);
    }
    const auto st = cache.stats();
    REQUIRE(st.write_backs >= BLOCKS - BOUND / B - 1);
    REQUIRE(st.write_back_batches > 0);
    // Each plug writes the slack's blocks (the last may write fewer).
    REQUIRE(st.write_back_batches <= st.write_backs / (SLACK / B) + 1);

    REQUIRE(cache.flush());
    AlignedBuffer got(B);
    for (uint64_t c = 0; c < BLOCKS; c++) {
        REQUIRE(dev.read(c * B, got.span()));
        REQUIRE(version_of(got.span(), c * B) == 3);
    }
}

TEST_CASE("block cache: a failed validation caches nothing", "[cache]")
{
    RamDevice dev(4 * B);
    int calls = 0;
    BlockCache cache(dev, 4 * B, [&](uint64_t pos, std::span<const uint8_t>) -> Expected<void> {
        calls++;
        if (pos == 2 * B) {
            return make_error(ErrorCode::CORRUPT_DATA, "bad block at {}", pos);
        }
        return {};
    });
    auto bad = cache.get(2 * B, B);
    REQUIRE_FALSE(bad);
    REQUIRE(error_code(bad.error()) == ErrorCode::CORRUPT_DATA);
    REQUIRE_FALSE(cache.resident(2 * B));
    REQUIRE(cache.get(B, B));
    REQUIRE(cache.get(B, B));
    REQUIRE(calls == 2);    // validated once per load
}

TEST_CASE("block cache: pinned blocks outlive the bound", "[cache]")
{
    RamDevice dev(8 * B);
    BlockCache cache(dev, 0);
    std::vector<CachePin> pins;
    for (uint64_t c = 0; c < 4; c++) {
        auto pin = cache.create(c * B, B);
        REQUIRE(pin);
        stamp(pin->span(), c * B, 1);
        pins.push_back(std::move(*pin));
    }
    REQUIRE(cache.resident_bytes() == 4 * B);
    REQUIRE(cache.stats().write_backs == 0);
    pins.clear();
    REQUIRE(cache.shrink());
    REQUIRE(cache.resident_bytes() == 0);
    AlignedBuffer got(B);
    for (uint64_t c = 0; c < 4; c++) {
        REQUIRE(dev.read(c * B, got.span()));
        REQUIRE(version_of(got.span(), c * B) == 1);
    }
}

TEST_CASE("block cache: reader fibers while a writer fiber creates and evicts", "[cache]")
{
    // The writer creates blocks copy-on-write style: a block is stamped once,
    // then published; readers pin published blocks and check their stamp.
    // With a bound of 4 blocks, readers' gets evict and write back the
    // writer's dirty blocks. The device completes later and out of order, so
    // fibers wait on loads and write-backs in flight (S5).
    constexpr size_t BLOCKS = 256;
    constexpr int READERS = 6;
    RamDevice dev(BLOCKS * B);
    tests::FiberDeviceDriver driver(dev, 11);
    BlockCache cache(driver, 4 * B);

    std::vector<uint64_t> published(BLOCKS);   // the version, 0: none
    bool done{false};
    uint64_t reads{0}, failures{0};

    std::vector<fibers::fiber> readers;
    for (int r = 0; r < READERS; r++) {
        readers.emplace_back([&, r] {
            std::mt19937_64 rng(r + 100);
            while (!done) {
                uint64_t k = rng() % BLOCKS;
                uint64_t v = published[k];
                if (v == 0) {
                    fibers::this_fiber::yield();
                    continue;
                }
                auto pin = cache.get(k * B, B);
                if (!pin || version_of(pin->span(), k * B) < static_cast<int64_t>(v)) {
                    failures++;
                }
                reads++;
            }
        });
    }

    fibers::fiber writer([&] {
        std::mt19937_64 rng(7);
        for (uint64_t v = 1; v <= 5000; v++) {
            uint64_t k = rng() % BLOCKS;
            // A published block is never changed in place: here only an
            // unpublished position gets a block.
            if (published[k] != 0) {
                continue;
            }
            auto pin = cache.create(k * B, B);
            REQUIRE(pin);
            stamp(pin->span(), k * B, v);
            pin->reset();
            published[k] = v;
            if (v % 500 == 0) {
                REQUIRE(cache.flush());
            }
        }
        // The readers go on over a cache that keeps 4 of 256 blocks.
        for (int c = 0; c < 2000; c++) {
            fibers::this_fiber::yield();
        }
        done = true;
    });
    REQUIRE(writer.join());
    for (auto& f: readers) {
        REQUIRE(f.join());
    }
    REQUIRE(failures == 0);
    REQUIRE(reads > 0);

    REQUIRE(cache.flush());
    AlignedBuffer got(B);
    for (uint64_t k = 0; k < BLOCKS; k++) {
        uint64_t v = published[k];
        REQUIRE(dev.read(k * B, got.span()));
        if (v) {
            REQUIRE(version_of(got.span(), k * B) == static_cast<int64_t>(v));
        }
    }
    auto st = cache.stats();
    REQUIRE(st.write_backs > 0);
    REQUIRE(st.misses > 0);
    REQUIRE(driver.max_pending > 1);
}

TEST_CASE("block cache: concurrent loads of one block load it once", "[cache]")
{
    RamDevice dev(4 * B);
    tests::FiberDeviceDriver driver(dev, 5);
    int loads{0};
    BlockCache cache(driver, 4 * B, [&](uint64_t, std::span<const uint8_t>) -> Expected<void> {
        loads++;
        return {};
    });
    std::vector<fibers::fiber> ff;
    int ok{0};
    for (int c = 0; c < 8; c++) {
        ff.emplace_back([&] {
            auto pin = cache.get(B, B);
            ok += pin.has_value();
        });
    }
    for (auto& f: ff) {
        REQUIRE(f.join());
    }
    REQUIRE(ok == 8);
    REQUIRE(loads == 1);
    REQUIRE(cache.stats().hits == 7);
}

TEST_CASE("block cache: a smaller block inside a freed larger one", "[cache]")
{
    // A freed dirty 16K block must never be written back over the 4K block
    // created inside it.
    RamDevice dev(8 * B);
    BlockCache cache(dev, 0, {}, 4 * B);
    {
        auto big = cache.create(4 * B, 4 * B);
        REQUIRE(big);
        stamp(big->span(), 4 * B, 1);
    }
    REQUIRE(cache.shrink());
    REQUIRE(cache.resident_bytes() == 0);   // evicted: written back
    {
        auto big = cache.get(4 * B, 4 * B);
        REQUIRE(big);
        stamp(big->span(), 4 * B, 2);
        cache.mark_dirty(*big);
        auto small = cache.create(6 * B, B);   // the big one leaves, detached
        REQUIRE(small);
        stamp(small->span(), 6 * B, 3);
        REQUIRE_FALSE(cache.resident(4 * B));
        REQUIRE(version_of(big->span(), 4 * B) == 2);   // its holder keeps its bytes
    }
    REQUIRE(cache.flush());
    AlignedBuffer got(B);
    REQUIRE(dev.read(6 * B, got.span()));
    REQUIRE(version_of(got.span(), 6 * B) == 3);
    // The big block's write-back of version 1 stands below; version 2 was
    // never written.
    AlignedBuffer whole(4 * B);
    REQUIRE(dev.read(4 * B, whole.span()));
    uint64_t v;
    std::memcpy(&v, whole.data() + 8, 8);
    REQUIRE(v == 1);
}

TEST_CASE("block cache: read_through sees resident blocks", "[cache]")
{
    RamDevice dev(8 * B);
    BlockCache cache(dev, 8 * B);
    auto a = cache.create(2 * B, 2 * B);
    REQUIRE(a);
    stamp(a->span(), 2 * B, 5);
    AlignedBuffer got(2 * B);
    REQUIRE(cache.read_through(3 * B, got.span()));     // the second half of a, then a zero block
    REQUIRE(std::memcmp(got.data(), a->data() + B, B) == 0);
    REQUIRE(std::all_of(got.data() + B, got.data() + 2 * B, [](uint8_t x) { return x == 0; }));
    AlignedBuffer raw(2 * B);
    REQUIRE(dev.read(3 * B, raw.span()));
    REQUIRE(std::all_of(raw.data(), raw.data() + 2 * B, [](uint8_t x) { return x == 0; }));
}

TEST_CASE("block cache: a pin outlives its cache", "[cache]")
{
    RamDevice dev(4 * B);
    CachePin pin;
    {
        BlockCache cache(dev, 4 * B);
        auto p = cache.create(B, B);
        REQUIRE(p);
        stamp(p->span(), B, 9);
        pin = std::move(*p);
    }
    REQUIRE(version_of(pin.span(), B) == 9);
    pin.reset();
}

TEST_CASE("block cache: a per-call validator", "[cache]")
{
    RamDevice dev(4 * B);
    BlockCache cache(dev, 4 * B);
    auto bad = cache.get(B, B, [](uint64_t, std::span<const uint8_t>) -> Expected<void> {
        return make_error(ErrorCode::CORRUPT_DATA, "no");
    });
    REQUIRE_FALSE(bad);
    REQUIRE(cache.get(B, B));
}

TEST_CASE("block cache: the write-back controller (W2: C5, C6)", "[cache]")
{
    constexpr size_t BLOCKS = 256;
    RamDevice dev(BLOCKS * B);
    tests::FiberDeviceDriver driver(dev, 23);
    BlockCache cache(driver, BLOCKS * B);
    cache.set_dirty_thresholds(8 * B, 32 * B);

    SECTION("C6: the writer is held at dirty_limit; the writes go in the background") {
        for (uint64_t k = 0; k < 200; k++) {
            auto pin = cache.create(k * B, B);
            REQUIRE(pin);
            stamp(pin->span(), k * B, 1);
            pin->reset();
            // The pin of the block just made was held during the throttle.
            REQUIRE(cache.dirty_bytes() <= 32 * B + B);
        }
        auto st = cache.stats();
        REQUIRE(st.background > 100);
        REQUIRE(st.throttled > 0);
        REQUIRE(st.write_backs == 0);       // nothing evicted: the bound holds all
        REQUIRE(cache.flush());
        REQUIRE(cache.dirty_count() == 0);
        REQUIRE(cache.background_in_flight() == 0);
        AlignedBuffer got(B);
        for (uint64_t k = 0; k < 200; k++) {
            REQUIRE(dev.read(k * B, got.span()));
            REQUIRE(version_of(got.span(), k * B) == 1);
        }
    }

    SECTION("C5: a block changed while its write is in flight stays dirty") {
        // Past dirty_background, the controller starts the oldest blocks'
        // writes; the device completes them later.
        for (uint64_t k = 0; k < 12; k++) {
            auto pin = cache.create(k * B, B);
            REQUIRE(pin);
            stamp(pin->span(), k * B, 1);
        }
        REQUIRE(cache.background_in_flight() > 0);
        // Block 0 is the oldest: WRITING now. The writer changes it.
        {
            auto pin = cache.get(0, B);
            REQUIRE(pin);
            REQUIRE(pin->dirty());
            cache.mark_dirty(*pin);
            stamp(pin->span(), 0, 2);
        }
        // Every write in flight ends.
        while (cache.background_in_flight()) {
            fibers::this_fiber::yield();
        }
        {
            auto pin = cache.get(0, B);
            REQUIRE(pin->dirty());
        }
        REQUIRE(cache.flush());
        AlignedBuffer got(B);
        REQUIRE(dev.read(0, got.span()));
        REQUIRE(version_of(got.span(), 0) == 2);
        for (uint64_t k = 1; k < 12; k++) {
            REQUIRE(dev.read(k * B, got.span()));
            REQUIRE(version_of(got.span(), k * B) == 1);
        }
    }

    SECTION("a block discarded while its write is in flight is never written again") {
        for (uint64_t k = 0; k < 12; k++) {
            auto pin = cache.create(k * B, B);
            REQUIRE(pin);
            stamp(pin->span(), k * B, 1);
        }
        REQUIRE(cache.background_in_flight() > 0);
        cache.discard(0);
        const size_t dirty = cache.dirty_count();
        while (cache.background_in_flight()) {
            fibers::this_fiber::yield();
        }
        REQUIRE(cache.dirty_count() <= dirty);
        REQUIRE(cache.flush());
        REQUIRE(cache.dirty_count() == 0);
    }
}

TEST_CASE("block cache: prefetch (R1, C7)", "[cache]")
{
    constexpr size_t BLOCKS = 128;
    RamDevice dev(BLOCKS * B);
    for (uint64_t k = 0; k < BLOCKS; k++) {
        AlignedBuffer b(B);
        stamp(b.span(), k * B, 5);
        REQUIRE(dev.write(k * B, b.span()));
    }
    tests::FiberDeviceDriver driver(dev, 41);
    int validations{0};
    // Readahead of 2-block entries needs a bound of 256 blocks.
    BlockCache cache(driver, 2 * BLOCKS * B, [&](uint64_t pos, std::span<const uint8_t> bytes) -> Expected<void> {
        validations++;
        if (version_of(bytes, pos) != 5) {
            return make_error(ErrorCode::CORRUPT_DATA, "bad block at {}", pos);
        }
        return {};
    });

    SECTION("a prefetched block is loaded in the background and validated by its first get") {
        for (uint64_t k = 0; k < 16; k++) {
            REQUIRE(cache.prefetch(k * B, B));
        }
        REQUIRE_FALSE(cache.prefetch(0, B));         // resident (LOADING)
        REQUIRE(cache.prefetches_in_flight() > 0);
        REQUIRE(validations == 0);
        for (uint64_t k = 0; k < 16; k++) {
            auto pin = cache.get(k * B, B);          // waits for a load in flight
            REQUIRE(pin);
            REQUIRE(version_of(pin->span(), k * B) == 5);
        }
        REQUIRE(validations == 16);
        auto again = cache.get(3 * B, B);
        REQUIRE(validations == 16);                  // validated once
        auto st = cache.stats();
        REQUIRE(st.prefetches == 16);
        REQUIRE(st.prefetch_hits == 16);
        REQUIRE(st.misses == 0);
    }

    SECTION("a block that fails its validation fails the get, then is loaded again") {
        AlignedBuffer bad(B);
        std::memset(bad.data(), 0x5A, B);
        REQUIRE(dev.write(7 * B, bad.span()));
        REQUIRE(cache.prefetch(7 * B, B));
        while (cache.prefetches_in_flight()) {
            fibers::this_fiber::yield();
        }
        REQUIRE(cache.resident(7 * B));
        REQUIRE_FALSE(cache.get(7 * B, B));
        REQUIRE_FALSE(cache.resident(7 * B));
        stamp(bad.span(), 7 * B, 5);
        REQUIRE(dev.write(7 * B, bad.span()));
        REQUIRE(cache.get(7 * B, B));
    }

    SECTION("a failed prefetch leaves nothing resident") {
        REQUIRE(cache.prefetch(BLOCKS * B, B));      // past the device's end
        while (cache.prefetches_in_flight()) {
            fibers::this_fiber::yield();
        }
        REQUIRE_FALSE(cache.resident(BLOCKS * B));
        REQUIRE(cache.resident_bytes() == 0);
    }

    SECTION("a prefetch that overlaps a resident block or one of its batch is skipped") {
        // A damaged branch node can name overlapping children; readahead is a
        // hint, and the loads that follow fail validation, not the process.
        {
            BlockCache::PrefetchBatch batch(cache);
            REQUIRE(cache.prefetch(16 * B, 2 * B));
            REQUIRE_FALSE(cache.prefetch(17 * B, B));    // inside the one before
            REQUIRE_FALSE(cache.prefetch(16 * B, 4 * B));  // contains it
            REQUIRE(cache.prefetch(18 * B, B));
        }
        while (cache.prefetches_in_flight()) {
            fibers::this_fiber::yield();
        }
        auto created = cache.create(32 * B, 4 * B);
        REQUIRE(created);
        REQUIRE_FALSE(cache.prefetch(34 * B, B));
        REQUIRE_FALSE(cache.prefetch(32 * B, 8 * B));
    }

    SECTION("a prefetch of another size does not fail a later get of the block") {
        // BC7: a damaged ID names a healthy block at a wrong level; readahead
        // guessed 2 blocks where 1 is. The block's own read still works.
        REQUIRE(cache.prefetch(16 * B, 2 * B));
        while (cache.prefetches_in_flight()) {
            fibers::this_fiber::yield();
        }
        auto got = cache.get(16 * B, B);
        REQUIRE(got);
    }

    SECTION("a small cache does not read ahead") {
        cache.set_bound(8 * B);
        REQUIRE_FALSE(cache.prefetch(0, B));
    }
}

// BC14: a held block (a prepared commit freed it) is not written back by an
// eviction either, only kept dirty: the commit discards it, a rollback
// releases it.
TEST_CASE("block cache: eviction leaves held blocks unwritten (BC14)", "[cache]")
{
    RamDevice dev(64 * B);
    BlockCache cache(dev, 4 * B);
    {
        auto pin = cache.create(0, B);
        REQUIRE(pin);
        stamp(pin->span(), 0, 7);
    }
    cache.hold(0, true);
    for (uint64_t c = 1; c < 32; c++) {
        auto pin = cache.create(c * B, B);
        REQUIRE(pin);
        stamp(pin->span(), c * B, 7);
    }
    AlignedBuffer got(B);
    REQUIRE(dev.read(0, got.span()));
    CHECK(version_of(got.span(), 0) != 7);
    CHECK(cache.resident(0));
    // Released (a rollback): written as any dirty block.
    cache.hold(0, false);
    REQUIRE(cache.flush());
    REQUIRE(dev.read(0, got.span()));
    CHECK(version_of(got.span(), 0) == 7);
}

// TR: wait_writes() returns when no write-back flies: a discard submitted
// after it is not overtaken by one (the run would hold data).
TEST_CASE("block cache: wait_writes() waits out write-backs in flight", "[cache]")
{
    constexpr size_t BLOCKS = 256;
    RamDevice dev(BLOCKS * B);
    tests::FiberDeviceDriver driver(dev, 13);
    BlockCache cache(driver, 4 * B);
    bool done = false;
    int waited = 0;
    fibers::fiber writer([&] {
        for (uint64_t c = 0; c < BLOCKS; c++) {
            auto pin = cache.create(c * B, B);
            REQUIRE(pin);
            stamp(pin->span(), c * B, 9);
        }
        done = true;
    });
    fibers::fiber trimmer([&] {
        while (!done) {
            if (cache.writes_in_flight() > 0) {
                cache.wait_writes();
                CHECK(cache.writes_in_flight() == 0);
                waited++;
            }
            fibers::this_fiber::yield();
        }
    });
    while (!done) {
        fibers::this_fiber::yield();
    }
    writer.join();
    trimmer.join();
    CHECK(waited > 0);
    REQUIRE(cache.flush());
    CHECK(cache.writes_in_flight() == 0);
}

// C6 with BC14: held blocks (more than the controller looks at in a round)
// do not keep it from writing the others: a hold moves a block to the dirty
// list's tail.
TEST_CASE("block cache: the controller writes past held blocks", "[cache]")
{
    constexpr size_t BLOCKS = 2048;
    RamDevice dev(BLOCKS * B);
    tests::FiberDeviceDriver driver(dev, 29);
    BlockCache cache(driver, BLOCKS * B);
    for (uint64_t k = 0; k < 1100; k++) {
        auto pin = cache.create(k * B, B);
        REQUIRE(pin);
        stamp(pin->span(), k * B, 1);
    }
    for (uint64_t k = 0; k < 1100; k++) {
        cache.hold(k * B, true);
    }
    // The creates throttle: past the limit the controller writes the
    // blocks that are not held.
    // Held blocks are not counted: the limit is the others'.
    CHECK(cache.dirty_bytes() == 0);
    cache.set_dirty_thresholds(8 * B, 32 * B);
    for (uint64_t k = 1100; k < 1150; k++) {
        auto pin = cache.create(k * B, B);
        REQUIRE(pin);
        stamp(pin->span(), k * B, 1);
        pin->reset();
    }
    CHECK(cache.dirty_bytes() <= 32 * B + B);
    CHECK(cache.stats().background >= 15);
    for (uint64_t k = 0; k < 1100; k++) {
        cache.hold(k * B, false);
    }
    REQUIRE(cache.flush());
}

// BC11: a block whose write fails is dirty and listed, even when a hold()
// and its release came while the write flew (it was left off the list:
// flush() missed it).
TEST_CASE("block cache: a failed write after a hold and its release is listed", "[cache]")
{
    RamDevice dev(4 * B);
    tests::FiberDeviceDriver driver(dev, 31);
    BlockCache cache(driver, 64 * B);
    {
        // Past the device's end: its write fails.
        auto pin = cache.create(8 * B, B);
        REQUIRE(pin);
        stamp(pin->span(), 8 * B, 1);
    }
    bool flushed = false;
    fibers::fiber flusher([&] {
        (void)cache.flush();
        flushed = true;
    });
    while (cache.writes_in_flight() == 0 && !flushed) {
        fibers::this_fiber::yield();
    }
    REQUIRE(cache.writes_in_flight() == 1);
    cache.hold(8 * B, true);
    cache.hold(8 * B, false);
    flusher.join();
    CHECK(cache.dirty_count() == 1);
    // Out of the way: discarded.
    cache.discard(8 * B);
}

// BC10: a create() that waits out a write may let another fiber insert at a
// position it scanned already: the new block still replaces it (the map and
// the ring disagreed: an eviction freed an entry the map kept).
TEST_CASE("block cache: create() over a block inserted while it waited", "[cache]")
{
    RamDevice dev(64 * B);
    tests::FiberDeviceDriver driver(dev, 37);
    BlockCache cache(driver, 64 * B);
    {
        auto pin = cache.create(B, B);
        REQUIRE(pin);
        stamp(pin->span(), B, 1);
    }
    int done = 0;
    fibers::fiber flusher([&] { (void)cache.flush(); done++; });
    while (cache.writes_in_flight() == 0) {
        fibers::this_fiber::yield();
    }
    fibers::fiber creator([&] {
        auto pin = cache.create(0, 2 * B);
        REQUIRE(pin);
        stamp(pin->span(), 0, 2);
        done++;
    });
    fibers::fiber reader([&] {
        (void)cache.get(0, B);
        done++;
    });
    while (done < 3) {
        fibers::this_fiber::yield();
    }
    flusher.join();
    creator.join();
    reader.join();
    CHECK(cache.resident_bytes() == 2 * B);
    auto got = cache.get(0, 2 * B);
    REQUIRE(got);
    CHECK(version_of(got->span(), 0) == 2);
}

// R1: a prefetch batch is its fiber's: another fiber's prefetch does not
// join it (its block waited for a plug of a suspended fiber: two walks, each
// waiting on the other, hung).
TEST_CASE("block cache: a prefetch batch of another fiber", "[cache]")
{
    constexpr size_t BLOCKS = 512;
    RamDevice dev(BLOCKS * B);
    for (uint64_t k = 0; k < BLOCKS; k++) {
        AlignedBuffer b(B);
        stamp(b.span(), k * B, 5);
        REQUIRE(dev.write(k * B, b.span()));
    }
    tests::FiberDeviceDriver driver(dev, 43);
    BlockCache cache(driver, BLOCKS * B);
    bool batch_open = false, b_done = false, b_done_while_open = false;
    fibers::fiber a([&] {
        BlockCache::PrefetchBatch batch(cache);
        REQUIRE(cache.prefetch(0, B));
        batch_open = true;
        for (int y = 0; y < 500 && !b_done; y++) {
            fibers::this_fiber::yield();
        }
        batch_open = false;
    });
    fibers::fiber b([&] {
        while (!batch_open) {
            fibers::this_fiber::yield();
        }
        REQUIRE(cache.prefetch(100 * B, B));
        auto pin = cache.get(100 * B, B);
        REQUIRE(pin);
        b_done = true;
        b_done_while_open = batch_open;
    });
    a.join();
    b.join();
    CHECK(b_done_while_open);
    while (cache.prefetches_in_flight()) {
        fibers::this_fiber::yield();
    }
}

// ER4: clear() waits out the calls that came in while it waited for the
// background reads (one's entry was removed under its load; its failure
// erased it a second time).
TEST_CASE("block cache: clear() and a call that came in meanwhile", "[cache]")
{
    for (uint64_t seed = 1; seed <= 40; seed++) {
    INFO("seed " << seed);
        constexpr size_t BLOCKS = 64;
        RamDevice dev(BLOCKS * B);
        tests::FiberDeviceDriver driver(dev, seed);
        BlockCache cache(driver, 4 * BLOCKS * B);
        for (uint64_t k = 0; k < BLOCKS; k++) {
            REQUIRE(cache.prefetch(k * B, B));
        }
        bool clearing = false, cleared = false;
        bool got_failed = false;
        fibers::fiber c([&] {
            clearing = true;
            cache.clear();
            cleared = true;
        });
        fibers::fiber g([&] {
            while (!clearing) {
                fibers::this_fiber::yield();
            }
            // Past the device's end: the load fails.
            auto pin = cache.get(2 * BLOCKS * B, B);
            got_failed = !pin;
        });
        c.join();
        g.join();
        CHECK(cleared);
        CHECK(got_failed);
        CHECK(cache.resident_bytes() == 0);
        // The cache still works: an entry in, then cleared.
        REQUIRE(cache.get(0, B));
        cache.clear();
        CHECK(cache.resident_bytes() == 0);
}
}

// BC10: a prefetched block another fiber's create() replaced while a get()
// waited on it, then refused by the get()'s validator: the get() erases only
// its own entry (it erased the map's new one, and counted the old twice).
TEST_CASE("block cache: a refused prefetched block create() replaced", "[cache]")
{
    for (uint64_t seed = 1; seed <= 40; seed++) {
        INFO("seed " << seed);
        RamDevice dev(256 * B);
        tests::FiberDeviceDriver driver(dev, seed);
        BlockCache cache(driver, 256 * B);
        REQUIRE(cache.prefetch(0, B));
        int done = 0;
        fibers::fiber creator([&] {
            auto pin = cache.create(0, B);
            REQUIRE(pin);
            stamp(pin->span(), 0, 4);
            done++;
        });
        fibers::fiber getter([&] {
            (void)cache.get(0, B, [](uint64_t, std::span<const uint8_t>) -> Expected<void> {
                return make_error(ErrorCode::CORRUPT_DATA, "no");
            });
            done++;
        });
        while (done < 2) {
            fibers::this_fiber::yield();
        }
        creator.join();
        getter.join();
        while (cache.prefetches_in_flight()) {
            fibers::this_fiber::yield();
        }
        CHECK(cache.resident_bytes() == B);
        auto got = cache.get(0, B);
        REQUIRE(got);
        CHECK(version_of(got->span(), 0) == 4);
    }
}
