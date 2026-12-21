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

// Set<Varchar> against a sorted stream of strings, Vector<UTinyInt> against a
// stream of bytes.

#include "model_driver.hpp"
#include "tree_aim.hpp"

#include <memoria/api/set/set_api.hpp>
#include <memoria/api/vector/vector_api.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdio>

namespace memoria::tests::model {
namespace {

using SetT = Set<Varchar>;
using VectorT = Vector<UTinyInt>;

// Keys sort as their numbers do.
std::string set_key(uint64_t n)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "k%012llu", static_cast<unsigned long long>(n));
    return buf;
}

uint64_t key_number(const std::string& k) {
    return std::stoull(k.substr(1));
}

template <typename View>
std::string to_string(const View& view)
{
    std::string_view sv = view;
    return std::string(sv);
}

// Operations:
//   app(n, seed)     append n keys, 1 to 8 apart
//   up(key)          upsert of key number `key`
//   rk(key)          remove(key)
//   rm(from, to)     the collection's remove(from, to)
//   cyc              commit and reopen
class SetHarness: public CtrHarness<SetT> {
    std::vector<std::string> m;

public:
    SetHarness(Trace& t, StoreKind k, const std::string& test, int32_t block):
        CtrHarness<SetT>(t, k, test, 2, block)
    {
        refresh(0);
    }

    size_t size() override { return m.size(); }

    int count_arg(const std::string& kind) const override {
        return kind == "app" ? 0 : -1;
    }

    auto at_fn() {
        return [this](const auto& chunk, size_t pos) -> std::string {
            std::string k = to_string(chunk->current_key());
            return k == m[pos] ? std::string() : "key " + std::to_string(pos) + " is " + k + ", the model has " + m[pos];
        };
    }

    auto content_fn() {
        return [this](const auto& chunk, size_t offset) -> std::string {
            auto keys = chunk->keys();
            if (offset + chunk->chunk_size() > m.size()) {
                return "the leaf at " + std::to_string(offset) + " goes past the end";
            }
            for (size_t c = 0; c < chunk->chunk_size(); c++) {
                if (to_string(keys[c]) != m[offset + c]) {
                    return "key " + std::to_string(offset + c) + " differs";
                }
            }
            return {};
        };
    }

    uint64_t aimed_key(Rng& rng)
    {
        if (m.empty()) {
            return rng(100);
        }
        size_t pos = aimed_pos(rng, b);
        if (pos >= m.size()) {
            return key_number(m.back()) + 1 + rng(3);
        }
        uint64_t k = key_number(m[pos]);
        switch (rng(4)) {
            case 0:  return k ? k - 1 : 0;
            case 1:  return k + 1;
            default: return k;
        }
    }

    Op generate(Rng& rng, Phase phase) override
    {
        uint64_t ds = rng(1 << 16);
        uint64_t r = rng(100);
        switch (phase) {
            case Phase::grow:
                if (r < 50) return Op("app", {grow_batch(rng), ds});
                if (r < 92) return Op("up", {aimed_key(rng)});
                if (r < 96) return Op("rk", {aimed_key(rng)});
                return Op("cyc");
            case Phase::churn:
            case Phase::tail:
                if (r < 30) return Op("up", {aimed_key(rng)});
                if (r < 58) return Op("rk", {aimed_key(rng)});
                if (r < 74) {
                    auto [from, to] = aimed_range(rng, 50);
                    return Op("rm", {from, to});
                }
                if (r < 94) return Op("app", {small_batch(rng), ds});
                return Op("cyc");
            case Phase::drain:
                if (r < 65) {
                    auto [from, to] = drain_range(rng);
                    return Op("rm", {from, to});
                }
                if (r < 92) return Op("rk", {aimed_key(rng)});
                if (r < 96) return Op("up", {aimed_key(rng)});
                return Op("cyc");
            case Phase::clear:
                return Op("rm", {0, m.size()});
        }
        return Op("cyc");
    }

    void apply(const Op& op) override
    {
        size_t size = m.size();
        std::vector<size_t> touched;
        if (op.kind == "app") {
            size_t n = op.arg(0);
            Rng data(op.arg(1));
            uint64_t k = m.empty() ? 0 : key_number(m.back());
            std::vector<std::string> ks;
            for (size_t c = 0; c < n; c++) {
                k += 1 + data(8);
                ks.push_back(set_key(k));
            }
            size_t done = 0;
            ctr->append([&](auto& buf) {
                size_t batch = std::min<size_t>(n - done, 1000);
                for (size_t c = 0; c < batch; c++) {
                    buf.append(U8StringView(std::string_view(ks[done + c])));
                }
                done += batch;
                return done >= n;
            });
            m.insert(m.end(), ks.begin(), ks.end());
            touched = {size ? size - 1 : 0, size, m.size() - 1};
        }
        else if (op.kind == "up" || op.kind == "rk") {
            std::string k = set_key(op.arg(0));
            auto f = rm::find_ge(m, k);
            if (op.kind == "up") {
                bool was = ctr->upsert(U8StringView(std::string_view(k)));
                trace.expect_eq(was, f.found, "upsert's result");
                if (!f.found) {
                    m.insert(m.begin() + static_cast<ptrdiff_t>(f.pos), k);
                }
            }
            else {
                bool was = ctr->remove(U8StringView(std::string_view(k)));
                trace.expect_eq(was, f.found, "remove's result");
                if (f.found) {
                    m.erase(m.begin() + static_cast<ptrdiff_t>(f.pos));
                }
            }
            touched = {f.pos ? f.pos - 1 : 0, f.pos, f.pos + 1};
        }
        else if (op.kind == "rm") {
            size_t from = std::min<size_t>(op.arg(0), size);
            size_t to = std::min<size_t>(std::max<size_t>(op.arg(1), from), size);
            // Set::remove(key) hides the collection's remove(from, to).
            static_cast<ICtrApi<Collection<Varchar>, Profile>&>(*ctr).remove(from, to);
            m.erase(m.begin() + static_cast<ptrdiff_t>(from), m.begin() + static_cast<ptrdiff_t>(to));
            touched = {from ? from - 1 : 0, from};
        }
        else if (op.kind == "cyc") {
            cycle();
        }
        else {
            trace.fail("unknown operation " + op.kind);
        }

        trace.expect_eq(static_cast<size_t>(ctr->size()), m.size(), "size()");
        refresh(m.size());
        impl([&](const auto& impl) {
            check_local(trace, impl, m.size(), touched, [&](size_t p) { return ctr->seek_entry(p); }, content_fn(), at_fn());
        });
    }

    void queries(Rng& rng, size_t n) override
    {
        size_t size = m.size();
        trace.expect_eq(static_cast<size_t>(ctr->size()), size, "size()");
        for (size_t q = 0; q < n; q++)
        {
            std::string k = set_key(aimed_key(rng));
            U8StringView kv{std::string_view(k)};
            auto f = rm::find_ge(m, k);
            auto ii = ctr->find(kv);
            std::string w = "find(" + k + ")";
            if (f.pos < size) {
                check_at(trace, ii, f.pos, at_fn(), w);
            }
            else {
                check_after_end(trace, ii, size, w);
            }
            trace.expect_eq(ii->is_found(kv), f.found, w + ": is_found");
            trace.expect_eq(ctr->contains(kv), f.found, "contains(" + k + ")");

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

            // read_to: the keys [start, start + len), to a boundary mostly.
            size_t start = aimed_pos(rng, b);
            size_t len = aimed_len(rng, b, start, 300);
            BatchDTBuffer<Varchar> buf;
            ctr->read_to(buf, start, len);
            size_t expected = std::min(len, size - std::min(start, size));
            w = "read_to(" + std::to_string(start) + ", " + std::to_string(len) + ")";
            trace.expect_eq(static_cast<size_t>(buf.size()), expected, w + ": size");
            for (size_t c = 0; c < expected; c++) {
                if (to_string(buf.get(c)) != m[start + c]) {
                    trace.fail(w + ": key " + std::to_string(start + c) + " differs");
                }
            }
        }
    }

    void full() override
    {
        check_leaves(trace, ctr->first_entry(), m.size(), content_fn(), "leaf walk");
        check_tree(trace, ctr);
    }
};

// Operations:
//   ins(pos, n, seed)   insert n random bytes at pos
//   app(n, seed)        append n random bytes
//   rm(from, to)        remove(from, to)
//   set(pos, v)         set(pos, v)
//   cyc                 commit and reopen
class VectorHarness: public CtrHarness<VectorT> {
    std::vector<uint8_t> m;

public:
    VectorHarness(Trace& t, StoreKind k, const std::string& test, int32_t block):
        CtrHarness<VectorT>(t, k, test, 3, block)
    {
        refresh(0);
    }

    size_t size() override { return m.size(); }

    int count_arg(const std::string& kind) const override {
        return kind == "app" ? 0 : kind == "ins" ? 1 : -1;
    }

    auto at_fn() {
        return [this](const auto& chunk, size_t pos) -> std::string {
            uint8_t v = chunk->current_key();
            return v == m[pos] ? std::string() : "element " + std::to_string(pos) + " is " + std::to_string(v) +
                   ", the model has " + std::to_string(m[pos]);
        };
    }

    auto content_fn() {
        return [this](const auto& chunk, size_t offset) -> std::string {
            auto keys = chunk->keys();
            if (offset + chunk->chunk_size() > m.size()) {
                return "the leaf at " + std::to_string(offset) + " goes past the end";
            }
            for (size_t c = 0; c < chunk->chunk_size(); c++) {
                if (keys[c] != m[offset + c]) {
                    return "element " + std::to_string(offset + c) + " differs";
                }
            }
            return {};
        };
    }

    static std::vector<uint8_t> bytes(uint64_t seed, size_t n)
    {
        Rng data(seed);
        std::vector<uint8_t> v(n);
        for (auto& x: v) {
            x = static_cast<uint8_t>(data(256));
        }
        return v;
    }

    Op generate(Rng& rng, Phase phase) override
    {
        uint64_t ds = rng(1 << 16);
        uint64_t r = rng(100);
        switch (phase) {
            case Phase::grow:
                if (r < 40) return Op("app", {grow_batch(rng), ds});
                if (r < 85) return Op("ins", {aimed_pos(rng, b), grow_batch(rng), ds});
                if (r < 92) {
                    auto [from, to] = aimed_range(rng, 30);
                    return Op("rm", {from, to});
                }
                return Op("cyc");
            case Phase::churn:
            case Phase::tail:
                if (r < 30) return Op("ins", {aimed_pos(rng, b), small_batch(rng), ds});
                if (r < 55) {
                    auto [from, to] = aimed_range(rng, 30);
                    return Op("rm", {from, to});
                }
                if (r < 75) return Op("set", {aimed_pos(rng, b, false), rng(256)});
                if (r < 94) return Op("app", {small_batch(rng), ds});
                return Op("cyc");
            case Phase::drain:
                if (r < 80) {
                    auto [from, to] = drain_range(rng);
                    return Op("rm", {from, to});
                }
                if (r < 90) return Op("set", {aimed_pos(rng, b, false), rng(256)});
                if (r < 95) return Op("ins", {aimed_pos(rng, b), rng.in(1, 20), ds});
                return Op("cyc");
            case Phase::clear:
                return Op("rm", {0, m.size()});
        }
        return Op("cyc");
    }

    void apply(const Op& op) override
    {
        size_t size = m.size();
        std::vector<size_t> touched;
        if (op.kind == "ins" || op.kind == "app") {
            bool app = op.kind == "app";
            size_t at = app ? size : std::min<size_t>(op.arg(0), size);
            auto v = bytes(op.arg(app ? 1 : 2), op.arg(app ? 0 : 1));
            std::vector<DTTViewType<UTinyInt>> views(v.begin(), v.end());
            if (app) {
                ctr->append(Span<const DTTViewType<UTinyInt>>(views.data(), views.size()));
            }
            else {
                ctr->insert(at, Span<const DTTViewType<UTinyInt>>(views.data(), views.size()));
            }
            m.insert(m.begin() + static_cast<ptrdiff_t>(at), v.begin(), v.end());
            touched = {at ? at - 1 : 0, at, at + v.size()};
        }
        else if (op.kind == "rm") {
            size_t from = std::min<size_t>(op.arg(0), size);
            size_t to = std::min<size_t>(std::max<size_t>(op.arg(1), from), size);
            ctr->remove(from, to);
            m.erase(m.begin() + static_cast<ptrdiff_t>(from), m.begin() + static_cast<ptrdiff_t>(to));
            touched = {from ? from - 1 : 0, from};
        }
        else if (op.kind == "set") {
            if (size == 0) {
                return;
            }
            size_t pos = std::min<size_t>(op.arg(0), size - 1);
            uint8_t v = static_cast<uint8_t>(op.arg(1));
            ctr->set(pos, v);
            m[pos] = v;
            touched = {pos};
        }
        else if (op.kind == "cyc") {
            cycle();
        }
        else {
            trace.fail("unknown operation " + op.kind);
        }

        trace.expect_eq(static_cast<size_t>(ctr->size()), m.size(), "size()");
        refresh(m.size());
        impl([&](const auto& impl) {
            check_local(trace, impl, m.size(), touched, [&](size_t p) { return ctr->seek_entry(p); }, content_fn(), at_fn());
        });
    }

    void queries(Rng& rng, size_t n) override
    {
        size_t size = m.size();
        trace.expect_eq(static_cast<size_t>(ctr->size()), size, "size()");
        for (size_t q = 0; q < n; q++)
        {
            size_t pos = aimed_pos(rng, b);
            auto jj = ctr->seek_entry(pos);
            std::string w = "seek_entry(" + std::to_string(pos) + ")";
            if (pos < size) {
                check_at(trace, jj, pos, at_fn(), w);
                trace.expect_eq(static_cast<size_t>(ctr->get(pos)), static_cast<size_t>(m[pos]),
                                "get(" + std::to_string(pos) + ")");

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

            // read_to: the elements [start, start + len), to a boundary or
            // across leaves.
            size_t start = aimed_pos(rng, b);
            size_t len = aimed_len(rng, b, start, rng.coin(0.8) ? 300 : 5000);
            BatchDTBuffer<UTinyInt> buf;
            ctr->read_to(buf, start, len);
            size_t expected = std::min(len, size - std::min(start, size));
            w = "read_to(" + std::to_string(start) + ", " + std::to_string(len) + ")";
            trace.expect_eq(static_cast<size_t>(buf.size()), expected, w + ": size");
            for (size_t c = 0; c < expected; c++) {
                if (buf.get(c) != m[start + c]) {
                    trace.fail(w + ": element " + std::to_string(start + c) + " differs");
                }
            }
        }
    }

    void full() override
    {
        check_leaves(trace, ctr->first_entry(), m.size(), content_fn(), "leaf walk");
        check_tree(trace, ctr);
    }
};

void set_test(StoreKind kind, const std::string& test, uint64_t seed0)
{
    Plan plan;
    plan.height = 3;
    model_test(test, seed0, plan, [=](Trace& trace) {
        return std::make_unique<SetHarness>(trace, kind, test, 1024);
    });
}

void vector_test(StoreKind kind, const std::string& test, uint64_t seed0)
{
    Plan plan;
    plan.height = 3;
    model_test(test, seed0, plan, [=](Trace& trace) {
        return std::make_unique<VectorHarness>(trace, kind, test, 1024);
    });
}

}

TEST_CASE("model.set.memory") {
    set_test(StoreKind::memory, "model.set.memory", 2001);
}

TEST_CASE("model.set.swmr") {
    set_test(StoreKind::swmr, "model.set.swmr", 2002);
}

TEST_CASE("model.set.cow") {
    set_test(StoreKind::cow, "model.set.cow", 2003);
}

TEST_CASE("model.set.lmdb") {
    set_test(StoreKind::lmdb, "model.set.lmdb", 2004);
}

TEST_CASE("model.vector.memory") {
    vector_test(StoreKind::memory, "model.vector.memory", 3001);
}

TEST_CASE("model.vector.swmr") {
    vector_test(StoreKind::swmr, "model.vector.swmr", 3002);
}

TEST_CASE("model.vector.cow") {
    vector_test(StoreKind::cow, "model.vector.cow", 3003);
}

TEST_CASE("model.vector.lmdb") {
    vector_test(StoreKind::lmdb, "model.vector.lmdb", 3004);
}

}
