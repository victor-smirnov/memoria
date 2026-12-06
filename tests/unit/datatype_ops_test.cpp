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

// The dense forms of the catalog's types (datatypes/catalog.hpp, DatatypeOps;
// docs/sql-tables-design.md, T4), their laws on every type that has one:
// from_writ then to_writ gives the value back; compare is dt_compare of the
// Writ values; equal is compare == 0; equal values hash equal; words is what
// from_writ wrote; the pad bytes are zero; a value of another type is refused.

#include <memoria/core/datatypes/catalog.hpp>
#include <memoria/core/datatypes/datatypes.hpp>
#include <memoria/core/tools/uid_256.hpp>
#include <memoria/core/tools/uid_64.hpp>
#include <memoria/core/tools/writ_datatypes.hpp>
#include <memoria/memoria_core.hpp>

#include <logos/writ/arena_string.hpp>
#include <logos/writ/document.hpp>
#include <logos/writ/typed_array.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstring>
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

std::vector<uint64_t> dense(const DatatypeOps& ops, lw::AnyVal v)
{
    std::vector<uint64_t> out;
    require_ok(ops.from_writ(v, out));
    return out;
}

// The laws over `values`, Writ values of `dt`.
void check_laws(const DatatypeDescr& dt, const std::vector<lw::AnyVal>& values)
{
    INFO(dt.name);
    const DatatypeOps* ops = datatype_ops(dt);
    REQUIRE(ops != nullptr);

    Doc doc;
    std::vector<std::vector<uint64_t>> forms;
    for (size_t c = 0; c < values.size(); c++) {
        INFO("value " << c);
        REQUIRE(dt_holds(dt, values[c]));
        auto w = dense(*ops, values[c]);
        REQUIRE(!w.empty());
        CHECK(ops->words(w.data()) == w.size());

        if (dt.form == WritForm::STRING || dt.form == WritForm::BYTES) {
            // The pad bytes past the body are zero.
            const size_t used = reinterpret_cast<const lw::ArenaString*>(w.data())->arena_size();
            const auto* bytes = reinterpret_cast<const uint8_t*>(w.data());
            for (size_t b = used; b < w.size() * 8; b++) {
                CHECK(bytes[b] == 0);
            }
        }

        // Back to Writ: the same value, and the same dense form again.
        lw::AnyVal back = require_ok(ops->to_writ(doc.arena(), w.data()));
        REQUIRE(dt_holds(dt, back));
        auto order = dt_compare(dt, back, values[c]);
        REQUIRE(order.has_value());
        CHECK(*order == 0);
        CHECK(dense(*ops, back) == w);

        forms.push_back(std::move(w));
    }

    for (size_t a = 0; a < values.size(); a++) {
        for (size_t b = 0; b < values.size(); b++) {
            INFO(a << " vs " << b);
            auto order = dt_compare(dt, values[a], values[b]);
            REQUIRE(order.has_value());
            const int c = ops->compare(forms[a].data(), forms[b].data());
            CHECK(c == sign(*order));
            CHECK(ops->equal(forms[a].data(), forms[b].data()) == (c == 0));
            if (c == 0) {
                CHECK(ops->hash(forms[a].data()) == ops->hash(forms[b].data()));
            }
        }
    }
}

template <typename DT, typename T>
std::vector<lw::AnyVal> ints(Doc& doc, uint32_t seed)
{
    std::mt19937_64 rng(seed);
    std::vector<T> vs{std::numeric_limits<T>::min(), std::numeric_limits<T>::max(), T(0), T(1)};
    if constexpr (std::is_signed_v<T>) {
        vs.push_back(T(-1));
    }
    for (int c = 0; c < 20; c++) {
        vs.push_back(static_cast<T>(rng()));
    }
    std::vector<lw::AnyVal> out;
    for (T v: vs) {
        out.push_back(require_ok(to_writ<DT>(doc.arena(), v)));
    }
    return out;
}

template <typename DT, typename T>
std::vector<lw::AnyVal> floats(Doc& doc, uint32_t seed)
{
    std::mt19937_64 rng(seed);
    using L = std::numeric_limits<T>;
    std::vector<T> vs{T(0), -T(0), T(1), T(-1), T(0.5), L::infinity(), -L::infinity(), L::quiet_NaN(),
                      -L::quiet_NaN(), L::min(), L::max(), L::lowest(), L::denorm_min(), L::epsilon()};
    std::uniform_real_distribution<T> d(T(-1e6), T(1e6));
    for (int c = 0; c < 16; c++) {
        vs.push_back(d(rng));
    }
    std::vector<lw::AnyVal> out;
    for (T v: vs) {
        out.push_back(require_ok(to_writ<DT>(doc.arena(), v)));
    }
    return out;
}

std::vector<std::string> byte_strings(uint32_t seed)
{
    std::mt19937_64 rng(seed);
    std::vector<std::string> vs{"", "a", "ab", "b", "abc", std::string(1, '\0'), std::string("a\0b", 3),
                                std::string(7, 'x'), std::string(8, 'x'), std::string(9, 'x'),
                                std::string(248, 'y'), std::string(249, 'y'), std::string(300, 'y'),
                                std::string(70000, 'z'), "\xff", "\xff\xfe"};
    for (int c = 0; c < 16; c++) {
        std::string s(rng() % 40, ' ');
        for (char& ch: s) {
            ch = char(rng() % 4 + 'a');
        }
        vs.push_back(s);
    }
    return vs;
}

lw::AnyVal byte_array(Doc& doc, const std::string& s)
{
    auto* arr = require_ok(lw::TypedArray<uint8_t>::create_from(doc.arena(), reinterpret_cast<const uint8_t*>(s.data()), s.size()));
    lw::AnyVal v;
    v.set_ref(arr);
    return v;
}

template <typename DT>
lw::AnyVal user_value(Doc& doc, const void* bytes) {
    return require_ok(detail::dt_user_value(doc.arena(), datatype_of<DT>().writ_code, bytes));
}

struct IntervalBytes {
    int64_t us;
    int32_t days;
    int32_t months;
};

}

TEST_CASE("dense forms: the types that have one", "[datatypes][dense]") {
    InitMemoriaCoreExplicit();

    for (const DatatypeDescr& dt: datatypes()) {
        INFO(dt.name);
        const bool none = dt.form == WritForm::DECIMAL || dt.form == WritForm::DOCUMENT || dt.form == WritForm::TUPLE;
        CHECK((datatype_ops(dt) == nullptr) == none);
    }
    CHECK(datatype_ops(TypeHash<UID256>::Value) == datatype_ops(TypeHash<Uid256>::Value));
    CHECK(datatype_ops(uint64_t(999'999'999)) == nullptr);
}

TEST_CASE("dense forms: integers and booleans", "[datatypes][dense]") {
    InitMemoriaCoreExplicit();
    Doc doc;
    check_laws(datatype_of<TinyInt>(), ints<TinyInt, int8_t>(doc, 1));
    check_laws(datatype_of<SmallInt>(), ints<SmallInt, int16_t>(doc, 2));
    check_laws(datatype_of<Integer>(), ints<Integer, int32_t>(doc, 3));
    check_laws(datatype_of<BigInt>(), ints<BigInt, int64_t>(doc, 4));
    check_laws(datatype_of<UTinyInt>(), ints<UTinyInt, uint8_t>(doc, 5));
    check_laws(datatype_of<USmallInt>(), ints<USmallInt, uint16_t>(doc, 6));
    check_laws(datatype_of<UInteger>(), ints<UInteger, uint32_t>(doc, 7));
    check_laws(datatype_of<UBigInt>(), ints<UBigInt, uint64_t>(doc, 8));
    check_laws(datatype_of<Boolean>(), {lw::AnyVal::pod_bool(false, uint8_t(lw::tc::WA_BOOL)),
                                        lw::AnyVal::pod_bool(true, uint8_t(lw::tc::WA_BOOL))});
}

TEST_CASE("dense forms: floats, -0 equal to 0, NaN above everything", "[datatypes][dense]") {
    InitMemoriaCoreExplicit();
    Doc doc;
    check_laws(datatype_of<Real>(), floats<Real, float>(doc, 11));
    check_laws(datatype_of<Double>(), floats<Double, double>(doc, 12));

    const DatatypeOps& ops = *datatype_ops(datatype_of<Double>());
    auto w = [&](double x) { return dense(ops, require_ok(detail::dt_make_f64(doc.arena(), x))); };
    CHECK(ops.compare(w(-0.0).data(), w(0.0).data()) == 0);
    CHECK(ops.compare(w(NAN).data(), w(INFINITY).data()) == 1);
    CHECK(ops.compare(w(NAN).data(), w(-NAN).data()) == 0);
}

TEST_CASE("dense forms: strings and bytes, bytewise then by length", "[datatypes][dense]") {
    InitMemoriaCoreExplicit();
    Doc doc;
    std::vector<lw::AnyVal> strings, bytes;
    for (const auto& s: byte_strings(21)) {
        strings.push_back(require_ok(detail::dt_make_str(doc.arena(), s)));
        bytes.push_back(byte_array(doc, s));
    }
    check_laws(datatype_of<Varchar>(), strings);
    check_laws(datatype_of<Binary>(), bytes);

    // A string's dense form is a Writ string's body: its view reads it.
    const DatatypeOps& ops = *datatype_ops(datatype_of<Varchar>());
    auto w = dense(ops, require_ok(detail::dt_make_str(doc.arena(), "row54321")));
    CHECK(w.size() == 2);   // a byte of length, 8 of text, padded
    CHECK(reinterpret_cast<const lw::ArenaString*>(w.data())->view() == "row54321");

    // Bytes are ordered by dt_compare (Writ does not order typed arrays).
    const DatatypeDescr& bin = datatype_of<Binary>();
    CHECK(dt_compare(bin, byte_array(doc, "ab"), byte_array(doc, "b")) == -1);
    CHECK(dt_compare(bin, byte_array(doc, "ab"), byte_array(doc, "a")) == 1);
    CHECK(dt_compare(bin, byte_array(doc, ""), byte_array(doc, "")) == 0);
    CHECK(!dt_holds(bin, require_ok(detail::dt_make_str(doc.arena(), "ab"))));
}

TEST_CASE("dense forms: user datatypes, temporal, UIDs and intervals", "[datatypes][dense]") {
    InitMemoriaCoreExplicit();
    Doc doc;
    std::mt19937_64 rng(31);

    std::vector<int64_t> ints{0, 1, -1, std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()};
    for (int c = 0; c < 16; c++) {
        ints.push_back(int64_t(rng()));
    }
    auto temporal = [&]<typename DT>() {
        std::vector<lw::AnyVal> vs;
        for (int64_t v: ints) {
            vs.push_back(user_value<DT>(doc, &v));
        }
        check_laws(datatype_of<DT>(), vs);
    };
    temporal.template operator()<Timestamp>();
    temporal.template operator()<TimestampWithTZ>();
    temporal.template operator()<Date>();
    temporal.template operator()<Time>();
    temporal.template operator()<TimeWithTZ>();

    std::vector<lw::AnyVal> u256, u64, uuid;
    for (int c = 0; c < 16; c++) {
        UID256 a(rng(), rng(), rng(), rng());
        a.set_type(UID256::Type::TYPE1);
        u256.push_back(user_value<Uid256>(doc, &a));
        uint64_t b = rng();
        u64.push_back(user_value<Uid64>(doc, &b));
        uint64_t c2[2] = {rng(), rng()};
        uuid.push_back(user_value<UUID>(doc, c2));
    }
    check_laws(datatype_of<Uid256>(), u256);
    check_laws(datatype_of<Uid64>(), u64);
    check_laws(datatype_of<UUID>(), uuid);

    std::vector<IntervalBytes> ivs{{0, 0, 0}, {0, 0, 1}, {0, 30, 0}, {86'400'000'000, 0, 0}, {0, 1, 0},
                                   {-1, 0, 0}, {0, 0, -1}, {1, 2, 3}, {0, 365, 0}, {0, 0, 12}};
    for (int c = 0; c < 16; c++) {
        ivs.push_back({int64_t(rng() % 1'000'000'000'000) - 500'000'000'000, int32_t(rng() % 1000) - 500,
                       int32_t(rng() % 100) - 50});
    }
    std::vector<lw::AnyVal> iv;
    for (const auto& x: ivs) {
        iv.push_back(user_value<Interval>(doc, &x));
    }
    check_laws(datatype_of<Interval>(), iv);

    // Equal by the span, as PostgreSQL's: '1 mon' = '30 days' = '720 hours'.
    const DatatypeDescr& idt = datatype_of<Interval>();
    CHECK(dt_compare(idt, iv[1], iv[2]) == 0);
    CHECK(dt_compare(idt, iv[3], iv[4]) == 0);
    CHECK(dt_compare(idt, iv[5], iv[0]) == -1);
}

TEST_CASE("dense forms: a value of another type is refused", "[datatypes][dense]") {
    InitMemoriaCoreExplicit();
    Doc doc;
    std::vector<uint64_t> out;
    lw::AnyVal str = require_ok(detail::dt_make_str(doc.arena(), "x"));
    lw::AnyVal big = require_ok(detail::dt_make_int(doc.arena(), 1000));
    lw::AnyVal f = require_ok(detail::dt_make_f64(doc.arena(), 0.1));

    CHECK(!datatype_ops(datatype_of<Integer>())->from_writ(str, out));
    CHECK(!datatype_ops(datatype_of<TinyInt>())->from_writ(big, out));   // out of range
    CHECK(!datatype_ops(datatype_of<Real>())->from_writ(f, out));        // not exact in a float
    CHECK(!datatype_ops(datatype_of<Varchar>())->from_writ(big, out));
    CHECK(!datatype_ops(datatype_of<Binary>())->from_writ(str, out));
    CHECK(!datatype_ops(datatype_of<Date>())->from_writ(big, out));
    CHECK(!datatype_ops(datatype_of<Boolean>())->from_writ(big, out));
    CHECK(out.empty());
}
