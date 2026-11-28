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

// Hot paths of the packed structures, one thread, in blocks of a B-tree
// node's size. "fill" inserts at random positions through prepare_*() and
// commit_*() until prepare says the block is full (the out-of-space signal),
// so it measures the insert path and the signal together. Each line is the
// best of `rounds` runs.
//
//   packed_bench [rounds] [sum|max|varchar|ssrle|map]

#include <memoria/core/packed/tools/packed_struct_ptrs.hpp>
#include <memoria/core/packed/datatype_buffer/packed_datatype_buffer.hpp>
#include <memoria/core/packed/sseq/packed_ssrle_seq.hpp>
#include <memoria/core/packed/sseq/packed_allocation_map.hpp>
#include <memoria/core/datatypes/datatypes.hpp>
#include <memoria/core/strings/string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

using namespace memoria;

namespace {

int rounds = 7;
volatile uint64_t sink;

template <typename Fn>
void measure(const char* name, Fn&& fn)
{
    double best = 1e300;
    uint64_t ops = 0;
    for (int r = 0; r < rounds; r++) {
        auto t0 = std::chrono::steady_clock::now();
        ops = fn();
        auto t1 = std::chrono::steady_clock::now();
        double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
        best = std::min(best, ns / static_cast<double>(ops));
    }
    std::printf("%-44s %10llu ops %10.1f ns/op\n", name, static_cast<unsigned long long>(ops), best);
}

constexpr size_t NODE = 8192;   // bytes of a packed struct's block

// Load-time validation of a full block, where the structure has it.
template <typename T>
void measure_validate(const char* name, const T* data)
{
    if constexpr (requires { { data->validate(size_t{}) }; }) {
        const auto* alloc = data->allocatable().allocator();
        size_t slot_size = alloc->element_size(0);
        measure(name, [&] {
            const uint64_t n = 20'000;
            uint64_t ok = 0;
            for (uint64_t c = 0; c < n; c++) {
                ok += alloc->validate(alloc->block_size()).has_value() &&
                      validate_packed_slot<T>(alloc, 0).has_value();
            }
            sink = ok;
            if (ok != n) {
                std::printf("validation failed\n");
                std::exit(1);
            }
            return n;
        });
        (void)slot_size;
    }
}

// --------------------------------------------------------------- datatype buffer

template <typename Buf>
using Holder = PkdStructHolder<Buf>;

// Fills an empty buffer at random positions until prepare_insert() fails.
template <typename Buf, typename MakeValue>
size_t fill_buffer(typename Buf::SparseObject& so, std::mt19937_64& rng, MakeValue&& make)
{
    size_t n = 0;
    while (true) {
        size_t pos = so.size() ? rng() % (so.size() + 1) : 0;
        auto value = make(n);
        auto state = so.make_update_state();
        auto status = so.prepare_insert(pos, 1, state.first, [&](size_t, size_t) -> const auto& { return value; });
        if (!is_success(status)) {
            break;
        }
        so.commit_insert(pos, 1, state.first, [&](size_t, size_t) -> const auto& { return value; });
        n++;
    }
    return n;
}

void bench_bigint_sum()
{
    using Buf = PackedDataTypeBufferT<BigInt, true, 1, DTOrdering::SUM>;
    std::unique_ptr<Holder<Buf>> holder;

    measure("dtbuf<BigInt,SUM> fill 8K (prepare+commit)", [&] {
        std::mt19937_64 rng(1);
        holder = Holder<Buf>::make_empty_unique(NODE);
        auto so = holder->get_so();
        return fill_buffer<Buf>(so, rng, [](size_t n) { return int64_t(n % 100 + 1); });
    });

    auto so = holder->get_so();
    size_t size = so.size();
    int64_t total = so.sum(0, 0, size);

    measure_validate("dtbuf<BigInt,SUM> validate 8K", holder->get_ptr());

    measure("dtbuf<BigInt,SUM> find_fw_gt", [&] {
        std::mt19937_64 rng(2);
        uint64_t s = 0;
        const uint64_t n = 2'000'000;
        for (uint64_t c = 0; c < n; c++) {
            s += so.find_fw_gt(0, int64_t(rng() % total)).local_pos();
        }
        sink = s;
        return n;
    });

    measure("dtbuf<BigInt,SUM> access", [&] {
        std::mt19937_64 rng(3);
        uint64_t s = 0;
        const uint64_t n = 20'000'000;
        for (uint64_t c = 0; c < n; c++) {
            s += so.access(0, rng() % size);
        }
        sink = s;
        return n;
    });

    measure("dtbuf<BigInt,SUM> sum(0, i)", [&] {
        std::mt19937_64 rng(4);
        uint64_t s = 0;
        const uint64_t n = 2'000'000;
        for (uint64_t c = 0; c < n; c++) {
            s += so.sum(0, 0, rng() % size);
        }
        sink = s;
        return n;
    });
}

void bench_bigint_max()
{
    using Buf = PackedDataTypeBufferT<BigInt, true, 1, DTOrdering::MAX>;
    std::unique_ptr<Holder<Buf>> holder;

    // Keys in order: insert at the position the key sorts to.
    measure("dtbuf<BigInt,MAX> fill 8K sorted", [&] {
        std::mt19937_64 rng(5);
        holder = Holder<Buf>::make_empty_unique(NODE);
        auto so = holder->get_so();
        size_t n = 0;
        while (true) {
            int64_t key = int64_t(rng() % 1'000'000'000);
            size_t pos = so.find_fw_ge(0, key).local_pos();
            auto state = so.make_update_state();
            if (!is_success(so.prepare_insert(pos, 1, state.first, [&](size_t, size_t) -> const auto& { return key; }))) {
                break;
            }
            so.commit_insert(pos, 1, state.first, [&](size_t, size_t) -> const auto& { return key; });
            n++;
        }
        return n;
    });

    auto so = holder->get_so();
    measure("dtbuf<BigInt,MAX> find_fw_ge", [&] {
        std::mt19937_64 rng(6);
        uint64_t s = 0;
        const uint64_t n = 5'000'000;
        for (uint64_t c = 0; c < n; c++) {
            s += so.find_fw_ge(0, int64_t(rng() % 1'000'000'000)).local_pos();
        }
        sink = s;
        return n;
    });
}

void bench_varchar()
{
    using Buf = PackedDataTypeBufferT<Varchar, true, 1, DTOrdering::MAX>;
    std::unique_ptr<Holder<Buf>> holder;
    std::vector<std::string> keys;
    for (size_t c = 0; c < 4096; c++) {
        keys.push_back("k" + std::to_string(1'000'000 + c * 7919 % 1'000'000) + std::string(c % 11, 'x'));
    }

    measure("dtbuf<Varchar,MAX> fill 8K sorted", [&] {
        holder = Holder<Buf>::make_empty_unique(NODE);
        auto so = holder->get_so();
        size_t n = 0;
        while (n < keys.size()) {
            U8StringView key(keys[n]);
            size_t pos = so.find_fw_ge(0, key).local_pos();
            auto state = so.make_update_state();
            if (!is_success(so.prepare_insert(pos, 1, state.first, [&](size_t, size_t) -> const auto& { return key; }))) {
                break;
            }
            so.commit_insert(pos, 1, state.first, [&](size_t, size_t) -> const auto& { return key; });
            n++;
        }
        return n;
    });

    auto so = holder->get_so();
    size_t size = so.size();
    measure_validate("dtbuf<Varchar,MAX> validate 8K", holder->get_ptr());

    measure("dtbuf<Varchar,MAX> find_fw_ge", [&] {
        std::mt19937_64 rng(7);
        uint64_t s = 0;
        const uint64_t n = 2'000'000;
        for (uint64_t c = 0; c < n; c++) {
            U8StringView key(keys[rng() % size]);
            s += so.find_fw_ge(0, key).local_pos();
        }
        sink = s;
        return n;
    });

    measure("dtbuf<Varchar,MAX> access", [&] {
        std::mt19937_64 rng(8);
        uint64_t s = 0;
        const uint64_t n = 20'000'000;
        for (uint64_t c = 0; c < n; c++) {
            s += so.access(0, rng() % size).size();
        }
        sink = s;
        return n;
    });
}

// ------------------------------------------------------------------- SSRLE

void bench_ssrle()
{
    using Seq = PkdSSRLESeqT<4>;
    using RunT = typename Seq::SymbolsRunT;
    using RunTraits = typename Seq::RunTraits;
    std::unique_ptr<Holder<Seq>> holder;

    // A run of 1 to 4 symbols at a random position, until the block is full.
    measure("ssrle<4> fill 8K (prepare+commit)", [&] {
        std::mt19937_64 rng(9);
        holder = Holder<Seq>::make_empty_unique(NODE);
        auto so = holder->get_so();
        size_t n = 0;
        while (true) {
            RunT run{1, size_t(rng() % 4), size_t(rng() % 4 + 1)};
            size_t pos = so.size() ? rng() % (so.size() + 1) : 0;
            auto state = so.make_update_state();
            if (!is_success(so.prepare_insert(pos, state.first, Span<const RunT>(&run, 1)))) {
                break;
            }
            so.commit_insert(pos, state.first, Span<const RunT>(&run, 1));
            n++;
        }
        return n;
    });

    auto so = holder->get_so();
    size_t size = so.size();
    size_t ones = static_cast<size_t>(so.rank_eq(size, 1));

    measure_validate("ssrle<4> validate 8K", holder->get_ptr());

    measure("ssrle<4> access", [&] {
        std::mt19937_64 rng(10);
        uint64_t s = 0;
        const uint64_t n = 2'000'000;
        for (uint64_t c = 0; c < n; c++) {
            s += so.access(rng() % size);
        }
        sink = s;
        return n;
    });

    measure("ssrle<4> rank_eq", [&] {
        std::mt19937_64 rng(11);
        uint64_t s = 0;
        const uint64_t n = 2'000'000;
        for (uint64_t c = 0; c < n; c++) {
            s += static_cast<uint64_t>(so.rank_eq(rng() % size, 1));
        }
        sink = s;
        return n;
    });

    measure("ssrle<4> select_fw_eq", [&] {
        std::mt19937_64 rng(12);
        uint64_t s = 0;
        const uint64_t n = 2'000'000;
        for (uint64_t c = 0; c < n; c++) {
            s += static_cast<uint64_t>(so.select_fw_eq(rng() % ones, 1).idx);
        }
        sink = s;
        return n;
    });
    (void)sizeof(RunTraits);
}

// ---------------------------------------------------------- allocation map

void bench_allocation_map()
{
    using AMap = PkdAllocationMap<PkdAllocationMapTypes>;
    size_t alloc_size = PackedAllocator::block_size(NODE, 1);
    std::vector<uint64_t> memory(alloc_size / sizeof(uint64_t) + 1);
    PackedAllocator* alloc = ptr_cast<PackedAllocator>(memory.data());
    alloc->allocatable().setTopLevelAllocator();
    alloc->init(alloc_size, 1);
    typename AMap::ExtData ext_data;
    typename AMap::SparseObject so(&ext_data, alloc->template allocate_default<AMap>(0));
    so.data()->enlarge(so.data()->capacity() / AMap::ValuesPerBranch * AMap::ValuesPerBranch);
    size_t size = so.size();

    measure_validate("allocation map validate 8K", so.data());

    measure("allocation map set_bits+clear_bits", [&] {
        std::mt19937_64 rng(13);
        const uint64_t n = 200'000;
        for (uint64_t c = 0; c < n; c++) {
            size_t level = rng() % 4;
            size_t lsize = size >> level;
            size_t pos = rng() % (lsize - 8);
            so.set_bits(level, pos, 4);
            so.clear_bits(level, pos, 4);
        }
        return n;
    });

    for (size_t c = 0; c < size; c += 3) {
        so.set_bits(0, c, 1);
    }
    so.reindex(false);
    size_t zeros = so.data()->sum(0);

    measure("allocation map select_fw", [&] {
        std::mt19937_64 rng(14);
        uint64_t s = 0;
        const uint64_t n = 2'000'000;
        for (uint64_t c = 0; c < n; c++) {
            s += so.select_fw(0, rng() % zeros, 0).idx;
        }
        sink = s;
        return n;
    });

    measure("allocation map rank", [&] {
        std::mt19937_64 rng(15);
        uint64_t s = 0;
        const uint64_t n = 5'000'000;
        for (uint64_t c = 0; c < n; c++) {
            s += so.rank(rng() % size, 0);
        }
        sink = s;
        return n;
    });
}

}

int main(int argc, char** argv)
{
    if (argc > 1) {
        rounds = std::max(1, std::atoi(argv[1]));
    }
    std::string only = argc > 2 ? argv[2] : "";
    auto run = [&](const char* group, void (*fn)()) {
        if (only.empty() || only == group) {
            fn();
        }
    };

    run("sum", bench_bigint_sum);
    run("max", bench_bigint_max);
    run("varchar", bench_varchar);
    run("ssrle", bench_ssrle);
    run("map", bench_allocation_map);
}
