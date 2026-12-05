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

// AllocationMap against its model, the bitmap with a vector of bits per
// level, with every query the stores use: the free-unit search of each
// level (find_unallocated, allocate, populate_allocation_pool), the run
// count, rank, scan, check_allocated, count_leaves and compare_with.

#include "model_driver.hpp"
#include "tree_aim.hpp"

#include <memoria/api/allocation_map/allocation_map_api.hpp>
#include <memoria/core/packed/sseq/packed_allocation_map.hpp>
#include <memoria/store/swmr/common/allocation_pool.hpp>

#include <catch2/catch_test_macros.hpp>

namespace memoria::tests::model {
namespace {

using AlcApi = ICtrApi<AllocationMap, Profile>;
using ALCMeta = AllocationMetadata<Profile>;
using Pool = AllocationPool<Profile, AlcApi::LEVELS>;
using AlcModel = rm::AllocationMapModel;
using Extent = AlcModel::Extent;

constexpr size_t LEVELS = AlcModel::LEVELS;
constexpr size_t MaxUnits = ALCMeta::ALC_SIZE_MAX - 1;

std::string str(const Extent& e) {
    return "[" + std::to_string(e.pos) + ", " + std::to_string(e.units) + " units of level " + std::to_string(e.level) + "]";
}

std::vector<Extent> extents_of(const ArenaBuffer<ALCMeta>& buf, size_t from = 0)
{
    std::vector<Extent> out;
    for (size_t c = from; c < buf.size(); c++) {
        out.push_back(Extent{buf[c].position(), buf[c].size_at_level(), buf[c].level()});
    }
    return out;
}

std::string str(const std::vector<Extent>& v)
{
    std::string s;
    for (size_t c = 0; c < v.size() && c < 8; c++) {
        s += str(v[c]) + " ";
    }
    if (v.size() > 8) {
        s += "... (" + std::to_string(v.size()) + ")";
    }
    return s;
}

// The (level, unit) pairs an extent covers.
void units_of(const Extent& e, std::vector<std::pair<size_t, size_t>>& out)
{
    for (size_t c = 0; c < e.units; c++) {
        out.emplace_back(e.level, (e.pos >> e.level) + c);
    }
}

// One allocation map and its model.
struct Map {
    CtrPtr<AllocationMap> ctr;
    AlcModel m;
    CtrID id;
    Boundaries b;

    // The level-0 position where each leaf ends, from the shape.
    std::vector<size_t> leaf_ends() const
    {
        std::vector<size_t> ends;
        if (b.height() == 0 || b.size == 0) return ends;
        for (size_t c = 1; c < b.starts[0].size(); c++) {
            ends.push_back(b.starts[0][c]);
        }
        ends.push_back(b.size);
        return ends;
    }
};

// Operations (map: 0 for a, 1 for b):
//   mk(map, level, unit, count, set)   mark_allocated / mark_unallocated
//   sb(map, seed, set)                 setup_bits of disjoint extents made from the seed
//   al(map, level, required)           allocate
//   po(map, level, capacity, cost)     populate_allocation_pool
//   ex(map, bits)                      expand
//   cmp                                compare_with
//   cyc                                commit and reopen
class AlcHarness: public Harness {
    Trace& trace;
    StoreKind kind;
    Env env;
    Map maps[2];

public:
    AlcHarness(Trace& t, StoreKind k, const std::string& test, int32_t block_a, int32_t block_b):
        trace(t), kind(k), env(k, test)
    {
        // b has other node sizes, so that compare_with walks two different
        // leaf layouts.
        maps[0].id = ctr_id(6);
        maps[1].id = ctr_id(7);
        maps[0].ctr = env.create<AllocationMap>(maps[0].id, block_a);
        maps[1].ctr = env.create<AllocationMap>(maps[1].id, block_b);
        refresh(maps[0]);
        refresh(maps[1]);
    }

    size_t size() override { return maps[0].m.size(); }
    size_t height() override { return maps[0].ctr->tree_height(); }
    size_t leaves() override { return maps[0].b.leaves(); }

    int count_arg(const std::string& kind) const override {
        return kind == "mk" ? 3 : kind == "al" ? 2 : kind == "ex" ? 1 : -1;
    }

    void refresh(Map& a)
    {
        a.b = boundaries_of(shape_of(trace, kind, a.ctr), 0);
        trace.expect_eq(a.b.size, a.m.size(), "the size in the tree's shape");
    }

    void full(Map& a)
    {
        auto content = [&](const auto& chunk, size_t offset) -> std::string {
            auto bm = chunk->bitmap();
            if (bm->size() != chunk->chunk_size()) {
                return "the bitmap has " + std::to_string(bm->size()) + " bits, chunk_size() is " +
                       std::to_string(chunk->chunk_size());
            }
            if (chunk->leaf_size() != static_cast<size_t>(chunk->chunk_size())) {
                return "leaf_size() is not chunk_size()";
            }
            if (offset % 512 || chunk->chunk_size() % 512) {
                return "a leaf that is not a multiple of 512 bits";
            }
            for (size_t ll = 0; ll < LEVELS; ll++) {
                for (size_t c = 0; c < (chunk->chunk_size() >> ll); c++) {
                    if (bm->get_bit(ll, c) != a.m.levels[ll][(offset >> ll) + c]) {
                        return "level " + std::to_string(ll) + ", unit " + std::to_string((offset >> ll) + c) + " differs";
                    }
                }
            }
            return {};
        };
        auto ends = check_leaves(trace, a.ctr->seek(0), a.m.size(), content, "leaf walk");
        trace.expect(ends == a.leaf_ends(), "the leaf walk and the tree's shape disagree on where the leaves end");
        check_tree(trace, a.ctr);
    }

    void full() override
    {
        full(maps[0]);
        full(maps[1]);
    }

    // A unit of `level` at a boundary: the unit of an aimed position, the
    // one before it or after it.
    size_t aimed_unit(Rng& rng, Map& a, size_t level)
    {
        size_t units = a.m.units(level);
        if (units == 0) return 0;
        size_t unit = aimed_pos(rng, a.b) >> level;
        switch (rng(4)) {
            case 0:  unit = unit ? unit - 1 : 0; break;
            case 1:  unit = unit + 1; break;
            default: break;
        }
        return std::min(unit, units - 1);
    }

    // `count` units from `unit` that cross a leaf or node boundary mostly.
    std::pair<size_t, size_t> aimed_extent(Rng& rng, Map& a, size_t level, size_t max_units)
    {
        size_t units = a.m.units(level);
        size_t unit = aimed_unit(rng, a, level);
        size_t count = rng.coin(0.5) ? rng.in(1, 4) : rng.in(1, max_units);
        if (rng.coin(0.5) && unit >= count / 2) {
            unit -= count / 2;   // across the boundary the unit is at
        }
        return {unit, std::min(units - unit, count)};
    }

    Op generate(Rng& rng, Phase phase) override
    {
        size_t which = rng.coin(0.8) ? 0 : 1;
        Map& a = maps[which];
        uint64_t r = rng(100);
        size_t level = rng(LEVELS);
        if (phase == Phase::grow || a.m.size() == 0) {
            if (r < 70 || a.m.size() == 0) {
                // Up to eight leaves at a time.
                size_t leaf = a.b.leaves() ? std::max<size_t>(512, a.b.size / a.b.leaves()) : 4096;
                return Op("ex", {which, 512 * rng.in(1, leaf * 8 / 512)});
            }
            auto [unit, count] = aimed_extent(rng, a, level, 300);
            return Op("mk", {which, level, unit, count, rng.coin(0.6) ? 1u : 0u});
        }
        if (r < 30) {
            auto [unit, count] = aimed_extent(rng, a, level, rng.coin(0.8) ? 30 : 3000);
            return Op("mk", {which, level, unit, count, rng.coin(0.6) ? 1u : 0u});
        }
        if (r < 42) return Op("sb", {which, rng(1 << 16), rng.coin(0.6) ? 1u : 0u});
        if (r < 57) {
            size_t free = a.m.free_units(level);
            size_t required = rng.coin(0.1) ? free + 1 : rng.coin(0.3) ? free : rng(std::min<size_t>(free, 3000) + 1);
            return Op("al", {which, level, required});
        }
        if (r < 70) return Op("po", {which, level, rng.in(3, 40), rng(4)});
        if (r < 73) return Op("ex", {which, 512 * rng.in(1, 8)});
        if (r < 88) return Op("cmp");
        return Op("cyc");
    }

    void mark(Map& a, size_t level, size_t unit, size_t count, bool set)
    {
        size_t units = a.m.units(level);
        if (units == 0) return;
        unit = std::min(unit, units - 1);
        count = std::max<size_t>(1, std::min(count, units - unit));
        if (set) {
            a.ctr->mark_allocated(unit << level, static_cast<int32_t>(level), count);
        }
        else {
            a.ctr->mark_unallocated(unit << level, static_cast<int32_t>(level), count);
        }
        a.m.setup(level, unit, count, set);
    }

    void setup_bits(Map& a, uint64_t seed, bool set)
    {
        // Disjoint extents, one per level or so, at boundaries.
        Rng rng(seed);
        std::vector<Extent> ext;
        size_t n = rng.in(1, 10);
        for (size_t c = 0; c < n; c++) {
            size_t level = rng(LEVELS);
            if (a.m.units(level) == 0) continue;
            auto [unit, count] = aimed_extent(rng, a, level, rng.coin() ? 5 : 2000);
            ext.push_back(Extent{unit << level, count, level});
        }
        std::sort(ext.begin(), ext.end(), [](auto& x, auto& y) {return x.pos < y.pos;});
        std::vector<Extent> disjoint;
        size_t limit = 0;
        for (auto e: ext) {
            if (e.pos >= limit) {
                disjoint.push_back(e);
                limit = e.pos + (e.units << e.level);
            }
        }
        std::vector<ALCMeta> metas;
        for (auto& e: disjoint) {
            metas.push_back(ALCMeta::from_ln(e.pos, e.units, e.level));
        }
        a.ctr->setup_bits(Span<ALCMeta>(metas.data(), metas.size()), set);
        for (auto& e: disjoint) {
            a.m.setup(e.level, e.pos >> e.level, e.units, set);
        }
    }

    void allocate(Map& a, size_t level, size_t required)
    {
        ArenaBuffer<ALCMeta> buf;
        auto sum = a.ctr->allocate(static_cast<int32_t>(level), required, buf);
        std::vector<Extent> expected;
        size_t expected_sum = a.m.find_unallocated(level, required, MaxUnits, expected);
        trace.expect_eq(static_cast<size_t>(sum), expected_sum, "allocate's sum");
        auto got = extents_of(buf);
        if (got != expected) {
            trace.fail("allocate: got " + str(got) + "; the model says " + str(expected));
        }
        if (expected_sum >= required) {
            for (auto& e: expected) {
                a.m.setup(e.level, e.pos >> e.level, e.units, true);
            }
        }
    }

    void populate(Map& a, size_t level, size_t capacity, uint64_t cost)
    {
        Pool pool(capacity);
        // Something in the pool, so that the leaf update cost can be paid.
        if (cost) {
            pool.add(ALCMeta::from_ln(0, cost, 0));
        }
        Pool expected_pool = pool;
        bool expected = a.m.populate_allocation_pool(expected_pool, level, cost, a.leaf_ends());
        bool got = a.ctr->populate_allocation_pool(pool, static_cast<int32_t>(level), cost);
        trace.expect_eq(got, expected, "populate_allocation_pool's result");

        std::vector<Extent> got_ext, expected_ext;
        pool.for_each([&](const ALCMeta& meta) {
            got_ext.push_back(Extent{meta.position(), meta.size_at_level(), meta.level()});
        });
        expected_pool.for_each([&](const ALCMeta& meta) {
            expected_ext.push_back(Extent{meta.position(), meta.size_at_level(), meta.level()});
        });
        if (got_ext != expected_ext) {
            trace.fail("the pool holds " + str(got_ext) + "; the model's holds " + str(expected_ext));
        }
    }

    void compare(Rng& rng)
    {
        Map& a = maps[0];
        Map& b = maps[1];
        auto expected = a.m.mismatches(b.m);
        std::vector<std::pair<size_t, size_t>> got;
        auto cnt = a.ctr->compare_with(b.ctr, [&](AllocationMapCompareHelper<Profile>& h) {
            size_t level = h.level();
            size_t my_unit = (h.my_base() >> level) + h.my_idx();
            size_t other_unit = (h.other_base() >> level) + h.other_idx();
            if (my_unit != other_unit) {
                trace.fail("compare_with: unit " + std::to_string(my_unit) + " against unit " + std::to_string(other_unit));
            }
            if (static_cast<size_t>(h.my_bit()) != a.m.levels[level][my_unit] ||
                static_cast<size_t>(h.other_bit()) != b.m.levels[level][my_unit]) {
                trace.fail("compare_with: the bits of level " + std::to_string(level) + ", unit " +
                           std::to_string(my_unit) + " are not the models'");
            }
            got.emplace_back(level, my_unit);
            return true;
        });
        std::sort(got.begin(), got.end());
        trace.expect_eq(static_cast<size_t>(cnt), expected.size(), "compare_with: the mismatches");
        trace.expect(got == expected, "compare_with: the mismatching units differ from the model's");

        if (expected.size() > 1) {
            size_t stop = rng.in(1, expected.size() - 1);
            size_t calls = 0;
            auto cnt2 = a.ctr->compare_with(b.ctr, [&](AllocationMapCompareHelper<Profile>&) {
                return ++calls < stop;
            });
            trace.expect_eq(static_cast<size_t>(cnt2), stop, "compare_with that stops: the mismatches");
        }
    }

    void apply(const Op& op) override
    {
        Map& a = maps[op.arg(0) ? 1 : 0];
        size_t touched = 0;
        if (op.kind == "mk") {
            mark(a, op.arg(1), op.arg(2), op.arg(3), op.arg(4) != 0);
            touched = op.arg(2) << op.arg(1);
        }
        else if (op.kind == "sb") {
            setup_bits(a, op.arg(1), op.arg(2) != 0);
        }
        else if (op.kind == "al") {
            allocate(a, op.arg(1), op.arg(2));
        }
        else if (op.kind == "po") {
            populate(a, op.arg(1), op.arg(2), op.arg(3));
        }
        else if (op.kind == "ex") {
            size_t n = std::max<uint64_t>(512, op.arg(1) / 512 * 512);
            touched = a.m.size();
            a.ctr->expand(n);
            a.m.expand(n);
        }
        else if (op.kind == "cmp") {
            Rng rng(mix64(maps[0].m.size() ^ maps[1].m.size()));
            compare(rng);
        }
        else if (op.kind == "cyc") {
            env.cycle();
            maps[0].ctr = env.find<AllocationMap>(maps[0].id);
            maps[1].ctr = env.find<AllocationMap>(maps[1].id);
        }
        else {
            trace.fail("unknown operation " + op.kind);
        }

        refresh(maps[0]);
        refresh(maps[1]);
        if (a.m.size() > 0) {
            local(a, {touched ? touched - 1 : 0, touched});
        }
    }

    // The leaves at the positions and their neighbours: every bit of every
    // level, the paths.
    void local(Map& a, const std::vector<size_t>& positions)
    {
        auto at = [&](const auto& chunk, size_t pos) -> std::string {
            for (size_t ll = 0; ll < LEVELS; ll++) {
                if (chunk->current_bit(ll) != static_cast<size_t>(a.m.allocated(ll, pos >> ll))) {
                    return "the bit of level " + std::to_string(ll) + " at " + std::to_string(pos) + " differs";
                }
            }
            return {};
        };
        auto content = [&](const auto& chunk, size_t offset) -> std::string {
            auto bm = chunk->bitmap();
            if (offset + chunk->chunk_size() > a.m.size()) {
                return "the leaf at " + std::to_string(offset) + " goes past the end";
            }
            for (size_t ll = 0; ll < LEVELS; ll++) {
                for (size_t c = 0; c < (chunk->chunk_size() >> ll); c++) {
                    if (bm->get_bit(ll, c) != a.m.levels[ll][(offset >> ll) + c]) {
                        return "level " + std::to_string(ll) + ", unit " + std::to_string((offset >> ll) + c) + " differs";
                    }
                }
            }
            return {};
        };
        with_impl<AllocationMap>(trace, kind, a.ctr, [&](const auto& impl) {
            check_local(trace, impl, a.m.size(), positions, [&](size_t p) { return a.ctr->seek(p); }, content, at);
        });
    }

    void queries(Rng& rng, size_t n) override
    {
        Map& a = maps[rng.coin(0.8) ? 0 : 1];
        auto& m = a.m;
        size_t size = m.size();
        trace.expect_eq(static_cast<size_t>(a.ctr->size()), size, "size()");

        std::vector<ApiProfileCtrSizeT<Profile>> ranks(LEVELS);
        a.ctr->unallocated(Span<ApiProfileCtrSizeT<Profile>>(ranks.data(), ranks.size()));
        for (size_t ll = 0; ll < LEVELS; ll++) {
            trace.expect_eq(static_cast<size_t>(a.ctr->unallocated_at(ll)), m.free_units(ll),
                            "unallocated_at(" + std::to_string(ll) + ")");
            trace.expect_eq(static_cast<size_t>(ranks[ll]), m.free_units(ll), "unallocated(), level " + std::to_string(ll));
        }

        for (size_t q = 0; q < n; q++)
        {
            size_t level = rng(LEVELS);
            size_t pos = aimed_pos(rng, a.b);
            if (rng.coin(0.5)) {
                pos = pos >> level << level;    // the unit's first bit
            }
            std::string lw = "level " + std::to_string(level) + ", position " + std::to_string(pos);

            auto status = a.ctr->get_allocation_status(level, pos);
            if (pos < size) {
                trace.expect(static_cast<bool>(status), "get_allocation_status(" + lw + "): empty");
                trace.expect_eq(static_cast<int>(status.value()), static_cast<int>(m.allocated(level, pos >> level)),
                                "get_allocation_status(" + lw + ")");
            }
            else {
                trace.expect(!status, "get_allocation_status(" + lw + ") past the end is not empty");
            }

            // rank(level, pos): free units of the level before the unit of pos.
            trace.expect_eq(static_cast<size_t>(a.ctr->rank(level, pos)), m.rank(level, pos >> level),
                            "rank(" + std::to_string(level) + ", " + std::to_string(pos) + ")");

            if (size && m.units(level))
            {
                auto [unit, units] = aimed_extent(rng, a, level, 40);
                ALCMeta meta = ALCMeta::from_ln(unit << level, units, level);
                trace.expect_eq(a.ctr->check_allocated(meta), m.all_allocated(level, unit, units),
                                "check_allocated(" + str(Extent{unit << level, units, level}) + ")");
            }

            if (pos < size)
            {
                auto ii = a.ctr->seek(pos);
                std::string w = "seek(" + std::to_string(pos) + ")";
                trace.expect_eq(static_cast<size_t>(ii->entry_offset()), pos, w + ": entry_offset");
                trace.expect_eq(static_cast<size_t>(ii->level0_pos()), pos, w + ": level0_pos");
                for (size_t ll = 0; ll < LEVELS; ll++) {
                    trace.expect_eq(ii->current_bit(ll), static_cast<size_t>(m.allocated(ll, pos >> ll)),
                                    w + "->current_bit(" + std::to_string(ll) + ")");
                }

                // count_fw(): the run of free level-0 bits from pos, and the
                // position after it.
                auto [cnt, jj] = ii->count_fw();
                size_t run = m.count_free(0, pos);
                trace.expect_eq(static_cast<size_t>(cnt), run, w + "->count_fw(): the run length");
                trace.expect_eq(static_cast<size_t>(jj->entry_offset()), pos + run, w + "->count_fw(): the position after the run");
            }
        }

        // The queries over the whole map after every other step: their cost
        // grows with the map.
        if (rng.coin(0.5)) {
            whole_map_queries(rng, a);
        }
    }

    void whole_map_queries(Rng& rng, Map& a)
    {
        auto& m = a.m;
        size_t size = m.size();

        // find_unallocated at every level, with what is required below, at
        // and above what is free.
        for (size_t ll = 0; ll < LEVELS; ll++)
        {
            size_t free = m.free_units(ll);
            size_t required = rng.coin(0.2) ? free + rng(3) : rng.coin(0.2) ? free : rng(free + 1);
            ArenaBuffer<ALCMeta> buf;
            auto sum = a.ctr->find_unallocated(static_cast<int32_t>(ll), required, buf);
            std::vector<Extent> expected;
            size_t expected_sum = m.find_unallocated(ll, required, MaxUnits, expected);
            std::string w = "find_unallocated(" + std::to_string(ll) + ", " + std::to_string(required) + ")";
            trace.expect_eq(static_cast<size_t>(sum), expected_sum, w + ": the sum");
            auto got = extents_of(buf);
            if (got != expected) {
                trace.fail(w + ": got " + str(got) + "; the model says " + str(expected));
            }
        }

        // scan(): the free units with an allocated unit above, as runs per
        // leaf; the union of the runs is independent of the leaves.
        {
            std::vector<std::pair<size_t, size_t>> got;
            size_t calls = 0;
            a.ctr->scan([&](Span<ALCMeta> span) {
                calls++;
                for (auto& alc: span) {
                    units_of(Extent{alc.position(), alc.size_at_level(), alc.level()}, got);
                }
                return true;
            });
            std::sort(got.begin(), got.end());
            auto expected = m.maximal_free_units();
            trace.expect_eq(got.size(), expected.size(), "scan(): the number of free units reported");
            trace.expect(got == expected, "scan(): the free units differ from the model's");
            trace.expect(m.free_units(0) == 0 || calls > 0, "scan() reported nothing with free units in the map");

            // Stopping after the first leaf.
            size_t calls1 = 0;
            a.ctr->scan([&](Span<ALCMeta>) {
                calls1++;
                return false;
            });
            trace.expect_eq(calls1, std::min<size_t>(calls, 1), "scan() that stops at once: the calls");
        }

        // count_leaves() of a sorted list of allocations, at boundaries.
        if (size)
        {
            auto ends = a.leaf_ends();
            std::vector<Extent> alcs;
            size_t n_alc = rng.in(1, 20);
            for (size_t c = 0; c < n_alc; c++) {
                size_t level = rng(LEVELS);
                if (m.units(level) == 0) continue;
                auto [unit, units] = aimed_extent(rng, a, level, rng.coin() ? 4 : 4000);
                alcs.push_back(Extent{unit << level, units, level});
            }
            std::sort(alcs.begin(), alcs.end(), [](auto& x, auto& y) {return x.pos < y.pos;});
            // Allocations do not overlap in the stores; cut overlaps away.
            std::vector<Extent> sorted;
            size_t limit = 0;
            for (auto e: alcs) {
                if (e.pos >= limit) {
                    sorted.push_back(e);
                    limit = e.pos + (e.units << e.level);
                }
            }
            std::vector<ALCMeta> metas;
            for (auto& e: sorted) {
                metas.push_back(ALCMeta::from_ln(e.pos, e.units, e.level));
            }
            trace.expect_eq(static_cast<size_t>(a.ctr->count_leaves(Span<const ALCMeta>(metas.data(), metas.size()))),
                            m.count_leaves(sorted, ends), "count_leaves(" + str(sorted) + ")");
        }
    }
};

void alcmap_test(StoreKind kind, const std::string& test, uint64_t seed0)
{
    Plan plan;
    plan.height = 3;
    plan.drains = false;
    plan.churn = 500;
    plan.queries = 3;
    model_test(test, seed0, plan, [=](Trace& trace) {
        return std::make_unique<AlcHarness>(trace, kind, test, 1024, 2048);
    });
}

}

TEST_CASE("model.alcmap.memory") {
    alcmap_test(StoreKind::memory, "model.alcmap.memory", 6001);
}

TEST_CASE("model.alcmap.swmr") {
    alcmap_test(StoreKind::swmr, "model.alcmap.swmr", 6002);
}

TEST_CASE("model.alcmap.cow") {
    alcmap_test(StoreKind::cow, "model.alcmap.cow", 6003);
}

// Small nodes (512 bytes) must work: a node size from set_new_block_size()
// is the leaves' size, at least the smallest nodes of the container's
// schema (ctr_node_size_limits(): a branch holds MinBranchChildren
// children, a leaf an entry of each stream).
// A 512-byte AllocationMap leaf has no room for a branch of bits
// (ValuesPerBranch): expand() appended empty leaves until memory ran out.
// From model.alcmap.memory with MEMORIA_MODEL_BLOCK=512, seed 6001.
TEST_CASE("model.regress.small_nodes_alcmap") {
    run_seeds("model.regress.small_nodes_alcmap", 6001, [&](Trace& trace, Rng&) {
        Plan plan;
        AlcHarness h(trace, StoreKind::memory, "model.regress.small_nodes_alcmap", 512, 512);
        Runner r(trace, h, trace.seed(), plan);
        r.replay(parse_ops("ex(0,3072);ex(0,16384);ex(1,512);ex(0,39936)"));
        h.cleanup();
    });
}

}
