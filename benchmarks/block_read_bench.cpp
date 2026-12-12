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

// The B-tree's block reads: point lookups (one getBlock() per tree level) and
// a leaf-by-leaf scan (one per leaf), on a Map<BigInt, BigInt> in the memory
// store and in a mapped SWMR store, from a read-only snapshot.
//
//   block_read_bench [entries] [rounds] [swmr file]
//
// Each line is the best of `rounds` runs, in ns per lookup or per leaf.

#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/memoria.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <limits>

using namespace memoria;

namespace {

using MapT = Map<BigInt, BigInt>;
using Clock = std::chrono::steady_clock;

double ns_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
}

template <typename CtrT>
void fill(CtrT& ctr, int64_t n)
{
    int64_t next = 0;
    ctr->append([&](auto& buf) {
        int64_t end = std::min(n, next + 10000);
        for (int64_t k = next; k < end; k++) {
            buf.keys().append(k);
            buf.values().append(k);
        }
        next = end;
        return next == n;
    });
}

template <typename CtrT>
void measure(const char* store, CtrT& ctr, int64_t n, int rounds)
{
    double best_find = std::numeric_limits<double>::max();
    double best_scan = std::numeric_limits<double>::max();
    int64_t sum = 0;

    for (int r = 0; r < rounds; r++)
    {
        auto t0 = Clock::now();
        for (int64_t k = 0; k < n; k++) {
            int64_t key = (k * 104729) % n;
            auto it = ctr->find(key);
            sum += it->is_found(key);
        }
        best_find = std::min(best_find, ns_since(t0) / n);

        t0 = Clock::now();
        int64_t leaves = 0;
        auto ii = ctr->first_entry();
        while (is_valid_chunk(ii)) {
            leaves++;
            sum += ii->chunk_size();
            ii = ii->next_chunk();
        }
        best_scan = std::min(best_scan, ns_since(t0) / leaves);
    }

    println("{:<8} find      {:8.1f} ns", store, best_find);
    println("{:<8} leaf scan {:8.1f} ns", store, best_scan);
    if (sum == 42) {
        println("");
    }
}

}

int main(int argc, char** argv)
{
    int64_t n = argc > 1 ? std::atoll(argv[1]) : 1000000;
    int rounds = argc > 2 ? std::atoi(argv[2]) : 5;
    U8String file = argc > 3 ? U8String(argv[3]) : U8String("block_read_bench.mma");

    {
        auto store = create_memory_store();
        ApiProfileCtrID<CoreApiProfile> ctr_id;
        value_or_throw(store->write([&](auto& snp) {
            auto ctr = create<MapT>(snp, MapT{});
            ctr_id = ctr->name();
            fill(ctr, n);
            snp.set_as_master();
        }));

        // The committed snapshot's container (a read-only one, as the SWMR
        // store's below).
        auto ro_ctr = find<MapT>(store->master(), ctr_id);
        measure("memory", ro_ctr, n, rounds);
    }

    {
        std::filesystem::remove(file.to_std_string());
        auto store = create_swmr_store(file, SWMRParams(1024));
        ApiProfileCtrID<CoreApiProfile> ctr_id;
        {
            value_or_throw(store->write([&](auto& snp) {
                auto ctr = create<MapT>(snp, MapT{});
                ctr_id = ctr->name();
                fill(ctr, n);
            }));
        }

        auto ro = store->open();
        auto ro_ctr = find<MapT>(ro, ctr_id);
        measure("swmr", ro_ctr, n, rounds);
        ro_ctr.reset();
        ro.reset();
        store->close();
        std::filesystem::remove(file.to_std_string());
    }
}
