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

// The laws of composition (api/common/ctr_compose.hpp,
// docs/ctr-api-design.md, section 8), against models: the std::set_*
// algorithms, vectors cut and joined.

#include <memoria/api/common/ctr_compose.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/vector/vector_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <algorithm>
#include <functional>
#include <map>
#include <ranges>
#include <string>
#include <vector>

using namespace memoria;
namespace rng = std::ranges;
namespace vw = std::views;

namespace {

using P = CoreApiProfile;
using CtrID = ApiProfileCtrID<P>;

static_assert(std::same_as<ctr::CtrNameT<ICtrApi<Map<Varchar, BigInt>, P>>, Map<Varchar, BigInt>>);
static_assert(std::same_as<ctr::CtrNameT<ICtrApi<Set<Varchar>, P>>, Set<Varchar>>);

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

std::string error_of(const std::function<void ()>& fn)
{
    try {
        fn();
    }
    catch (const ErrorException& ex) {
        return std::to_string(static_cast<uint64_t>(error_code(ex.error())));
    }
    return "none";
}

std::string skey(int c) { return fmt::format("k{:06}", c); }

using Entries = std::vector<std::pair<std::string, std::string>>;

// Keys from..to by step, values tagged.
Entries entries(int from, int to, int step, std::string_view tag) {
    Entries out;
    for (int c = from; c < to; c += step) {
        out.emplace_back(skey(c), fmt::format("{}{}", tag, c));
    }
    return out;
}

template <typename CtrPtr>
auto entries_of(const CtrPtr& c) {
    return ctr::entries(c) | rng::to<std::vector>();
}

auto by_key = [](const auto& a, const auto& b) { return a.first < b.first; };

}

TEST_CASE("compose: merges of maps are the std::set_* algorithms", "[ctr-compose]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        // Multiples of 2 and of 3, each with a few thousand entries: keys of
        // both, of one, runs of each.
        const auto ea = entries(0, 12000, 2, "a");
        const auto eb = entries(0, 12000, 3, "b");
        auto a = ctr::build(snp, Map<Varchar, Varchar>(), ctr_id(1), ea);
        auto b = ctr::build(snp, Map<Varchar, Varchar>(), ctr_id(2), eb);

        Entries expected;
        rng::set_union(ea, eb, std::back_inserter(expected), by_key);
        CHECK((ctr::set_union(a, b) | rng::to<Entries>()) == expected);

        auto merged = ctr::merge(snp, a, b, ctr_id(3));
        CHECK(entries_of(merged) == expected);

        // keep_right: of a key of both, b's value.
        expected.clear();
        rng::set_union(eb, ea, std::back_inserter(expected), by_key);
        CHECK((ctr::set_union(a, b, ctr::keep_right) | rng::to<Entries>()) == expected);

        // combine: both values.
        auto both = ctr::merge(snp, a, b, ctr_id(4), ctr::combine([](const auto& l, const auto& r) {
            return std::string(l) + "+" + std::string(r);
        }));
        CHECK(*ctr::get(both, skey(6)) == "a6+b6");
        CHECK(*ctr::get(both, skey(4)) == "a4");
        CHECK(*ctr::get(both, skey(9)) == "b9");
        CHECK(both->size() == merged->size());

        expected.clear();
        rng::set_intersection(ea, eb, std::back_inserter(expected), by_key);
        CHECK((ctr::set_intersection(a, b) | rng::to<Entries>()) == expected);

        expected.clear();
        rng::set_difference(ea, eb, std::back_inserter(expected), by_key);
        CHECK((ctr::set_difference(a, b) | rng::to<Entries>()) == expected);

        // With an empty one.
        auto empty = create(snp, Map<Varchar, Varchar>(), ctr_id(5));
        CHECK((ctr::set_union(a, empty) | rng::to<Entries>()) == ea);
        CHECK((ctr::set_union(empty, b) | rng::to<Entries>()) == eb);
        auto none = ctr::set_intersection(a, empty);
        CHECK(none.begin() == none.end());
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("compose: sets", "[ctr-compose]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        auto keys = [](int from, int to, int step) {
            std::vector<std::string> out;
            for (int c = from; c < to; c += step) {
                out.push_back(skey(c));
            }
            return out;
        };
        auto ka = keys(0, 9000, 2), kb = keys(0, 9000, 5);
        auto a = ctr::build(snp, Set<Varchar>(), ctr_id(10), ka);
        auto b = ctr::build(snp, Set<Varchar>(), ctr_id(11), kb);

        std::vector<std::string> expected;
        rng::set_union(ka, kb, std::back_inserter(expected));
        CHECK(entries_of(ctr::merge(snp, a, b, ctr_id(12))) == expected);

        expected.clear();
        rng::set_difference(ka, kb, std::back_inserter(expected));
        CHECK(entries_of(ctr::build(snp, Set<Varchar>(), ctr_id(13), ctr::set_difference(a, b))) == expected);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("compose: clone, split and concat", "[ctr-compose]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        const auto all = entries(0, 10000, 1, "v");
        auto map = ctr::build(snp, Map<Varchar, Varchar>(), ctr_id(20), all);

        // A clone is equal, and independent.
        auto copy = ctr::clone(snp, map, ctr_id(21));
        CHECK(entries_of(copy) == all);
        copy->remove_key(skey(5));
        map->upsert_key(skey(5), std::string("changed"));
        CHECK(copy->size() == 9999);
        CHECK(*ctr::get(map, skey(5)) == "changed");
        map->upsert_key(skey(5), std::string("v5"));

        // Split, then concat: the container. Sizes add up.
        for (uint64_t pos: {uint64_t{0}, uint64_t{1}, uint64_t{4321}, uint64_t{9999}, uint64_t{10000}, uint64_t{20000}}) {
            INFO("split at " << pos);
            auto part = ctr::clone(snp, map, ctr_id(30 + pos));
            auto tail = ctr::split(snp, part, pos, ctr_id(100000 + pos));
            const uint64_t at = std::min<uint64_t>(pos, all.size());
            CHECK(part->size() == at);
            CHECK(tail->size() == all.size() - at);
            CHECK(entries_of(tail) == Entries(all.begin() + at, all.end()));
            ctr::concat(part, tail);
            CHECK(entries_of(part) == all);
            CHECK(tail->size() == all.size() - at);     // concat leaves b
        }

        // split_at_key: keys < k stay.
        auto part = ctr::clone(snp, map, ctr_id(40));
        auto tail = ctr::split_at_key(snp, part, std::string("k005000x"), ctr_id(41));
        CHECK(ctr::back(part)->first == skey(5000));
        CHECK(ctr::front(tail)->first == skey(5001));

        // concat of keyed containers: b's keys after a's, else refused and
        // nothing changed.
        const auto before = entries_of(part);
        CHECK(error_of([&] { ctr::concat(tail, part); }) == std::to_string(static_cast<uint64_t>(ErrorCode::INVALID_ARGUMENT)));
        CHECK(entries_of(part) == before);
        CHECK(tail->size() == 4999);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("compose: vectors split and concatenate anywhere", "[ctr-compose]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        auto bytes = vw::iota(0, 30000) | vw::transform([](int c) { return static_cast<uint8_t>(c * 13); });
        const auto model = bytes | rng::to<std::vector>();
        auto vec = ctr::build(snp, Vector<UTinyInt>(), ctr_id(50), bytes);

        auto tail = ctr::split(snp, vec, 12345, ctr_id(51));
        CHECK(entries_of(vec) == std::vector<uint8_t>(model.begin(), model.begin() + 12345));
        CHECK(entries_of(tail) == std::vector<uint8_t>(model.begin() + 12345, model.end()));

        // Concatenation in the other order: no keys, no order.
        ctr::concat(tail, vec);
        auto expected = std::vector<uint8_t>(model.begin() + 12345, model.end());
        expected.insert(expected.end(), model.begin(), model.begin() + 12345);
        CHECK(entries_of(tail) == expected);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("compose: a container into itself is refused", "[ctr-compose]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto vec = ctr::build(snp, Vector<UTinyInt>(), ctr_id(60), vw::repeat(uint8_t{3}, 5000));
        const auto invalid = std::to_string(static_cast<uint64_t>(ErrorCode::INVALID_ARGUMENT));
        CHECK(error_of([&] { ctr::concat(vec, vec); }) == invalid);
        CHECK(error_of([&] { ctr::insert(vec, 10, ctr::source(vec, 0, 100)); }) == invalid);
        CHECK(vec->size() == 5000);

        // Through a clone, it is a copy.
        auto copy = ctr::clone(snp, vec, ctr_id(61));
        ctr::concat(vec, copy);
        CHECK(vec->size() == 10000);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}
