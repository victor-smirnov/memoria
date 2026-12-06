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

// Batches as Writ documents against Q2's words (docs/sql-engine-design.md, 5.3
// and 5.4): the same tuples (i64 a, i64 b, a variable-size s) in Q2's `Store`
// (rows of words, symbols interned for the program), in row batches and in
// column batches.
//
//   batch_bench [n] [op]
//
// Ops, each a noinline function `op_<name>` for callgrind's --toggle-collect:
// build (n tuples in; a sealed batch out, or a Store filled), scan (the sum of
// b), probe (a join B.b = A.a with A.s = B.s, the index built included), merge
// (B into A), compact (`compactify` of a sealed batch). Without `op`, every
// line: the best of 5 runs, in ns per tuple.

#include <memoria/ee/batch.hpp>
#include <memoria/ee/store.hpp>
#include <memoria/ee/values.hpp>

#include <fmt/format.h>

#include <chrono>
#include <cstdlib>
#include <functional>
#include <random>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::ee;

namespace {

struct Tuple {
    int64_t a, b;
    uint32_t s;   // into the pool
};

struct Data {
    std::vector<std::string> pool;
    std::vector<Tuple> A, B;
};

Data make_data(size_t n)
{
    std::mt19937_64 rng(42);
    Data d;
    const size_t p = std::max<size_t>(n / 50, 16);
    for (size_t i = 0; i < p; i++) {
        std::string s(8 + rng() % 17, 'a');
        for (auto& c: s) {
            c = char('a' + rng() % 26);
        }
        d.pool.push_back(std::move(s));
    }
    const int64_t range = int64_t(std::max<size_t>(n / 4, 4));
    for (auto* v: {&d.A, &d.B}) {
        for (size_t i = 0; i < n; i++) {
            v->push_back(Tuple{int64_t(rng() % range), int64_t(rng() % range), uint32_t(rng() % p)});
        }
    }
    return d;
}

const BatchLayout layout({Phys::i64, Phys::i64, Phys::var});

struct StoreSide {
    SymbolTable syms;
    Store store{3};
};

[[gnu::noinline]] void op_build_store(const Data& d, const std::vector<Tuple>& ts, StoreSide& out)
{
    for (const auto& t: ts) {
        const Word w[3] = {from_i64(t.a), from_i64(t.b), out.syms.intern(d.pool[t.s])};
        out.store.insert(w);
    }
}

[[gnu::noinline]] Batch op_build_batch(const Data& d, const std::vector<Tuple>& ts, Format fmt)
{
    BatchBuilder bb(layout, fmt);
    for (const auto& t: ts) {
        const uint64_t c[3] = {uint64_t(t.a), uint64_t(t.b), bb.intern(d.pool[t.s])};
        bb.append(c);
    }
    auto r = bb.seal();
    if (!r) {
        std::abort();
    }
    return std::move(*r);
}

[[gnu::noinline]] Batch op_build_rows(const Data& d, const std::vector<Tuple>& ts) { return op_build_batch(d, ts, Format::rows); }
[[gnu::noinline]] Batch op_build_columns(const Data& d, const std::vector<Tuple>& ts) { return op_build_batch(d, ts, Format::columns); }

[[gnu::noinline]] int64_t op_scan_store(const Store& s)
{
    int64_t sum = 0;
    for (size_t i = 0; i < s.size(); i++) {
        sum += as_i64(s.row(i)[1]);
    }
    return sum;
}

[[gnu::noinline]] int64_t op_scan_rows(const Batch& b)
{
    int64_t sum = 0;
    for (size_t i = 0; i < b.size(); i++) {
        sum += int64_t(b.row_ptr(i)[1]);
    }
    return sum;
}

[[gnu::noinline]] int64_t op_scan_columns(const Batch& b)
{
    int64_t sum = 0;
    const uint64_t* c = b.column(1);
    for (size_t i = 0; i < b.size(); i++) {
        sum += int64_t(c[i]);
    }
    return sum;
}

// Store's index is built on the first lookup: a fresh copy each run.
[[gnu::noinline]] int64_t op_probe_store(const Store& a, const Store& b)
{
    int64_t sum = 0;
    for (size_t j = 0; j < b.size(); j++) {
        const auto t = b.row(j);
        const Word key[1] = {t[1]};
        if (auto* rows = a.candidates(1, key)) {
            for (auto r: *rows) {
                const auto x = a.row(r);
                if (x[0] == t[1] && x[2] == t[2]) {
                    sum += as_i64(x[1]);
                }
            }
        }
    }
    return sum;
}

template <Format F>
int64_t probe(const Batch& a, const Batch& b)
{
    ColumnIndex ix(a, 0);
    int64_t sum = 0;
    for (size_t j = 0; j < b.size(); j++) {
        uint64_t key, s;
        if constexpr (F == Format::rows) {
            const uint64_t* t = b.row_ptr(j);
            key = t[1];
            s = t[2];
        }
        else {
            key = b.column(1)[j];
            s = b.column(2)[j];
        }
        ix.lookup(ColumnIndex::hash_slot(Phys::i64, key), [&](uint32_t r) {
            if constexpr (F == Format::rows) {
                const uint64_t* x = a.row_ptr(r);
                if (x[0] == key && Batch::var_equal(a, x[2], b, s)) {
                    sum += int64_t(x[1]);
                }
            }
            else {
                if (a.column(0)[r] == key && Batch::var_equal(a, a.column(2)[r], b, s)) {
                    sum += int64_t(a.column(1)[r]);
                }
            }
        });
    }
    return sum;
}

[[gnu::noinline]] int64_t op_probe_rows(const Batch& a, const Batch& b) { return probe<Format::rows>(a, b); }
[[gnu::noinline]] int64_t op_probe_columns(const Batch& a, const Batch& b) { return probe<Format::columns>(a, b); }

// Q2's merge: a round's new tuples inserted into the full relation.
[[gnu::noinline]] void op_merge_store(Store& full, const Store& fresh)
{
    for (size_t i = 0; i < fresh.size(); i++) {
        full.insert(fresh.row(i));
    }
}

[[gnu::noinline]] Batch op_merge_batch(const Batch& a, const Batch& b)
{
    auto r = merge(a, b);
    if (!r) {
        std::abort();
    }
    return std::move(*r);
}

[[gnu::noinline]] Batch op_compact(const Batch& a)
{
    auto r = a.compacted();
    if (!r) {
        std::abort();
    }
    return std::move(*r);
}

using Clock = std::chrono::steady_clock;

double best_ns(int runs, const std::function<void()>& prepare, const std::function<void()>& fn)
{
    double best = 1e300;
    for (int i = 0; i < runs; i++) {
        prepare();
        const auto t0 = Clock::now();
        fn();
        best = std::min(best, std::chrono::duration<double, std::nano>(Clock::now() - t0).count());
    }
    return best;
}

}

int main(int argc, char** argv)
{
    const size_t n = argc > 1 ? size_t(std::atoll(argv[1])) : 100000;
    const std::string op = argc > 2 ? argv[2] : "";
    const Data d = make_data(n);

    StoreSide sa, sb;
    op_build_store(d, d.A, sa);
    op_build_store(d, d.B, sb);
    // B's symbols are the program's: one table for both sides.
    StoreSide sb2;
    for (const auto& t: d.B) {
        const Word w[3] = {from_i64(t.a), from_i64(t.b), sa.syms.intern(d.pool[t.s])};
        sb2.store.insert(w);
    }
    Batch ra = op_build_rows(d, d.A), rb = op_build_rows(d, d.B);
    Batch ca = op_build_columns(d, d.A), cb = op_build_columns(d, d.B);
    volatile int64_t sink = 0;

    if (!op.empty()) {
        // One op, for callgrind --toggle-collect=op_<name>.
        if (op == "build_store") { StoreSide s; op_build_store(d, d.A, s); }
        else if (op == "build_rows") { sink = int64_t(op_build_rows(d, d.A).size()); }
        else if (op == "build_columns") { sink = int64_t(op_build_columns(d, d.A).size()); }
        else if (op == "scan_store") { sink = op_scan_store(sa.store); }
        else if (op == "scan_rows") { sink = op_scan_rows(ra); }
        else if (op == "scan_columns") { sink = op_scan_columns(ca); }
        else if (op == "probe_store") { Store a = sa.store; sink = op_probe_store(a, sb2.store); }
        else if (op == "probe_rows") { sink = op_probe_rows(ra, rb); }
        else if (op == "probe_columns") { sink = op_probe_columns(ca, cb); }
        else if (op == "merge_store") { Store a = sa.store; op_merge_store(a, sb2.store); sink = int64_t(a.size()); }
        else if (op == "merge_rows") { sink = int64_t(op_merge_batch(ra, rb).size()); }
        else if (op == "merge_columns") { sink = int64_t(op_merge_batch(ca, cb).size()); }
        else if (op == "compact_rows") { sink = int64_t(op_compact(ra).size()); }
        else if (op == "compact_columns") { sink = int64_t(op_compact(ca).size()); }
        else { fmt::print(stderr, "unknown op {}\n", op); return 2; }
        fmt::print("{} {} var-equal {} by-hash {}\n", op, int64_t(sink), var_stats.equal_calls, var_stats.decided_by_hash);
        return 0;
    }

    const double per = double(n);
    fmt::print("n {}, distinct strings {}; tuples after consolidation: A {}, B {}\n", n, d.pool.size(), ra.size(), rb.size());
    fmt::print("bytes: store words {} ; row batch {} ; column batch {}\n", sa.store.size() * 24, ra.bytes(), ca.bytes());
    auto line = [&](const char* name, double ns) { fmt::print("{:<16} {:8.1f} ns/tuple\n", name, ns / per); };
    line("build store", best_ns(5, [] {}, [&] { StoreSide s; op_build_store(d, d.A, s); }));
    line("build rows", best_ns(5, [] {}, [&] { sink = int64_t(op_build_rows(d, d.A).size()); }));
    line("build columns", best_ns(5, [] {}, [&] { sink = int64_t(op_build_columns(d, d.A).size()); }));
    line("scan store", best_ns(5, [] {}, [&] { sink = op_scan_store(sa.store); }));
    line("scan rows", best_ns(5, [] {}, [&] { sink = op_scan_rows(ra); }));
    line("scan columns", best_ns(5, [] {}, [&] { sink = op_scan_columns(ca); }));
    Store copy{3};
    line("probe store", best_ns(5, [&] { copy = sa.store; }, [&] { sink = op_probe_store(copy, sb2.store); }));
    var_stats = {};
    line("probe rows", best_ns(5, [] {}, [&] { sink = op_probe_rows(ra, rb); }));
    line("probe columns", best_ns(5, [] {}, [&] { sink = op_probe_columns(ca, cb); }));
    line("merge store", best_ns(5, [&] { copy = sa.store; }, [&] { op_merge_store(copy, sb2.store); }));
    line("merge rows", best_ns(5, [] {}, [&] { sink = int64_t(op_merge_batch(ra, rb).size()); }));
    line("merge columns", best_ns(5, [] {}, [&] { sink = int64_t(op_merge_batch(ca, cb).size()); }));
    line("compact rows", best_ns(5, [] {}, [&] { sink = int64_t(op_compact(ra).size()); }));
    line("compact columns", best_ns(5, [] {}, [&] { sink = int64_t(op_compact(ca).size()); }));
    fmt::print("var equality across batches: {} calls, {} decided by the hash\n", var_stats.equal_calls, var_stats.decided_by_hash);
    return 0;
}
