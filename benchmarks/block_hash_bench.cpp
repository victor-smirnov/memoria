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

// The cost of a block's seal (docs/merkle-design.md, section 3): XXH3-128 of a
// block in one pass, and with the header's holes (the seal of a node, three
// holes). Under callgrind: block_hash_bench 1 gives one call of each per size.
//
//   block_hash_bench [ITERATIONS]

#include <memoria/core/tools/block_hash.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace memoria;

int main(int argc, char** argv)
{
    const long iterations = argc > 1 ? std::atol(argv[1]) : 200000;
    for (size_t size: {size_t{4096}, size_t{8192}, size_t{65536}}) {
        std::vector<uint8_t> bytes(size);
        for (size_t c = 0; c < size; c++) {
            bytes[c] = static_cast<uint8_t>(c * 131 + 7);
        }
        const HashHole holes[] = {{4, 4}, {48, 8}, {152, 16}};

        uint64_t sink = 0;
        auto t0 = std::chrono::steady_clock::now();
        for (long i = 0; i < iterations; i++) {
            bytes[0] = static_cast<uint8_t>(i);
            sink += block_hash(bytes).lo;
        }
        auto t1 = std::chrono::steady_clock::now();
        for (long i = 0; i < iterations; i++) {
            bytes[0] = static_cast<uint8_t>(i);
            sink += block_hash(bytes, holes).lo;
        }
        auto t2 = std::chrono::steady_clock::now();

        auto ns = [&](auto a, auto b) {
            return std::chrono::duration<double, std::nano>(b - a).count() / static_cast<double>(iterations);
        };
        std::printf("%6zu bytes: one pass %8.1f ns (%5.2f GB/s), with 3 holes %8.1f ns  [%llx]\n", size,
                    ns(t0, t1), static_cast<double>(size) / ns(t0, t1), ns(t1, t2),
                    static_cast<unsigned long long>(sink & 0xf));
    }
    return 0;
}
