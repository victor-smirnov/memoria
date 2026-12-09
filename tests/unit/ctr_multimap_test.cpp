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

// Multimaps in L3-L5 (docs/ctr-api-design.md, section 5, "Multimap:
// groups"): the laws of a map's, against the model std::map<K,
// std::vector<V>>.

#include <memoria/api/common/ctr_compose.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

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
using MMap = Multimap<Varchar, Varchar>;
using IMMap = ICtrApi<MMap, P>;
using NMap = Multimap<UBigInt, UBigInt>;

using Model = std::map<std::string, std::vector<std::string>>;
using Entries = std::vector<std::pair<std::string, std::vector<std::string>>>;

static_assert(ctr::Chunked<IMMap> && ctr::Searchable<IMMap> && ctr::Removable<IMMap>);
static_assert(ctr::Grouped<IMMap> && !ctr::Paired<IMMap>);
static_assert(std::same_as<ctr::CtrRunValueT<IMMap>, Varchar>);

using Run = ctr::RunRange<IMMap>;
static_assert(rng::forward_range<Run> && rng::sized_range<Run> && rng::borrowed_range<Run>);
static_assert(std::same_as<rng::range_reference_t<Run>, DTRef<Varchar>>);

using MEntries = ctr::EntryRange<IMMap>;
static_assert(rng::forward_range<MEntries> && rng::sized_range<MEntries>);
static_assert(std::same_as<rng::range_value_t<MEntries>, std::pair<std::string, std::vector<std::string>>>);

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

std::string skey(int c) { return fmt::format("k{:05}", c); }

// Keys 0, 2, 4...: runs of c % 7 values (none too); key 200 has a run of
// thousands, across leaves.
Model make_model(int keys) {
    Model m;
    for (int c = 0; c < keys; c++) {
        auto& run = m[skey(2 * c)];
        const int n = c == 100 ? 6000 : c % 7;
        for (int v = 0; v < n; v++) {
            run.push_back(fmt::format("v{}-{}", c, v));
        }
    }
    return m;
}

template <typename CtrPtr>
void fill_by_upserts(CtrPtr& mm, const Model& m) {
    for (const auto& [k, run]: m) {
        std::vector<U8StringView> views(run.begin(), run.end());
        mm->upsert(U8StringView(k), Span<const U8StringView>(views.data(), views.size()));
    }
}

template <typename CtrPtr>
Entries entries_of(const CtrPtr& c) {
    return ctr::entries(c) | rng::to<Entries>();
}

Entries entries_of(const Model& m) {
    return Entries(m.begin(), m.end());
}

}

TEST_CASE("multimap: entries, runs, search", "[ctr-multimap]")
{
    auto store = create_memory_store();
    auto snp = store->master()->branch();
    auto mm = create(snp, MMap(), ctr_id(1));
    const auto model = make_model(1500);
    fill_by_upserts(mm, model);

    REQUIRE(mm->size() == model.size());
    CHECK(entries_of(mm) == entries_of(model));
    CHECK((ctr::entries(mm) | rng::to<Model>()) == model);

    // A run: its size, its values by spans.
    auto run = *ctr::get(mm, skey(200));
    CHECK(run.size() == 6000);
    CHECK(static_cast<std::vector<std::string>>(run) == model.at(skey(200)));
    size_t by_spans = 0;
    for (auto span: run.spans()) {
        by_spans += span.size();
    }
    CHECK(by_spans == 6000);

    // A key with no values, and one that is not there.
    CHECK(ctr::get(mm, skey(0))->empty());
    CHECK(!ctr::get(mm, skey(1)));
    CHECK(ctr::contains(mm, skey(2)));
    CHECK(!ctr::contains(mm, skey(3)));

    // lower_bound is the model's.
    for (int c: {0, 1, 2, 199, 200, 201, 2998, 2999, 5000}) {
        INFO("key " << c);
        auto cur = ctr::lower_bound(mm, skey(c));
        auto it = model.lower_bound(skey(c));
        CHECK(cur.position() == static_cast<uint64_t>(std::distance(model.begin(), it)));
        if (it != model.end()) {
            CHECK(std::string(cur.key()) == it->first);
            CHECK(static_cast<std::vector<std::string>>(cur.run()) == it->second);
        }
    }

    // key_range and at.
    auto slice = ctr::key_range(mm, skey(100), skey(300)) | rng::to<Entries>();
    CHECK(slice == Entries(model.lower_bound(skey(100)), model.lower_bound(skey(300))));
    CHECK(ctr::at(mm, 3)->first == skey(6));
}

// Point reads (docs/ctr-api-design.md, section 6): every key and every key
// between two, against the model, with runs of 10^4 (leaves of no keys).
// find() of a key between a leaf's last key and the next leaf's first stops
// after the leaf's entries: there the read is the cursor's (the next leaf
// with entries), elsewhere the chunk's. The test asks that both happen.
TEST_CASE("multimap: point reads at the leaves' edges", "[ctr-multimap]")
{
    auto store = create_memory_store();
    auto snp = store->master()->branch();

    Model model;
    for (int c = 0; c < 400; c++) {
        auto& run = model[skey(2 * c)];
        const int n = c % 9 == 4 ? 10000 : c % 5;
        for (int v = 0; v < n; v++) {
            run.push_back(fmt::format("v{}-{}", c, v));
        }
    }
    auto mm = ctr::build(snp, MMap(), ctr_id(7), model);

    size_t past_leaf = 0;
    uint64_t pos = 0;
    for (const auto& [k, run]: model) {
        INFO("key " << k);
        auto chunk = mm->find(U8StringView(k));
        if (chunk->entry_offset_in_chunk() >= chunk->chunk_size()) {
            past_leaf++;
        }
        CHECK(ctr::contains(mm, k));
        auto got = ctr::get(mm, k);
        REQUIRE(got.has_value());
        CHECK(static_cast<std::vector<std::string>>(*got) == run);
        CHECK(got->size() == run.size());
        CHECK(ctr::lower_bound(mm, k).position() == pos);
        pos++;
    }
    for (int c = -1; c < 400; c++) {
        const auto k = c < 0 ? std::string("") : skey(2 * c + 1);
        INFO("absent key " << k);
        auto chunk = mm->find(U8StringView(k));
        if (chunk && chunk->entry_offset_in_chunk() >= chunk->chunk_size()) {
            past_leaf++;
        }
        CHECK_FALSE(ctr::contains(mm, k));
        CHECK_FALSE(ctr::get(mm, k).has_value());
    }
    CHECK(ctr::upper_bound(mm, skey(2 * 399)).position() == model.size());
    // The cursor's path was taken.
    CHECK(past_leaf > 0);
}

TEST_CASE("multimap: erase by position", "[ctr-multimap]")
{
    auto store = create_memory_store();
    auto snp = store->master()->branch();
    auto mm = create(snp, MMap(), ctr_id(2));
    const auto model = make_model(600);
    fill_by_upserts(mm, model);

    auto expected = entries_of(model);
    ctr::erase(mm, 90, 110);       // over the long run
    expected.erase(expected.begin() + 90, expected.begin() + 110);
    CHECK(entries_of(mm) == expected);

    ctr::clear(mm);
    CHECK(mm->size() == 0);
}

TEST_CASE("multimap: sources", "[ctr-multimap]")
{
    auto store = create_memory_store();
    auto snp = store->master()->branch();
    const auto model = make_model(1200);

    // From the model itself: pairs of a key and a vector of values.
    auto mm = ctr::build(snp, MMap(), ctr_id(10), model);
    CHECK(entries_of(mm) == entries_of(model));
    CHECK((*ctr::get(mm, skey(200)) | rng::to<std::vector<std::string>>()) == model.at(skey(200)));

    // Appended after its keys; out of order, refused and nothing changed.
    Model tail{{"z1", {"a", "b"}}, {"z2", {}}, {"z3", {"c"}}};
    ctr::append(mm, tail);
    auto expected = model;
    expected.insert(tail.begin(), tail.end());
    CHECK(entries_of(mm) == entries_of(expected));
    const auto invalid = static_cast<uint64_t>(ErrorCode::INVALID_ARGUMENT);
    bool refused = false;
    try {
        ctr::append(mm, Model{{"a", {"x"}}});
    }
    catch (const ErrorException& ex) {
        refused = static_cast<uint64_t>(error_code(ex.error())) == invalid;
    }
    CHECK(refused);
    CHECK(entries_of(mm) == entries_of(expected));

    // Upsert: the key's run replaced; a new key inserted in its place.
    ctr::upsert(mm, Model{{skey(200), {"only"}}, {skey(201), {"p", "q"}}});
    expected[skey(200)] = {"only"};
    expected[skey(201)] = {"p", "q"};
    CHECK(entries_of(mm) == entries_of(expected));

    // A slice as a source, by frames: ending at the key of the long run
    // (key 100: its run's rest is in the heads of the leaves after its own),
    // and starting at it.
    const auto all = entries_of(mm);
    for (auto [from, to]: {std::pair<uint64_t, uint64_t>{50, 101}, {100, 102}, {100, 101}, {0, 1}, {101, 1203}}) {
        INFO("source " << from << ".." << to);
        auto part = ctr::build(snp, MMap(), ctr_id(100 + from * 7 + to), ctr::source(mm, from, to));
        CHECK(entries_of(part) == Entries(all.begin() + from, all.begin() + to));
    }

    // Any range of values: a generated multimap of numbers.
    auto nm = ctr::build(snp, NMap(), ctr_id(11), vw::iota(0, 300) | vw::transform([](int c) {
        return std::pair(static_cast<uint64_t>(c), vw::iota(uint64_t{0}, static_cast<uint64_t>(c % 5)));
    }));
    CHECK(nm->size() == 300);
    CHECK((*ctr::get(nm, uint64_t{9}) | rng::to<std::vector<uint64_t>>()) == std::vector<uint64_t>{0, 1, 2, 3});
}

TEST_CASE("multimap: clone, split, concat", "[ctr-multimap]")
{
    auto store = create_memory_store();
    auto snp = store->master()->branch();
    const auto model = make_model(800);
    const auto all = entries_of(model);
    auto mm = ctr::build(snp, MMap(), ctr_id(20), model);

    auto copy = ctr::clone(snp, mm, ctr_id(21));
    CHECK(entries_of(copy) == all);

    for (uint64_t pos: {uint64_t{0}, uint64_t{1}, uint64_t{100}, uint64_t{101}, uint64_t{799}, uint64_t{800}}) {
        INFO("split at " << pos);
        auto part = ctr::clone(snp, mm, ctr_id(30 + pos));
        auto tail = ctr::split(snp, part, pos, ctr_id(2000 + pos));
        CHECK(entries_of(part) == Entries(all.begin(), all.begin() + pos));
        CHECK(entries_of(tail) == Entries(all.begin() + pos, all.end()));
        ctr::concat(part, tail);
        CHECK(entries_of(part) == all);
    }

    auto part = ctr::clone(snp, mm, ctr_id(40));
    auto tail = ctr::split_at_key(snp, part, skey(401), ctr_id(41));
    CHECK(ctr::back(part)->first == skey(400));
    CHECK(ctr::front(tail)->first == skey(402));
}

TEST_CASE("multimap: merges", "[ctr-multimap]")
{
    auto store = create_memory_store();
    auto snp = store->master()->branch();

    // Keys multiples of 2 and of 3; a key of both has both runs.
    Model ma, mb;
    for (int c = 0; c < 3000; c += 2) {
        ma[skey(c)] = {fmt::format("a{}", c)};
    }
    for (int c = 0; c < 3000; c += 3) {
        mb[skey(c)] = {fmt::format("b{}", c), fmt::format("b{}+", c)};
    }
    mb[skey(1500)] = std::vector<std::string>(3000, "long");
    auto a = ctr::build(snp, MMap(), ctr_id(50), ma);
    auto b = ctr::build(snp, MMap(), ctr_id(51), mb);

    auto union_of = [&](bool left) {
        Model m = left ? mb : ma;
        for (const auto& [k, v]: (left ? ma : mb)) {
            m[k] = v;
        }
        return m;
    };
    CHECK(entries_of(ctr::merge(snp, a, b, ctr_id(52))) == entries_of(union_of(true)));
    CHECK((ctr::set_union(a, b, ctr::keep_right) | rng::to<Model>()) == union_of(false));

    // combine: both runs, the left one first.
    auto both = ctr::merge(snp, a, b, ctr_id(53), ctr::combine([](const auto& l, const auto& r) {
        return vw::concat(l, r);
    }));
    Model expected = union_of(true);
    for (const auto& [k, v]: ma) {
        if (mb.contains(k)) {
            expected[k].insert(expected[k].end(), mb.at(k).begin(), mb.at(k).end());
        }
    }
    CHECK(entries_of(both) == entries_of(expected));

    Model inter, diff;
    for (const auto& [k, v]: ma) {
        (mb.contains(k) ? inter : diff)[k] = v;
    }
    CHECK((ctr::set_intersection(a, b) | rng::to<Model>()) == inter);
    CHECK((ctr::set_difference(a, b) | rng::to<Model>()) == diff);
}

// remove_all(from, to) with `from` after `to`: an empty range, nothing
// removed (the reversed iterators went to the removal of the leaves).
TEST_CASE("multimap: remove_all() of a reversed key range", "[ctr-multimap]")
{
    auto store = create_memory_store();
    auto snp = store->master()->branch();
    auto mm = create(snp, MMap(), ctr_id(3));
    const auto model = make_model(600);
    fill_by_upserts(mm, model);
    const auto expected = entries_of(model);
    std::string res = "accepted";
    try {
        CHECK_FALSE(mm->remove_all(U8StringView(skey(500)), U8StringView(skey(100))));
    }
    catch (const std::exception& ex) { res = ex.what(); }
    INFO(res);
    CHECK(res == "accepted");
    CHECK(entries_of(mm) == expected);
    CHECK(mm->remove_all(U8StringView(skey(100)), U8StringView(skey(100))) == false);
    CHECK(entries_of(mm) == expected);
}
