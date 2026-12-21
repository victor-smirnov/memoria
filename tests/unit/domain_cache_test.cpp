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

// A domain's cache's laws (stores/include/memoria/store/device/domain_cache.hpp,
// docs/msqld-parallelism-design.md P3.3a).

#include <memoria/store/device/domain_cache.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace memoria::store;

namespace {

constexpr size_t Align = 4096;

// A block's bytes: its position, size and version, recognizable.
std::vector<uint8_t> block_bytes(uint64_t pos, size_t size, uint32_t version)
{
    std::vector<uint8_t> b(size);
    for (size_t i = 0; i < size; i += 8) {
        const uint64_t w = pos * 0x9E3779B97F4A7C15ull ^ (uint64_t(version) << 32) ^ i;
        std::memcpy(b.data() + i, &w, std::min<size_t>(8, size - i));
    }
    return b;
}

}

TEST_CASE("domain cache: D1-D3 against a model", "[domain-cache]")
{
    std::mt19937_64 rng(20261212);
    // Small: evictions happen; 4 shards of 64 KiB.
    DomainCache cache(256 * 1024, Align, 64 * 1024, 4);
    // The model: what a get may give (D1) — the last put of each block not
    // dropped since; evictions make misses, never other bytes.
    struct Put { size_t size; uint32_t version; };
    std::map<uint64_t, Put> model;
    uint32_t version = 0;
    for (int op = 0; op < 20000; op++) {
        const size_t size = Align << (rng() % 5);   // 4..64 KiB
        const uint64_t pos = (rng() % 256) * size;  // buddy-placed
        switch (rng() % 4) {
            case 0: case 1: {
                const auto b = block_bytes(pos, size, ++version);
                cache.put(pos, b);
                // A put replaces the blocks at its position only; others it
                // overlaps are the caller's to drop (a store frees first).
                model[pos] = Put{size, version};
                break;
            }
            case 2: {
                std::vector<uint8_t> out(size);
                if (cache.get(pos, out)) {
                    auto it = model.find(pos);
                    REQUIRE(it != model.end());
                    REQUIRE(it->second.size == size);
                    REQUIRE(out == block_bytes(pos, size, it->second.version));
                }
                break;
            }
            case 3: {
                const uint64_t from = rng() % (256 * 64 * 1024);
                const uint64_t to = from + 1 + rng() % (128 * 1024);
                cache.drop(from, to);
                // D3: nothing overlapping is resident.
                for (auto it = model.begin(); it != model.end();) {
                    if (it->first < to && it->first + it->second.size > from) {
                        std::vector<uint8_t> out(it->second.size);
                        REQUIRE_FALSE(cache.get(it->first, out));
                        it = model.erase(it);
                    }
                    else {
                        ++it;
                    }
                }
                break;
            }
        }
        // D2
        REQUIRE(cache.resident_bytes() <= cache.bound());
    }
    const auto st = cache.stats();
    CHECK(st.evictions > 0);
    CHECK(st.hits > 0);
    CHECK(st.dropped > 0);
}

TEST_CASE("domain cache: a block above a shard's share is not kept", "[domain-cache]")
{
    DomainCache cache(64 * 1024, Align, 1 << 20, 4);   // 16 KiB a shard
    const auto big = block_bytes(0, 32 * 1024, 1);
    cache.put(0, big);
    std::vector<uint8_t> out(big.size());
    CHECK_FALSE(cache.get(0, out));
    CHECK(cache.resident_bytes() == 0);
    // Another size at a resident position: a miss, not the other's bytes.
    const auto small = block_bytes(0, Align, 2);
    cache.put(0, small);
    std::vector<uint8_t> twice(2 * Align);
    CHECK_FALSE(cache.get(0, twice));
    std::vector<uint8_t> once(Align);
    CHECK(cache.get(0, once));
    CHECK(once == small);
}

TEST_CASE("domain cache: threads put, get and drop", "[domain-cache][threads]")
{
    // Each block's versions only grow; a get gives some version of the
    // block whole (never torn, never another block's), D2 throughout.
    DomainCache cache(512 * 1024, Align, 16 * 1024, 8);
    std::atomic<bool> stop{false};
    std::mutex fm;
    std::string failure;
    auto fail = [&](std::string m) {
        std::lock_guard lk(fm);
        if (failure.empty()) failure = std::move(m);
    };
    auto check_block = [&](uint64_t pos, const std::vector<uint8_t>& out) {
        // The version is in the high word of the first 8 bytes.
        uint64_t w0;
        std::memcpy(&w0, out.data(), 8);
        const uint32_t v = uint32_t((w0 ^ (pos * 0x9E3779B97F4A7C15ull)) >> 32);
        if (out != block_bytes(pos, out.size(), v)) fail("a torn or foreign block at " + std::to_string(pos));
    };
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; t++) {
        threads.emplace_back([&, t] {
            std::mt19937_64 rng(t);
            uint32_t version = uint32_t(t) << 24;
            while (!stop.load(std::memory_order_relaxed)) {
                const uint64_t pos = (rng() % 512) * Align;
                std::vector<uint8_t> out(Align);
                switch (rng() % 8) {
                    case 0: case 1: cache.put(pos, block_bytes(pos, Align, ++version)); break;
                    case 2: cache.drop(pos, pos + Align * (1 + rng() % 4)); break;
                    default:
                        if (cache.get(pos, out)) check_block(pos, out);
                }
                if (cache.resident_bytes() > cache.bound()) fail("above the bound");
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    stop = true;
    for (auto& t: threads) t.join();
    INFO(failure);
    CHECK(failure.empty());
    CHECK(cache.stats().hits > 0);
}

TEST_CASE("domain cache: set_bound evicts down to the new bound at once (budget C2)", "[domain-cache]")
{
    // docs/msqld-cache-budget-design.md: a server's division lowers a
    // domain's bound; D2 holds when set_bound returns, what stays is the
    // blocks put (D1), and a raised bound keeps more again.
    DomainCache cache(512 * 1024, Align, 16 * 1024, 4);
    for (uint64_t i = 0; i < 128; i++) cache.put(i * Align, block_bytes(i * Align, Align, 1));
    REQUIRE(cache.resident_bytes() > 256 * 1024);   // the shards' shares, uneven
    cache.set_bound(128 * 1024);
    CHECK(cache.bound() == 128 * 1024);
    CHECK(cache.resident_bytes() <= 128 * 1024);
    CHECK(cache.resident_bytes() > 0);
    CHECK(cache.stats().bound == 128 * 1024);
    std::vector<uint8_t> out(Align);
    size_t kept = 0;
    for (uint64_t i = 0; i < 128; i++) {
        if (cache.get(i * Align, out)) {
            CHECK(out == block_bytes(i * Align, Align, 1));
            kept++;
        }
    }
    CHECK(kept * Align == cache.resident_bytes());
    // Puts after it stay within it.
    for (uint64_t i = 128; i < 256; i++) cache.put(i * Align, block_bytes(i * Align, Align, 1));
    CHECK(cache.resident_bytes() <= 128 * 1024);
    cache.set_bound(1024 * 1024);
    for (uint64_t i = 0; i < 256; i++) cache.put(i * Align, block_bytes(i * Align, Align, 2));
    CHECK(cache.resident_bytes() > 512 * 1024);
    CHECK(cache.resident_bytes() <= 1024 * 1024);
    // A bound below a shard's block: nothing kept, nothing put.
    cache.set_bound(Align);
    CHECK(cache.resident_bytes() == 0);
    cache.put(0, block_bytes(0, Align, 3));
    CHECK(cache.resident_bytes() == 0);
}
