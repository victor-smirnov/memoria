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

// The laws of the containers' concepts (api/common/ctr_ranges.hpp,
// docs/ctr-api-design.md, section 5), checked on every container of the core
// API with several datatypes and sizes, against a model: a std::vector of
// the entries.

#include <memoria/api/common/ctr_ranges.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/vector/vector_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <algorithm>
#include <map>
#include <ranges>
#include <string>
#include <vector>

using namespace memoria;
namespace rng = std::ranges;

namespace {

using P = CoreApiProfile;

using MapSS = ICtrApi<Map<Varchar, Varchar>, P>;
using MapII = ICtrApi<Map<BigInt, BigInt>, P>;
using SetS  = ICtrApi<Set<Varchar>, P>;
using VecB  = ICtrApi<Vector<UTinyInt>, P>;
using VecS  = ICtrApi<Vector<Varchar>, P>;

// The concepts each container models.
static_assert(ctr::Chunked<MapSS> && ctr::Searchable<MapSS> && ctr::Removable<MapSS>);
static_assert(ctr::Chunked<MapII> && ctr::Searchable<MapII> && ctr::Removable<MapII>);
static_assert(ctr::Chunked<SetS> && ctr::Searchable<SetS> && ctr::Removable<SetS>);
static_assert(ctr::Chunked<VecB> && !ctr::Searchable<VecB> && ctr::Removable<VecB>);
static_assert(ctr::Chunked<VecS> && !ctr::Searchable<VecS>);

static_assert(std::same_as<ctr::CtrKeyT<MapSS>, Varchar>);
static_assert(std::same_as<ctr::CtrProfileT<MapSS>, P>);
static_assert(ctr::KeyFor<std::string, MapSS> && ctr::KeyFor<int, MapII> && !ctr::KeyFor<uint64_t, MapII>);

// The ranges.
using EntriesSS = decltype(ctr::entries(std::declval<const MapSS&>()));
using EntriesB  = decltype(ctr::entries(std::declval<const VecB&>()));
static_assert(rng::forward_range<EntriesSS> && rng::sized_range<EntriesSS> && rng::common_range<EntriesSS>);
static_assert(rng::view<EntriesSS> && rng::borrowed_range<EntriesSS>);
static_assert(std::same_as<rng::range_reference_t<EntriesSS>, std::pair<HeldView<Varchar>, HeldView<Varchar>>>);
static_assert(std::same_as<rng::range_value_t<EntriesSS>, std::pair<std::string, std::string>>);
static_assert(std::same_as<rng::range_reference_t<EntriesB>, uint8_t>);
static_assert(rng::forward_range<decltype(ctr::chunks(std::declval<const VecS&>()))>);

using CtrID = ApiProfileCtrID<P>;

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

// The key of a model's entry.
template <typename E>
const auto& key_of(const E& e) {
    if constexpr (requires { e.first; }) {
        return e.first;
    }
    else {
        return e;
    }
}

// The entries as owned values: what a range of the container is compared to.
template <typename R>
auto owned(R&& r) {
    return std::forward<R>(r) | rng::to<std::vector>();
}

// ---------------------------------------------------------------------------
// The laws of Sized and Chunked.

template <typename CtrPtr, typename Model>
void check_chunked(const CtrPtr& c, const Model& model)
{
    const auto n = static_cast<uint64_t>(model.size());

    // Sized.
    REQUIRE(c->size() == n);
    CHECK(ctr::empty(c) == model.empty());
    CHECK(static_cast<uint64_t>(rng::distance(ctr::entries(c))) == n);
    CHECK(ctr::entries(c).size() == model.size());

    // The entries are the model.
    CHECK(owned(ctr::entries(c)) == model);

    // Chunks partition the entries: none is empty, joined they are the entries.
    Model joined;
    std::vector<uint64_t> bounds{0};
    for (auto chunk: ctr::chunks(c)) {
        if constexpr (requires { chunk.first; }) {
            REQUIRE(chunk.first.size() == chunk.second.size());
            CHECK_FALSE(chunk.first.empty());
            for (auto [k, v]: std::views::zip(chunk.first, chunk.second)) {
                joined.emplace_back(k, v);
            }
            bounds.push_back(bounds.back() + chunk.first.size());
        }
        else {
            CHECK_FALSE(chunk.empty());
            rng::copy(chunk, std::back_inserter(joined));
            bounds.push_back(bounds.back() + chunk.size());
        }
    }
    CHECK(joined == model);
    if (n >= 3000) {
        CHECK(bounds.size() > 3);   // several chunks: the laws above are about their seams
    }

    // Positions: a cursor at i is at i; at(i) is the model's; after the end,
    // the size.
    std::vector<uint64_t> probes = bounds;
    for (uint64_t b: bounds) {
        if (b > 0) probes.push_back(b - 1);
        probes.push_back(b + 1);
    }
    probes.push_back(n / 2);
    probes.push_back(n + 10);
    for (uint64_t i: probes) {
        INFO("position " << i << " of " << n);
        auto cur = ctr::cursor(c, i);
        CHECK(cur.position() == std::min(i, n));
        CHECK(static_cast<bool>(cur) == (i < n));
        auto e = ctr::at(c, i);
        REQUIRE(e.has_value() == (i < n));
        if (i < n) {
            CHECK(typename Model::value_type(*e) == model[i]);
        }
    }

    if (n > 0) {
        CHECK(typename Model::value_type(*ctr::front(c)) == model.front());
        CHECK(typename Model::value_type(*ctr::back(c)) == model.back());
    }
    else {
        CHECK_FALSE(ctr::front(c).has_value());
        CHECK_FALSE(ctr::back(c).has_value());
    }

    // entries(c, i, j) is the [i, j) slice of the model, clamped; and the
    // same through chunks(c, i, j).
    for (uint64_t i: probes) {
        for (uint64_t j: {i, i + 1, i + 7, n, n + 3, bounds.size() > 2 ? bounds[2] : n}) {
            INFO("entries " << i << ", " << j << " of " << n);
            const uint64_t f = std::min(i, n), t = std::clamp(j, f, n);
            Model slice(model.begin() + f, model.begin() + t);
            CHECK(owned(ctr::entries(c, i, j)) == slice);

            Model from_chunks;
            for (auto chunk: ctr::chunks(c, i, j)) {
                if constexpr (requires { chunk.first; }) {
                    for (auto [k, v]: std::views::zip(chunk.first, chunk.second)) {
                        from_chunks.emplace_back(k, v);
                    }
                }
                else {
                    rng::copy(chunk, std::back_inserter(from_chunks));
                }
            }
            CHECK(from_chunks == slice);
        }
    }

    // A cursor advanced by k is the cursor at i + k.
    for (uint64_t i: {uint64_t{0}, n / 3}) {
        for (uint64_t k: {uint64_t{1}, uint64_t{5}, n / 2 + 1, n + 1}) {
            auto cur = ctr::cursor(c, i);
            cur.advance(k);
            CHECK(cur.position() == std::min(i + k, n));
            if (i + k < n) {
                CHECK(typename Model::value_type(cur.entry()) == model[i + k]);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// The laws of Searchable: keys strictly ordered; lower_bound is the model's;
// contains, get and key_range agree with it.

template <typename CtrPtr, typename Model, typename Keys>
void check_searchable(const CtrPtr& c, const Model& model, const Keys& probes)
{
    CHECK(rng::adjacent_find(model, [](const auto& a, const auto& b) { return !(key_of(a) < key_of(b)); }) ==
          model.end());

    auto model_lb = [&](const auto& k) {
        return static_cast<uint64_t>(rng::partition_point(model, [&](const auto& e) { return key_of(e) < k; }) -
                                     model.begin());
    };

    for (const auto& k: probes) {
        INFO("key " << fmt::format("{}", k));
        const uint64_t lb = model_lb(k);
        const bool has = lb < model.size() && key_of(model[lb]) == k;

        CHECK(ctr::lower_bound(c, k).position() == lb);
        CHECK(ctr::upper_bound(c, k).position() == lb + (has ? 1 : 0));
        CHECK(ctr::contains(c, k) == has);
        CHECK(c->find(k)->is_found(k) == has);

        if constexpr (requires { model[0].second; }) {
            auto v = ctr::get(c, k);
            REQUIRE(v.has_value() == has);
            if (has) {
                CHECK(*v == model[lb].second);
            }
        }

        for (const auto& k2: probes) {
            const uint64_t lb2 = model_lb(k2);
            Model slice(model.begin() + lb, model.begin() + std::max(lb, lb2));
            CHECK(owned(ctr::key_range(c, k, k2)) == slice);
        }
    }
}

// ---------------------------------------------------------------------------
// Point reads (docs/ctr-api-design.md, section 6): for every key of the model
// and every key between two of them, before the first and after the last,
// contains and get agree with the model; so does find()->is_found(). Every
// key, so the leaves' edges are among them.

template <typename CtrPtr, typename Model, typename Keys>
void check_point_reads(const CtrPtr& c, const Model& model, const Keys& absent)
{
    for (const auto& e: model) {
        const auto& k = key_of(e);
        INFO("key " << fmt::format("{}", k));
        CHECK(ctr::contains(c, k));
        CHECK(c->find(k)->is_found(k));
        if constexpr (requires { e.second; }) {
            auto v = ctr::get(c, k);
            REQUIRE(v.has_value());
            CHECK(*v == e.second);
        }
    }
    for (const auto& k: absent) {
        INFO("absent key " << fmt::format("{}", k));
        CHECK_FALSE(ctr::contains(c, k));
        CHECK_FALSE(c->find(k)->is_found(k));
        if constexpr (requires { model[0].second; }) {
            CHECK_FALSE(ctr::get(c, k).has_value());
        }
    }
}

// ---------------------------------------------------------------------------
// The laws of Removable: erase(i, j) leaves take(i) ++ drop(j); clear leaves
// nothing.

template <typename CtrPtr, typename Model>
void check_removable(CtrPtr& c, Model model)
{
    const uint64_t n = model.size();
    for (auto [i, j]: {std::pair{n / 3, n / 3 + n / 4}, std::pair{uint64_t{0}, uint64_t{1}},
                       std::pair{n / 2, n / 2}, std::pair{n > 2 ? n - 2 : 0, n + 5}}) {
        INFO("erase " << i << ", " << j << " of " << model.size());
        const uint64_t size = model.size();
        const uint64_t f = std::min(i, size), t = std::clamp(j, f, size);
        ctr::erase(c, i, j);
        model.erase(model.begin() + f, model.begin() + t);
        CHECK(owned(ctr::entries(c)) == model);
    }
    ctr::clear(c);
    CHECK(ctr::empty(c));
    CHECK(rng::empty(ctr::entries(c)));
}

std::string skey(uint64_t c) { return fmt::format("k{:06}", c); }

}

TEST_CASE("ctr laws: Map<Varchar, Varchar>", "[ctr-laws]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        for (uint64_t size: {0, 1, 7, 3000}) {
            INFO("size " << size);
            auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(100 + size));
            std::vector<std::pair<std::string, std::string>> model;
            for (uint64_t c = 0; c < size; c++) {
                auto k = skey(c * 2);
                auto v = fmt::format("v{}-{}", c, std::string(c % 13, '*'));
                map->upsert_key(k, v);
                model.emplace_back(k, v);
            }

            check_chunked(map, model);

            std::vector<std::string> probes{"", "k", skey(0), skey(1), skey(size), skey(size * 2), "z"};
            if (size > 2) {
                probes.push_back(skey(size - 1));
                probes.push_back(skey(size));
            }
            check_searchable(map, model, probes);

            std::vector<std::string> absent{"", "k", "z"};
            for (uint64_t c = 0; c < size; c++) {
                absent.push_back(skey(c * 2 + 1));
            }
            check_point_reads(map, model, absent);

            // ranges::to a std::map: the entries as owned pairs.
            auto copy = ctr::entries(map) | rng::to<std::map<std::string, std::string>>();
            CHECK(copy.size() == size);

            check_removable(map, model);
        }
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("ctr laws: Map<BigInt, BigInt>", "[ctr-laws]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        for (uint64_t size: {0, 1, 5000}) {
            INFO("size " << size);
            auto map = create(snp, Map<BigInt, BigInt>(), ctr_id(200 + size));
            std::vector<std::pair<int64_t, int64_t>> model;
            for (int64_t c = 0; c < static_cast<int64_t>(size); c++) {
                map->upsert_key(c * 2 - 100, c * c);
                model.emplace_back(c * 2 - 100, c * c);
            }

            check_chunked(map, model);
            std::vector<int64_t> probes{-1000, -100, -99, 0, 1, 2, static_cast<int64_t>(size), 1'000'000};
            check_searchable(map, model, probes);

            std::vector<int64_t> absent{-1000, 1'000'000};
            for (int64_t c = 0; c < static_cast<int64_t>(size); c++) {
                absent.push_back(c * 2 - 99);
            }
            check_point_reads(map, model, absent);
            check_removable(map, model);
        }
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("ctr laws: Set<Varchar>", "[ctr-laws]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        for (uint64_t size: {0, 1, 4000}) {
            INFO("size " << size);
            auto set = create(snp, Set<Varchar>(), ctr_id(300 + size));
            std::vector<std::string> model;
            for (uint64_t c = 0; c < size; c++) {
                set->upsert(skey(c * 2));
                model.push_back(skey(c * 2));
            }

            check_chunked(set, model);
            std::vector<std::string> probes{"", skey(0), skey(1), skey(size), "zz"};
            check_searchable(set, model, probes);

            std::vector<std::string> absent{"", "zz"};
            for (uint64_t c = 0; c < size; c++) {
                absent.push_back(skey(c * 2 + 1));
            }
            check_point_reads(set, model, absent);
            check_removable(set, model);
        }
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("ctr laws: Vector<UTinyInt> and Vector<Varchar>", "[ctr-laws]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        for (uint64_t size: {0, 1, 20000}) {
            INFO("size " << size);
            auto bytes = create(snp, Vector<UTinyInt>(), ctr_id(400 + size));
            std::vector<uint8_t> model;
            for (uint64_t c = 0; c < size; c++) {
                model.push_back(static_cast<uint8_t>(c * 7));
            }
            if (size) {
                bytes->append(Span<const uint8_t>(model.data(), model.size()));
            }
            check_chunked(bytes, model);
            check_removable(bytes, model);

            auto strings = create(snp, Vector<Varchar>(), ctr_id(500 + size));
            std::vector<std::string> smodel;
            std::vector<U8StringView> views;
            for (uint64_t c = 0; c < size / 10; c++) {
                smodel.push_back(fmt::format("s{}", c * 31 % 1000));
            }
            for (const auto& s: smodel) {
                views.push_back(s);
            }
            if (!views.empty()) {
                strings->append(Span<const U8StringView>(views.data(), views.size()));
            }
            check_chunked(strings, smodel);
        }
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

namespace {

// A key the profile does not take is rejected by the derived operations as
// by the virtual functions: no silent conversion of a uint64_t to BigInt.
template <typename C, typename K>
concept ContainsWith = requires(const C& c, const K& k) { ctr::contains(c, k); };

static_assert(ContainsWith<MapII, int> && ContainsWith<MapII, int64_t>);
static_assert(!ContainsWith<MapII, uint64_t> && !ContainsWith<MapII, double>);
static_assert(ContainsWith<SetS, const char*> && !ContainsWith<SetS, int>);
static_assert(!ContainsWith<VecB, int>);    // a vector is not searchable

}

TEST_CASE("ctr laws: std::ranges over entries; the container or its pointer", "[ctr-laws]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<BigInt, Varchar>(), ctr_id(600));
        for (int64_t c = 0; c < 2000; c++) {
            map->upsert_key(c, fmt::format("{}", c % 10 == 0 ? "ten" : "other"));
        }

        const auto& ref = *map;
        CHECK(ctr::entries(ref).size() == 2000);
        CHECK(rng::count_if(ctr::entries(map), [](const auto& e) { return e.second == "ten"; }) == 200);

        auto it = rng::find_if(ctr::entries(map), [](const auto& e) { return e.first > 1500 && e.second == "ten"; });
        REQUIRE(it != ctr::entries(map).end());
        CHECK((*it).first == 1510);
        CHECK(it.cursor().position() == 1510);

        auto keys = ctr::entries(map, 10, 20) | std::views::keys | rng::to<std::vector>();
        CHECK(keys == std::vector<int64_t>{10, 11, 12, 13, 14, 15, 16, 17, 18, 19});

        // Map's and Set's for_each are derived from the ranges.
        int64_t sum = 0;
        map->for_each([&](int64_t k, const auto&) { sum += k; });
        CHECK(sum == 1999 * 2000 / 2);

        size_t chunks = 0, entries = 0;
        map->for_each_chunk([&](const auto& ks, const auto& vs) {
            CHECK(ks.size() == vs.size());
            chunks++;
            entries += ks.size();
        });
        CHECK(entries == 2000);
        CHECK(chunks == static_cast<size_t>(rng::distance(ctr::chunks(map))));

        // A cursor reads in place along a leaf.
        auto cur = ctr::cursor(map, 100);
        CHECK(cur.state() == ctr::CursorState::at);
        CHECK(cur.key() == 100);
        CHECK(cur.value() == "ten");
        CHECK(cur.keys_rest().front() == 100);
        CHECK(cur.keys_rest().size() == cur.rest_in_chunk());
        cur.advance(1900);
        CHECK(cur.state() == ctr::CursorState::after_end);
        CHECK(cur.position() == 2000);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}
