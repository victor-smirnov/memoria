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

// The memory store's commits (docs/merkle-design.md 2.6, the M1 probe):
// Map<BigInt, BigInt> of `entries`, then `commits` snapshots of `keys`
// random upserts each.
//
//   memory_commit_bench <entries> <commits> <keys>
//
// Instructions (docs/packed-performance.md): run_commits() is the probe,
//
//   valgrind --tool=callgrind --toggle-collect='*run_commits*' \
//       build/release/benchmarks/memory_commit_bench 100000 200 100
//
// and M1 alone: --toggle-collect='*seal_snapshot*'.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/memoria.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>

using namespace memoria;

namespace {

using MapT = Map<BigInt, BigInt>;

UID256 map_id() {
    UID256 id(0x0be4c40000000001ull, 0x0be4c40000000001ull, 0x0be4c40000000001ull, 0x0be4c40000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

[[gnu::noinline]] void run_commits(SharedPtr<IMemoryStore<CoreApiProfile>>& store, int commits, int keys, int64_t entries)
{
    std::mt19937_64 rng(7);
    for (int c = 0; c < commits; c++) {
        value_or_throw(store->write([&](auto& snp) {
            auto map = find<MapT>(snp, map_id());
            for (int k = 0; k < keys; k++) {
                map->upsert_key(static_cast<int64_t>(rng() % static_cast<uint64_t>(entries)), c);
            }
            snp.set_as_master();
        }));
    }
}

}

int main(int argc, char** argv)
{
    if (argc < 4) {
        std::fprintf(stderr, "usage: memory_commit_bench <entries> <commits> <keys>\n");
        return 1;
    }
    const int64_t entries = std::atoll(argv[1]);
    const int commits = std::atoi(argv[2]);
    const int keys = std::atoi(argv[3]);

    auto store = create_memory_store();
    {
        value_or_throw(store->write([&](auto& snp) {
            auto map = create(snp, MapT(), map_id());
            for (int64_t k = 0; k < entries; k++) {
                map->upsert_key(k, k);
            }
            snp.set_as_master();
        }));
    }

    auto t0 = std::chrono::steady_clock::now();
    run_commits(store, commits, keys, entries);
    auto t1 = std::chrono::steady_clock::now();
    std::printf("%d commits of %d upserts: %.1f us a commit\n", commits, keys,
                std::chrono::duration<double, std::micro>(t1 - t0).count() / commits);
    return 0;
}
