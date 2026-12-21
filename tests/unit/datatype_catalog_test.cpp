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

// The datatype catalog (datatypes/catalog.hpp): every type is found, the
// static order of each orderable type (operator< of its view, which the
// packed structures search with) agrees with the Writ order, values travel
// to Writ and back, and conversion is strict.

#include <memoria/core/datatypes/catalog.hpp>
#include <memoria/core/datatypes/datatypes.hpp>
#include <memoria/core/datatypes/writ_doc_dt.hpp>
#include <memoria/core/datatypes/writ_key_dt.hpp>
#include <memoria/core/tools/writ_keys.hpp>
#include <memoria/core/tools/writ_datatypes.hpp>
#include <memoria/memoria_core.hpp>

#include <logos/writ/document.hpp>
#include <logos/writ/text_parser.hpp>
#include <logos/writ/compound_types.hpp>
#include <logos/writ/object_array.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace memoria;
namespace lw = logos::writ;
using memoria::tests::require_ok;

namespace {

struct Doc {
    lw::WritCtr ctr = std::move(*lw::WritCtr::make());
    lw::Arena& arena() { return ctr.arena(); }
};

int sign(int v) { return (v > 0) - (v < 0); }

// For every pair of `values`: the Writ order of their Writ values is the
// order of operator<, and each comes back from Writ as it went.
template <typename DT>
void check_order(const std::vector<DTTViewType<DT>>& values)
{
    const DatatypeDescr& dt = datatype_of<DT>();
    REQUIRE(dt.has(DTCap::ORDERED));

    Doc doc;
    std::vector<lw::AnyVal> wv;
    for (const auto& v: values) {
        lw::AnyVal av = require_ok(to_writ<DT>(doc.arena(), v));
        REQUIRE(dt_holds(dt, av));
        auto back = from_writ<DT>(av);
        REQUIRE(back.has_value());
        CHECK(*back == v);
        wv.push_back(av);
    }

    for (size_t a = 0; a < values.size(); a++) {
        for (size_t b = 0; b < values.size(); b++) {
            int expected = (values[b] < values[a]) - (values[a] < values[b]);
            auto order = dt_compare(dt, wv[a], wv[b]);
            REQUIRE(order.has_value());
            INFO(dt.name << ": " << a << " vs " << b);
            CHECK(sign(*order) == expected);
        }
    }
}

template <typename T>
std::vector<T> int_values(uint32_t seed)
{
    std::mt19937_64 rng(seed);
    std::vector<T> out{std::numeric_limits<T>::min(), std::numeric_limits<T>::max(), T(0), T(1)};
    if constexpr (std::is_signed_v<T>) {
        out.push_back(T(-1));
    }
    for (int c = 0; c < 24; c++) {
        out.push_back(static_cast<T>(rng()));
    }
    return out;
}

}

TEST_CASE("catalog: every type is found by its hash and its name", "[datatypes][catalog]") {
    InitMemoriaCoreExplicit();

    for (const DatatypeDescr& dt: datatypes()) {
        CHECK(find_datatype(dt.type_hash) == &dt);
        CHECK(find_datatype(std::string_view(dt.name)) == &dt);
        if (dt.form == WritForm::USER) {
            INFO(dt.name);
            REQUIRE(lw::find_user_datatype(dt.writ_code) != nullptr);
            CHECK(lw::find_user_datatype(dt.writ_code)->size == dt.size);
        }
    }

    CHECK(find_datatype(TypeHash<UID256>::Value) == find_datatype(TypeHash<Uid256>::Value));
    CHECK(find_datatype("UID64") == find_datatype("Uid64"));
    CHECK(datatype_of<Uid256>().writ_code == WRIT_UID256_CODE);
    CHECK(datatype_of<Uid64>().writ_code == WRIT_UID64_CODE);
    CHECK(find_datatype("NoSuchType") == nullptr);
    CHECK(!datatype_of<WritDoc>().has(DTCap::ORDERED));
}

TEST_CASE("catalog: the static order is the Writ order", "[datatypes][catalog]") {
    InitMemoriaCoreExplicit();

    check_order<TinyInt>(int_values<int8_t>(1));
    check_order<UTinyInt>(int_values<uint8_t>(2));
    check_order<SmallInt>(int_values<int16_t>(3));
    check_order<USmallInt>(int_values<uint16_t>(4));
    check_order<Integer>(int_values<int32_t>(5));
    check_order<UInteger>(int_values<uint32_t>(6));
    check_order<BigInt>(int_values<int64_t>(7));
    check_order<UBigInt>(int_values<uint64_t>(8));

    check_order<Boolean>({false, true});

    // Floats without NaN: operator< does not order it, Writ orders it highest.
    check_order<Double>({0.0, -0.0, 1.5, -1.5, 1e300, -1e300, 0.1,
        std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::denorm_min()});
    check_order<Real>({0.0f, -0.0f, 1.5f, -1.5f, 3e38f, 0.1f, std::numeric_limits<float>::infinity()});

    std::vector<std::string> strings{"", "a", "ab", "b", "abc", "\xff", "Z", std::string("a\0b", 3)};
    std::vector<U8StringView> svs;
    for (auto& s: strings) svs.emplace_back(s);
    check_order<Varchar>(svs);

    auto i64 = int_values<int64_t>(9);
    check_order<Timestamp>(i64);
    check_order<TimestampWithTZ>(i64);
    check_order<Date>(i64);
    check_order<TimeWithTZ>(i64);
    check_order<Time>(i64);

    std::mt19937_64 rng(11);
    std::vector<UUID> uuids{UUID(), UUID(0, 1), UUID(1, 0), UUID(~0ull, ~0ull)};
    for (int c = 0; c < 16; c++) uuids.emplace_back(rng() % 4, rng());
    check_order<UUID>(uuids);

    std::vector<UID64> uid64s;
    for (int c = 0; c < 16; c++) uid64s.push_back(UID64::from_raw(rng()));
    check_order<Uid64>(uid64s);
    check_order<UID64>(uid64s);
}

TEST_CASE("catalog: Writ orders NaN highest, as one value", "[datatypes][catalog]") {
    Doc doc;
    const DatatypeDescr& dt = datatype_of<Double>();
    auto nan = require_ok(to_writ<Double>(doc.arena(), std::numeric_limits<double>::quiet_NaN()));
    auto inf = require_ok(to_writ<Double>(doc.arena(), std::numeric_limits<double>::infinity()));
    CHECK(dt_compare(dt, nan, inf) == 1);
    CHECK(dt_compare(dt, inf, nan) == -1);
    CHECK(dt_compare(dt, nan, nan) == 0);
}

TEST_CASE("catalog: conversion is strict", "[datatypes][catalog]") {
    InitMemoriaCoreExplicit();
    Doc doc;
    auto& ar = doc.arena();

    auto i = [&](int64_t v) { return require_ok(lw::make_i64_in(ar, v)); };
    auto u = [&](uint64_t v) { return require_ok(detail::dt_make_uint(ar, v)); };
    auto f64 = [&](double v) { return require_ok(detail::dt_make_f64(ar, v)); };
    auto f32 = [&](float v) { return require_ok(detail::dt_make_f32(ar, v)); };
    auto boolean = lw::AnyVal::pod_bool(true, uint8_t(lw::tc::WA_BOOL));
    auto str = require_ok(lw::make_str_in(ar, "text"));

    auto converts = [&](const DatatypeDescr& dt, lw::AnyVal v) {
        auto r = dt_convert(dt, ar, v);
        return r.has_value() && dt_holds(dt, *r);
    };

    // Integers between widths, in range.
    CHECK(converts(datatype_of<TinyInt>(), i(-128)));
    CHECK_FALSE(converts(datatype_of<TinyInt>(), i(128)));
    CHECK(converts(datatype_of<UTinyInt>(), i(255)));
    CHECK_FALSE(converts(datatype_of<UTinyInt>(), i(-1)));
    CHECK(converts(datatype_of<UBigInt>(), u(~0ull)));
    CHECK_FALSE(converts(datatype_of<BigInt>(), u(~0ull)));
    CHECK(converts(datatype_of<BigInt>(), u(5)));

    // No float to an integer, not even an integral one.
    CHECK_FALSE(converts(datatype_of<BigInt>(), f64(2.0)));

    // An integer to a float only when exact.
    CHECK(converts(datatype_of<Double>(), i(int64_t(1) << 53)));
    CHECK_FALSE(converts(datatype_of<Double>(), i((int64_t(1) << 53) + 1)));
    CHECK(converts(datatype_of<Real>(), i(1 << 24)));
    CHECK_FALSE(converts(datatype_of<Real>(), i((1 << 24) + 1)));
    CHECK_FALSE(converts(datatype_of<Double>(), u(~0ull)));

    // A double to a float only when exact; the result is in the type's width.
    auto half = require_ok(dt_convert(datatype_of<Real>(), ar, f64(0.5)));
    CHECK(lw::is_ref_of(half, lw::tc::F32));
    CHECK_FALSE(converts(datatype_of<Real>(), f64(0.1)));
    auto widened = require_ok(dt_convert(datatype_of<Double>(), ar, f32(0.1f)));
    CHECK(lw::is_ref_of(widened, lw::tc::F64));

    // A bool only from a bool, a string only from a string.
    CHECK(converts(datatype_of<Boolean>(), boolean));
    CHECK_FALSE(converts(datatype_of<Boolean>(), i(1)));
    CHECK(converts(datatype_of<Varchar>(), str));
    CHECK_FALSE(converts(datatype_of<Varchar>(), i(1)));
    CHECK_FALSE(converts(datatype_of<BigInt>(), str));

    // A user datatype only from itself.
    auto ts = require_ok(to_writ<Timestamp>(ar, 1000));
    CHECK(converts(datatype_of<Timestamp>(), ts));
    CHECK_FALSE(converts(datatype_of<Date>(), ts));
    CHECK_FALSE(converts(datatype_of<Timestamp>(), i(1000)));

    // No order across types.
    CHECK_FALSE(dt_compare(datatype_of<BigInt>(), i(1), f64(1.0)).has_value());
    CHECK_FALSE(dt_compare(datatype_of<Timestamp>(), ts, i(1000)).has_value());
    CHECK_FALSE(dt_compare(datatype_of<WritDoc>(), str, str).has_value());

    auto err = dt_convert(datatype_of<TinyInt>(), ar, f64(1.5));
    REQUIRE_FALSE(err.has_value());
    CHECK(to_string(err.error()).find("a float does not convert") != std::string::npos);
}


// WritTuple (12.1, C10 of docs/sql-engine-design.md): an array of ordered values,
// ordered element by element, a prefix before its extensions; a map anywhere in it
// is not a tuple (Writ does not order maps).
TEST_CASE("catalog: tuples are arrays of ordered values, ordered element by element", "[datatypes][catalog]") {
    InitMemoriaCoreExplicit();
    const DatatypeDescr& dt = datatype_of<WritTuple>();
    CHECK(dt.has(DTCap::ORDERED));
    CHECK(dt.form == WritForm::TUPLE);

    std::vector<lw::WritCtr> docs;
    auto val = [&](std::string_view text) {
        docs.push_back(require_ok(lw::text_parse(text)));
        return docs.back().root();
    };

    CHECK(dt_holds(dt, val("[1, \"a\", [2, null], 1.5]")));
    CHECK(dt_holds(dt, val("[]")));
    CHECK_FALSE(dt_holds(dt, val("1")));
    CHECK_FALSE(dt_holds(dt, val("[1, {a: 1}]")));
    CHECK_FALSE(dt_holds(dt, val("[[{a: 1}]]")));

    // In order: null first, a prefix before its extensions, then element by element.
    const std::vector<std::string_view> ordered{
        "[]", "[null]", "[null, 5]", "[1]", "[1, \"a\"]", "[1, \"a\", 0]", "[1, \"b\"]", "[2, \"a\"]", "[\"a\"]",
    };
    std::vector<WritKeyImage> keys;
    for (auto text: ordered) {
        keys.push_back(require_ok(writ_key_image(dt, val(text))));
        require_ok(writ_key_check(dt, keys.back().view()));
    }
    for (size_t a = 0; a < keys.size(); a++) {
        for (size_t b = 0; b < keys.size(); b++) {
            INFO(ordered[a] << " vs " << ordered[b]);
            CHECK(keys[a].view().compare(keys[b].view()) == (a < b ? -1 : (a > b ? 1 : 0)));
            CHECK(sign(*dt_compare(dt, writ_key_value(keys[a].view()), writ_key_value(keys[b].view()))) == (a < b ? -1 : (a > b ? 1 : 0)));
        }
    }
    // Equal values, equal keys: an integer whatever its width, a decimal whatever its scale.
    CHECK(require_ok(writ_key_image(dt, val("[1, 2.50m]"))).view() == require_ok(writ_key_image(dt, val("[1, 2.5m]"))).view());
    CHECK_FALSE(writ_key_image(dt, val("[{a: 1}]")).has_value());
}

// WritKeyBuilder: an image made in place equals the compactified one's value, is
// a valid image, and the builder takes the next key after start().
TEST_CASE("catalog: keys built in place are keys", "[datatypes][catalog]") {
    InitMemoriaCoreExplicit();
    const DatatypeDescr& dt = datatype_of<WritTuple>();
    auto b = require_ok(WritKeyBuilder::make(64));

    // [i, s, 2.5m] in `ar`.
    auto tuple = [](lw::Arena& ar, int64_t i, std::string_view s) {
        auto* arr = require_ok(lw::ObjectArray::create(ar, 3));
        require_ok(arr->push_back(require_ok(lw::make_i64_in(ar, i)), ar));
        require_ok(arr->push_back(require_ok(lw::make_str_in(ar, s)), ar));
        auto* d = require_ok(lw::Decimal::create(ar, 25, 1, false));
        lw::AnyVal dv;
        dv.set_ref(d);
        require_ok(arr->push_back(dv, ar));
        lw::AnyVal a;
        a.set_ref(arr);
        return a;
    };
    const std::string long_text(500, 'x');
    for (auto [i, text]: std::vector<std::pair<int64_t, std::string_view>>{{1, "a"}, {-7, ""}, {int64_t(1) << 60, long_text}}) {
        INFO(i << " " << text.size());
        Doc doc;
        const auto compact = require_ok(writ_key_image(dt, tuple(doc.arena(), i, text)));
        auto* ar = require_ok(b.start(64 + text.size() * 2 + 256));
        const WritKeyView k = require_ok(b.finish(dt, tuple(*ar, i, text)));
        require_ok(writ_key_check(dt, k));
        CHECK(k == compact.view());
        CHECK(k.hash() == compact.view().hash());
    }
    auto* ar = require_ok(b.start());
    CHECK_FALSE(b.finish(dt, require_ok(lw::make_i64_in(*ar, 1))).has_value());
    CHECK_FALSE(b.finish(datatype_of<WritDoc>(), tuple(*ar, 1, "a")).has_value());
}
