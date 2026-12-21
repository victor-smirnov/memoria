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

// The write side of frames (docs/ctr-api-design.md, section 11, step F5):
// containers made of entries against containers made of frames.
//
//   frames_write_bench [values] [rounds] [filter]
//
// `filter`: only the lines that contain it (as "Multimap UBigInt geo1").
//
// Lines, in ns per value (a multimap's keys and values; a map's entries; the
// maps of the library: Map<Varchar, Varchar>, Map<BigInt, BigInt>),
// the best of `rounds`:
//
//   build    range      ctr::build of a std::map, entry by entry
//   clone    entries    ctr::build of ctr::entries(c), entry by entry
//   clone    source     ctr::clone: by frames (F5) or by chunks (before)
//   merge/I  entries    ctr::build of the merge read as a range of entries
//   merge/I  source     ctr::merge: by frames (F5) or the same range (before)
//
// Merges: I, keys of the two containers interleaved (one by one); B, in
// blocks of 1000 keys.
//
// Instructions of one line alone (docs/packed-performance.md: count
// instructions, not time): under callgrind with --collect-atstart=no only
// the lines' operations are counted, the models and the inputs they read
// are not:
//
//   valgrind --tool=callgrind --collect-atstart=no \
//       frames_write_bench 100000 1 "Multimap UBigInt geo1 clone source"

#include <memoria/api/common/ctr_compose.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/memoria.hpp>

#include <fmt/format.h>

#if __has_include(<valgrind/callgrind.h>)
#include <valgrind/callgrind.h>
#define MEMORIA_BENCH_COLLECT() CALLGRIND_TOGGLE_COLLECT
#else
#define MEMORIA_BENCH_COLLECT()
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace memoria;

namespace {

using Clock = std::chrono::steady_clock;

double ns_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
}

template <typename DT>
struct Gen;

template <>
struct Gen<Varchar> {
    using T = std::string;
    std::lognormal_distribution<double> len{3.0, 0.5};    // median 20

    T operator()(std::mt19937_64& rng) {
        const size_t n = std::clamp<size_t>(static_cast<size_t>(len(rng)), 8, 64);
        std::string s(n, 'a');
        for (auto& c: s) {
            c = static_cast<char>('a' + rng() % 26);
        }
        return s;
    }
};

template <>
struct Gen<UBigInt> {
    using T = uint64_t;
    T operator()(std::mt19937_64& rng) { return rng(); }
};

template <>
struct Gen<BigInt> {
    using T = int64_t;
    T operator()(std::mt19937_64& rng) { return static_cast<int64_t>(rng()); }
};

std::string filter;
uint64_t next_id = 1;

UID256 fresh_id() {
    UID256 id(next_id++, 1, 1, 1);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

// A range over a range's begin and end: what it is read as, entry by entry,
// whatever else it is (a merge is a source too, F5).
template <typename R>
struct AsRange {
    R& r;
    auto begin() const { return r.begin(); }
    auto end() const { return r.end(); }
};

// Keys split between two models: one by one (interleaved), or in blocks.
template <typename M>
std::pair<M, M> split_model(const M& m, size_t block)
{
    M a, b;
    size_t c = 0;
    for (const auto& e: m) {
        ((c++ / block) % 2 == 0 ? a : b).insert(e);
    }
    return {std::move(a), std::move(b)};
}

template <typename Name, typename Model>
void run_lines(const std::string& head, const Model& model, double per, int rounds)
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        auto line = [&](const char* op, const char* variant, auto&& make) {
            const auto text = fmt::format("{} {} {}", head, op, variant);
            if (text.find(filter) == std::string::npos) {
                return;
            }
            double best = std::numeric_limits<double>::max();
            for (int r = 0; r < rounds; r++) {
                auto t0 = Clock::now();
                MEMORIA_BENCH_COLLECT();
                auto ctr = make();
                MEMORIA_BENCH_COLLECT();
                best = std::min(best, ns_since(t0) / per);
                ctr->drop();
            }
            fmt::println("{:28} {:8} {:8} {:9.2f}", head, op, variant, best);
        };

        auto src = ctr::build(snp, Name(), fresh_id(), model);

        line("build", "range", [&] { return ctr::build(snp, Name(), fresh_id(), model); });
        line("clone", "entries", [&] { return ctr::build(snp, Name(), fresh_id(), ctr::entries(src)); });
        line("clone", "source", [&] { return ctr::clone(snp, src, fresh_id()); });

        for (size_t block: {size_t{1}, size_t{1000}}) {
            const auto [ma, mb] = split_model(model, block);
            auto a = ctr::build(snp, Name(), fresh_id(), ma);
            auto b = ctr::build(snp, Name(), fresh_id(), mb);
            const char* op = block == 1 ? "merge/I" : "merge/B";
            line(op, "entries", [&] {
                auto m = ctr::set_union(a, b);
                return ctr::build(snp, Name(), fresh_id(), AsRange<decltype(m)>{m});
            });
            line(op, "source", [&] { return ctr::merge(snp, a, b, fresh_id()); });
            a->drop();
            b->drop();
        }
        src->drop();
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

template <typename DT>
void multimap(const char* kname, const char* rname, double mean, size_t values, int rounds)
{
    using T = typename Gen<DT>::T;
    std::mt19937_64 rng(42);
    Gen<DT> gen;
    std::map<T, std::vector<T>> model;
    std::geometric_distribution<size_t> geo(1.0 / (mean + 1.0));
    size_t total = 0;
    while (total < values) {
        auto [it, fresh] = model.try_emplace(gen(rng));
        if (!fresh) {
            continue;
        }
        const size_t n = geo(rng);
        for (size_t c = 0; c < n; c++) {
            it->second.push_back(gen(rng));
        }
        total += n;
    }
    run_lines<Multimap<DT, DT>>(fmt::format("Multimap {} {}", kname, rname), model,
                                static_cast<double>(total + model.size()), rounds);
}

template <typename DT>
void map(const char* kname, size_t values, int rounds)
{
    using T = typename Gen<DT>::T;
    std::mt19937_64 rng(42);
    Gen<DT> gen;
    std::map<T, T> model;
    while (model.size() < values) {
        model.try_emplace(gen(rng), gen(rng));
    }
    run_lines<Map<DT, DT>>(fmt::format("Map {}", kname), model, static_cast<double>(model.size()), rounds);
}

}

int main(int argc, char** argv)
{
    const size_t values = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1000000;
    const int rounds = argc > 2 ? std::atoi(argv[2]) : 3;
    filter = argc > 3 ? argv[3] : "";

    // A container's lines are wanted when the filter names it or a line of it.
    auto wanted = [](const std::string& ctr) {
        return ctr.starts_with(filter) || filter.starts_with(ctr);
    };

    fmt::println("{:28} {:8} {:8} {:>9}", "container", "op", "variant", "ns");
    if (wanted("Map Varchar")) {
        map<Varchar>("Varchar", values, rounds);
    }
    if (wanted("Map BigInt")) {
        map<BigInt>("BigInt", values, rounds);
    }
    for (auto [rname, mean]: {std::pair{"geo1", 1.0}, std::pair{"geo64", 64.0}}) {
        if (wanted(fmt::format("Multimap Varchar {}", rname))) {
            multimap<Varchar>("Varchar", rname, mean, values, rounds);
        }
        if (wanted(fmt::format("Multimap UBigInt {}", rname))) {
            multimap<UBigInt>("UBigInt", rname, mean, values, rounds);
        }
    }
}
