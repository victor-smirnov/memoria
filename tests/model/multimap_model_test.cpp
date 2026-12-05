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

// Multimap<UBigInt, UBigInt>, the BTFL container, against its model: the
// keys stream, the values stream and the structure stream of symbols.

#include "model_driver.hpp"
#include "tree_aim.hpp"

#include <memoria/api/multimap/multimap_api.hpp>

#include <catch2/catch_test_macros.hpp>

namespace memoria::tests::model {
namespace {

using MultimapT = Multimap<UBigInt, UBigInt>;
using Model = rm::MultimapModel<uint64_t, uint64_t>;

// Operations:
//   app(n, seed)          append_entries: n keys, 1 to 8 apart, with values
//   ins(pos, n, seed)     insert_entries before key number pos (prepend_entries for 0), keys in the gap
//   up(key, nvals, seed)  upsert(key, nvals values)
//   rk(key)               remove(key)
//   ra(from, to)          remove_all(from, to): the keys in [from, to)
//   rp(from, to)          remove_keys(from, to): the keys number from to to, by position
//   cyc                   commit and reopen
class MultimapHarness: public CtrHarness<MultimapT> {
    Model m;
    // The boundaries of the values stream and of the structure stream; b
    // (the base's) is the keys stream.
    Boundaries vb, sb;

public:
    MultimapHarness(Trace& t, StoreKind k, const std::string& test, int32_t block):
        CtrHarness<MultimapT>(t, k, test, 5, block)
    {
        refresh_all();
    }

    size_t size() override { return m.size(); }

    int count_arg(const std::string& kind) const override {
        return kind == "app" ? 0 : kind == "ins" ? 1 : kind == "up" ? 1 : -1;
    }

    void refresh_all()
    {
        auto shape = shape_of(trace, kind, ctr);
        b = boundaries_of(shape, 0);
        vb = boundaries_of(shape, 1);
        sb = boundaries_of(shape, 2);
        trace.expect_eq(b.size, m.size(), "the keys in the tree's shape");
        trace.expect_eq(vb.size, m.values.size(), "the values in the tree's shape");
        trace.expect_eq(sb.size, m.structure.size(), "the structure symbols in the tree's shape");
    }

    auto at_fn() {
        return [this](const auto& chunk, size_t pos) -> std::string {
            uint64_t k = chunk->current_key();
            return k == m.keys[pos] ? std::string() : "key " + std::to_string(pos) + " is " + std::to_string(k) +
                   ", the model has " + std::to_string(m.keys[pos]);
        };
    }

    auto content_fn() {
        return [this](const auto& chunk, size_t offset) -> std::string {
            auto keys = chunk->keys();
            if (offset + chunk->chunk_size() > m.size()) {
                return "the leaf at " + std::to_string(offset) + " goes past the end";
            }
            for (size_t c = 0; c < chunk->chunk_size(); c++) {
                if (keys[c] != m.keys[offset + c]) {
                    return "key " + std::to_string(offset + c) + " is " + std::to_string(keys[c]) +
                           ", the model has " + std::to_string(m.keys[offset + c]) + " (leaf of " +
                           std::to_string(chunk->chunk_size()) + " keys from " + std::to_string(offset) + ")";
                }
            }
            return {};
        };
    }

    static std::vector<uint64_t> values(Rng& data, size_t n)
    {
        std::vector<uint64_t> v(n);
        for (auto& x: v) {
            x = data(1000000000);
        }
        return v;
    }

    // The number of values for a new key: none, a few, or more than a leaf
    // holds (the leaves after it then hold values only).
    size_t values_count(Rng& rng)
    {
        uint64_t r = rng(10);
        if (r == 0) return 0;
        if (r < 7) return rng.in(1, 20);
        return rng.in(1, std::max<size_t>(40, (vb.leaves() ? vb.size / vb.leaves() : 100) * 3));
    }

    // The key number at a boundary of one of the three streams: the key
    // there, or the key whose values cross the boundary.
    size_t aimed_key_number(Rng& rng)
    {
        uint64_t r = rng(3);
        if (r == 0 || m.values.empty()) {
            return aimed_pos(rng, b);
        }
        size_t spos;
        if (r == 1) {
            size_t v = aimed_pos(rng, vb, false);
            spos = *rm::select_fw(m.structure, 0, v, 1, SeqOpType::EQ);
        }
        else {
            spos = aimed_pos(rng, sb, false);
        }
        size_t keys = rm::rank(m.structure, spos + 1, 0, SeqOpType::EQ);
        return keys ? keys - 1 : 0;
    }

    uint64_t aimed_key(Rng& rng)
    {
        if (m.size() == 0) {
            return 1000 + rng(100);
        }
        size_t k = aimed_key_number(rng);
        if (k >= m.size()) {
            return m.keys.back() + 1 + rng(3);
        }
        switch (rng(4)) {
            case 0:  return m.keys[k] ? m.keys[k] - 1 : 0;
            case 1:  return m.keys[k] + 1;
            default: return m.keys[k];
        }
    }

    Op generate(Rng& rng, Phase phase) override
    {
        uint64_t ds = rng(1 << 16);
        uint64_t r = rng(100);
        size_t entries = std::max<size_t>(4, leaf_avg() / 2);
        switch (phase) {
            case Phase::grow:
                if (r < 40) return Op("app", {rng.in(1, entries * (rng.coin(0.7) ? 2 : 10)), ds});
                if (r < 60) return Op("ins", {aimed_key_number(rng), rng.in(1, entries * 4), ds});
                if (r < 95) return Op("up", {aimed_key(rng), values_count(rng), ds});
                return Op("cyc");
            case Phase::churn:
            case Phase::tail:
                if (r < 35) return Op("up", {aimed_key(rng), values_count(rng), ds});
                if (r < 60) return Op("rk", {aimed_key(rng)});
                if (r < 70) {
                    uint64_t k1 = aimed_key(rng), k2 = aimed_key(rng);
                    return Op("ra", {std::min(k1, k2), std::max(k1, k2) + (rng.coin(0.5) ? 1 : 0)});
                }
                if (r < 80) return Op("ins", {aimed_key_number(rng), rng.in(1, rng.coin(0.6) ? 4 : entries * 2), ds});
                if (r < 95) return Op("app", {rng.in(1, rng.coin(0.6) ? 4 : entries * 2), ds});
                return Op("cyc");
            case Phase::drain:
                if (r < 55) {
                    // A range of keys that ends at boundaries.
                    if (m.size() == 0) return Op("cyc");
                    auto [from, to] = drain_range(rng);
                    uint64_t k1 = m.keys[std::min(from, m.size() - 1)];
                    uint64_t k2 = to < m.size() ? m.keys[to] : m.keys.back() + 1;
                    if (rng.coin(0.3)) {
                        return Op("rp", {std::min(from, m.size()), std::min(to, m.size())});
                    }
                    return Op("ra", {k1, k2});
                }
                if (r < 90) return Op("rk", {aimed_key(rng)});
                if (r < 95) return Op("up", {aimed_key(rng), values_count(rng), ds});
                return Op("cyc");
            case Phase::clear:
                return Op("ra", {0, m.size() ? m.keys.back() + 1 : 1});
        }
        return Op("cyc");
    }

    // Entries for a batch insert: keys and their values.
    using Entries = std::vector<std::pair<uint64_t, std::vector<uint64_t>>>;

    void insert_batch(const Entries& entries, bool append, size_t at_k)
    {
        size_t done = 0;
        auto producer = [&](auto& buf) {
            size_t batch = std::min<size_t>(entries.size() - done, 500);
            for (size_t c = 0; c < batch; c++) {
                auto& e = entries[done + c];
                buf.symbols().append_run(0, 1);
                buf.keys().append(e.first);
                if (e.second.size()) {
                    buf.symbols().append_run(1, e.second.size());
                    buf.values().append(e.second);
                }
            }
            done += batch;
            return done >= entries.size();
        };
        if (append) {
            ctr->append_entries(producer);
        }
        else if (at_k == 0) {
            ctr->prepend_entries(producer);
        }
        else {
            ctr->insert_entries(m.keys[at_k], producer);
        }
        for (size_t c = 0; c < entries.size(); c++) {
            m.insert_at(at_k + c, entries[c].first, entries[c].second);
        }
    }

    void apply(const Op& op) override
    {
        size_t size = m.size();
        std::vector<size_t> touched;
        if (op.kind == "app" || op.kind == "ins") {
            bool app = op.kind == "app";
            size_t n = op.arg(app ? 0 : 1);
            Rng data(op.arg(app ? 1 : 2));
            size_t at_k = app ? size : std::min<size_t>(op.arg(0), size);
            uint64_t lo = at_k ? m.keys[at_k - 1] : (size ? (m.keys.front() > n + 1 ? m.keys.front() - n - 1 : 0) : 1000);
            uint64_t hi = app || at_k == size ? ~uint64_t{0} : m.keys[at_k];
            Entries entries;
            uint64_t k = lo;
            for (size_t c = 0; c < n; c++) {
                k += app ? 1 + data(8) : 1;
                if (k >= hi) break;
                size_t nv = data(10) == 0 ? 0 : data(10) < 8 ? data.in(1, 20) : data.in(1, 600);
                entries.emplace_back(k, values(data, nv));
            }
            if (entries.empty()) {
                return;
            }
            insert_batch(entries, app || at_k == size, at_k);
            touched = {at_k ? at_k - 1 : 0, at_k, at_k + entries.size()};
        }
        else if (op.kind == "up") {
            uint64_t k = op.arg(0);
            Rng data(op.arg(2));
            auto vals = values(data, op.arg(1));
            std::vector<DTTViewType<UBigInt>> views(vals.begin(), vals.end());
            bool updated = ctr->upsert(k, Span<const DTTViewType<UBigInt>>(views.data(), views.size()));
            trace.expect_eq(updated, m.upsert(k, vals), "upsert's result");
            size_t p = m.find(k).pos;
            touched = {p ? p - 1 : 0, p, p + 1};
        }
        else if (op.kind == "rk") {
            uint64_t k = op.arg(0);
            bool removed = ctr->remove(k);
            trace.expect_eq(removed, m.remove(k), "remove's result");
            size_t p = m.find(k).pos;
            touched = {p ? p - 1 : 0, p};
        }
        else if (op.kind == "ra") {
            uint64_t from = op.arg(0), to = std::max(op.arg(0), op.arg(1));
            ctr->remove_all(from, to);
            size_t a = m.find(from).pos, z = m.find(to).pos;
            m.remove_keys(a, z);
            touched = {a ? a - 1 : 0, a};
        }
        else if (op.kind == "rp") {
            size_t a = std::min<size_t>(op.arg(0), m.size()), z = std::min<size_t>(std::max(op.arg(0), op.arg(1)), m.size());
            ctr->remove_keys(a, z);
            m.remove_keys(a, z);
            touched = {a ? a - 1 : 0, a};
        }
        else if (op.kind == "cyc") {
            cycle();
        }
        else {
            trace.fail("unknown operation " + op.kind);
        }

        trace.expect_eq(static_cast<size_t>(ctr->size()), m.size(), "size()");
        refresh_all();
        impl([&](const auto& impl) {
            check_local(trace, impl, m.size(), touched, [&](size_t p) { return ctr->seek_key(p); }, content_fn(), at_fn(), true);
            for (size_t p: touched) {
                if (p < m.size()) {
                    check_values(ctr->seek_key(p), p, "key " + std::to_string(p) + " after the update", false);
                }
            }
        });
    }

    // The values of key number k through its values chunk: walked chunk by
    // chunk, and positioned with next(n) and prev(n) in the window, at the
    // window's boundaries and its chunks'.
    void check_values(const auto& kk, size_t k, const std::string& w, bool skips = true)
    {
        Rng rng(mix64(k ^ m.size()));
        auto win = m.values_window(k);
        auto vv = kk->values_chunk();
        trace.expect_eq(static_cast<size_t>(vv->size()), win.size, w + "->values_chunk()->size()");

        size_t off = 0;
        size_t chunks = 0;
        std::vector<size_t> ends;
        while (!vv->is_after_end())
        {
            std::string wc = w + "->values_chunk(), chunk " + std::to_string(chunks);
            trace.expect_eq(static_cast<size_t>(vv->entry_offset()), off, wc + ": entry_offset");
            auto span = vv->values();
            trace.expect(span.size() > 0, wc + ": an empty chunk before the end");
            trace.expect(off + span.size() <= win.size, wc + ": the chunk goes past the key's values");
            for (size_t c = 0; c < span.size(); c++) {
                if (span[c] != m.values[win.offset + off + c]) {
                    trace.fail(wc + ": value " + std::to_string(off + c) + " differs");
                }
            }
            off += span.size();
            ends.push_back(off);
            chunks++;
            vv = chunks % 2 ? vv->next(span.size()) : vv->next_chunk();
        }
        trace.expect_eq(off, win.size, w + ": the values chunks hold");

        if (win.size > 0 && skips)
        {
            // To a chunk's end, its last value, the window's end and past it.
            auto v0 = kk->values_chunk();
            size_t e = ends[rng(ends.size())];
            size_t cand[] = {e - 1, e, e + 1, win.size - 1, win.size, rng(win.size + 2)};
            size_t d = cand[rng(6)];
            auto v1 = v0->next(d);
            std::string wd = w + "->values_chunk()->next(" + std::to_string(d) + ")";
            if (d >= win.size) {
                trace.expect(v1->is_after_end(), wd + ": not after the end of the key's values");
            }
            else {
                trace.expect_eq(static_cast<size_t>(v1->entry_offset()), d, wd + ": entry_offset");
                trace.expect_eq(static_cast<uint64_t>(v1->current_value()), m.values[win.offset + d],
                                wd + ": current_value");

                // To the window's start, past it, to the start of v1's chunk.
                size_t chunk_start = 0;
                for (size_t x: ends) {
                    if (x <= d) chunk_start = x;
                }
                size_t back[] = {d, d + 1, d - chunk_start, rng(d + 2)};
                size_t bk = back[rng(4)];
                auto v2 = v1->prev(bk);
                std::string we = wd + "->prev(" + std::to_string(bk) + ")";
                if (bk > d) {
                    trace.expect(v2->is_before_start(), we + ": not before the start of the key's values");
                }
                else {
                    trace.expect_eq(static_cast<size_t>(v2->entry_offset()), d - bk, we + ": entry_offset");
                    trace.expect_eq(static_cast<uint64_t>(v2->current_value()),
                                    m.values[win.offset + d - bk], we + ": current_value");
                }
            }
        }
    }

    void queries(Rng& rng, size_t n) override
    {
        size_t size = m.size();
        trace.expect_eq(static_cast<size_t>(ctr->size()), size, "size()");
        for (size_t q = 0; q < n; q++)
        {
            uint64_t k = aimed_key(rng);
            auto f = m.find(k);
            std::string w = "find_key(" + std::to_string(k) + ")";
            auto ii = ctr->find_key(k);
            if (f.pos < size) {
                check_at(trace, ii, f.pos, at_fn(), w);
                check_values(ii, f.pos, w);
            }
            else {
                check_after_end(trace, ii, size, w);
            }
            trace.expect_eq(ii->is_found(k), f.found, w + ": is_found");
            trace.expect_eq(ctr->contains(k), f.found, "contains(" + std::to_string(k) + ")");

            size_t pos = aimed_key_number(rng);
            auto jj = ctr->seek_key(pos);
            w = "seek_key(" + std::to_string(pos) + ")";
            if (pos < size) {
                check_at(trace, jj, pos, at_fn(), w);

                // values_chunk(idx) of another key of the leaf: its first or
                // last, or any.
                size_t cs = jj->chunk_size();
                size_t cand[] = {0, cs - 1, rng(cs)};
                size_t idx = cand[rng(3)];
                size_t key = pos - jj->entry_offset_in_chunk() + idx;
                auto win = m.values_window(key);
                auto vv = jj->values_chunk(idx);
                std::string wv = w + "->values_chunk(" + std::to_string(idx) + ")";
                trace.expect_eq(static_cast<size_t>(vv->size()), win.size, wv + "->size()");
                if (win.size) {
                    trace.expect_eq(static_cast<uint64_t>(vv->current_value()), m.values[win.offset],
                                    wv + ": the first value");
                }

                size_t d = aimed_fw_distance(rng, b, pos);
                check_skip(trace, jj->next(d), rm::skip_fw(size, pos, d), size, at_fn(),
                           w + "->next(" + std::to_string(d) + ")");

                d = aimed_bw_distance(rng, b, pos);
                check_skip(trace, jj->prev(d), rm::skip_bw(size, pos, d), size, at_fn(),
                           w + "->prev(" + std::to_string(d) + ")");
            }
            else {
                check_after_end(trace, jj, size, w);
            }
        }
    }

    void full() override
    {
        trace.expect(m.check().empty(), "the model is broken: " + m.check());
        check_leaves(trace, ctr->seek_key(0), m.size(), content_fn(), "leaf walk", true);
        check_tree(trace, ctr);
    }
};

void multimap_test(StoreKind kind, const std::string& test, uint64_t seed0)
{
    Plan plan;
    plan.height = kind == StoreKind::memory ? 4 : 3;
    model_test(test, seed0, plan, [=](Trace& trace) {
        return std::make_unique<MultimapHarness>(trace, kind, test, 1024);
    });
}

}

TEST_CASE("model.multimap.memory") {
    multimap_test(StoreKind::memory, "model.multimap.memory", 5001);
}

TEST_CASE("model.multimap.swmr") {
    multimap_test(StoreKind::swmr, "model.multimap.swmr", 5002);
}

TEST_CASE("model.multimap.cow") {
    multimap_test(StoreKind::cow, "model.multimap.cow", 5003);
}

TEST_CASE("model.multimap.lmdb") {
    multimap_test(StoreKind::lmdb, "model.multimap.lmdb", 5004);
}

// A removal in one leaf that left the root with one child removed the root
// from the start path, not from the stop path: ctr_remove_entries() then
// returned the stop path with the old root, and an upsert's insert at the
// iterator the removal returns hit a node that is not in its parent (PANIC
// "Child ... is not found in its parent node"). Found when upsert stopped
// searching the key again (model.multimap.memory, seed 5001, step 1472);
// ctr_check_path_in_tree() after the removal catches it at once.
TEST_CASE("model.regress.remove_stale_stop_path") {
    run_seeds("model.regress.remove_stale_stop_path", 5001, [&](Trace& trace, Rng&) {
        Plan plan;
        plan.height = 4;
        MultimapHarness h(trace, StoreKind::memory, "model.regress.remove_stale_stop_path", 1024);
        Runner r(trace, h, trace.seed(), plan);
        r.replay(parse_ops(
            "app(2,26228);ins(32,10,28393);ins(36,8,6280);app(8,35055);app(3,15825);app(5,10826);"
            "app(6,26207);ins(42,2,16861);up(1115,1,10332);app(5,15130);ins(25,4,19045);app(30,34508);"
            "up(1261,1,32381);up(1113,1,53880);up(1290,0,54969);app(3,9165);app(30,32342);ins(104,3,4902);"
            "up(1693,14,18686);up(1052,0,11573);app(14,14261);up(1965,10,54779);up(1363,1,11327);"
            "ins(47,1,1440);up(2223,82,39451);up(2373,2,56710);ins(142,3,55399);app(8,28979);app(5,1265);"
            "ins(299,2,38614);app(6,59324);ins(303,4,17305);app(39,58204);up(2630,1,5551)"));
        h.cleanup();
    });
}

// Small nodes (512 bytes) must work: a node size from set_new_block_size()
// is the leaves' size, at least the smallest nodes of the container's
// schema (ctr_node_size_limits(): a branch holds MinBranchChildren
// children, a leaf an entry of each stream).
// A 512-byte Multimap leaf has no room for a value with its symbol: an
// upsert's batch appended empty leaves until memory ran out. And an empty
// 512-byte Multimap branch does not fit its node at all: the layout
// panicked ("packed allocator is out of space"). Reduced from
// model.multimap.memory with MEMORIA_MODEL_BLOCK=512, seed 5001.
TEST_CASE("model.regress.small_nodes_multimap") {
    for (const char* ops: {
            "ins(0,7,24038);up(1001,1407,58126)",
            "app(38,34342);app(21,11694);ins(0,3,3667);up(2313,100,15855);app(7,62445);up(1463,22,33742);"
            "ins(289,8,16319);app(33,30971)"})
    {
        run_seeds("model.regress.small_nodes_multimap", 5001, [&](Trace& trace, Rng&) {
            Plan plan;
            MultimapHarness h(trace, StoreKind::memory, "model.regress.small_nodes_multimap", 512);
            Runner r(trace, h, trace.seed(), plan);
            r.replay(parse_ops(ops));
            h.cleanup();
        });
    }
}

}
