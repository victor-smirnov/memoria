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

// The laws of the datatypes' value model (core/datatypes/dt_values.hpp,
// docs/ctr-api-design.md, section 3), checked on every datatype: one generic
// check, instantiated for each, over values given in their order.

#include <memoria/core/datatypes/datatypes.hpp>
#include <memoria/core/datatypes/writ_key_dt.hpp>
#include <memoria/core/datatypes/writ_doc_dt.hpp>
#include <memoria/core/datatypes/catalog.hpp>
#include <memoria/core/tools/writ_keys.hpp>
#include <memoria/core/tools/writ_documents.hpp>
#include <memoria/core/tools/uuid.hpp>
#include <memoria/core/tools/uid_256.hpp>

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <logos/writ/document.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <format>
#include <limits>
#include <map>
#include <ranges>
#include <string>
#include <unordered_set>
#include <vector>

using namespace memoria;
namespace writ = logos::writ;

namespace {

// ---------------------------------------------------------------------------
// The static laws of a datatype's kinds and spans.

template <typename DT>
consteval bool static_laws()
{
    using View  = DTViewT<DT>;
    using Ref   = DTRef<DT>;
    using Value = DTValue<DT>;
    using SpanT = DTSpan<DT>;

    // Law 1.
    static_assert(std::regular<Value>);
    static_assert(std::equality_comparable<Ref>);
    static_assert(std::equality_comparable_with<Ref, Value>);
    static_assert(std::equality_comparable_with<Ref, View>);
    if constexpr (std::three_way_comparable<View>) {
        static_assert(std::totally_ordered<Value>);
        static_assert(std::three_way_comparable<Ref>);
        static_assert(std::totally_ordered_with<Ref, Value>);
    }
    static_assert(std::is_nothrow_copy_constructible_v<View>);
    static_assert(std::is_nothrow_copy_constructible_v<Ref>);
    static_assert(std::is_nothrow_move_constructible_v<Ref>);

    // Law 5.
    static_assert(std::same_as<std::common_reference_t<Ref, Value&>, Value>);
    static_assert(std::common_reference_with<Ref&&, Value&>);

    // Spans.
    static_assert(std::ranges::random_access_range<SpanT>);
    static_assert(std::ranges::sized_range<SpanT>);
    static_assert(std::ranges::view<SpanT>);
    static_assert(!std::ranges::borrowed_range<SpanT>);
    static_assert(std::same_as<std::ranges::range_value_t<SpanT>, Value>);
    if constexpr (FixedSizeDataType<DT>) {
        static_assert(std::ranges::contiguous_range<SpanT>);
        static_assert(std::same_as<std::ranges::range_reference_t<SpanT>, const View&>);
        static_assert(std::same_as<Ref, View> && std::same_as<Value, View>);
    }
    else {
        static_assert(std::same_as<std::ranges::range_reference_t<SpanT>, Ref>);
        static_assert(std::derived_from<Ref, View>);
    }
    return true;
}

static_assert(static_laws<BigInt>());
static_assert(static_laws<UBigInt>());
static_assert(static_laws<Integer>());
static_assert(static_laws<Double>());
static_assert(static_laws<Boolean>());
static_assert(static_laws<UUID>());
static_assert(static_laws<UID256>());
static_assert(static_laws<Varchar>());
static_assert(static_laws<WritKey>());
static_assert(static_laws<WritDoc>());

static_assert(std::same_as<DTValue<Varchar>, std::string>);
static_assert(std::same_as<DTValue<WritKey>, DTOwned<WritKey>>);
static_assert(std::same_as<DTRef<Varchar>, HeldView<Varchar>>);
static_assert(std::same_as<DTRef<BigInt>, int64_t>);

// ---------------------------------------------------------------------------
// The dynamic laws, over views given in their order (strictly increasing for
// an ordered datatype; distinct otherwise), and pairs of equal values of
// different images.

template <typename DT>
void check_laws(const std::vector<DTViewT<DT>>& views,
                const std::vector<std::pair<DTViewT<DT>, DTViewT<DT>>>& equal_pairs = {})
{
    using View  = DTViewT<DT>;
    using Value = DTValue<DT>;

    constexpr bool ordered = std::three_way_comparable<View>;

    // A deque: a vector of bools has no bools to refer to.
    std::deque<Value> values;
    for (const auto& v: views) {
        values.push_back(dt_value<DT>(v));
    }

    // The views in memory of their own, as a leaf keeps them.
    std::unique_ptr<View[]> storage(new View[views.size()]);
    std::ranges::copy(views, storage.get());

    // Refs without a holder: their memory is the views' own.
    auto ref = [](const View& v) { return make_dt_ref<DT>(nullptr, v); };

    for (size_t i = 0; i < views.size(); i++) {
        INFO("value " << i << ": " << fmt::format("{}", views[i]));

        // Law 2: the round trip.
        CHECK(dt_view<DT>(values[i]) == views[i]);
        CHECK(Value(dt_view<DT>(values[i])) == values[i]);
        CHECK(dt_value<DT>(ref(views[i])) == values[i]);

        // Law 1: a copy is equal, and stays equal to the original.
        Value copy = values[i];
        CHECK(copy == values[i]);

        // Law 4: one hash for every kind.
        const size_t h = DTHash<DT>{}(views[i]);
        CHECK(DTHash<DT>{}(values[i]) == h);
        CHECK(DTHash<DT>{}(ref(views[i])) == h);
        CHECK(std::hash<Value>{}(values[i]) == h);

        // Law 6: one text for every kind.
        const std::string text = fmt::format("{}", views[i]);
        CHECK(fmt::format("{}", values[i]) == text);
        CHECK(fmt::format("{}", ref(views[i])) == text);

        for (size_t j = 0; j < views.size(); j++) {
            INFO("other " << j);

            // Law 3: comparisons of any two kinds agree with the views'.
            const bool eq = i == j;
            CHECK((views[i] == views[j]) == eq);
            CHECK((values[i] == values[j]) == eq);
            CHECK((ref(views[i]) == values[j]) == eq);
            CHECK((values[i] == ref(views[j])) == eq);
            CHECK((ref(views[i]) == views[j]) == eq);
            CHECK((ref(views[i]) == ref(views[j])) == eq);
            CHECK(DTEqual<DT>{}(values[i], ref(views[j])) == eq);

            if constexpr (ordered) {
                const auto order = i <=> j;
                CHECK((views[i] <=> views[j]) == order);
                CHECK((values[i] <=> values[j]) == order);
                CHECK((ref(views[i]) <=> values[j]) == order);
                CHECK((values[i] <=> ref(views[j])) == order);
                CHECK((ref(views[i]) <=> ref(views[j])) == order);
                CHECK(DTLess<DT>{}(ref(views[i]), values[j]) == (i < j));
            }
        }
    }

    // Law 4: transparent lookup of values by views and refs.
    std::unordered_set<Value, DTHash<DT>, DTEqual<DT>> set(values.begin(), values.end());
    CHECK(set.size() == values.size());
    for (const auto& v: views) {
        CHECK(set.contains(v));
        CHECK(set.contains(ref(v)));
    }

    for (const auto& [a, b]: equal_pairs) {
        INFO("equal values of other images: " << fmt::format("{}", a));
        CHECK(a == b);
        CHECK(dt_value<DT>(a) == dt_value<DT>(b));
        CHECK(DTHash<DT>{}(a) == DTHash<DT>{}(b));
        CHECK(set.contains(a) == set.contains(b));
    }

    // Spans of the views: a range of refs, to values.
    DTSpan<DT> span(nullptr, Span<const View>(storage.get(), views.size()));
    CHECK(span.size() == views.size());
    CHECK(std::ranges::distance(span) == static_cast<std::ptrdiff_t>(views.size()));
    CHECK(std::ranges::equal(span, values));

    auto copied = span | std::ranges::to<std::vector>();
    static_assert(std::same_as<decltype(copied), std::vector<Value>>);
    CHECK(std::ranges::equal(copied, values));

    if (!views.empty()) {
        CHECK(span.front() == values.front());
        CHECK(span.back() == values.back());
        CHECK(span[views.size() / 2] == values[views.size() / 2]);
        CHECK(std::ranges::equal(span.subspan(1), values | std::views::drop(1)));
        CHECK(std::ranges::equal(span.first(1), values | std::views::take(1)));
        CHECK(std::ranges::equal(span.last(1), values | std::views::drop(values.size() - 1)));
        CHECK(span.subspan(views.size() + 5).empty());
    }

    if constexpr (ordered) {
        CHECK(std::ranges::is_sorted(span));
        auto reversed = span | std::views::reverse | std::ranges::to<std::vector>();
        std::ranges::sort(reversed);
        CHECK(std::ranges::equal(reversed, values));
        for (size_t i = 0; i < views.size(); i++) {
            CHECK(std::ranges::lower_bound(span, views[i]) - span.begin() == static_cast<std::ptrdiff_t>(i));
        }
    }
}

// ---------------------------------------------------------------------------
// Writ values.

template <typename T>
T ok(Expected<T>&& r)
{
    if (!r) {
        FAIL(fmt::format("{}", r.error()));
    }
    return std::move(*r);
}

struct WritValues {
    writ::WritCtr doc = *writ::WritCtr::make(4096);

    writ::AnyVal i(int64_t v) { return ok(detail::dt_make_int(doc.arena(), v)); }
    writ::AnyVal d(double v) { return ok(detail::dt_make_f64(doc.arena(), v)); }
    writ::AnyVal s(std::string_view v) { return ok(detail::dt_make_str(doc.arena(), v)); }
};

std::vector<uint64_t> doc_words(int64_t v)
{
    auto doc = *writ::WritCtr::make(256);
    doc.set_root(*doc.make_int(v));
    auto image = ok(writ_image(doc));
    auto bytes = writ_image_bytes(image);
    std::vector<uint64_t> words(bytes.size() / sizeof(uint64_t));
    std::memcpy(words.data(), bytes.data(), bytes.size());
    return words;
}

using CtrID = ApiProfileCtrID<CoreApiProfile>;

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

}

TEST_CASE("dt laws: integers, reals, booleans", "[dt-laws]")
{
    check_laws<BigInt>({std::numeric_limits<int64_t>::min(), -5, 0, 1, 1ll << 40, std::numeric_limits<int64_t>::max()});
    check_laws<UBigInt>({0, 1, 1ull << 63, std::numeric_limits<uint64_t>::max()});
    check_laws<Integer>({-7, 0, 7});
    check_laws<Double>({-std::numeric_limits<double>::infinity(), -1.5, 0.0, 1e-300, 2.0});
    check_laws<Boolean>({false, true});
}

TEST_CASE("dt laws: UUID and UID256", "[dt-laws]")
{
    check_laws<UUID>({UUID(0, 0), UUID(0, 1), UUID(1, 0), UUID(~0ull, ~0ull)});
    check_laws<UID256>({UID256(0, 0, 0, 0), UID256(1, 0, 0, 0), UID256(0, 0, 0, 1), UID256(5, 5, 5, 5)});
}

TEST_CASE("dt laws: Varchar", "[dt-laws]")
{
    std::vector<std::string> strings{"", "a", "a\x01", "ab", std::string(100, 'b'), "\xff"};
    std::vector<U8StringView> views(strings.begin(), strings.end());
    check_laws<Varchar>(views);

    // The value type is std::string: a ref converts to it, and compares with it.
    HeldView<Varchar> ref(nullptr, views[3]);
    std::string s = ref;
    CHECK(s == "ab");
    CHECK(ref == std::string("ab"));
    CHECK(ref < std::string("b"));
    CHECK(std::format("{}", ref) == "ab");
}

TEST_CASE("dt laws: WritKey, with -0.0 and +0.0 one key of two images", "[dt-laws]")
{
    WritValues v;
    const auto& str = datatype_of<Varchar>();
    const auto& dbl = datatype_of<Double>();

    std::vector<WritKeyImage> strings{
        ok(writ_key_image(str, v.s(""))), ok(writ_key_image(str, v.s("a"))),
        ok(writ_key_image(str, v.s("ab"))), ok(writ_key_image(str, v.s(std::string(100, 'b'))))
    };
    std::vector<WritKeyView> string_views;
    for (const auto& k: strings) {
        string_views.push_back(k.view());
    }
    check_laws<WritKey>(string_views);

    auto minus_zero = ok(writ_key_image(dbl, v.d(-0.0)));
    auto plus_zero = ok(writ_key_image(dbl, v.d(0.0)));
    REQUIRE(minus_zero.words() != plus_zero.words());

    std::vector<WritKeyImage> doubles{
        ok(writ_key_image(dbl, v.d(-1.5))), plus_zero, ok(writ_key_image(dbl, v.d(2.0)))
    };
    std::vector<WritKeyView> double_views;
    for (const auto& k: doubles) {
        double_views.push_back(k.view());
    }
    check_laws<WritKey>(double_views, {{minus_zero.view(), plus_zero.view()}});
}

TEST_CASE("dt laws: WritDoc", "[dt-laws]")
{
    std::vector<std::vector<uint64_t>> docs{doc_words(1), doc_words(2), doc_words(1ll << 50)};
    std::vector<WritDocView> views;
    for (const auto& d: docs) {
        views.push_back(WritDocView(d.data(), d.size()));
    }
    check_laws<WritDoc>(views);
}

TEST_CASE("dt laws: the spans of a container's chunks", "[dt-laws]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto strings = create(snp, Map<Varchar, Varchar>(), ctr_id(1));
        auto numbers = create(snp, Map<BigInt, BigInt>(), ctr_id(2));

        std::map<std::string, std::string> model;
        for (int c = 0; c < 50; c++) {
            auto k = fmt::format("key-{:03}", c);
            auto v = fmt::format("value-{}", c * c);
            strings->upsert_key(k, v);
            numbers->upsert_key(c, c * 10);
            model[k] = v;
        }

        // Keys and values of a chunk, zipped: entries with structured bindings,
        // and owned copies of them.
        auto chunk = strings->first_entry();
        auto keys = chunk->keys();
        auto values = chunk->values();
        REQUIRE(keys.size() == model.size());

        size_t n = 0;
        for (auto [k, v]: std::views::zip(keys, values)) {
            CHECK(model.at(std::string(k)) == v);
            n++;
        }
        CHECK(n == model.size());

        auto copy = std::views::zip(keys, values) | std::ranges::to<std::map<std::string, std::string>>();
        CHECK(copy == model);

        // A ref outlives its chunk and span: it keeps the leaf.
        DTRef<Varchar> first = keys[0];
        chunk = decltype(chunk){};
        keys = decltype(keys){};
        values = decltype(values){};
        CHECK(first == "key-000");

        // Fixed-size: the leaf's memory itself.
        auto nchunk = numbers->first_entry();
        auto nkeys = nchunk->keys();
        static_assert(std::ranges::contiguous_range<decltype(nkeys)>);
        CHECK(std::ranges::equal(nkeys, std::views::iota(int64_t{0}, int64_t{50})));
        CHECK(std::ranges::data(nkeys) == nkeys.storage().data());
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}
