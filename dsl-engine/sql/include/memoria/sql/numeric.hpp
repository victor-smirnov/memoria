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

// SQL's numeric, PostgreSQL's (docs/sql-numeric-design.md): a decimal of up to
// 131,072 digits before the point and 16,383 after, and NaN, Infinity and
// -Infinity, with PostgreSQL's arithmetic and digits.
//
// Two forms of a finite value (N1). The short form, a 128-bit coefficient and
// a scale 0..38, holds every value of at most 38 digits; the long form,
// PostgreSQL's base-10000 digits, the others. A finite value that fits the
// short form is short (canonical): the forms tell nothing about the value but
// its size. A long value's digits live elsewhere (a TextPool, a row, a key),
// as a string's bytes do: a Numeric is a view, made owned by own().

#pragma once

#include <memoria/sql/text_pool.hpp>

#include <memoria/core/error.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace memoria::sql {

using i128 = __int128;

struct Numeric {
    enum class Kind: uint8_t { finite, nan, pinf, ninf };

    // The long form's digits: the weight of the first base-10000 digit
    // (int32, little-endian), then the digits (int16 each), without leading
    // or trailing zero digits; at least one digit.
    struct Long {
        const char* bytes;
        uint32_t size;
    };

    union {
        i128 coef{};   // the short form: the value × 10^scale
        Long lng;
    };
    int32_t scale{};   // digits after the point: the display scale
    Kind kind{Kind::finite};
    bool is_long{};
    bool negative{};   // the long form's sign
    // The rest of the 32 bytes, zero: a zeroed numeric (a Value's default) is
    // one 32-byte store, not five (docs/sql-numeric-design.md, N6).
    uint8_t reserved_[9]{};

    static constexpr int32_t MAX_DIGITS = 38;   // the short form's
    static constexpr int32_t MAX_PRECISION = 1000;   // numeric(p, s): 1 <= p <= 1000
    static constexpr int32_t MIN_SCALE = -1000;      // -1000 <= s <= 1000
    static constexpr int32_t MAX_SCALE = 1000;

    static Numeric of_int(int64_t v) noexcept { return Numeric{v, 0}; }
    static Numeric of_i128(i128 v, TextPool& pool);
    static Numeric nan() noexcept { Numeric n; n.kind = Kind::nan; return n; }
    static Numeric pinf() noexcept { Numeric n; n.kind = Kind::pinf; return n; }
    static Numeric ninf() noexcept { Numeric n; n.kind = Kind::ninf; return n; }

    // numeric_in: NaN, [+-]Infinity, [+-]inf (any case), decimal with an
    // exponent and `_` between digits, integers in 0x, 0o, 0b; PostgreSQL's
    // errors (22P02, 22003).
    static Expected<Numeric> parse(std::string_view text, TextPool& pool);
    // `digits` significant digits (15: float8's DBL_DIG; 6: float4's FLT_DIG);
    // NaN and the infinities as themselves.
    static Expected<Numeric> of_double(double v, TextPool& pool, int digits = 15);

    bool is_special() const noexcept { return kind != Kind::finite; }
    bool is_nan() const noexcept { return kind == Kind::nan; }
    bool is_inf() const noexcept { return kind == Kind::pinf || kind == Kind::ninf; }
    bool is_short() const noexcept { return kind == Kind::finite && !is_long; }

    // numeric_out: no exponent, `scale` digits after the point.
    std::string text() const;
    double to_double() const noexcept;
    // Rounded half away from zero, as PostgreSQL's numeric to integer casts;
    // `type` names the target in the errors ("bigint", "integer", ...).
    Expected<int64_t> to_int64(std::string_view type = "bigint") const;
    // The value as an i128 when it is an integer that fits (generate_series'
    // counters, keys); nullopt otherwise.
    std::optional<i128> integral() const noexcept;

    // -1, 0, 1 (an infinity's sign; NaN: 0).
    int sign() const noexcept;
    // The short form without trailing zeros of the fraction.
    Numeric normalized() const noexcept;
};

// The digits of a long value into `pool` (a Value kept past its statement's
// pool); a short or special value as it is.
Numeric own(Numeric a, TextPool& pool);

// PostgreSQL's operators and functions, its result scales and errors.
Expected<Numeric> add(Numeric a, Numeric b, TextPool& pool);
Expected<Numeric> sub(Numeric a, Numeric b, TextPool& pool);
Expected<Numeric> mul(Numeric a, Numeric b, TextPool& pool);
Expected<Numeric> div(Numeric a, Numeric b, TextPool& pool);        // select_div_scale's scale
Expected<Numeric> div_trunc(Numeric a, Numeric b, TextPool& pool);  // div(a, b): the integer quotient
Expected<Numeric> mod(Numeric a, Numeric b, TextPool& pool);
Expected<Numeric> power_of(Numeric a, Numeric b, TextPool& pool);
Expected<Numeric> sqrt_of(Numeric a, TextPool& pool);
Expected<Numeric> exp_of(Numeric a, TextPool& pool);
Expected<Numeric> ln_of(Numeric a, TextPool& pool);
Expected<Numeric> log_of(Numeric base, Numeric a, TextPool& pool);  // log(b, x)
Expected<Numeric> gcd(Numeric a, Numeric b, TextPool& pool);
Expected<Numeric> lcm(Numeric a, Numeric b, TextPool& pool);
Expected<Numeric> factorial(int64_t n, TextPool& pool);
Expected<Numeric> round(Numeric a, int32_t scale, TextPool& pool);
Expected<Numeric> trunc(Numeric a, int32_t scale, TextPool& pool);
Expected<Numeric> ceil(Numeric a, TextPool& pool);
Expected<Numeric> floor(Numeric a, TextPool& pool);
Expected<Numeric> trim_scale(Numeric a, TextPool& pool);
// numeric(p, s): the value rounded to s digits after the point, and no more
// than p - s before it (22003); NaN fits, an infinity does not.
Expected<Numeric> apply_typmod(Numeric a, int32_t precision, int32_t scale, TextPool& pool);
std::optional<int32_t> scale_of(Numeric a) noexcept;       // NULL (nullopt) for NaN and the infinities
std::optional<int32_t> min_scale_of(Numeric a) noexcept;
// var_pop, var_samp, stddev_pop, stddev_samp of n values (n > 0; a sample's
// n > 1) of sum `sum_x` and sum of squares `sum_x2`: PostgreSQL's
// numeric_stddev_internal; NaN when a sum is NaN or infinite.
// An aggregate's running sums: exact and unbounded, as PostgreSQL's NumericVar
// accumulators (a sum of squares past numeric's range, a square's scale past
// 16383); `checked` makes such a value a numeric or 22003.
Expected<Numeric> accum_add(Numeric sum, Numeric x, TextPool& pool);
Expected<Numeric> accum_add_square(Numeric sum2, Numeric x, TextPool& pool);
Expected<Numeric> checked(Numeric a, TextPool& pool);
Expected<Numeric> variance(int64_t n, Numeric sum_x, Numeric sum_x2, bool sample, bool root, TextPool& pool);
Numeric neg(Numeric a) noexcept;
Numeric abs(Numeric a) noexcept;
Numeric sign_of(Numeric a) noexcept;                         // sign(): -1, 0, 1, NaN
// -Infinity < every number < Infinity < NaN; NaN equals NaN.
int compare(Numeric a, Numeric b) noexcept;
uint64_t hash(Numeric a) noexcept;                  // equal values (1.0 = 1.00) hash equal

// A numeric in a Writ document (docs/sql-json-design.md, R2): a user datatype
// of variable size, PostgreSQL's NumericVar. Its bytes: kind (u8: Kind), sign
// (u8: 1 negative), 0 (u16), display scale (i32), then for a finite value
// the weight of the first digit (i32) and the base-10000 digits (i16 each,
// no leading or trailing zero digit; zero has none).
inline constexpr uint32_t NumericWritHeader = 12;
void numeric_writ_bytes(const Numeric& a, std::string& out);
// nullptr when `p` is a numeric's bytes, else why not.
const char* numeric_writ_check(const uint8_t* p, uint32_t len) noexcept;
// The numeric of checked bytes: a view of them when long (valid while they are).
Numeric numeric_of_writ(const uint8_t* p, uint32_t len) noexcept;

}
