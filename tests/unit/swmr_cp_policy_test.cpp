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

// The laws of ConsistencyPoint::AUTO (SnapshotDescriptor::
// should_make_consistency_point()): a commit makes a consistency point when
// the commits since the last one reach the snapshot threshold, the blocks
// allocated since reach the allocation threshold, or the timeout has passed.
// What a commit made is read from the image a crash right after it leaves:
// it opens at the last consistency point.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <map>
#include <vector>

using namespace memoria;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Entries = std::map<int64_t, int64_t>;

CtrID map_id() {
    UID256 id(0x0fc3000000000001ull, 0x0fc3000000000001ull, 0x0fc3000000000001ull, 0x0fc3000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

constexpr uint64_t REGION = 64ull << 20;
constexpr uint64_t STORE = 8ull << 20;

constexpr SWMRProfileKind KINDS[] = {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP};

// The content a crash now leaves: the image opened from a copy.
Entries crash_content(const store::AlignedBuffer& region, SWMRProfileKind kind)
{
    std::vector<uint8_t> image(region.span().data(), region.span().data() + REGION);
    auto st = open_device_swmr_store(std::make_unique<store::RamDevice>(std::span<uint8_t>(image)), kind);
    Entries out;
    auto map = find<MapT>(st->open(), map_id());
    REQUIRE(map);
    map->for_each([&](auto k, auto v) {
        out[k] = v;
    });
    st->close();
    return out;
}

struct Run {
    store::AlignedBuffer region{REGION};
    SharedPtr<ISWMRStore<CoreApiProfile>> st;
    Entries model;
    int64_t next{};

    explicit Run(SWMRProfileKind kind)
    {
        st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), STORE), kind);
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = create(snp, MapT(), map_id());
            map->upsert_key(-1, -1);
            model[-1] = -1;
        }));
    }

    // A commit of `n` new keys with AUTO.
    void commit(int64_t n)
    {
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::AUTO);
            auto map = find<MapT>(snp, map_id());
            for (int64_t c = 0; c < n; c++, next++) {
                map->upsert_key(next, next * 5);
                model[next] = next * 5;
            }
        }));
    }
};

}

TEST_CASE("cp policy: the snapshot threshold", "[store][cp]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: KINDS)
    {
        DYNAMIC_SECTION(static_cast<int>(kind)) {
            Run run(kind);
            run.st->set_cp_timeout(-1);
            run.st->set_cp_allocation_threshold(~uint64_t{0} >> 1);
            run.st->set_cp_snapshot_threshold(5);

            // The threshold set after the last consistency point applies
            // from the next one: one made by hand starts the count.
            value_or_throw(run.st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            Entries durable = run.model;
            for (int c = 1; c <= 23; c++)
            {
                run.commit(3);
                if (c % 5 == 0) {
                    durable = run.model;
                }
                INFO("commit " << c);
                CHECK(crash_content(run.region, kind) == durable);
            }
            run.st->close();
        }
    }
}

TEST_CASE("cp policy: a timeout of 0 makes every commit one; no thresholds, none", "[store][cp]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: KINDS)
    {
        DYNAMIC_SECTION(static_cast<int>(kind)) {
            Run run(kind);
            run.st->set_cp_allocation_threshold(~uint64_t{0} >> 1);
            run.st->set_cp_snapshot_threshold(~uint64_t{0} >> 1);
            run.st->set_cp_timeout(0);
            value_or_throw(run.st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            for (int c = 0; c < 4; c++) {
                run.commit(10);
                CHECK(crash_content(run.region, kind) == run.model);
            }

            run.st->set_cp_timeout(-1);
            value_or_throw(run.st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            const Entries durable = run.model;
            for (int c = 0; c < 30; c++) {
                run.commit(50);
            }
            CHECK(crash_content(run.region, kind) == durable);
            run.st->close();
        }
    }
}

TEST_CASE("cp policy: the allocation threshold", "[store][cp]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: KINDS)
    {
        DYNAMIC_SECTION(static_cast<int>(kind)) {
            Run run(kind);
            run.st->set_cp_timeout(-1);
            run.st->set_cp_snapshot_threshold(~uint64_t{0} >> 1);
            run.st->set_cp_allocation_threshold(64);
            value_or_throw(run.st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));

            // Small commits allocate few blocks: they accumulate, and one of
            // them makes the consistency point. A large commit alone does.
            const Entries before = run.model;
            run.commit(1);
            CHECK(crash_content(run.region, kind) == before);
            bool made = false;
            for (int c = 0; c < 200 && !made; c++) {
                run.commit(1);
                made = crash_content(run.region, kind) == run.model;
            }
            CHECK(made);

            run.commit(20000);
            CHECK(crash_content(run.region, kind) == run.model);
            run.st->close();
        }
    }
}
