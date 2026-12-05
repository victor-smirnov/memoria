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
//   packed_bench [rounds] [sum|max|varchar|ssrle|map|batch]
//
// "batch" (docs/packed-performance.md, step P1) is L0's path: inserts of
// batches from the input buffer (*_io_substream; SSRLE runs) at the end and
// in the middle, `chunk` elements at a time, until the block is full;
// removes, split + merge, a full read. The structs are a multimap's: values
// unordered (UBigInt, Varchar), keys indexed MAX (UBigInt), the structure
// SSRLE<2> with runs of values geometric with means 1 and 64.

#include <memoria/core/packed/tools/packed_struct_ptrs.hpp>
#include <memoria/core/packed/datatype_buffer/packed_datatype_buffer.hpp>
#include <memoria/core/packed/sseq/packed_ssrle_seq.hpp>
#include <memoria/core/packed/sseq/packed_allocation_map.hpp>
#include <memoria/api/common/ctr_batch_input.hpp>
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
    if (ops == 0) {
        // Nothing done: a batch larger than the block.
        std::printf("%-44s %10s\n", name, "n/a");
        return;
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

    measure_validate("allocation map validate 8K", so.data().raw());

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


// ------------------------------------------------------------------ batches

// L0's batch insert: `chunk` elements of the input buffer at a time, at the
// end or in the middle, until prepare says the block is full.
template <typename Buf, typename DT>
void bench_io_fill(const std::string& name, const BatchDTBuffer<DT>& input)
{
    for (size_t chunk: {size_t{1}, size_t{16}, size_t{256}}) {
        for (bool middle: {false, true}) {
            const auto label = name + " io " + (middle ? "mid" : "end") + " x" + std::to_string(chunk);
            measure(label.c_str(), [&] {
                auto holder = Holder<Buf>::make_empty_unique(NODE);
                auto so = holder->get_so();
                size_t start = 0;
                while (start + chunk <= input.size()) {
                    const size_t at = middle ? so.size() / 2 : so.size();
                    auto state = so.make_update_state();
                    if (!is_success(so.prepare_insert_io_substream(at, input, start, chunk, state.first))) {
                        break;
                    }
                    so.commit_insert_io_substream(at, input, start, chunk, state.first);
                    start += chunk;
                }
                return start;
            });
        }
    }
}

// A full block: filled at the end by chunks of 256, halved when one does
// not fit.
template <typename Buf, typename DT>
std::unique_ptr<Holder<Buf>> full_block(const BatchDTBuffer<DT>& input)
{
    auto holder = Holder<Buf>::make_empty_unique(NODE);
    auto so = holder->get_so();
    size_t start = 0;
    size_t chunk = 256;
    while (start < input.size() && chunk > 0) {
        const size_t n = std::min<size_t>(chunk, input.size() - start);
        auto state = so.make_update_state();
        if (!is_success(so.prepare_insert_io_substream(so.size(), input, start, n, state.first))) {
            chunk /= 2;
            continue;
        }
        so.commit_insert_io_substream(so.size(), input, start, n, state.first);
        start += n;
    }
    return holder;
}

template <typename Buf, typename DT>
void bench_dtbuf_rest(const std::string& name, const BatchDTBuffer<DT>& input)
{
    // A full read, element by element: what a scan of a column costs.
    {
        auto holder = full_block<Buf>(input);
        auto so = holder->get_so();
        const size_t size = so.size();
        measure((name + " read all").c_str(), [&] {
            uint64_t s = 0;
            for (int r = 0; r < 100; r++) {
                for (size_t c = 0; c < size; c++) {
                    if constexpr (requires { so.access(0, c).size(); }) {
                        s += so.access(0, c).size();
                    }
                    else {
                        s += static_cast<uint64_t>(so.access(0, c));
                    }
                }
            }
            sink = s;
            return 100 * size;
        });
    }

    // Removes of 16 from the middle, until empty.
    measure((name + " remove mid x16").c_str(), [&] {
        auto holder = full_block<Buf>(input);
        auto so = holder->get_so();
        const size_t size = so.size();
        while (so.size() > 0) {
            const size_t n = std::min<size_t>(16, so.size());
            const size_t at = (so.size() - n) / 2;
            auto state = so.make_update_state();
            if (!is_success(so.prepare_remove(at, at + n, state.first))) {
                std::printf("remove refused\n");
                std::exit(1);
            }
            so.commit_remove(at, at + n, state.first);
        }
        return size;
    });

    // Split at the middle into an empty block, then merge back (the
    // right part into the left), per element moved.
    {
        auto left = full_block<Buf>(input);
        const size_t size = left->get_so().size();
        measure((name + " split+merge").c_str(), [&] {
            const uint64_t n = 2000;
            for (uint64_t c = 0; c < n; c++) {
                auto right = Holder<Buf>::make_empty_unique(NODE);
                auto ls = left->get_so();
                auto rs = right->get_so();
                ls.split_to(rs, size / 2);
                auto state = ls.make_update_state();
                if (!is_success(rs.prepare_merge_with(ls, state.first))) {
                    std::printf("merge refused\n");
                    std::exit(1);
                }
                rs.commit_merge_with(ls, state.first);
            }
            return n * (size - size / 2);
        });
    }
}

// SSRLE<2>, a multimap's structure: a key (0), then its run of values (1).
void bench_ssrle_batch(const char* name, double mean)
{
    using Seq = PkdSSRLESeqT<2>;
    using RunT = typename Seq::SymbolsRunT;

    std::mt19937_64 rng(21);
    std::geometric_distribution<size_t> geo(1.0 / (mean + 1.0));
    std::vector<RunT> runs;
    while (runs.size() < 16384) {
        runs.push_back(RunT{1, 0, 1});
        const size_t n = geo(rng);
        if (n > 0) {
            runs.push_back(RunT{1, 1, n});
        }
    }

    for (size_t chunk: {size_t{1}, size_t{16}, size_t{256}}) {
        for (bool middle: {false, true}) {
            const auto label = std::string(name) + " io " + (middle ? "mid" : "end") + " x" + std::to_string(chunk);
            measure(label.c_str(), [&] {
                auto holder = Holder<Seq>::make_empty_unique(NODE);
                auto so = holder->get_so();
                size_t start = 0;
                while (start + chunk <= runs.size()) {
                    const size_t at = middle ? so.size() / 2 : so.size();
                    auto state = so.make_update_state();
                    Span<const RunT> part(runs.data() + start, chunk);
                    if (!is_success(so.prepare_insert(at, state.first, part))) {
                        break;
                    }
                    so.commit_insert(at, state.first, part);
                    start += chunk;
                }
                // Per symbol.
                return static_cast<uint64_t>(so.size());
            });
        }
    }

    auto holder = Holder<Seq>::make_empty_unique(NODE);
    {
        auto so = holder->get_so();
        size_t start = 0;
        while (start < runs.size()) {
            const size_t n = std::min<size_t>(256, runs.size() - start);
            auto state = so.make_update_state();
            Span<const RunT> part(runs.data() + start, n);
            if (!is_success(so.prepare_insert(so.size(), state.first, part))) {
                break;
            }
            so.commit_insert(so.size(), state.first, part);
            start += n;
        }
    }
    auto so = holder->get_so();
    const size_t size = so.size();

    measure((std::string(name) + " decode all").c_str(), [&] {
        uint64_t s = 0;
        for (int r = 0; r < 100; r++) {
            s += so.iterator().as_vector().size();
        }
        sink = s;
        return 100 * size;
    });

    measure((std::string(name) + " rank_eq").c_str(), [&] {
        std::mt19937_64 rng(22);
        uint64_t s = 0;
        const uint64_t n = 2'000'000;
        for (uint64_t c = 0; c < n; c++) {
            s += static_cast<uint64_t>(so.rank_eq(rng() % size, 0));
        }
        sink = s;
        return n;
    });
}

void bench_batch()
{
    std::mt19937_64 rng(20);

    BatchDTBuffer<UBigInt> values;
    for (size_t c = 0; c < 8192; c++) {
        values.append(rng());
    }
    BatchDTBuffer<UBigInt> keys;
    for (size_t c = 0; c < 8192; c++) {
        keys.append(uint64_t(c) * 1000 + rng() % 1000);
    }
    std::vector<std::string> strings;
    for (size_t c = 0; c < 8192; c++) {
        strings.push_back(std::string(8 + rng() % 40, char('a' + c % 26)));
    }
    BatchDTBuffer<Varchar> vstrings;
    for (const auto& str: strings) {
        vstrings.append(U8StringView(str));
    }

    using UValues = PackedDataTypeBufferT<UBigInt, false, 1, DTOrdering::UNORDERED>;
    using UKeys = PackedDataTypeBufferT<UBigInt, true, 1, DTOrdering::MAX>;
    using VValues = PackedDataTypeBufferT<Varchar, false, 1, DTOrdering::UNORDERED>;

    bench_io_fill<UValues>("dtbuf<UBigInt,unord>", values);
    bench_dtbuf_rest<UValues>("dtbuf<UBigInt,unord>", values);
    bench_io_fill<UKeys>("dtbuf<UBigInt,MAX>", keys);
    bench_dtbuf_rest<UKeys>("dtbuf<UBigInt,MAX>", keys);
    bench_io_fill<VValues>("dtbuf<Varchar,unord>", vstrings);
    bench_dtbuf_rest<VValues>("dtbuf<Varchar,unord>", vstrings);

    bench_ssrle_batch("ssrle<2> geo1", 1.0);
    bench_ssrle_batch("ssrle<2> geo64", 64.0);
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
    run("batch", bench_batch);
}
