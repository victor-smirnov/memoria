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

// tests-rr reruns a failed test from the seed it recorded, so a seed must
// give the same sequences every time, and every bit of the 64-bit seed must
// matter. std::seed_seq keeps only the low 32 bits of each element, and
// Seed() took int32_t, so seeds that differ in the high half used to give the
// same sequences.

#include <memoria/core/tools/random.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <vector>

using namespace memoria;

namespace {

std::vector<int64_t> draw(int64_t seed)
{
    Seed(seed);
    SeedBI(seed);

    std::vector<int64_t> values;
    for (int c = 0; c < 16; c++) {
        values.push_back(getRandomG());
        values.push_back(getBIRandomG());
    }
    return values;
}

}

TEST_CASE("A seed gives the same random sequences every time", "[random]")
{
    const int64_t seed = 1'764'180'000'123LL; // a getTimeInMillis()-sized seed
    REQUIRE(draw(seed) == draw(seed));
}

TEST_CASE("Seeds that differ only in the high 32 bits give different sequences", "[random]")
{
    const int64_t low = 123'456;
    const int64_t high = low + (int64_t{1} << 32);

    REQUIRE(draw(low) != draw(high));
}
