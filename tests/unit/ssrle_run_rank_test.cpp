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

// The ranks of an SSRLE run against its symbols counted one by one: of two
// symbols they are a popcount of the pattern (docs/packed-performance.md,
// 5.20), of more a loop. The law: rank_eq(i, s) is the number of symbols s
// among the run's first i, for every i up to its full length.

#include <memoria/core/ssrle/ssrle.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <random>

using namespace memoria;

namespace {

template <size_t Bps>
void ranks_against_symbols(uint64_t seed)
{
    using RunT = SSRLERun<Bps>;
    constexpr size_t Symbols = size_t{1} << Bps;
    std::mt19937_64 rng(seed);

    for (int t = 0; t < 400; t++)
    {
        const size_t max_len = 64 / Bps - 8;
        const size_t len = 1 + rng() % max_len;
        uint64_t pattern = 0;
        for (size_t c = 0; c < len; c++) {
            pattern |= (rng() % Symbols) << (c * Bps);
        }
        const size_t run_length = t % 3 == 0 ? 1 + rng() % 5 : 1;
        const RunT run{len, pattern, run_length};
        if (!run) {
            continue;
        }

        INFO("Bps " << Bps << ", run " << run.to_string());
        for (size_t s = 0; s < Symbols; s++) {
            uint64_t expected = 0;
            for (uint64_t i = 0; i <= run.full_run_length(); i++) {
                REQUIRE(run.rank_eq(i, s) == expected);
                if (i < run.full_run_length()) {
                    expected += run.pattern_symbol(i % len) == s;
                }
            }
            REQUIRE(run.full_rank_eq(s) == expected);
        }
    }
}

}

TEST_CASE("SSRLE runs: ranks against the symbols", "[ssrle]")
{
    ranks_against_symbols<1>(41);
    ranks_against_symbols<2>(42);
    ranks_against_symbols<4>(43);
}
