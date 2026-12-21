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

// PerBlock (docs/writer-block-state.md): a writer's state of a block by ID,
// an array by position for CowLite's IDs. L1: the answers of a map keyed by
// ID, while no two blocks alive share a position and no dead one is asked
// about.

#include <memoria/store/swmr/common/per_block.hpp>

#include <catch2/catch_test_macros.hpp>

#include <map>
#include <random>
#include <vector>

using namespace memoria;

namespace {

using LiteID = CowBlockID<UID64>;

struct Val {
    int32_t a{};
    bool b{};
    bool operator==(const Val&) const = default;
};

LiteID lite_id(uint64_t position, uint64_t level) {
    return LiteID{UID64(position, level)};
}

}

TEST_CASE("PerBlock: the answers of a map keyed by ID (L1)", "[store][per-block]")
{
    std::mt19937_64 rng(7);
    PerBlock<LiteID, Val> dense;
    // A map by the ID's raw value: a dead block's entry not erased stays, and
    // a block born again with its ID finds it.
    std::map<uint64_t, Val> model;
    std::map<uint64_t, LiteID> alive;        // a position's block alive

    const uint64_t positions = 200'000;      // several pages
    for (int step = 0; step < 400'000; step++) {
        const uint64_t pos = 1 + rng() % positions;
        const int op = static_cast<int>(rng() % 5);
        auto it = alive.find(pos);
        if (it == alive.end()) {
            // A block born at the position, of a random level: any earlier
            // entry there is a dead block's.
            const LiteID id = lite_id(pos, rng() % 6);
            alive.emplace(pos, id);
            auto m = model.find(id.value().atoms()[0]);
            const Val* found = dense.find(id);
            REQUIRE((found != nullptr) == (m != model.end()));
            Val& v = dense[id];
            CHECK(v == (m != model.end() ? m->second : Val{}));
            // A dead block's entry at the position, of another ID, is gone
            // (overwritten): the map's would stay, never asked about.
            for (uint64_t level = 0; level < 6; level++) {
                if (level != id.value().metadata()) model.erase(lite_id(pos, level).value().atoms()[0]);
            }
            v = Val{static_cast<int32_t>(rng() % 1000), (rng() & 1) != 0};
            model[id.value().atoms()[0]] = v;
            continue;
        }
        const LiteID id = it->second;
        const uint64_t key = id.value().atoms()[0];
        switch (op) {
        case 0: {   // the block dies with its entry erased
            dense.erase(id);
            model.erase(key);
            alive.erase(it);
            CHECK(dense.find(id) == nullptr);
            break;
        }
        case 1: {   // the block dies, its entry left (stale)
            alive.erase(it);
            break;
        }
        case 2: {   // a change through operator[]
            Val& v = dense[id];
            auto m = model.find(key);
            CHECK(v == (m != model.end() ? m->second : Val{}));
            v.a++;
            model[key] = v;
            break;
        }
        default: {  // a lookup
            const Val* v = dense.find(id);
            auto m = model.find(key);
            REQUIRE((v != nullptr) == (m != model.end()));
            if (v) CHECK(*v == m->second);
            break;
        }
        }
    }
    // Every alive block's entry, as the model has it.
    for (const auto& [pos, id]: alive) {
        const Val* v = dense.find(id);
        auto m = model.find(id.value().atoms()[0]);
        REQUIRE((v != nullptr) == (m != model.end()));
        if (v) CHECK(*v == m->second);
    }
    dense.clear();
    CHECK(dense.empty());
    for (const auto& [pos, id]: alive) CHECK(dense.find(id) == nullptr);
}

TEST_CASE("PerBlock: other IDs in a map", "[store][per-block]")
{
    PerBlock<uint64_t, Val> map;
    CHECK(map.empty());
    map[5] = Val{1, true};
    CHECK(map.find(5) != nullptr);
    CHECK(*map.find(5) == Val{1, true});
    CHECK(map.find(6) == nullptr);
    map.erase(5);
    CHECK(map.empty());
}
