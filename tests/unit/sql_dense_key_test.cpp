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

// The laws of an index's key (memoria/sql/dense_key.hpp; docs/sql-tables-design.md,
// T3 as revised at T-e): the bytes' order is SQL's order of the values
// (compare(), value.hpp), of single columns and of tuples; equal values give
// equal bytes; a prefix orders before its extensions; a column's size is its
// bytes'; the RID reads back.

#include <memoria/sql/array.hpp>
#include <memoria/sql/dense_key.hpp>
#include <memoria/sql/json.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <deque>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

const TypeId kinds[] = {TypeId::boolean, TypeId::int2, TypeId::int4, TypeId::int8, TypeId::float8, TypeId::numeric,
                        TypeId::text, TypeId::bytea, TypeId::date, TypeId::timestamp, TypeId::interval};

struct Gen {
    std::mt19937_64 rng;
    std::deque<std::string> texts;

    int64_t edge_int()
    {
        const int64_t e[] = {0, 1, -1, 255, 256, -256, -257, std::numeric_limits<int64_t>::min(),
                             std::numeric_limits<int64_t>::max(), std::numeric_limits<int64_t>::min() + 1};
        switch (rng() % 4) {
            case 0: return e[rng() % std::size(e)];
            case 1: return int64_t(rng() % 1000) - 500;
            default: return int64_t(rng()) >> (rng() % 64);
        }
    }

    std::string_view text()
    {
        // Few letters, zero and 0xFF bytes: many equal values and prefixes.
        const char alphabet[] = {'a', 'b', '\0', '\xff', 'z'};
        std::string s(rng() % 6, '\0');
        for (auto& c: s) c = alphabet[rng() % 5];
        return texts.emplace_back(std::move(s));
    }

    Value value(TypeId t)
    {
        switch (t) {
            case TypeId::boolean: return Value::of_bool(rng() & 1);
            case TypeId::int2: return Value::of_int(t, int16_t(edge_int()));
            case TypeId::int4: return Value::of_int(t, int32_t(edge_int()));
            case TypeId::float8: {
                const double d[] = {0.0, -0.0, 1.5, -1.5, std::nan(""), std::numeric_limits<double>::infinity(),
                                    -std::numeric_limits<double>::infinity(), 1e-300, -1e300};
                return Value::of_float(t, rng() % 2 ? d[rng() % std::size(d)] : double(edge_int()) / 3.0);
            }
            case TypeId::numeric: {
                Numeric n;
                n.scale = int32_t(rng() % 39);
                n.coef = rng() % 3 ? i128(edge_int()) : i128(edge_int()) * i128(edge_int() | 1);
                return Value::of_numeric(n);
            }
            case TypeId::interval: {
                Interval iv;
                iv.months = int32_t(rng() % 25) - 12;
                iv.days = int32_t(rng() % 61) - 30;
                iv.us = int64_t(rng() % 5) * 3600'000'000ll - 7200'000'000ll;
                return Value::of_interval(iv);
            }
            case TypeId::text: case TypeId::bytea: return Value::of_text(t, text());
            default: return Value::of_int(t, edge_int());
        }
    }
};

std::string key_of(std::span<const Value> vals)
{
    std::string k;
    for (const auto& v: vals) dense::key_append(v, k);
    return k;
}

int sign(int x) { return (x > 0) - (x < 0); }

}

TEST_CASE("sql dense key: the bytes' order is SQL's, a column and tuples", "[sql-dense]")
{
    Gen g{std::mt19937_64(11), {}};
    for (TypeId t: kinds) {
        for (int i = 0; i < 4000; i++) {
            const Value a = g.value(t), b = g.value(t);
            const std::string ka = key_of(std::span<const Value>(&a, 1)), kb = key_of(std::span<const Value>(&b, 1));
            INFO("type " << int(t) << ": " << (format(a) ? *format(a) : "?") << " vs " << (format(b) ? *format(b) : "?"));
            REQUIRE(sign(ka.compare(kb)) == sign(compare(a, b)));
            CHECK(dense::key_column_size(ka, 0) == ka.size());
        }
    }
    // Tuples of two columns and a RID: lexicographic; a prefix first.
    for (int i = 0; i < 20000; i++) {
        const TypeId t0 = kinds[g.rng() % std::size(kinds)], t1 = kinds[g.rng() % std::size(kinds)];
        const Value a[] = {g.value(t0), g.value(t1)};
        const Value b[] = {g.value(t0), g.value(t1)};
        int expect = sign(compare(a[0], b[0]));
        if (!expect) expect = sign(compare(a[1], b[1]));
        const auto ka = key_of(a), kb = key_of(b);
        REQUIRE(sign(ka.compare(kb)) == expect);

        const auto pa = key_of(std::span<const Value>(a, 1));
        CHECK(ka.starts_with(pa));
        CHECK(pa.compare(ka) < 0);

        const int64_t rid = int64_t(g.rng() >> 1) >> (g.rng() % 63);
        std::string kr = ka;
        dense::key_append_int(rid, kr);
        const auto back = dense::key_rid(kr, 0);
        REQUIRE(back);
        CHECK(*back == rid);
        CHECK(dense::key_rid(kr, pa.size()) == back);
    }
}

TEST_CASE("sql dense key: equal values, one key; integers' edges", "[sql-dense]")
{
    auto one = [](const Value& v) { return key_of(std::span<const Value>(&v, 1)); };
    CHECK(one(Value::of_numeric(Numeric{15, 1})) == one(Value::of_numeric(Numeric{150, 2})));
    CHECK(one(Value::of_numeric(Numeric{-15, 1})) == one(Value::of_numeric(Numeric{-1500000, 6})));
    CHECK(one(Value::of_float(TypeId::float8, 0.0)) == one(Value::of_float(TypeId::float8, -0.0)));
    CHECK(one(Value::of_float(TypeId::float8, std::nan(""))) == one(Value::of_float(TypeId::float8, -std::nan(""))));
    CHECK(one(Value::of_text(TypeId::bpchar, "ab  ")) == one(Value::of_text(TypeId::text, "ab")));
    // A month is 30 days in an interval's order (PostgreSQL's).
    CHECK(one(Value::of_interval(Interval{0, 30, 0})) == one(Value::of_interval(Interval{0, 0, 1})));

    for (int64_t x: {int64_t(0), int64_t(1), int64_t(-1), std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()}) {
        std::string k;
        dense::key_append_int(x, k);
        CHECK(dense::key_int(k, 0) == x);
    }
    // Cut short: no column.
    std::string k;
    dense::key_append(Value::of_text(TypeId::text, "abc"), k);
    CHECK(dense::key_column_size(std::string_view(k).substr(0, k.size() - 1), 0) == 0);
}

TEST_CASE("sql dense key: NULL after every value, a column of its own", "[sql-dense]")
{
    Gen g{std::mt19937_64(17), {}};
    const Value null = Value::null_of(TypeId::int4);
    const std::string kn = key_of(std::span<const Value>(&null, 1));
    CHECK(dense::key_column_size(kn, 0) == kn.size());
    for (TypeId t: kinds) {
        for (int i = 0; i < 500; i++) {
            const Value a = g.value(t);
            CHECK(key_of(std::span<const Value>(&a, 1)) < kn);
            // In a tuple: (a, NULL) after (a, b), before (a', ...) for a' > a.
            const Value b = g.value(t);
            const Value with_null[] = {a, null};
            const Value with_b[] = {a, b};
            CHECK(key_of(with_b) < key_of(with_null));
            std::string kr = key_of(with_null);
            dense::key_append_int(42, kr);
            CHECK(dense::key_rid(kr, 0) == std::optional<int64_t>(42));
        }
    }
}

// docs/sql-gin-design.md, G1: jsonb's and arrays' keys, the same laws.
TEST_CASE("sql dense key: jsonb and arrays order as compareJsonbContainers and array_cmp", "[sql-dense]")
{
    if (!jsonb_supported()) SKIP("jsonb needs a newer Logos");
    std::mt19937_64 rng(5);
    std::deque<std::string> keep;
    // A JSON text: few keys and values, nested, empty containers, numbers of several scales.
    auto json = [&](this auto& self, int depth) -> std::string {
        const int k = int(rng() % (depth > 2 ? 6 : 9));
        const char* nums[] = {"0", "1", "1.0", "-1", "2.50", "100", "-0.001", "1e3"};
        const char* strs[] = {"\"\"", "\"a\"", "\"b\"", "\"ab\"", "\"a\\u00ff\""};
        const char* keys[] = {"a", "b", "aa", "c"};
        switch (k) {
            case 0: return "null";
            case 1: return rng() & 1 ? "true" : "false";
            case 2: case 3: return nums[rng() % std::size(nums)];
            case 4: case 5: return strs[rng() % std::size(strs)];
            case 6: case 7: {
                std::string s = "[";
                const size_t n = rng() % 4;
                for (size_t i = 0; i < n; i++) s += (i ? ", " : "") + self(depth + 1);
                return s + "]";
            }
            default: {
                std::string s = "{";
                const size_t n = rng() % 4;
                for (size_t i = 0; i < n; i++) s += std::string(i ? ", " : "") + "\"" + keys[rng() % std::size(keys)] + "\": " + self(depth + 1);
                return s + "}";
            }
        }
    };
    auto jsonb = [&]() {
        auto image = jsonb_in(json(0));
        REQUIRE(image);
        return Value::of_text(TypeId::jsonb, keep.emplace_back(std::move(*image)));
    };
    for (int i = 0; i < 20000; i++) {
        const Value a = jsonb(), b = jsonb();
        const auto ka = key_of(std::span<const Value>(&a, 1)), kb = key_of(std::span<const Value>(&b, 1));
        INFO(*format(a) << " vs " << *format(b));
        REQUIRE(sign(ka.compare(kb)) == sign(compare(a, b)));
        CHECK(dense::key_column_size(ka, 0) == ka.size());
        // A tuple of (jsonb, int): the jsonb column is skipped exactly.
        std::string kt = ka;
        dense::key_append_int(i, kt);
        CHECK(dense::key_rid(kt, dense::key_column_size(kt, 0)) == i);
    }
    // Arrays of integers and of text with NULLs: element-wise, NULL after every value, a
    // prefix first.
    Gen g{std::mt19937_64(7), {}};
    auto array = [&](TypeId elem) {
        ArrayBuilder ab(elem);
        const size_t n = g.rng() % 4;
        for (size_t i = 0; i < n; i++) {
            if (g.rng() % 5 == 0) ab.push(Value::null_of(elem));
            else ab.push(elem == TypeId::int4 ? Value::of_int(TypeId::int4, int32_t(g.rng() % 5) - 2) : g.value(TypeId::text));
        }
        return Value::of_text(TypeId::array, keep.emplace_back(std::move(ab).finish()));
    };
    for (TypeId elem: {TypeId::int4, TypeId::text}) {
        for (int i = 0; i < 20000; i++) {
            const Value a = array(elem), b = array(elem);
            const auto ka = key_of(std::span<const Value>(&a, 1)), kb = key_of(std::span<const Value>(&b, 1));
            INFO(*format(a) << " vs " << *format(b));
            REQUIRE(sign(ka.compare(kb)) == sign(compare(a, b)));
            CHECK(dense::key_column_size(ka, 0) == ka.size());
        }
    }
}
