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

// Merges as batch sources (docs/ctr-api-design.md, section 11, F5.4). A
// merge is a range of entries and a batch source; the law: for every mode
// (union, intersection, difference) and policy (keep_left, keep_right,
// combine), the container built from the source, the source read as a range,
// and std::set_* over the model are the same entries. The shapes that the
// batch path copies by frames: keys interleaved one by one, blocks of one
// side longer than a leaf (the galloping search), a multimap's runs across
// leaves on either side, a side empty.

#include <memoria/api/common/ctr_compose.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <map>
#include <random>
#include <ranges>
#include <string>
#include <vector>

using namespace memoria;
namespace rng = std::ranges;
namespace vw = std::views;

namespace {

using P = CoreApiProfile;
using CtrID = ApiProfileCtrID<P>;

uint64_t next_id = 1;

CtrID fresh_id() {
    const uint64_t n = next_id++;
    UID256 id(n, 7, 7, 7);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

std::string skey(int c) { return fmt::format("k{:07}", c); }

enum class Mode { union_, intersection, difference };

const char* name(Mode m) {
    return m == Mode::union_ ? "union" : m == Mode::intersection ? "intersection" : "difference";
}

// The model of a merge of two std::maps (a map's or a multimap's model).
template <typename M, typename Combine>
M model_merge(const M& a, const M& b, Mode mode, int policy, Combine&& combine)
{
    M out;
    for (const auto& [k, v]: a) {
        auto it = b.find(k);
        if (it == b.end()) {
            if (mode != Mode::intersection) {
                out.emplace(k, v);
            }
        }
        else if (mode != Mode::difference) {
            out.emplace(k, policy == 0 ? v : policy == 1 ? it->second : combine(v, it->second));
        }
    }
    if (mode == Mode::union_) {
        for (const auto& [k, v]: b) {
            out.try_emplace(k, v);
        }
    }
    return out;
}

// Keys of both sides: one by one, in blocks of `block`, and a long block of
// one side (`gap` keys of a alone) in the middle.
std::pair<std::vector<int>, std::vector<int>> key_sets(std::mt19937_64& rng, int keys, int block)
{
    std::vector<int> ka, kb;
    std::uniform_int_distribution<int> pick(0, 9);
    for (int c = 0; c < keys; c++) {
        const bool long_a = c > keys / 3 && c < keys / 3 + 5000;
        const int side = long_a ? 0 : (c / block) % 2;
        const int p = pick(rng);
        if (p < 2) {            // both
            ka.push_back(c);
            kb.push_back(c);
        }
        else if (side == 0) {
            ka.push_back(c);
        }
        else {
            kb.push_back(c);
        }
    }
    return {ka, kb};
}

template <typename CtrPtr>
auto entries_of(const CtrPtr& c) {
    return ctr::entries(c) | rng::to<std::vector>();
}

template <typename A, typename B, typename Policy>
auto merged(Mode mode, const A& a, const B& b, Policy policy)
{
    if constexpr (std::same_as<Policy, ctr::keep_left_t>) {
        return mode == Mode::union_ ? ctr::set_union(a, b, policy)
             : mode == Mode::intersection ? ctr::set_intersection(a, b, policy)
             : ctr::set_difference(a, b);
    }
    else {
        // set_difference has no policy: its entries are of a alone.
        return mode == Mode::union_ ? ctr::set_union(a, b, policy) : ctr::set_intersection(a, b, policy);
    }
}

}

TEST_CASE("merge sources of maps: built, read as ranges, the model", "[ctr-merge-source]")
{
    using Name = Map<Varchar, Varchar>;
    using M = std::map<std::string, std::string>;
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        std::mt19937_64 rng(11);

        for (int block: {1, 30, 3000}) {
            const auto [ka, kb] = key_sets(rng, 30000, block);
            M ma, mb;
            for (int k: ka) ma[skey(k)] = fmt::format("a{}", k);
            for (int k: kb) mb[skey(k)] = fmt::format("b{}", k);
            auto a = ctr::build(snp, Name(), fresh_id(), ma);
            auto b = ctr::build(snp, Name(), fresh_id(), mb);
            auto empty = ctr::build(snp, Name(), fresh_id(), M{});
            const auto join = [](const std::string& l, const std::string& r) { return l + "+" + r; };
            const auto combine = ctr::combine([](const auto& l, const auto& r) {
                return std::string(l) + "+" + std::string(r);
            });

            for (Mode mode: {Mode::union_, Mode::intersection, Mode::difference}) {
                INFO("block " << block << ", " << name(mode));
                const M expected = model_merge(ma, mb, mode, 0, join);
                auto built = ctr::build(snp, Name(), fresh_id(), merged(mode, a, b, ctr::keep_left));
                CHECK((entries_of(built) | rng::to<M>()) == expected);
                CHECK((merged(mode, a, b, ctr::keep_left) | rng::to<M>()) == expected);

                CHECK((entries_of(ctr::build(snp, Name(), fresh_id(), merged(mode, a, empty, ctr::keep_left))) | rng::to<M>()) ==
                      model_merge(ma, M{}, mode, 0, join));
                CHECK((entries_of(ctr::build(snp, Name(), fresh_id(), merged(mode, empty, b, ctr::keep_left))) | rng::to<M>()) ==
                      model_merge(M{}, mb, mode, 0, join));

                if (mode != Mode::difference) {
                    const M right = model_merge(ma, mb, mode, 1, join);
                    CHECK((entries_of(ctr::build(snp, Name(), fresh_id(), merged(mode, a, b, ctr::keep_right))) | rng::to<M>()) == right);
                    CHECK((merged(mode, a, b, ctr::keep_right) | rng::to<M>()) == right);

                    const M both = model_merge(ma, mb, mode, 2, join);
                    CHECK((entries_of(ctr::build(snp, Name(), fresh_id(), merged(mode, a, b, combine))) | rng::to<M>()) == both);
                }
            }
        }
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("merge sources of multimaps: runs across leaves on either side", "[ctr-merge-source]")
{
    using Name = Multimap<Varchar, Varchar>;
    using M = std::map<std::string, std::vector<std::string>>;
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        std::mt19937_64 rng(12);
        std::geometric_distribution<int> geo(0.3);

        for (int block: {1, 40, 2000}) {
            const auto [ka, kb] = key_sets(rng, 12000, block);
            M ma, mb;
            auto run = [&](int k, char tag) {
                // Mostly short runs, none too; some of thousands, across leaves.
                const int n = k % 997 == 0 ? 3000 : geo(rng);
                std::vector<std::string> r;
                for (int v = 0; v < n; v++) {
                    r.push_back(fmt::format("{}{}-{}", tag, k, v));
                }
                return r;
            };
            for (int k: ka) ma[skey(k)] = run(k, 'a');
            for (int k: kb) mb[skey(k)] = run(k, 'b');
            auto a = ctr::build(snp, Name(), fresh_id(), ma);
            auto b = ctr::build(snp, Name(), fresh_id(), mb);
            auto empty = ctr::build(snp, Name(), fresh_id(), M{});
            const auto join = [](const std::vector<std::string>& l, const std::vector<std::string>& r) {
                auto out = l;
                out.insert(out.end(), r.begin(), r.end());
                return out;
            };
            const auto combine = ctr::combine([](const auto& l, const auto& r) { return vw::concat(l, r); });

            for (Mode mode: {Mode::union_, Mode::intersection, Mode::difference}) {
                INFO("block " << block << ", " << name(mode));
                const M expected = model_merge(ma, mb, mode, 0, join);
                auto built = ctr::build(snp, Name(), fresh_id(), merged(mode, a, b, ctr::keep_left));
                CHECK((entries_of(built) | rng::to<M>()) == expected);
                CHECK((merged(mode, a, b, ctr::keep_left) | rng::to<M>()) == expected);

                CHECK((entries_of(ctr::build(snp, Name(), fresh_id(), merged(mode, a, empty, ctr::keep_left))) | rng::to<M>()) ==
                      model_merge(ma, M{}, mode, 0, join));
                CHECK((entries_of(ctr::build(snp, Name(), fresh_id(), merged(mode, empty, b, ctr::keep_left))) | rng::to<M>()) ==
                      model_merge(M{}, mb, mode, 0, join));

                if (mode != Mode::difference) {
                    const M right = model_merge(ma, mb, mode, 1, join);
                    CHECK((entries_of(ctr::build(snp, Name(), fresh_id(), merged(mode, a, b, ctr::keep_right))) | rng::to<M>()) == right);

                    const M both = model_merge(ma, mb, mode, 2, join);
                    CHECK((entries_of(ctr::build(snp, Name(), fresh_id(), merged(mode, a, b, combine))) | rng::to<M>()) == both);
                }
            }
        }
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("merge sources of sets", "[ctr-merge-source]")
{
    using Name = Set<Varchar>;
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        std::mt19937_64 rng(13);

        const auto [ka, kb] = key_sets(rng, 20000, 50);
        std::vector<std::string> sa, sb;
        for (int k: ka) sa.push_back(skey(k));
        for (int k: kb) sb.push_back(skey(k));
        auto a = ctr::build(snp, Name(), fresh_id(), sa);
        auto b = ctr::build(snp, Name(), fresh_id(), sb);

        std::vector<std::string> u, i, d;
        rng::set_union(sa, sb, std::back_inserter(u));
        rng::set_intersection(sa, sb, std::back_inserter(i));
        rng::set_difference(sa, sb, std::back_inserter(d));
        auto strings = [](const auto& c) {
            return entries_of(c) | vw::transform([](const auto& k) { return std::string(k); }) | rng::to<std::vector>();
        };
        CHECK(strings(ctr::build(snp, Name(), fresh_id(), ctr::set_union(a, b))) == u);
        CHECK(strings(ctr::build(snp, Name(), fresh_id(), ctr::set_intersection(a, b))) == i);
        CHECK(strings(ctr::build(snp, Name(), fresh_id(), ctr::set_difference(a, b))) == d);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("merge sources into one of their containers are refused", "[ctr-merge-source]")
{
    using Name = Map<Varchar, Varchar>;
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        std::map<std::string, std::string> ma{{"a", "1"}, {"c", "3"}};
        std::map<std::string, std::string> mb{{"b", "2"}};
        auto a = ctr::build(snp, Name(), fresh_id(), ma);
        auto b = ctr::build(snp, Name(), fresh_id(), mb);

        // Its entries borrow a's leaves, which the batch would change.
        CHECK_THROWS(ctr::append(a, ctr::set_union(a, b)));
        CHECK_THROWS(ctr::append(b, ctr::set_union(a, b)));
        CHECK((entries_of(a) | rng::to<std::map<std::string, std::string>>()) == ma);
        CHECK((entries_of(b) | rng::to<std::map<std::string, std::string>>()) == mb);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}
