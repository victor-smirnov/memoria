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

// Map<BigInt, BigInt> against its model: a sorted stream of keys and the
// stream of their values.

#include "model_driver.hpp"
#include "tree_aim.hpp"

#include <memoria/api/map/map_api.hpp>

#include <catch2/catch_test_macros.hpp>

namespace memoria::tests::model {
namespace {

using MapT = Map<BigInt, BigInt>;

// Keys start here, so that prepends stay positive.
constexpr int64_t KeyBase = 1 << 20;

struct MapModel {
    std::vector<int64_t> keys;
    std::vector<int64_t> values;

    bool upsert(int64_t k, int64_t v)
    {
        auto f = rm::find_ge(keys, k);
        if (f.found) {
            values[f.pos] = v;
        }
        else {
            keys.insert(keys.begin() + static_cast<ptrdiff_t>(f.pos), k);
            values.insert(values.begin() + static_cast<ptrdiff_t>(f.pos), v);
        }
        return f.found;
    }

    bool remove(int64_t k)
    {
        auto f = rm::find_ge(keys, k);
        if (f.found) {
            keys.erase(keys.begin() + static_cast<ptrdiff_t>(f.pos));
            values.erase(values.begin() + static_cast<ptrdiff_t>(f.pos));
        }
        return f.found;
    }
};

// Operations:
//   app(n, seed)        append n entries, keys 1 to 8 apart
//   ins(pos, n, seed)   up to n entries in the key gap before entry pos (prepend for 0)
//   up(key, value)      upsert_key
//   rk(key)             remove_key
//   rm(from, to)        remove(from, to)
//   cyc                 commit and reopen
class MapHarness: public CtrHarness<MapT> {
    MapModel m;

public:
    MapHarness(Trace& t, StoreKind k, const std::string& test, int32_t block):
        CtrHarness<MapT>(t, k, test, 1, block)
    {
        refresh(0);
    }

    size_t size() override { return m.keys.size(); }

    int count_arg(const std::string& kind) const override {
        return kind == "app" ? 0 : kind == "ins" ? 1 : -1;
    }

    std::string at(const auto& chunk, size_t pos)
    {
        int64_t k = chunk->current_key();
        int64_t v = chunk->current_value();
        if (k != m.keys[pos] || v != m.values[pos]) {
            return "entry " + std::to_string(pos) + " is (" + std::to_string(k) + ", " + std::to_string(v) +
                   "), the model has (" + std::to_string(m.keys[pos]) + ", " + std::to_string(m.values[pos]) + ")";
        }
        return {};
    }

    std::string content(const auto& chunk, size_t offset)
    {
        auto keys = chunk->keys();
        auto values = chunk->values();
        if (offset + chunk->chunk_size() > m.keys.size()) {
            return "the leaf of " + std::to_string(chunk->chunk_size()) + " entries at " + std::to_string(offset) +
                   " goes past the end";
        }
        for (size_t c = 0; c < chunk->chunk_size(); c++) {
            if (keys[c] != m.keys[offset + c] || values[c] != m.values[offset + c]) {
                return "entry " + std::to_string(offset + c) + " differs";
            }
        }
        return {};
    }

    auto at_fn() { return [this](const auto& c, size_t p) { return at(c, p); }; }
    auto content_fn() { return [this](const auto& c, size_t o) { return content(c, o); }; }

    // A key at a boundary: the key of an aimed position, or next to it.
    int64_t aimed_key(Rng& rng)
    {
        size_t size = m.keys.size();
        if (size == 0) {
            return KeyBase + static_cast<int64_t>(rng(100));
        }
        size_t pos = aimed_pos(rng, b);
        if (pos >= size) {
            return m.keys.back() + 1 + static_cast<int64_t>(rng(3));
        }
        switch (rng(4)) {
            case 0:  return m.keys[pos] - 1;
            case 1:  return m.keys[pos] + 1;
            default: return m.keys[pos];
        }
    }

    Op generate(Rng& rng, Phase phase) override
    {
        size_t size = m.keys.size();
        uint64_t ds = rng(1 << 16);
        uint64_t r = rng(100);
        switch (phase) {
            case Phase::grow:
                if (r < 35) return Op("app", {grow_batch(rng), ds});
                if (r < 65) return Op("ins", {aimed_pos(rng, b), grow_batch(rng), ds});
                if (r < 90) return Op("up", {static_cast<uint64_t>(aimed_key(rng)), rng(1000000)});
                if (r < 95) return Op("rk", {static_cast<uint64_t>(aimed_key(rng))});
                return Op("cyc");
            case Phase::churn:
            case Phase::tail:
                if (r < 22) return Op("up", {static_cast<uint64_t>(aimed_key(rng)), rng(1000000)});
                if (r < 44) return Op("rk", {static_cast<uint64_t>(aimed_key(rng))});
                if (r < 60) {
                    auto [from, to] = aimed_range(rng, 60);
                    return Op("rm", {from, to});
                }
                if (r < 78) return Op("ins", {aimed_pos(rng, b), small_batch(rng), ds});
                if (r < 90) return Op("app", {small_batch(rng), ds});
                if (r < 94) return Op("ins", {0, small_batch(rng), ds});
                return Op("cyc");
            case Phase::drain:
                if (r < 65) {
                    auto [from, to] = drain_range(rng);
                    return Op("rm", {from, to});
                }
                if (r < 90) return Op("rk", {static_cast<uint64_t>(aimed_key(rng))});
                if (r < 95) return Op("up", {static_cast<uint64_t>(aimed_key(rng)), rng(1000000)});
                return Op("cyc");
            case Phase::clear:
                return Op("rm", {0, size});
        }
        return Op("cyc");
    }

    // The chunk an insert returns is after the inserted entries: its
    // position, its leaf's size and its entry are the leaf's after the
    // insert (docs/btfl-rides-design.md, "Item 4: done").
    template <typename Impl>
    void check_inserted(const Impl& impl, const auto& chunk, size_t pos, const std::string& w)
    {
        trace.expect(static_cast<bool>(chunk), w + ": no chunk");
        trace.expect_eq(chunk->chunk_size(), chunk->keys().size(), w + ": chunk_size() is the leaf's size");
        if (pos < m.keys.size()) {
            check_at(trace, chunk, pos, at_fn(), w);
        }
        else {
            check_after_end(trace, chunk, m.keys.size(), w);
        }
        check_chunk_state(trace, impl, chunk, w);
    }

    void apply(const Op& op) override
    {
        size_t size = m.keys.size();
        std::vector<size_t> touched;

        if (op.kind == "app" || op.kind == "ins") {
            bool app = op.kind == "app";
            size_t n = op.arg(app ? 0 : 1);
            Rng data(op.arg(app ? 1 : 2));
            size_t at_pos = app ? size : std::min<size_t>(op.arg(0), size);

            int64_t lo, hi;
            if (app) {
                lo = m.keys.empty() ? KeyBase : m.keys.back();
                hi = std::numeric_limits<int64_t>::max();
            }
            else {
                lo = at_pos ? m.keys[at_pos - 1] : (m.keys.empty() ? KeyBase : m.keys.front()) - static_cast<int64_t>(n) - 1;
                hi = at_pos < size ? m.keys[at_pos] : lo + static_cast<int64_t>(n) + 1;
            }
            std::vector<int64_t> ks, vs;
            int64_t k = lo;
            for (size_t c = 0; c < n; c++) {
                k += app ? 1 + static_cast<int64_t>(data(8)) : 1;
                if (k >= hi) break;
                ks.push_back(k);
                vs.push_back(static_cast<int64_t>(data(1000000)));
            }
            if (ks.empty()) {
                return;
            }
            auto prod = [&, done = size_t{0}](auto& buf) mutable {
                size_t batch = std::min<size_t>(ks.size() - done, 1000);
                for (size_t c = 0; c < batch; c++) {
                    buf.keys().append(ks[done + c]);
                    buf.values().append(vs[done + c]);
                }
                done += batch;
                return done >= ks.size();
            };
            auto ch = app ? ctr->append(prod) : at_pos == 0 ? ctr->prepend(prod) : ctr->insert(lo + 1, prod);
            m.keys.insert(m.keys.begin() + static_cast<ptrdiff_t>(at_pos), ks.begin(), ks.end());
            m.values.insert(m.values.begin() + static_cast<ptrdiff_t>(at_pos), vs.begin(), vs.end());
            impl([&](const auto& impl) {
                check_inserted(impl, ch, at_pos + ks.size(),
                               app ? "the chunk append() returns" : at_pos ? "the chunk insert() returns" : "the chunk prepend() returns");
            });
            touched = {at_pos ? at_pos - 1 : 0, at_pos, at_pos + ks.size()};
        }
        else if (op.kind == "up") {
            int64_t k = static_cast<int64_t>(op.arg(0));
            int64_t v = static_cast<int64_t>(op.arg(1));
            bool updated = ctr->upsert_key(k, v);
            trace.expect_eq(updated, m.upsert(k, v), "upsert_key's result");
            size_t p = rm::find_ge(m.keys, k).pos;
            touched = {p ? p - 1 : 0, p, p + 1};
        }
        else if (op.kind == "rk") {
            int64_t k = static_cast<int64_t>(op.arg(0));
            bool removed = ctr->remove_key(k);
            trace.expect_eq(removed, m.remove(k), "remove_key's result");
            size_t p = rm::find_ge(m.keys, k).pos;
            touched = {p ? p - 1 : 0, p};
        }
        else if (op.kind == "rm") {
            size_t from = std::min<size_t>(op.arg(0), size);
            size_t to = std::min<size_t>(std::max<size_t>(op.arg(1), from), size);
            ctr->remove(from, to);
            m.keys.erase(m.keys.begin() + static_cast<ptrdiff_t>(from), m.keys.begin() + static_cast<ptrdiff_t>(to));
            m.values.erase(m.values.begin() + static_cast<ptrdiff_t>(from), m.values.begin() + static_cast<ptrdiff_t>(to));
            touched = {from ? from - 1 : 0, from};
        }
        else if (op.kind == "cyc") {
            cycle();
        }
        else {
            trace.fail("unknown operation " + op.kind);
        }

        trace.expect_eq(static_cast<size_t>(ctr->size()), m.keys.size(), "size()");
        refresh(m.keys.size());
        impl([&](const auto& impl) {
            check_local(trace, impl, m.keys.size(), touched, [&](size_t p) { return ctr->seek_entry(p); }, content_fn(), at_fn());
        });
    }

    void queries(Rng& rng, size_t n) override
    {
        size_t size = m.keys.size();
        trace.expect_eq(static_cast<size_t>(ctr->size()), size, "size()");
        for (size_t q = 0; q < n; q++)
        {
            int64_t k = aimed_key(rng);
            auto f = rm::find_ge(m.keys, k);
            auto ii = ctr->find(k);
            std::string w = "find(" + std::to_string(k) + ")";
            if (f.pos < size) {
                check_at(trace, ii, f.pos, at_fn(), w);
            }
            else {
                check_after_end(trace, ii, size, w);
            }
            trace.expect_eq(ii->is_found(k), f.found, w + ": is_found");

            size_t pos = aimed_pos(rng, b);
            auto jj = ctr->seek_entry(pos);
            w = "seek_entry(" + std::to_string(pos) + ")";
            if (pos < size) {
                check_at(trace, jj, pos, at_fn(), w);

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
        check_leaves(trace, ctr->first_entry(), m.keys.size(), content_fn(), "leaf walk");
        check_tree(trace, ctr);
    }

};

void map_test(StoreKind kind, const std::string& test, uint64_t seed0)
{
    Plan plan;
    plan.height = 3;
    int32_t block = 1024;
    model_test(test, seed0, plan, [=](Trace& trace) {
        return std::make_unique<MapHarness>(trace, kind, test, block);
    });
}

}

TEST_CASE("model.map.memory") {
    map_test(StoreKind::memory, "model.map.memory", 1001);
}

TEST_CASE("model.map.swmr") {
    map_test(StoreKind::swmr, "model.map.swmr", 1002);
}

TEST_CASE("model.map.cow") {
    map_test(StoreKind::cow, "model.map.cow", 1003);
}

TEST_CASE("model.map.lmdb") {
    map_test(StoreKind::lmdb, "model.map.lmdb", 1004);
}

// Small nodes (512 bytes) must work: a node size from set_new_block_size()
// is the leaves' size, at least the smallest nodes of the container's
// schema (ctr_node_size_limits(): a branch holds MinBranchChildren
// children, a leaf an entry of each stream).
// A 512-byte Map branch held one or two children: a split of a branch of
// one child made an empty node, and the insert after it panicked ("Can't
// insert node ... into the right path"). Reduced from model.map.memory with
// MEMORIA_MODEL_BLOCK=512, seed 1001.
TEST_CASE("model.regress.small_nodes_map") {
    run_seeds("model.regress.small_nodes_map", 1001, [&](Trace& trace, Rng&) {
        Plan plan;
        MapHarness h(trace, StoreKind::memory, "model.regress.small_nodes_map", 512);
        Runner r(trace, h, trace.seed(), plan);
        r.replay(parse_ops(
            "ins(0,5,16925);app(145,4636);app(310,30411);up(1050278,631149);app(234,47087);"
            "ins(547,3,13961);ins(634,3,49857);app(23,44742);app(25,13877);app(17,11589);"
            "ins(781,174,6720);app(12,11565);up(1051396,851540);app(22,62328);app(20,32267);"
            "ins(611,4,59362);app(59,50098);ins(1013,10,51539);up(1052679,178418);app(18,55482);"
            "app(109,14562);ins(1095,12,33688);app(11,13533);up(1049005,452783);ins(693,6,19605);"
            "app(9,29302);up(1052613,327640);app(12,11167);ins(482,4,56338);up(1051223,802924);"
            "up(1051808,550335);ins(262,3,8958);up(1051418,81536);app(4,20710);app(20,50070);app(2,1510);"
            "ins(165,4,30833);up(1052103,619406);up(1050902,623068);ins(522,2,58249);ins(1192,4,39980);"
            "app(9,11364);ins(676,4,44880);app(13,13198);ins(1163,7,58646);up(1051250,874955);"
            "ins(549,9,12907);app(6,47790);app(15,15173);ins(622,6,42797);up(1052237,685138);"
            "up(1051669,284665);ins(755,6,26189);up(1052226,125926);ins(774,3,6401);app(64,14556);"
            "app(104,20947);ins(1521,1,42519);ins(1455,1,929);ins(0,11,26032);rm(1486,1493);rm(81,510);"
            "rm(821,827);ins(326,6,17961);ins(1095,1,25027)"));
        h.cleanup();
    });
}

}
