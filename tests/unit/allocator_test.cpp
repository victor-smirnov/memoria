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

// The SWMR allocator: allocation metadata, the allocation pool, bitmaps and
// the packed allocation map.

#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/api/allocation_map/allocation_map_api.hpp>
#include <memoria/store/swmr/common/allocation_pool.hpp>
#include <memoria/core/packed/sseq/packed_allocation_map.hpp>
#include <memoria/core/tools/bitmap.hpp>
#include <memoria/core/error_adapters.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_tostring.hpp>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <random>
#include <set>
#include <utility>
#include <vector>

using namespace memoria;

// Ranges print as [from, to) in failure messages.
template <>
struct Catch::StringMaker<std::pair<uint64_t, uint64_t>> {
    static std::string convert(const std::pair<uint64_t, uint64_t>& r) {
        return "[" + std::to_string(r.first) + ", " + std::to_string(r.second) + ")";
    }
};

namespace {

// The SWMR stores' API profile.
using Profile = ApiProfile<CowLiteProfile>;
using Meta    = AllocationMetadata<Profile>;
using Pool    = AllocationPool<Profile, 9>;

// Level-0 blocks the pool holds, summed over its entries.
uint64_t pool_blocks(const Pool& pool)
{
    uint64_t sum = 0;
    pool.for_each([&](const Meta& m){ sum += m.size1(); });
    return sum;
}

// Level-0 blocks [position, limit) of each allocation, sorted.
using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;

void require_disjoint(Ranges ranges)
{
    std::sort(ranges.begin(), ranges.end());
    for (size_t c = 1; c < ranges.size(); c++) {
        INFO("ranges " << c - 1 << " and " << c);
        REQUIRE(ranges[c - 1].second <= ranges[c].first);
    }
}

}

// ---------------------------------------------------------------- metadata

TEST_CASE("AllocationMetadata: every field holds its maximum", "[allocator][metadata]")
{
    Meta m = Meta::from_ln(Meta::POSITION_MAX - 1, Meta::ALC_SIZE_MAX - 1, Meta::LEVELS_MAX - 1);
    CHECK(m.position() == Meta::POSITION_MAX - 1);
    CHECK(m.size_n()   == Meta::ALC_SIZE_MAX - 1);
    CHECK(m.level()    == Meta::LEVELS_MAX - 1);

    Meta r = Meta::from_raw(m.raw_data());
    CHECK(r.position() == m.position());
    CHECK(r.size_n()   == m.size_n());
    CHECK(r.level()    == m.level());
}

TEST_CASE("AllocationMetadata: out-of-range fields are refused", "[allocator][metadata]")
{
    CHECK_THROWS(Meta::from_ln(0, Meta::ALC_SIZE_MAX, 0));
    CHECK_THROWS(Meta::from_ln(Meta::POSITION_MAX, 1, 0));
    CHECK_THROWS(Meta::from_ln(0, 1, Meta::LEVELS_MAX));

    Meta m = Meta::from_ln(0, Meta::ALC_SIZE_MAX - 1, 0);
    CHECK_THROWS(m.enlarge1(1));
    CHECK_FALSE(m.fits(1));
}

TEST_CASE("AllocationMetadata: take() cuts `amount` units off the front", "[allocator][metadata]")
{
    Meta m = Meta::from_ln(64, 10, 2);
    Meta head = m.take(3);

    CHECK(head.position() == 64);
    CHECK(head.size_n()   == 3);
    CHECK(head.level()    == 2);

    CHECK(m.position() == 64 + (3 << 2));
    CHECK(m.size_n()   == 7);
    CHECK(head.limit() == m.position());
}

TEST_CASE("AllocationMetadata: take_for() counts the head in the target level", "[allocator][metadata]")
{
    Meta m = Meta::from_ln(0, 4, 3);
    Meta head = m.take_for(1, 0);

    CHECK(head.position() == 0);
    CHECK(head.level()    == 0);
    CHECK(head.size_n()   == 8);
    CHECK(head.size1()    == 8);

    CHECK(m.position() == 8);
    CHECK(m.size_n()   == 3);

    CHECK_THROWS(m.take_for(1, 4));
}

TEST_CASE("AllocationMetadata: as_level() keeps the blocks", "[allocator][metadata]")
{
    Meta m = Meta::from_ln(16, 3, 2);

    Meta l0 = m.as_level(0);
    CHECK(l0.level()    == 0);
    CHECK(l0.position() == 16);
    CHECK(l0.size_n()   == 12);
    CHECK(l0.size1()    == m.size1());

    Meta l1 = m.as_level(1);
    CHECK(l1.size_n() == 6);
    CHECK(l1.size1()  == m.size1());

    CHECK_THROWS(m.as_level(3));
}

// ---------------------------------------------------------------- pool

TEST_CASE("AllocationPool: borrowing from above loses no blocks", "[allocator][pool]")
{
    Pool pool(64);
    pool.set_reserve(32);
    // 8 units of level 3: 64 level-0 blocks.
    REQUIRE(pool.add(Meta::from_ln(0, 8, 3)));
    REQUIRE(pool.level0_total() == 64);

    Ranges given;
    uint64_t given_blocks = 0;
    while (auto alc = pool.allocate_one(0))
    {
        given.emplace_back(alc->position(), alc->limit());
        given_blocks += alc->size1();

        // The running total matches what the queues hold.
        REQUIRE(pool.level0_total() == pool_blocks(pool));
        REQUIRE(pool.level0_total() + given_blocks == 64);
    }

    // Ordinary allocations stop at the reserve.
    CHECK(pool.level0_total() == pool.reserve());
    require_disjoint(given);
}

TEST_CASE("AllocationPool: the reserve is kept for reserved allocations", "[allocator][pool]")
{
    Pool pool(64);
    uint64_t reserve = 32;
    pool.set_reserve(reserve);
    REQUIRE(pool.add(Meta::from_ln(0, reserve + 1, 0)));

    CHECK(pool.allocate_one(0));
    CHECK(pool.level0_total() == reserve);

    // At the reserve and below it, ordinary allocations are refused.
    CHECK_FALSE(pool.allocate_one(0));
    REQUIRE(pool.allocate_reserved(0));
    CHECK(pool.level0_total() == reserve - 1);
    CHECK_FALSE(pool.allocate_one(0));
    CHECK_FALSE(pool.allocate_one(1));
}

TEST_CASE("AllocationPool: borrowing never fills the pool past its capacity", "[allocator][pool]")
{
    constexpr size_t CAPACITY = 12;
    Pool pool(CAPACITY);

    // Disjoint, non-joinable top-level entries until add() refuses one.
    size_t added = 0;
    while (pool.add(Meta::from_ln(added * 512, 1, 8))) {
        added++;
    }
    REQUIRE(added > 0);
    REQUIRE(pool.entries() <= CAPACITY);

    // Each allocation may start a queue on every lower level.
    for (size_t c = 0; c < 100; c++)
    {
        if (!pool.allocate_one(0)) {
            break;
        }
        REQUIRE(pool.entries() <= CAPACITY);
    }

    AllocationPoolData<CAPACITY> data;
    CHECK_NOTHROW(pool.store(data));
    CHECK(data.size() == pool.entries());

    Pool loaded(CAPACITY);
    loaded.load(data);
    CHECK(loaded.level0_total() == pool.level0_total());
}

TEST_CASE("AllocationPoolData: push_back refuses an overflow", "[allocator][pool]")
{
    AllocationPoolData<2> data;
    data.push_back(1);
    data.push_back(2);
    CHECK_THROWS(data.push_back(3));
    CHECK(data.size() == 2);
}

// ---------------------------------------------------------------- bitmaps

TEST_CASE("CountTrailingZeroes(buf, pos, limit) stops at limit", "[allocator][bitmap]")
{
    uint64_t buf[2] = {0, 0};
    SetBit(buf, 10, 1);

    // The set bit lies past the limit, in the same cell.
    CHECK(CountTrailingZeroes(buf, 0, 5) == 5);
    CHECK(CountTrailingZeroes(buf, 2, 5) == 3);
    CHECK(CountTrailingZeroes(buf, 0, 10) == 10);
    CHECK(CountTrailingZeroes(buf, 0, 11) == 10);

    // Across cells: the limit falls in the second one.
    buf[0] = 0;
    SetBit(buf, 70, 1);
    CHECK(CountTrailingZeroes(buf, 3, 66) == 63);
    CHECK(CountTrailingZeroes(buf, 3, 71) == 67);
}

// ---------------------------------------------------------------- packed allocation map

namespace {

using AllocMap = PkdAllocationMap<PkdAllocationMapTypes>;

struct FreeMap {
    void operator()(AllocMap* map) const { std::free(map); }
};

using AllocMapPtr = std::unique_ptr<AllocMap, FreeMap>;

// A map of `size` level-0 entries, all free, with room for `capacity`.
AllocMapPtr make_map(size_t size, size_t capacity = 0)
{
    size_t bits = capacity ? capacity : size;
    size_t block_size = AllocMap::block_size(bits);
    void* mem = std::aligned_alloc(64, (block_size + 63) / 64 * 64);
    REQUIRE(mem != nullptr);
    std::memset(mem, 0, block_size);

    auto* map = new (mem) AllocMap();
    map->allocatable().setTopLevelAllocator();
    map->init_by_size(bits);
    map->enlarge(size);
    return AllocMapPtr(map);
}

// The free runs of a level, as scan_unallocated() reports them. The bound
// keeps a scan that does not advance from running forever.
Ranges free_runs(const AllocMap& map, size_t level)
{
    Ranges runs;
    map.scan_unallocated(level, [&](size_t pos, size_t size) {
        runs.emplace_back(pos, pos + size);
        return runs.size() < 100000;
    });
    return runs;
}

}

TEST_CASE("PkdAllocationMap: clearing bits keeps every level consistent", "[allocator][pkd_map]")
{
    // Levels 3 and up are shorter than two 64-bit atoms.
    auto map = make_map(512);

    map->set_bits(0, 0, 512);
    map->reindex();
    CHECK_NOTHROW(map->check());

    map->clear_bits(0, 100, 50);
    CHECK_NOTHROW(map->check());

    map->clear_bits(0, 0, 512);
    CHECK_NOTHROW(map->check());
    for (size_t ll = 0; ll < AllocMap::Indexes; ll++) {
        INFO("level " << ll);
        CHECK(map->get_bit(ll, 0) == 0);
    }
}

TEST_CASE("PkdAllocationMap: enlarging keeps every level consistent", "[allocator][pkd_map]")
{
    auto map = make_map(512, 1024);
    map->set_bits(0, 0, 3);
    map->set_bits(0, 200, 70);
    map->reindex();
    CHECK_NOTHROW(map->check());

    map->enlarge(512);
    CHECK_NOTHROW(map->check());

    map->set_bits(0, 700, 1);
    map->reindex();
    CHECK_NOTHROW(map->check());
}

TEST_CASE("PkdAllocationMap: scan_unallocated reports each free run once", "[allocator][pkd_map]")
{
    auto map = make_map(1024);
    map->set_bits(0, 0, 10);
    map->set_bits(0, 20, 10);
    map->set_bits(0, 600, 1);
    // set_bits() is a batch step: the caller reindexes after the batch.
    map->reindex();

    Ranges expected = {{10, 20}, {30, 600}, {601, 1024}};
    CHECK(free_runs(*map, 0) == expected);

    // Level 1: an entry is free when both its level-0 halves are.
    Ranges expected_l1 = {{5, 10}, {15, 300}, {301, 512}};
    CHECK(free_runs(*map, 1) == expected_l1);
}

TEST_CASE("PkdAllocationMap: populate_allocation_pool hands out every free block once", "[allocator][pkd_map]")
{
    auto map = make_map(1024);
    map->set_bits(0, 0, 10);
    map->set_bits(0, 20, 10);
    map->set_bits(0, 600, 1);
    // set_bits() is a batch step: the caller reindexes after the batch.
    map->reindex();
    size_t free_blocks = 1024 - 21;

    Pool pool(64);
    constexpr size_t BASE = 4096;
    CHECK(map->populate_allocation_pool(BASE, pool, 0));
    CHECK_NOTHROW(map->check());

    CHECK(pool.level0_total() == free_blocks);
    CHECK(pool_blocks(pool) == free_blocks);

    // The pool's entries are disjoint and lie inside the map's range; the map
    // marks them all allocated.
    Ranges given;
    pool.for_each([&](const Meta& m){ given.emplace_back(m.position(), m.limit()); });
    require_disjoint(given);
    for (auto [pos, limit]: given) {
        REQUIRE(pos >= BASE);
        REQUIRE(limit <= BASE + 1024);
    }
    CHECK(free_runs(*map, 0).empty());
}

TEST_CASE("PkdAllocationMap: populate_allocation_pool across index blocks", "[allocator][pkd_map]")
{
    // Every even level-0 entry allocated: no upper level has a free entry,
    // and level 0 has one-block runs in each of the map's four index blocks.
    // populate marks each run as the scan reports it, so the index of the
    // blocks behind the scan is stale while the scan goes on.
    constexpr size_t SIZE = 2048;
    auto map = make_map(SIZE);
    for (size_t c = 0; c < SIZE; c += 2) {
        map->set_bits(0, c, 1);
    }
    map->reindex();
    REQUIRE(free_runs(*map, 0).size() == SIZE / 2);

    Pool pool(SIZE);
    CHECK(map->populate_allocation_pool(0, pool, 0));
    CHECK_NOTHROW(map->check());

    CHECK(pool.level0_total() == SIZE / 2);
    CHECK(pool_blocks(pool) == SIZE / 2);
    CHECK(free_runs(*map, 0).empty());

    Ranges given;
    pool.for_each([&](const Meta& m){ given.emplace_back(m.position(), m.limit()); });
    require_disjoint(given);
}

// ---------------------------------------------------------------- metadata, more

TEST_CASE("AllocationMetadata: set_size_n, enlarge1 and shrink change only the size", "[allocator][metadata]")
{
    Meta meta = Meta::from_ln(4096, 10, 4);

    meta.set_size_n(200);
    CHECK(meta.size_n() == 200);
    CHECK(meta.level() == 4);
    CHECK(meta.position() == 4096);

    meta.enlarge1(50);
    CHECK(meta.size_n() == 250);

    meta.shrink(249);
    CHECK(meta.size_n() == 1);
    CHECK(meta.level() == 4);
    CHECK(meta.position() == 4096);

    CHECK_THROWS(meta.enlarge1(Meta::ALC_SIZE_MAX));
    CHECK_THROWS(meta.shrink(2));
}

TEST_CASE("AllocationMetadata: joins adjacent extents of the same level", "[allocator][metadata]")
{
    Meta first  = Meta::from_ln(0, 2, 1);
    Meta second = Meta::from_ln(4, 3, 1);
    Meta other  = Meta::from_ln(4, 1, 2);

    CHECK(first.joinable_with(second));
    first.join(second);
    CHECK(first.size_n() == 5);
    CHECK(first.limit() == 10);

    CHECK_THROWS(first.join(other));
}

// ---------------------------------------------------------------- pool, more

TEST_CASE("AllocationPool: reserved allocations honor the requested level", "[allocator][pool]")
{
    Pool pool(64);
    pool.set_reserve(1000);
    REQUIRE(pool.add(Meta::from_ln(0, 4, 3)));

    // The reserve covers the whole pool: ordinary allocations are refused,
    // reserved ones of any level are served by splitting the level-3 extent.
    CHECK_FALSE(pool.can_allocate(1));
    CHECK(pool.can_allocate(1, true));
    CHECK_FALSE(pool.allocate_one(1));

    auto alc = pool.allocate_reserved(1);
    REQUIRE(alc);
    CHECK(alc->level() == 1);
    CHECK(alc->size1() == 2);
    CHECK(pool.level0_total() == 30);

    // No extent of level 4 or above.
    CHECK_FALSE(pool.can_allocate(4, true));
    CHECK_FALSE(pool.allocate_reserved(4));
}

TEST_CASE("AllocationPool: load() refuses data that does not fit", "[allocator][pool]")
{
    constexpr size_t CAPACITY = 12;

    AllocationPoolData<CAPACITY> data;
    for (size_t c = 0; c < CAPACITY; c++) {
        data.push_back(Meta::from_ln(c * 512, 1, 8).raw_data());
    }

    // A smaller pool can't hold every extent: dropping some would leak them.
    Pool small(CAPACITY / 2);
    CHECK_THROWS(small.load(data));

    // Room for every extent plus the slots kept for borrowing (9 levels).
    Pool fits(CAPACITY + 9);
    CHECK_NOTHROW(fits.load(data));
    CHECK(fits.level0_total() == CAPACITY * 256);
}

TEST_CASE("AllocationPool: drain() removes the smallest extents first", "[allocator][pool]")
{
    Pool pool(64);
    REQUIRE(pool.add(Meta::from_ln(0, 1, 0)));        // 1 block
    REQUIRE(pool.add(Meta::from_ln(1024, 2, 8)));     // 512 blocks
    REQUIRE(pool.add(Meta::from_ln(64, 3, 2)));       // 12 blocks
    REQUIRE(pool.add(Meta::from_ln(8, 1, 1)));        // 2 blocks
    REQUIRE(pool.level0_total() == 527);

    auto drained = pool.drain(2, 0);
    REQUIRE(drained.size() == 2);
    CHECK(drained[0].size1() == 1);
    CHECK(drained[1].size1() == 2);
    CHECK(pool.level0_total() == 524);
    CHECK(pool.level0_total() == pool_blocks(pool));

    // It keeps at least 'keep_l0' blocks.
    auto kept = pool.drain(10, 520);
    CHECK(kept.empty());
    CHECK(pool.level0_total() == 524);

    auto rest = pool.drain(10, 0);
    CHECK(rest.size() == 2);
    CHECK(pool.level0_total() == 0);
    CHECK(pool.entries() == 0);
}

TEST_CASE("AllocationPool: load() refuses a pool that breaks an invariant", "[allocator][pool]")
{
    auto load = [](std::vector<Meta> extents, uint64_t file_blocks) {
        AllocationPoolData<16> data;
        for (auto& m: extents) {
            data.push_back(m.raw_data());
        }
        Pool pool(16 + 9);
        pool.load(data, 2, file_blocks);
        return pool.level0_total();
    };
    auto code = [&](std::vector<Meta> extents, uint64_t file_blocks) -> Optional<ErrorCode> {
        try {
            load(extents, file_blocks);
        }
        catch (const ErrorException& ex) {
            return error_code(ex.error());
        }
        return Optional<ErrorCode>{};
    };

    CHECK(load({Meta::from_ln(8, 2, 2), Meta::from_ln(100, 3, 0)}, 1024) == 11);

    // Overlapping extents of two levels: a block would be handed out twice.
    CHECK((code({Meta::from_ln(8, 2, 2), Meta::from_ln(10, 1, 0)}, 1024) == ErrorCode::CORRUPT_DATA));
    // Not aligned to its level.
    CHECK((code({Meta::from_ln(6, 1, 2)}, 1024) == ErrorCode::CORRUPT_DATA));
    // Empty.
    CHECK((code({Meta::from_ln(16, 0, 1)}, 1024) == ErrorCode::CORRUPT_DATA));
    // Past the end of the file, or in the header blocks.
    CHECK((code({Meta::from_ln(1020, 2, 2)}, 1022) == ErrorCode::CORRUPT_DATA));
    CHECK((code({Meta::from_ln(0, 1, 1)}, 1024) == ErrorCode::CORRUPT_DATA));
}

TEST_CASE("AllocationPool: a refill target limits what a refill takes", "[allocator][pool]")
{
    Pool pool(32);
    REQUIRE(pool.add(Meta::from_ln(0, 3, 0)));
    CHECK(pool.refill_units(4, 100) == 100);
    CHECK_FALSE(pool.refill_done());

    pool.set_refill_target(40);
    // 37 blocks missing: three units of 16 blocks.
    CHECK(pool.refill_units(4, 100) == 3);
    CHECK(pool.refill_units(4, 2) == 2);
    CHECK(pool.refill_units(0, 100) == 37);
    REQUIRE(pool.add(Meta::from_ln(64, 3, 4)));
    CHECK(pool.refill_done());
    CHECK(pool.refill_units(0, 100) == 0);

    pool.set_refill_target(Pool::NO_REFILL_TARGET);
    CHECK_FALSE(pool.refill_done());
}

// Random adds, allocations at every level, reserved or not, and drains: the
// pool keeps its invariants, hands out no block twice and loses none.
TEST_CASE("AllocationPool: random operations keep the invariants", "[allocator][pool]")
{
    uint64_t seed = 0x9001;
    if (const char* s = std::getenv("MEMORIA_POOL_SEED")) {
        seed = std::strtoull(s, nullptr, 0);
    }
    INFO("seed " << seed << " (MEMORIA_POOL_SEED)");
    std::mt19937_64 rng(seed);
    auto rnd = [&](uint64_t n) { return n ? rng() % n : 0; };

    constexpr uint64_t FILE_BLOCKS = 1 << 16;
    Pool pool(24);
    std::set<uint64_t> free_blocks;   // not in the pool and not handed out
    for (uint64_t b = 0; b < FILE_BLOCKS; b++) free_blocks.insert(b);
    std::set<uint64_t> in_pool;

    // A random aligned extent of free blocks, as long as it stays free.
    auto take_free = [&](uint64_t level, uint64_t units) -> Optional<Meta> {
        uint64_t unit = uint64_t{1} << level;
        uint64_t start = rnd(FILE_BLOCKS / unit) * unit;
        uint64_t got = 0;
        while (got < units) {
            uint64_t from = start + got * unit;
            bool all_free = from + unit <= FILE_BLOCKS;
            for (uint64_t b = from; all_free && b < from + unit; b++) {
                all_free = free_blocks.count(b) > 0;
            }
            if (!all_free) break;
            got++;
        }
        return got > 0 ? Optional<Meta>{Meta::from_ln(start, got, level)} : Optional<Meta>{};
    };

    for (int step = 0; step < 20000; step++)
    {
        INFO("step " << step);
        uint64_t op = rnd(100);
        if (op < 40) {
            auto meta = take_free(rnd(9), rnd(4) + 1);
            if (meta && pool.add(*meta)) {
                for (uint64_t b = meta->position(); b < meta->limit(); b++) {
                    free_blocks.erase(b);
                    in_pool.insert(b);
                }
            }
        }
        else if (op < 95) {
            uint64_t level = rnd(9);
            bool reserved = rnd(2);
            bool can = pool.can_allocate(level, reserved);
            auto alc = reserved ? pool.allocate_reserved(level) : pool.allocate_one(level);
            REQUIRE(static_cast<bool>(alc) == can);
            if (alc) {
                REQUIRE(alc->level() == level);
                REQUIRE(alc->size_at_level() == 1);
                REQUIRE(alc->position() % (uint64_t{1} << level) == 0);
                for (uint64_t b = alc->position(); b < alc->limit(); b++) {
                    REQUIRE(in_pool.erase(b) == 1);
                }
            }

        }
        else {
            for (auto& meta: pool.drain(rnd(4), rnd(64))) {
                for (uint64_t b = meta.position(); b < meta.limit(); b++) {
                    REQUIRE(in_pool.erase(b) == 1);
                    free_blocks.insert(b);
                }
            }
        }

        pool.set_reserve(rnd(16));
        U8String problem = pool.broken_invariant(0, FILE_BLOCKS);
        INFO(problem.to_std_string());
        REQUIRE(problem.is_empty());
        REQUIRE(pool.level0_total() == in_pool.size());
    }
}

// ---------------------------------------------------------------- bitmaps, more

TEST_CASE("CountTrailingZeroes(buf, pos, limit) matches a bit by bit count", "[allocator][bitmap]")
{
    // Set bits in all cells, including bits past every limit tested.
    const uint64_t buf[3] = {
        0x8000'0000'0000'0100ull,
        0x0000'0010'0000'0000ull,
        0xF000'0000'0000'0000ull
    };

    auto slowly = [&](size_t pos, size_t limit) {
        size_t cnt = 0;
        for (size_t c = pos; c < limit && !((buf[c / 64] >> (c % 64)) & 1); c++) {
            cnt++;
        }
        return cnt;
    };

    for (size_t pos = 0; pos < 192; pos += 7)
    {
        for (size_t limit = pos; limit <= 192; limit += 5)
        {
            INFO("pos " << pos << ", limit " << limit);
            CHECK(CountTrailingZeroes(buf, pos, limit) == slowly(pos, limit));
        }
    }
}
