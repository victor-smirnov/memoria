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

// The laws of sources and of the operations that take them
// (api/common/ctr_sources.hpp, docs/ctr-api-design.md, section 7):
//
//   append(c, s):     entries(c) ++ s
//   prepend(c, s):    s ++ entries(c)
//   insert(c, i, s):  take(c, i) ++ s ++ drop(c, i)
//   a keyed batch out of order, or a source that throws: c as it was.

#include <memoria/api/common/ctr_sources.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/vector/vector_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <functional>
#include <generator>
#include <map>
#include <set>
#include <ranges>
#include <stdexcept>
#include <string>
#include <vector>

using namespace memoria;
namespace rng = std::ranges;
namespace vw = std::views;

namespace {

using P = CoreApiProfile;
using MapSS = ICtrApi<Map<Varchar, Varchar>, P>;
using MapII = ICtrApi<Map<BigInt, BigInt>, P>;
using SetS  = ICtrApi<Set<Varchar>, P>;
using VecB  = ICtrApi<Vector<UTinyInt>, P>;

// What a source of each container is.
static_assert(ctr::SourceFor<std::vector<std::pair<std::string, std::string>>, MapSS>);
static_assert(ctr::SourceFor<std::map<std::string, std::string>, MapSS>);
static_assert(ctr::SourceFor<std::vector<std::tuple<const char*, std::string_view>>, MapSS>);
static_assert(ctr::SourceFor<std::vector<std::pair<int, short>>, MapII>);
static_assert(!ctr::SourceFor<std::vector<std::pair<uint64_t, int>>, MapII>);   // the profile's rules
static_assert(!ctr::SourceFor<std::vector<std::string>, MapSS>);                // not entries
static_assert(ctr::SourceFor<std::vector<std::string>, SetS>);
static_assert(ctr::SourceFor<decltype(vw::iota(0, 10)), MapII> == false);
static_assert(ctr::SourceFor<decltype(vw::repeat(uint8_t{1}, 10)), VecB>);
static_assert(ctr::SourceFor<std::generator<std::string>, SetS>);
static_assert(!ctr::SourceFor<std::vector<int>, VecB>);     // int to UTinyInt may lose

using CtrID = ApiProfileCtrID<P>;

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
    catch (const std::exception& ex) {
        return ex.what();
    }
    return "none";
}

std::string code(ErrorCode code) {
    return std::to_string(static_cast<uint64_t>(code));
}

std::string skey(int c) { return fmt::format("k{:06}", c); }

template <typename CtrPtr>
auto entries_of(const CtrPtr& c) {
    return ctr::entries(c) | rng::to<std::vector>();
}

using Entries = std::vector<std::pair<std::string, std::string>>;

Entries entries(int from, int to, int step = 1) {
    Entries out;
    for (int c = from; c < to; c += step) {
        out.emplace_back(skey(c), fmt::format("v{}", c));
    }
    return out;
}

Entries cat(Entries a, const Entries& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

}

TEST_CASE("sources: append and prepend of a map are concatenations", "[ctr-sources]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(1));

        // An empty source, and an STL vector by reference: more than a batch.
        ctr::append(map, Entries{});
        CHECK(map->size() == 0);

        auto middle = entries(5000, 9000);
        ctr::append(map, middle);
        CHECK(entries_of(map) == middle);

        // A std::map, and a view composed of the standard library's.
        std::map<std::string, std::string> after;
        for (const auto& [k, v]: entries(9000, 9500)) {
            after.emplace(k, v);
        }
        ctr::append(map, after);
        auto tail = vw::iota(9500, 12000) | vw::transform([](int c) { return std::pair(skey(c), fmt::format("v{}", c)); });
        ctr::append(map, tail);
        CHECK(entries_of(map) == cat(middle, entries(9000, 12000)));

        // Prepend: a coroutine, and a function until it gives nothing.
        auto gen = [](int from, int to) -> std::generator<std::pair<std::string, std::string>> {
            for (int c = from; c < to; c++) {
                co_yield {skey(c), fmt::format("v{}", c)};
            }
        };
        ctr::prepend(map, gen(2000, 5000));
        int next = 0;
        ctr::prepend(map, ctr::from_fn([&]() -> Optional<std::pair<std::string, std::string>> {
            if (next < 2000) {
                auto e = std::pair(skey(next), fmt::format("v{}", next));
                next++;
                return e;
            }
            return {};
        }));
        CHECK(entries_of(map) == entries(0, 12000));

        // A single entry, by value.
        ctr::append(map, vw::single(std::pair(skey(20000), std::string("last"))));
        CHECK(ctr::back(map)->first == skey(20000));
        CHECK(map->size() == 12001);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("sources: a keyed batch out of order is refused, and changes nothing", "[ctr-sources]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(2));
        ctr::append(map, entries(1000, 3000));
        const auto before = entries_of(map);

        const auto invalid = code(ErrorCode::INVALID_ARGUMENT);

        // Not increasing: late in the source, after more than a batch went in.
        auto unordered = entries(3000, 6000);
        std::swap(unordered[2500], unordered[2501]);
        CHECK(error_of([&] { ctr::append(map, unordered); }) == invalid);
        CHECK(entries_of(map) == before);

        // A key repeated.
        auto repeated = entries(3000, 3010);
        repeated.push_back(repeated.back());
        CHECK(error_of([&] { ctr::append(map, repeated); }) == invalid);

        // Not after the container's last key, not before its first.
        CHECK(error_of([&] { ctr::append(map, entries(2999, 3005)); }) == invalid);
        CHECK(error_of([&] { ctr::prepend(map, entries(990, 1001)); }) == invalid);
        CHECK(entries_of(map) == before);

        // A source that throws, after more than a batch.
        auto failing = vw::iota(3000, 6000) | vw::transform([](int c) {
            if (c == 5500) {
                throw std::runtime_error("the source failed");
            }
            return std::pair(skey(c), std::string("x"));
        });
        CHECK(error_of([&] { ctr::append(map, failing); }) == "the source failed");
        CHECK(entries_of(map) == before);

        // The snapshot is usable: a valid batch goes in.
        ctr::append(map, entries(3000, 3100));
        CHECK(map->size() == 2100);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("sources: sets, and upsert in any order", "[ctr-sources]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto set = create(snp, Set<Varchar>(), ctr_id(3));

        std::vector<std::string> keys;
        for (int c = 0; c < 3000; c++) {
            keys.push_back(skey(c * 2));
        }
        ctr::append(set, keys);
        CHECK(entries_of(set) == keys);

        std::vector<std::string> unordered{skey(5), skey(1), skey(3), skey(1)};
        CHECK(error_of([&] { ctr::append(set, unordered); }) == code(ErrorCode::INVALID_ARGUMENT));

        ctr::upsert(set, unordered);
        CHECK(set->size() == 3003);
        CHECK(set->contains(skey(3)));

        auto map = create(snp, Map<BigInt, BigInt>(), ctr_id(4));
        ctr::upsert(map, std::vector<std::pair<int, int>>{{5, 50}, {1, 10}, {5, 55}});
        CHECK(entries_of(map) == std::vector<std::pair<int64_t, int64_t>>{{1, 10}, {5, 55}});
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// upsert_sorted's laws (docs/ctr-api-design.md, 7.4): upsert's entries, set_union
// by keys with the source's values; the count is the keys new; a source out of
// order is refused.
TEST_CASE("sources: a sorted source merged in runs", "[ctr-sources]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        // Shapes: into an empty set, after its keys, runs between them, keys it
        // has, keys alone, before its first key.
        struct Shape {
            int from, to, step;
        };
        const Shape shapes[] = {{0, 5000, 1}, {6000, 9000, 3}, {1, 5000, 10}, {0, 5000, 7},
                                {-50, 10000, 997}, {-3000, -1, 2}, {0, 1, 1}};
        auto set = create(snp, Set<Varchar>(), ctr_id(10));
        auto twin = create(snp, Set<Varchar>(), ctr_id(11));
        std::set<std::string> model;
        for (const auto& [from, to, step]: shapes) {
            std::vector<std::string> run;
            size_t fresh = 0;
            for (int c = from; c < to; c += step) {
                auto k = fmt::format("k{:+07}", c);
                fresh += !model.contains(k);
                run.push_back(std::move(k));
            }
            std::ranges::sort(run);
            CHECK(size_t(ctr::upsert_sorted(set, run)) == fresh);
            ctr::upsert(twin, run);
            model.insert(run.begin(), run.end());
            CHECK(entries_of(set) == std::vector<std::string>(model.begin(), model.end()));
            CHECK(entries_of(set) == entries_of(twin));
        }

        // A map: the source's values replace the map's.
        auto map = create(snp, Map<BigInt, BigInt>(), ctr_id(20));
        std::map<int64_t, int64_t> mm;
        for (int round = 0; round < 4; round++) {
            std::vector<std::pair<int64_t, int64_t>> run;
            for (int64_t k = round; k < 6000; k += 1 + round * 2) {
                run.emplace_back(k, k * 10 + round);
            }
            size_t fresh = 0;
            for (auto [k, v]: run) {
                fresh += !mm.contains(k);
                mm[k] = v;
            }
            CHECK(size_t(ctr::upsert_sorted(map, run)) == fresh);
            CHECK(entries_of(map) == std::vector<std::pair<int64_t, int64_t>>(mm.begin(), mm.end()));
        }

        // Out of order: refused; the runs before it stay.
        const auto before = entries_of(set);
        std::vector<std::string> bad{"k+999990", "k+999991", "k+999995", "k+999993"};
        CHECK(error_of([&] { ctr::upsert_sorted(set, bad); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(entries_of(set).size() <= before.size() + 2);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("sources: a vector, at any position", "[ctr-sources]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto vec = create(snp, Vector<UTinyInt>(), ctr_id(5));

        std::vector<uint8_t> model;
        ctr::append(vec, vw::repeat(uint8_t{7}, 10000));
        model.insert(model.end(), 10000, 7);

        std::vector<uint8_t> mid;
        for (int c = 0; c < 3000; c++) {
            mid.push_back(static_cast<uint8_t>(c));
        }
        ctr::insert(vec, 4000, mid);
        model.insert(model.begin() + 4000, mid.begin(), mid.end());

        ctr::prepend(vec, vw::single(uint8_t{1}));
        model.insert(model.begin(), 1);
        ctr::insert(vec, 1'000'000, vw::single(uint8_t{2}));    // past the end: at the end
        model.push_back(2);

        CHECK(entries_of(vec) == model);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("sources: a container's entries, copied by chunks; build", "[ctr-sources]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto src = ctr::build(snp, Map<Varchar, Varchar>(), ctr_id(6), entries(0, 8000));
        CHECK(src->size() == 8000);

        // A part of it into a new container, and the rest after it.
        auto dst = ctr::build(snp, Map<Varchar, Varchar>(), ctr_id(7), ctr::source(src, 1000, 5000));
        CHECK(entries_of(dst) == entries(1000, 5000));
        ctr::append(dst, ctr::source(src, 5000, 8000));
        ctr::prepend(dst, ctr::source(src, 0, 1000));
        CHECK(entries_of(dst) == entries_of(src));

        // Copies keep the order too.
        CHECK(error_of([&] { ctr::append(dst, ctr::source(src, 10, 20)); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(dst->size() == 8000);

        // Sets and vectors.
        auto set = ctr::build(snp, Set<Varchar>(), ctr_id(8), entries(0, 3000) | vw::keys);
        auto set2 = ctr::build(snp, Set<Varchar>(), ctr_id(9), ctr::source(set, 100, 2900));
        CHECK(entries_of(set2) == (entries(100, 2900) | vw::keys | rng::to<std::vector>()));

        auto vec = ctr::build(snp, Vector<UTinyInt>(), ctr_id(10), vw::iota(0, 20000) |
                              vw::transform([](int c) { return static_cast<uint8_t>(c); }));
        auto vec2 = create(snp, Vector<UTinyInt>(), ctr_id(11));
        ctr::append(vec2, ctr::source(vec));
        ctr::insert(vec2, 100, ctr::source(vec, 0, 50));
        auto model = entries_of(vec);
        model.insert(model.begin() + 100, model.begin(), model.begin() + 50);
        CHECK(entries_of(vec2) == model);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("sources: L0 keeps the order of keys for raw producers too", "[ctr-sources]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<BigInt, BigInt>(), ctr_id(20));
        ctr::append(map, vw::iota(0, 5000) | vw::transform([](int c) { return std::pair(c * 10, c); }));
        const auto before = entries_of(map);
        const auto invalid = code(ErrorCode::INVALID_ARGUMENT);

        // The buffer filled by hand: out of order in the third batch.
        int calls = 0;
        CHECK(error_of([&] {
            map->append([&](auto& b) {
                for (int c = 0; c < 1000; c++) {
                    b.keys().append(int64_t{100000 + calls * 1000 + (calls == 2 && c == 500 ? -5000 : c)});
                    b.values().append(int64_t{0});
                }
                return ++calls == 4;
            });
        }) == invalid);
        CHECK(entries_of(map) == before);

        // Between the keys around the place of an insertion.
        CHECK(error_of([&] {
            map->insert(int64_t{105}, [&](auto& b) {
                b.keys().append(int64_t{101});
                b.keys().append(int64_t{111});      // not before 110
                b.values().append(int64_t{0});
                b.values().append(int64_t{0});
                return true;
            });
        }) == invalid);
        CHECK(entries_of(map) == before);

        map->insert(int64_t{105}, [&](auto& b) {
            b.keys().append(int64_t{101});
            b.keys().append(int64_t{109});
            b.values().append(int64_t{1});
            b.values().append(int64_t{2});
            return true;
        });
        CHECK(map->size() == 5002);
        CHECK(*ctr::get(map, 109) == 2);

        // Sets too.
        auto set = create(snp, Set<Varchar>(), ctr_id(21));
        ctr::append(set, std::vector<std::string>{"b", "d"});
        CHECK(error_of([&] {
            set->prepend([&](auto& b) {
                b.append(U8StringView("a"));
                b.append(U8StringView("c"));
                return true;
            });
        }) == invalid);
        CHECK(set->size() == 2);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}
