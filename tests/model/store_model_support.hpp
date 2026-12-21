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

#pragma once

// What the stores' model tests share: a snapshot's content as a few Maps by
// container number, the changes writers make, and the comparison of a
// snapshot with a content.

#include "model_support.hpp"

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>

#include <functional>
#include <map>
#include <set>
#include <string>

namespace memoria::tests::model {

using MapT = Map<BigInt, BigInt>;
using ROSnapshotPtr = SharedPtr<ISWMRStoreReadOnlySnapshot<Profile>>;
using WSnapshotPtr = SharedPtr<ISWMRStoreWritableSnapshot<Profile>>;

using Entries = std::map<int64_t, int64_t>;
using Content = std::map<uint64_t, Entries>;   // container number -> entries

constexpr uint64_t MaxCtrs = 6;
constexpr uint64_t CtrNumbers = 32;

// The container operations of a writer: a write transaction's context is
// them itself; a writer pointer (the internal handle) is cast.
template <typename Snp>
decltype(auto) find_ops(Snp& snp)
{
    if constexpr (requires { snp.is_aborted(); }) {
        return (snp);
    }
    else {
        return memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(snp);
    }
}

template <typename Snp>
decltype(auto) create_ops(Snp& snp)
{
    if constexpr (requires { snp.is_aborted(); }) {
        return (snp);
    }
    else {
        return memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<Profile>>(snp);
    }
}

template <typename Snp>
CtrPtr<MapT> find_map(Trace& trace, Snp& snp, uint64_t n)
{
    auto&& ro = find_ops(snp);
    auto ctr = memoria::find<MapT>(ro, ctr_id(n));
    trace.expect(static_cast<bool>(ctr), "container " + std::to_string(n) + " is not found in the writer");
    return ctr;
}

inline uint64_t free_number(Rng& rng, const Content& cur)
{
    for (int c = 0; c < 100; c++) {
        uint64_t n = rng(CtrNumbers);
        if (!cur.count(n)) return n;
    }
    for (uint64_t n = 0; n < CtrNumbers; n++) {
        if (!cur.count(n)) return n;
    }
    return CtrNumbers;
}

inline uint64_t some_number(Rng& rng, const Content& cur)
{
    auto ii = cur.begin();
    std::advance(ii, static_cast<ptrdiff_t>(rng(cur.size())));
    return ii->first;
}

// One change of a writable snapshot, the same in `cur`: create or drop a
// Map, append a run after its last key, upsert or remove keys, remove a
// range. `begin` names the step.
template <typename Snp>
void map_operation(Trace& trace, Rng& rng, Snp& snp, Content& cur,
                      const std::function<void (const std::string&)>& begin)
{
    uint64_t r = rng(100);
    if (cur.empty() || (r < 8 && cur.size() < MaxCtrs)) {
        uint64_t n = free_number(rng, cur);
        begin("create map " + std::to_string(n));
        auto&& ops = create_ops(snp);
        auto ctr = memoria::create(ops, MapT(), ctr_id(n));
        (void)ctr;
        cur[n] = {};
        return;
    }

    uint64_t n = some_number(rng, cur);
    Entries& m = cur[n];

    if (r < 12) {
        begin("drop map " + std::to_string(n));
        trace.expect(snp->drop_ctr(ctr_id(n)), "drop_ctr() returns false");
        cur.erase(n);
    }
    else if (r < 40) {
        // A run after the last key: trees of a few levels.
        int64_t k = m.empty() ? 1000 : m.rbegin()->first;
        size_t len = rng.coin(0.2) ? rng.in(2000, 20000) : rng.in(1, 500);
        begin("append " + std::to_string(len) + " to map " + std::to_string(n));
        std::vector<std::pair<int64_t, int64_t>> kv;
        for (size_t c = 0; c < len; c++) {
            k += 1 + static_cast<int64_t>(rng(4));
            kv.emplace_back(k, static_cast<int64_t>(rng(1000000)));
        }
        auto ctr = find_map(trace, snp, n);
        ctr->append([&, done = size_t{0}](auto& buf) mutable {
            size_t batch = std::min<size_t>(kv.size() - done, 1000);
            for (size_t c = 0; c < batch; c++) {
                buf.keys().append(kv[done + c].first);
                buf.values().append(kv[done + c].second);
            }
            done += batch;
            return done >= kv.size();
        });
        for (auto& [kk, vv]: kv) m[kk] = vv;
    }
    else if (r < 70) {
        size_t len = rng.in(1, 50);
        begin("upsert " + std::to_string(len) + " keys in map " + std::to_string(n));
        auto ctr = find_map(trace, snp, n);
        int64_t hi = m.empty() ? 2000 : m.rbegin()->first + 100;
        for (size_t c = 0; c < len; c++) {
            int64_t k = static_cast<int64_t>(rng(static_cast<uint64_t>(hi)));
            int64_t v = static_cast<int64_t>(rng(1000000));
            bool updated = ctr->upsert_key(k, v);
            trace.expect_eq(updated, m.count(k) > 0, "upsert_key(" + std::to_string(k) + ")'s result");
            m[k] = v;
        }
    }
    else if (r < 85) {
        size_t len = rng.in(1, 50);
        begin("remove " + std::to_string(len) + " keys from map " + std::to_string(n));
        auto ctr = find_map(trace, snp, n);
        for (size_t c = 0; c < len && !m.empty(); c++) {
            int64_t k;
            if (rng.coin(0.7)) {
                auto ii = m.begin();
                std::advance(ii, static_cast<ptrdiff_t>(rng(m.size())));
                k = ii->first;
            }
            else {
                k = static_cast<int64_t>(rng(static_cast<uint64_t>(m.rbegin()->first + 10)));
            }
            bool removed = ctr->remove_key(k);
            trace.expect_eq(removed, m.erase(k) > 0, "remove_key(" + std::to_string(k) + ")'s result");
        }
    }
    else {
        size_t size = m.size();
        size_t from = size ? rng(size) : 0;
        size_t to = std::min(size, from + (rng.coin(0.2) ? rng.in(1, size + 1) : rng.in(1, 300)));
        begin("remove [" + std::to_string(from) + ", " + std::to_string(to) + ") of map " + std::to_string(n));
        auto ctr = find_map(trace, snp, n);
        ctr->remove(from, to);
        auto a = m.begin();
        std::advance(a, static_cast<ptrdiff_t>(from));
        auto b = a;
        std::advance(b, static_cast<ptrdiff_t>(to - from));
        m.erase(a, b);
    }
}

// The first difference of the snapshot from `content`; empty if none.
// Touches nothing of the model: reader threads call it.
// Of a read-only snapshot, or of a writable one (its changes so far).
template <typename SnpPtr>
std::string snapshot_differences(const SnpPtr& snp, const Content& content, const std::string& what)
{
    std::set<uint64_t> names;
    for (const auto& name: snp->container_names()) {
        for (uint64_t n = 0; n < CtrNumbers; n++) {
            if (name == ctr_id(n)) names.insert(n);
        }
    }
    std::set<uint64_t> expected;
    for (auto& [n, m]: content) expected.insert(n);
    if (names != expected) {
        std::string s = what + ": the snapshot has maps";
        for (auto n: names) s += " " + std::to_string(n);
        s += ", the model";
        for (auto n: expected) s += " " + std::to_string(n);
        return s;
    }

    auto ro = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(snp);
    for (auto& [n, m]: content)
    {
        std::string w = what + ", map " + std::to_string(n);
        auto ctr = memoria::find<MapT>(ro, ctr_id(n));
        if (!ctr) return w + ": not found";
        if (static_cast<size_t>(ctr->size()) != m.size()) {
            return w + ": size() is " + std::to_string(ctr->size()) + ", the model has " + std::to_string(m.size());
        }

        auto ii = m.begin();
        size_t offset = 0;
        auto chunk = ctr->first_entry();
        while (is_valid_chunk(chunk))
        {
            auto keys = chunk->keys();
            auto values = chunk->values();
            for (size_t c = 0; c < chunk->chunk_size(); c++, ++ii, ++offset) {
                if (ii == m.end()) return w + ": more entries than the model's " + std::to_string(m.size());
                int64_t k = keys[c];
                int64_t v = values[c];
                if (k != ii->first || v != ii->second) {
                    return w + ": entry " + std::to_string(offset) + " is (" + std::to_string(k) + ", " +
                           std::to_string(v) + "), the model has (" + std::to_string(ii->first) + ", " +
                           std::to_string(ii->second) + ")";
                }
            }
            chunk = chunk->next_chunk();
        }
        if (ii != m.end()) {
            return w + ": " + std::to_string(offset) + " entries, the model has " + std::to_string(m.size());
        }
    }
    return {};
}

}
