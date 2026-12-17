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

// A SQL value in the executor (docs/sql-engine-design.md, 6.1): a type, a
// null flag and the value in its physical form. A string's bytes live
// elsewhere (a batch's value table, a statement's text pool): a Value is a
// view, copied into storage where it is kept.

#pragma once

#include <memoria/sql/datetime.hpp>
#include <memoria/sql/numeric.hpp>
#include <memoria/sql/types.hpp>

#include <memoria/core/error.hpp>

#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>

namespace memoria::sql {

struct Value {
    TypeId type{TypeId::unknown};
    bool null{true};
    union {
        bool b;
        int64_t i;
        double f;
        Numeric n;
        Interval iv;   // over n's coefficient: rows keep an interval as a numeric's cells
    };
    std::string_view s;

    Value() noexcept: n{} {}

    static Value null_of(TypeId t) noexcept { Value v; v.type = t; return v; }
    static Value of_bool(bool x) noexcept { Value v; v.type = TypeId::boolean; v.null = false; v.b = x; return v; }
    static Value of_int(TypeId t, int64_t x) noexcept { Value v; v.type = t; v.null = false; v.i = x; return v; }
    static Value of_float(TypeId t, double x) noexcept { Value v; v.type = t; v.null = false; v.f = x; return v; }
    static Value of_numeric(Numeric x) noexcept { Value v; v.type = TypeId::numeric; v.null = false; v.n = x; return v; }
    static Value of_text(TypeId t, std::string_view x) noexcept { Value v; v.type = t; v.null = false; v.s = x; return v; }
    static Value of_interval(Interval x) noexcept { Value v; v.type = TypeId::interval; v.null = false; v.iv = x; return v; }
};

// PostgreSQL's text of a value (float8out, numeric_out, boolout: t/f); nullopt
// for NULL.
std::optional<std::string> format(const Value& v);

// extra_float_digits (F66), PostgreSQL's float8out's: above 0 the shortest
// text that reads back; 0 and below `%.*g` of 15 (real: 6) plus it digits.
// The thread's, as PostgreSQL's GUC is the backend's: a Database sets it from
// the session's setting when a statement runs and when its rows are read.
void set_extra_float_digits(int n) noexcept;
int extra_float_digits() noexcept;

// The order of two non-null values of one type (text: bytes, the C
// collation; float: NaN after everything, as PostgreSQL).
int compare(const Value& a, const Value& b) noexcept;
// G15: under a collation (memoria/sql/collation.hpp's id): a string's by it,
// any other value's as above.
int compare(const Value& a, const Value& b, uint16_t coll) noexcept;
// Equal values of one type hash equal (1.0 = 1.00, -0.0 = 0.0, char(n)'s pads).
uint64_t hash(const Value& v) noexcept;
// Equality of grouping and DISTINCT: nulls equal each other.
bool same(const Value& a, const Value& b) noexcept;

// A value converted to a type, PostgreSQL's cast: `assignment` is the
// conversion into a column (varchar(n)'s overlong value an error), not an
// explicit CAST (which truncates).
Expected<Value> cast(const Value& v, SqlType to, TextPool& pool, bool assignment = false);

// A typed value from its text (the input function of the type).
Expected<Value> parse_value(std::string_view text, SqlType t, TextPool& pool);

// PostgreSQL's integer range checks.
Expected<int64_t> check_range(TypeId t, int64_t v);

// A time's fraction rounded to `mod` digits (time(p), timestamp(p)); mod < 0: as it is.
int64_t round_time(int64_t us, int32_t mod) noexcept;

// btrim/ltrim/rtrim's: `s` without its leading (`left`) and trailing
// (`right`) characters found in `chars`, by UTF-8 characters (Q-R36: by bytes,
// a multibyte character was cut apart).
std::string_view trim_chars(std::string_view s, std::string_view chars, bool left, bool right) noexcept;

// An interval's typmod with fields (Q-R35; PostgreSQL's INTERVAL_TYPMOD): the
// fields' range in the high half, SECOND's precision in the low (0xFFFF:
// none); without fields the precision alone, as before (-1: none).
enum class IvRange: int32_t {
    none, year, month, day, hour, minute, second, year_month, day_hour, day_minute, day_second,
    hour_minute, hour_second, minute_second
};
int32_t iv_mod(IvRange r, int32_t precision) noexcept;
IvRange iv_range_of(int32_t mod) noexcept;
int32_t iv_precision_of(int32_t mod) noexcept;   // -1: none
std::string_view iv_range_name(IvRange r) noexcept;   // "day to second"; "" for none
std::optional<IvRange> iv_range_named(std::string_view name) noexcept;
// A value restricted to the typmod: the fields below the range's lowest
// dropped, the seconds rounded to the precision (AdjustIntervalForTypmod).
Interval iv_restrict(Interval v, int32_t mod) noexcept;
// An interval's text read under the typmod: a bare number is of the range's
// lowest field ('1' YEAR is a year), MINUTE TO SECOND's 'm:s' is minutes and
// seconds (DecodeInterval's).
std::string iv_text_for(std::string_view text, int32_t mod);

}
