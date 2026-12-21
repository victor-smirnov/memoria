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

// Frames against chunks (docs/ctr-api-design.md, section 11, step F4): the
// reads of a multimap's leaves, by the chunks' interface as it was before
// frames (values_chunk() per key; keys() was an array of views made per
// leaf, until F4, now the leaf's column) and by frames (columns in the
// leaf's packed layout, runs derived per frame or found per key by select
// over the structure column). The numbers and what follows from them are in
// the design doc.
//
//   frames_bench [values] [rounds] [lookups] [filter]
//
// A map's lines (runs "map"): a scan of its entries, a key's value, a key's
// presence (half the keys absent).
//
// `filter`: only the lines that contain it (as "UBigInt geo1 keys").
//
// Distributions: keys Varchar of 8..64 bytes (log-normal) or UBigInt; values
// alike; runs geometric with means 1, 4, 64, and runs of 10^4. Each line is
// the best of `rounds` runs, in ns per value (scans) or per lookup.

#include <memoria/api/common/ctr_compose.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/memoria.hpp>

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace memoria;

namespace {

using P = CoreApiProfile;
using Clock = std::chrono::steady_clock;

double ns_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
}

// What a read gives the reader: every byte it would look at, folded.
template <typename T>
uint64_t touch(const T& v)
{
    if constexpr (std::integral<T>) {
        return static_cast<uint64_t>(v);
    }
    else {
        return v.size() + (v.size() ? static_cast<uint8_t>(v[v.size() - 1]) : 0u);
    }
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

// Map<BigInt, BigInt> (a map of UBigInt is not instantiated).
template <>
struct Gen<BigInt> {
    using T = int64_t;
    T operator()(std::mt19937_64& rng) { return static_cast<int64_t>(rng() >> 1); }
};

struct Runs {
    const char* name;
    double mean;        // geometric; 0: fixed runs of `fixed`
    size_t fixed;
};

template <typename DT>
using Model = std::map<typename Gen<DT>::T, std::vector<typename Gen<DT>::T>>;

template <typename DT>
Model<DT> make_model(size_t values, Runs runs, std::mt19937_64& rng)
{
    Gen<DT> gen;
    Model<DT> model;
    std::geometric_distribution<size_t> geo(runs.mean > 0 ? 1.0 / (runs.mean + 1.0) : 0.5);
    size_t total = 0;
    while (total < values) {
        auto [it, fresh] = model.try_emplace(gen(rng));
        if (!fresh) {
            continue;
        }
        const size_t n = runs.mean > 0 ? geo(rng) : runs.fixed;
        for (size_t c = 0; c < n; c++) {
            it->second.push_back(gen(rng));
        }
        total += n;
    }
    return model;
}

struct Best {
    double ns = std::numeric_limits<double>::max();
    void operator()(double v) { ns = std::min(ns, v); }
};

template <typename F>
double best_of(int rounds, double per, F&& f, uint64_t& sink)
{
    Best best;
    for (int r = 0; r < rounds; r++) {
        auto t0 = Clock::now();
        sink += f();
        best(ns_since(t0) / per);
    }
    return best.ns;
}

std::string filter;

template <typename KDT, typename VDT>
void bench(const char* kname, Runs runs, size_t values, int rounds, size_t lookups)
{
    using Name = Multimap<KDT, VDT>;
    using F = Frame<Name>;

    std::mt19937_64 rng(42);
    const auto model = make_model<KDT>(values, runs, rng);
    size_t total = 0;
    for (const auto& [k, run]: model) {
        total += run.size();
    }

    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        UID256 id(1, 1, 1, 1);
        id.set_type(UID256::Type::TYPE1);
        auto mm = ctr::build(snp, Name(), id, model);

        std::vector<typename Gen<KDT>::T> keys;
        for (const auto& [k, run]: model) {
            keys.push_back(k);
        }
        std::vector<typename Gen<KDT>::T> probes;
        for (size_t c = 0; c < lookups; c++) {
            probes.push_back(keys[rng() % keys.size()]);
        }

        uint64_t sink = 0;
        const double per_value = static_cast<double>(std::max<size_t>(total + model.size(), 1));
        const double per_key = static_cast<double>(model.size());
        const double per_lookup = static_cast<double>(lookups);

        auto line = [&](const char* op, const char* variant, auto&& measure) {
            const auto head = fmt::format("{} {} {} {}", kname, runs.name, op, variant);
            if (head.find(filter) == std::string::npos) {
                return;
            }
            const double ns = measure();
            fmt::println("{:8} {:6} {:10} {:22} {:9.2f}", kname, runs.name, op, variant, ns);
        };

        // A run read by values_chunk(): its spans, chunk by chunk.
        auto read_run_chunks = [](auto vc) {
            uint64_t s = 0;
            if (!vc || vc->is_after_end()) {
                return s;
            }
            size_t rest = static_cast<size_t>(vc->size());
            while (rest > 0 && vc) {
                auto span = vc->values().subspan(vc->entry_offset_in_chunk());
                const size_t n = std::min(rest, span.size());
                for (size_t c = 0; c < n; c++) {
                    s += touch(span[c]);
                }
                rest -= n;
                if (rest > 0) {
                    vc = vc->next_chunk();
                }
            }
            return s;
        };

        // --- A full scan: every key and every value.

        line("scan", "chunks", [&] { return best_of(rounds, per_value, [&] {
            uint64_t s = 0;
            for (auto chunk = mm->seek_key(0); chunk; chunk = chunk->next_chunk()) {
                const auto ks = chunk->keys();
                for (size_t i = 0; i < ks.size(); i++) {
                    s += touch(ks[i]);
                    s += read_run_chunks(chunk->values_chunk(i));
                }
            }
            return s;
        }, sink); });

        line("scan", "entries", [&] { return best_of(rounds, per_value, [&] {
            uint64_t s = 0;
            for (auto [k, run]: ctr::entries(mm)) {
                s += touch(k);
                for (auto v: run) {
                    s += touch(v);
                }
            }
            return s;
        }, sink); });

        line("scan", "entries/spans", [&] { return best_of(rounds, per_value, [&] {
            uint64_t s = 0;
            for (auto [k, run]: ctr::entries(mm)) {
                s += touch(k);
                for (auto col: run.spans()) {
                    for (auto v: col) {
                        s += touch(v);
                    }
                }
            }
            return s;
        }, sink); });

        line("scan", "frames", [&] { return best_of(rounds, per_value, [&] {
            uint64_t s = 0;
            for (auto chunk = mm->seek_key(0); chunk; chunk = chunk->next_chunk()) {
                const auto f = F::make(F::request_all(), [&](FrameRequest r, FrameABI& abi) {
                    chunk->export_frame(r, abi);
                });
                auto touch_col = [&](auto col) {
                    col.visit([&](const auto& c) {
                        for (auto v: c) {
                            s += touch(v);
                        }
                    });
                };
                if constexpr (requires { f.template column<"key">().visit([](const auto&) {}); }) {
                    touch_col(f.template column<"key">());
                    touch_col(f.template column<"value">());
                }
                else {
                    for (auto v: f.template column<"key">()) {
                        s += touch(v);
                    }
                    for (auto v: f.template column<"value">()) {
                        s += touch(v);
                    }
                }
                s += f.template runs<"values">().back();
            }
            return s;
        }, sink); });

        // --- Keys alone.

        line("keys", "chunks keys()", [&] { return best_of(rounds, per_key, [&] {
            uint64_t s = 0;
            for (auto chunk = mm->seek_key(0); chunk; chunk = chunk->next_chunk()) {
                for (auto k: chunk->keys()) {
                    s += touch(k);
                }
            }
            return s;
        }, sink); });

        line("keys", "ctr::chunks", [&] { return best_of(rounds, per_key, [&] {
            uint64_t s = 0;
            for (auto col: ctr::chunks(mm)) {
                for (auto k: col) {
                    s += touch(k);
                }
            }
            return s;
        }, sink); });

        // What a leaf costs, by parts: the walk alone; the export into an ABI;
        // a typed frame of it.
        line("keys", "walk", [&] { return best_of(rounds, per_key, [&] {
            uint64_t s = 0;
            for (auto chunk = mm->seek_key(0); chunk; chunk = chunk->next_chunk()) {
                s += chunk->chunk_size();
            }
            return s;
        }, sink); });

        line("keys", "walk+export", [&] { return best_of(rounds, per_key, [&] {
            uint64_t s = 0;
            for (auto chunk = mm->seek_key(0); chunk; chunk = chunk->next_chunk()) {
                std::array<StreamABI, F::Streams> streams{};
                std::array<ColumnABI, F::Columns> columns{};
                FrameABI abi{streams, columns, ColumnABI{}, nullptr};
                chunk->export_frame(F::template request<"key">(), abi);
                s += streams[0].size;
            }
            return s;
        }, sink); });

        line("keys", "walk+frame", [&] { return best_of(rounds, per_key, [&] {
            uint64_t s = 0;
            for (auto chunk = mm->seek_key(0); chunk; chunk = chunk->next_chunk()) {
                const auto f = F::make(F::template request<"key">(), [&](FrameRequest r, FrameABI& abi) {
                    chunk->export_frame(r, abi);
                });
                s += f.stream(0).size;
            }
            return s;
        }, sink); });

        line("keys", "frames<key>", [&] { return best_of(rounds, per_key, [&] {
            uint64_t s = 0;
            for (auto chunk = mm->seek_key(0); chunk; chunk = chunk->next_chunk()) {
                const auto f = F::make(F::template request<"key">(), [&](FrameRequest r, FrameABI& abi) {
                    chunk->export_frame(r, abi);
                });
                for (auto k: f.template column<"key">()) {
                    s += touch(k);
                }
            }
            return s;
        }, sink); });

        // Leaf by leaf with keys: from a leaf's last key, the next key, by a
        // ride over the keys' sizes, past the leaves of no keys.
        line("keys", "frames<key>/skip", [&] { return best_of(rounds, per_key, [&] {
            uint64_t s = 0;
            for (auto chunk = mm->seek_key(0); chunk && !chunk->is_after_end();) {
                const auto f = F::make(F::template request<"key">(), [&](FrameRequest r, FrameABI& abi) {
                    chunk->export_frame(r, abi);
                });
                const auto keys = f.template column<"key">();
                for (auto k: keys) {
                    s += touch(k);
                }
                chunk = chunk->next(keys.size() - chunk->entry_offset_in_chunk());
            }
            return s;
        }, sink); });

        // Leaf by leaf with keys: the next leaf with keys by the tree's sizes,
        // the leaves of none passed in their parents (next_chunk_with_entries).
        line("keys", "frames<key>/in", [&] { return best_of(rounds, per_key, [&] {
            uint64_t s = 0;
            for (auto chunk = mm->seek_key(0); chunk && !chunk->is_after_end(); chunk = chunk->next_chunk_with_entries()) {
                const auto f = F::make(F::template request<"key">(), [&](FrameRequest r, FrameABI& abi) {
                    chunk->export_frame(r, abi);
                });
                for (auto k: f.template column<"key">()) {
                    s += touch(k);
                }
            }
            return s;
        }, sink); });

        // --- A point read: a key's values.

        line("get", "chunks", [&] { return best_of(rounds, per_lookup, [&] {
            uint64_t s = 0;
            for (const auto& k: probes) {
                auto chunk = mm->find(k);
                s += read_run_chunks(chunk->values_chunk());
            }
            return s;
        }, sink); });

        line("get", "ctr::get", [&] { return best_of(rounds, per_lookup, [&] {
            uint64_t s = 0;
            for (const auto& k: probes) {
                for (auto v: *ctr::get(mm, k)) {
                    s += touch(v);
                }
            }
            return s;
        }, sink); });

        // The key's run found by select over the structure column; the heads
        // of the leaves after, by select of the first key.
        auto select_run = [&](const auto& chunk) {
            uint64_t s = 0;
            const size_t idx = chunk->entry_offset_in_chunk();
            auto f = F::make(F::request_all(), [&](FrameRequest r, FrameABI& abi) { chunk->export_frame(r, abi); });
            const auto st = f.structure();
            const uint64_t pos = st.select(idx, 0).value();
            const auto next = st.select(idx + 1, 0);
            const uint64_t from = st.rank(pos, 1);
            const uint64_t to = next ? st.rank(*next, 1) : f.stream(1).size;
            auto values_of = [&](const F& fr, uint64_t a, uint64_t b) {
                const auto col = fr.template column<"value">();
                for (uint64_t c = a; c < b; c++) {
                    s += touch(col[c]);
                }
            };
            values_of(f, from, to);
            if (!next) {
                for (auto ch = chunk->next_chunk(); ch; ch = ch->next_chunk()) {
                    auto g = F::make(F::request_all(), [&](FrameRequest r, FrameABI& abi) { ch->export_frame(r, abi); });
                    const auto gst = g.structure();
                    const auto first = gst.select(0, 0);
                    values_of(g, 0, first ? gst.rank(*first, 1) : g.stream(1).size);
                    if (first) {
                        break;
                    }
                }
            }
            return s;
        };

        line("get", "frames/select", [&] { return best_of(rounds, per_lookup, [&] {
            uint64_t s = 0;
            for (const auto& k: probes) {
                s += select_run(mm->find(k));
            }
            return s;
        }, sink); });

        // --- The size of a key's run.

        line("run size", "chunks", [&] { return best_of(rounds, per_lookup, [&] {
            uint64_t s = 0;
            for (const auto& k: probes) {
                s += mm->find(k)->values_chunk()->size();
            }
            return s;
        }, sink); });

        line("run size", "ctr::get", [&] { return best_of(rounds, per_lookup, [&] {
            uint64_t s = 0;
            for (const auto& k: probes) {
                s += ctr::get(mm, k)->size();
            }
            return s;
        }, sink); });

        line("run size", "frames/select", [&] { return best_of(rounds, per_lookup, [&] {
            uint64_t s = 0;
            for (const auto& k: probes) {
                auto chunk = mm->find(k);
                const size_t idx = chunk->entry_offset_in_chunk();
                auto f = F::make(F::request_all(), [&](FrameRequest r, FrameABI& abi) { chunk->export_frame(r, abi); });
                const auto st = f.structure();
                const uint64_t pos = st.select(idx, 0).value();
                const auto next = st.select(idx + 1, 0);
                const uint64_t from = st.rank(pos, 1);
                if (next) {
                    s += st.rank(*next, 1) - from;
                }
                else {
                    // The leaf's last key: its tail, one ride.
                    auto t = F::make(F::template request_tails<"values">(),
                                     [&](FrameRequest r, FrameABI& abi) { chunk->export_frame(r, abi); });
                    s += f.stream(1).size - from + t.template tail<"values">();
                }
            }
            return s;
        }, sink); });

        if (sink == 42) {
            fmt::println("");
        }
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// A map's reads: a scan of its entries (as a range of entries, and by
// frames), a point read of a key's value, and a key's presence. Keys and
// values of the same datatype, `values` entries; the lines' runs are "map".
template <typename DT>
void map_bench(const char* kname, size_t values, int rounds, size_t lookups)
{
    using Name = Map<DT, DT>;
    using F = Frame<Name>;
    using T = typename Gen<DT>::T;

    std::mt19937_64 rng(42);
    Gen<DT> gen;
    std::map<T, T> model;
    while (model.size() < values) {
        model.try_emplace(gen(rng), gen(rng));
    }

    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        UID256 id(2, 2, 2, 2);
        id.set_type(UID256::Type::TYPE1);
        auto map = ctr::build(snp, Name(), id, model);

        std::vector<T> keys;
        for (const auto& [k, v]: model) {
            keys.push_back(k);
        }
        // Present keys, and as many absent ones for contains.
        std::vector<T> probes, mixed;
        for (size_t c = 0; c < lookups; c++) {
            probes.push_back(keys[rng() % keys.size()]);
            mixed.push_back(c % 2 ? probes.back() : gen(rng));
        }

        uint64_t sink = 0;
        const double per_entry = static_cast<double>(model.size());
        const double per_lookup = static_cast<double>(lookups);

        auto line = [&](const char* op, const char* variant, auto&& measure) {
            const auto head = fmt::format("{} map {} {}", kname, op, variant);
            if (head.find(filter) == std::string::npos) {
                return;
            }
            const double ns = measure();
            fmt::println("{:8} {:6} {:10} {:22} {:9.2f}", kname, "map", op, variant, ns);
        };

        line("scan", "entries", [&] { return best_of(rounds, per_entry, [&] {
            uint64_t s = 0;
            for (auto [k, v]: ctr::entries(map)) {
                s += touch(k) + touch(v);
            }
            return s;
        }, sink); });

        line("scan", "frames", [&] { return best_of(rounds, per_entry, [&] {
            uint64_t s = 0;
            for (auto chunk = map->seek_entry(0); chunk; chunk = chunk->next_chunk()) {
                const auto f = F::make(F::request_all(), [&](FrameRequest r, FrameABI& abi) {
                    chunk->export_frame(r, abi);
                });
                auto touch_col = [&](auto col) {
                    if constexpr (requires { col.visit([](const auto&) {}); }) {
                        col.visit([&](const auto& c) {
                            for (auto v: c) {
                                s += touch(v);
                            }
                        });
                    }
                    else {
                        for (auto v: col) {
                            s += touch(v);
                        }
                    }
                };
                touch_col(f.template column<"key">());
                touch_col(f.template column<"value">());
            }
            return s;
        }, sink); });

        line("get", "ctr::get", [&] { return best_of(rounds, per_lookup, [&] {
            uint64_t s = 0;
            for (const auto& k: probes) {
                s += touch(*ctr::get(map, k));
            }
            return s;
        }, sink); });

        line("contains", "ctr::contains", [&] { return best_of(rounds, per_lookup, [&] {
            uint64_t s = 0;
            for (const auto& k: mixed) {
                s += ctr::contains(map, k);
            }
            return s;
        }, sink); });

        if (sink == 42) {
            fmt::println("");
        }
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

}

int main(int argc, char** argv)
{
    const size_t values = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1000000;
    const int rounds = argc > 2 ? std::atoi(argv[2]) : 3;
    const size_t lookups = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 100000;
    filter = argc > 4 ? argv[4] : "";

    const Runs runs[] = {{"geo1", 1, 0}, {"geo4", 4, 0}, {"geo64", 64, 0}, {"1e4", 0, 10000}};

    fmt::println("{:8} {:6} {:10} {:22} {:>9}", "keys", "runs", "op", "variant", "ns");
    // A container's lines are wanted when the filter names it or a line of it.
    auto wanted = [](const std::string& ctr) {
        return ctr.starts_with(filter) || filter.starts_with(ctr);
    };
    for (const auto& r: runs) {
        if (wanted(fmt::format("Varchar {} ", r.name))) {
            bench<Varchar, Varchar>("Varchar", r, values, rounds, lookups);
        }
    }
    for (const auto& r: runs) {
        if (wanted(fmt::format("UBigInt {} ", r.name))) {
            bench<UBigInt, UBigInt>("UBigInt", r, values, rounds, lookups);
        }
    }
    if (wanted("Varchar map ")) {
        map_bench<Varchar>("Varchar", values, rounds, lookups);
    }
    if (wanted("BigInt map ")) {
        map_bench<BigInt>("BigInt", values, rounds, lookups);
    }
}
