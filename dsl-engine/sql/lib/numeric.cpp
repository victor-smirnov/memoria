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

// SQL's numeric (docs/sql-numeric-design.md). The short form's fast paths
// (add, sub, mul, mod, compare, hash, typmod) are here; everything else, and
// a fast path's overflow, goes through PostgreSQL's NumericVar functions
// (pg_numeric.inc, its license in its header): the digits are PostgreSQL's.

#include <memoria/sql/numeric.hpp>
#include <memoria/sql/database.hpp>

#include <algorithm>
#include <cassert>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>

namespace memoria::sql {

namespace pgn {
#include "pg_numeric.inc"
}

namespace numeric_detail {
// Tests turn the short form's fast paths off to check them against the long
// path (law 3).
thread_local bool fast_paths = true;
}

namespace {

using u128 = unsigned __int128;
using pgn::NumericDigit;
using pgn::int64;

constexpr i128 pow10(int n) noexcept
{
    i128 r = 1;
    for (int i = 0; i < n; i++) {
        r *= 10;
    }
    return r;
}

struct Pow10 {
    i128 v[39];
    constexpr Pow10(): v{} { for (int i = 0; i <= 38; i++) v[i] = pow10(i); }
};
constexpr Pow10 P10;

constexpr i128 LIMIT = pow10(38);   // the short form: |coef| < 10^38

i128 iabs(i128 v) noexcept { return v < 0 ? -v : v; }

bool fast() noexcept { return numeric_detail::fast_paths; }

Unexpected sql_error(std::string_view state, std::string_view message)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{} (SQLSTATE {})", message, state);
}

// The first error the port reported since the last call, cleared.
std::optional<Unexpected> port_error()
{
    if (!pgn::pgn_error.state) {
        return std::nullopt;
    }
    auto e = pgn::pgn_error.detail[0] ? sql_error_detail(pgn::pgn_error.state, pgn::pgn_error.message, pgn::pgn_error.detail)
                                      : sql_error(pgn::pgn_error.state, pgn::pgn_error.message);
    pgn::pgn_error = pgn::PgnError{};
    return e;
}

// A NumericVar that frees its digits.
struct Var {
    pgn::NumericVar v;

    Var() noexcept { std::memset(&v, 0, sizeof(v)); }
    ~Var() { pgn::free_var(&v); }
    Var(const Var&) = delete;
    Var& operator=(const Var&) = delete;

    pgn::NumericVar* operator->() noexcept { return &v; }
    pgn::NumericVar* p() noexcept { return &v; }
};

int special_sign(Numeric::Kind k) noexcept
{
    switch (k) {
        case Numeric::Kind::nan: return NUMERIC_NAN;
        case Numeric::Kind::pinf: return NUMERIC_PINF;
        case Numeric::Kind::ninf: return NUMERIC_NINF;
        default: return NUMERIC_POS;
    }
}

// A short value's base-10000 digits.
void short_to_var(i128 coef, int32_t scale, Var& out)
{
    const bool neg = coef < 0;
    const u128 m = u128(iabs(coef));
    out->dscale = scale;
    out->sign = neg ? NUMERIC_NEG : NUMERIC_POS;
    if (m == 0) {
        out->ndigits = 0;
        out->weight = 0;
        out->sign = NUMERIC_POS;
        return;
    }
    const u128 p = u128(P10.v[scale]);
    u128 ip = m / p;
    const u128 fp = m % p;
    NumericDigit ig[12];
    int ni = 0;
    while (ip > 0) {
        ig[ni++] = NumericDigit(ip % 10000);
        ip /= 10000;
    }
    const int nf = (scale + 3) / 4;
    pgn::alloc_var(out.p(), ni + nf);
    for (int i = 0; i < ni; i++) {
        out->digits[i] = ig[ni - 1 - i];
    }
    for (int k = 0; k < nf; k++) {
        const int below = scale - 4 * (k + 1);   // decimal digits after this group
        NumericDigit g;
        if (below >= 0) {
            g = NumericDigit((fp / u128(P10.v[below])) % 10000);
        }
        else {
            g = NumericDigit((fp % u128(P10.v[4 + below])) * u128(P10.v[-below]));
        }
        out->digits[ni + k] = g;
    }
    out->weight = ni - 1;
    pgn::strip_var(out.p());
    out->dscale = scale;
}

void to_var(const Numeric& a, Var& out)
{
    if (a.is_special()) {
        out->sign = special_sign(a.kind);
        out->ndigits = 0;
        out->weight = 0;
        out->dscale = 0;
        return;
    }
    if (!a.is_long) {
        short_to_var(a.coef, a.scale, out);
        return;
    }
    int32_t weight;
    std::memcpy(&weight, a.lng.bytes, 4);
    const int n = int((a.lng.size - 4) / 2);
    pgn::alloc_var(out.p(), n);
    if (n > 0) {
        std::memcpy(out->digits, a.lng.bytes + 4, size_t(n) * 2);
    }
    out->weight = weight;
    out->sign = a.negative ? NUMERIC_NEG : NUMERIC_POS;
    out->dscale = a.scale;
}

// The short form of a stripped finite value, when it has one.
std::optional<i128> var_to_short(const pgn::NumericVar& v) noexcept
{
    if (v.dscale > Numeric::MAX_DIGITS) {
        return std::nullopt;
    }
    const int dscale = v.dscale;
    i128 ip = 0;      // the integer part
    i128 frac = 0;    // the fraction × 10^dscale
    for (int i = 0; i < v.ndigits; i++) {
        const int pos = v.weight - i;   // the digit's power of 10000
        const NumericDigit d = v.digits[i];
        if (pos >= 0) {
            // ip × 10000^... : the digits are in order, so Horner's.
            if (__builtin_mul_overflow(ip, i128(10000), &ip) || __builtin_add_overflow(ip, i128(d), &ip)) {
                return std::nullopt;
            }
        }
        else {
            const int below = dscale - 4 * (-pos);   // decimal digits after this group
            if (d == 0) continue;
            if (below >= 0) {
                frac += i128(d) * P10.v[below];
            }
            else if (below > -4 && d % NumericDigit(P10.v[-below]) == 0) {
                frac += i128(d) / P10.v[-below];
            }
            else {
                return std::nullopt;   // digits past the display scale: kept as they are
            }
        }
    }
    // An integer part below the first digit's power (weight > ndigits - 1).
    for (int pos = v.weight - v.ndigits; pos >= 0; pos--) {
        if (__builtin_mul_overflow(ip, i128(10000), &ip)) {
            return std::nullopt;
        }
    }
    i128 c;
    if (__builtin_mul_overflow(ip, P10.v[dscale], &c) || __builtin_add_overflow(c, frac, &c) || c >= LIMIT) {
        return std::nullopt;
    }
    return v.sign == NUMERIC_NEG ? -c : c;
}

// A result: special, short (when it fits) or long (its digits in `pool`);
// PostgreSQL's make_result, its range check included.
Expected<Numeric> from_var(Var& r, TextPool& pool, bool checked = true)
{
    if (auto e = port_error()) {
        return std::move(*e);
    }
    if (r->sign == NUMERIC_NAN) return Numeric::nan();
    if (r->sign == NUMERIC_PINF) return Numeric::pinf();
    if (r->sign == NUMERIC_NINF) return Numeric::ninf();
    pgn::strip_var(r.p());
    if (r->ndigits == 0) {
        r->weight = 0;
        r->sign = NUMERIC_POS;
    }
    if (checked && (r->weight > NUMERIC_WEIGHT_MAX || r->weight < INT16_MIN || r->dscale > NUMERIC_DSCALE_MAX)) {
        return sql_error("22003", "value overflows numeric format");
    }
    if (auto c = var_to_short(r.v)) {
        return Numeric{*c, r->dscale};
    }
    std::string bytes(4 + size_t(r->ndigits) * 2, '\0');
    const int32_t w = r->weight;
    std::memcpy(bytes.data(), &w, 4);
    if (r->ndigits > 0) {
        std::memcpy(bytes.data() + 4, r->digits, size_t(r->ndigits) * 2);
    }
    const std::string_view kept = pool.keep(std::move(bytes));
    Numeric n;
    n.lng = Numeric::Long{kept.data(), uint32_t(kept.size())};
    n.scale = r->dscale;
    n.is_long = true;
    n.negative = r->sign == NUMERIC_NEG;
    return n;
}

void clear_port_error() noexcept { pgn::pgn_error = pgn::PgnError{}; }

// coef × 10^n, nullopt past the short form.
std::optional<i128> scale_up(i128 coef, int n) noexcept
{
    if (n > 38) {
        return coef == 0 ? std::optional<i128>(0) : std::nullopt;
    }
    i128 r;
    if (__builtin_mul_overflow(coef, P10.v[n], &r) || iabs(r) >= LIMIT) {
        return std::nullopt;
    }
    return r;
}

i128 div_round(i128 num, i128 den) noexcept
{
    i128 q = num / den;
    const i128 r = num % den;
    if (iabs(r) * 2 >= iabs(den)) {
        q += (num < 0) == (den < 0) ? 1 : -1;
    }
    return q;
}

int sign_rank(const Numeric& a) noexcept
{
    switch (a.kind) {
        case Numeric::Kind::ninf: return 0;
        case Numeric::Kind::finite: return 1;
        case Numeric::Kind::pinf: return 2;
        case Numeric::Kind::nan: return 3;
    }
    return 1;
}

// The PostgreSQL wrapper's shape: two finite operands through a var function.
template <typename Fn>
Expected<Numeric> binary(Numeric a, Numeric b, TextPool& pool, Fn&& fn)
{
    clear_port_error();
    Var x, y, r;
    to_var(a, x);
    to_var(b, y);
    fn(x, y, r);
    return from_var(r, pool);
}

template <typename Fn>
Expected<Numeric> unary(Numeric a, TextPool& pool, Fn&& fn)
{
    clear_port_error();
    Var x, r;
    to_var(a, x);
    fn(x, r);
    return from_var(r, pool);
}

Unexpected division_by_zero() { return sql_error("22012", "division by zero"); }

int get_min_scale(const pgn::NumericVar& v) noexcept
{
    int last = v.ndigits - 1;
    while (last >= 0 && v.digits[last] == 0) {
        last--;
    }
    if (last < 0) {
        return 0;
    }
    int min_scale = (last - v.weight) * DEC_DIGITS;
    if (min_scale <= 0) {
        return 0;
    }
    NumericDigit d = v.digits[last];
    while (d % 10 == 0) {
        min_scale--;
        d /= 10;
    }
    return min_scale;
}

}

// ---- the value

Numeric Numeric::of_i128(i128 v, TextPool& pool)
{
    if (iabs(v) < LIMIT) {
        return Numeric{v, 0};
    }
    clear_port_error();
    Var r;
    pgn::int128_to_numericvar(v, r.p());
    return *from_var(r, pool);
}

Expected<Numeric> Numeric::parse(std::string_view text, TextPool& pool)
{
    // numeric_in.
    const std::string str(text);
    const char* cp = str.c_str();
    while (*cp && std::isspace(static_cast<unsigned char>(*cp))) cp++;
    const char* numstart = cp;
    int sign = NUMERIC_POS;
    if (*cp == '+') {
        cp++;
    }
    else if (*cp == '-') {
        sign = NUMERIC_NEG;
        cp++;
    }
    auto invalid = [&]() {
        return sql_error("22P02", "invalid input syntax for type numeric: \"" + str + "\"");
    };
    auto rest_is_space = [](const char* p) {
        for (; *p; p++) {
            if (!std::isspace(static_cast<unsigned char>(*p))) return false;
        }
        return true;
    };
    if (!std::isdigit(static_cast<unsigned char>(*cp)) && *cp != '.') {
        Numeric r;
        if (strncasecmp(numstart, "NaN", 3) == 0) {
            r = nan();
            cp = numstart + 3;
        }
        else if (strncasecmp(cp, "Infinity", 8) == 0) {
            r = sign == NUMERIC_POS ? pinf() : ninf();
            cp += 8;
        }
        else if (strncasecmp(cp, "inf", 3) == 0) {
            r = sign == NUMERIC_POS ? pinf() : ninf();
            cp += 3;
        }
        else {
            return invalid();
        }
        if (!rest_is_space(cp)) return invalid();
        return r;
    }
    int base = 10;
    if (cp[0] == '0') {
        switch (cp[1]) {
            case 'x': case 'X': base = 16; break;
            case 'o': case 'O': base = 8; break;
            case 'b': case 'B': base = 2; break;
            default: break;
        }
    }
    clear_port_error();
    Var v;
    if (base == 10) {
        if (!pgn::set_var_from_str(str.c_str(), cp, v.p(), &cp, nullptr)) {
            return *port_error();
        }
        v->sign = sign;
    }
    else if (!pgn::set_var_from_non_decimal_integer_str(str.c_str(), cp + 2, sign, base, v.p(), &cp, nullptr)) {
        return *port_error();
    }
    if (!rest_is_space(cp)) return invalid();
    return from_var(v, pool);
}

Expected<Numeric> Numeric::of_double(double v, TextPool& pool, int digits)
{
    if (std::isnan(v)) return nan();
    if (std::isinf(v)) return v > 0 ? pinf() : ninf();
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*g", digits, v);
    clear_port_error();
    Var r;
    const char* end;
    if (!pgn::set_var_from_str(buf, buf, r.p(), &end, nullptr)) {
        return *port_error();
    }
    return from_var(r, pool);
}

std::string Numeric::text() const
{
    switch (kind) {
        case Kind::nan: return "NaN";
        case Kind::pinf: return "Infinity";
        case Kind::ninf: return "-Infinity";
        case Kind::finite: break;
    }
    if (is_long) {
        Var v;
        to_var(*this, v);
        char* s = pgn::get_str_from_var(v.p());
        std::string r(s);
        pgn::pfree(s);
        return r;
    }
    u128 v = u128(iabs(coef));
    std::string digits;
    do {
        digits.push_back(char('0' + int(v % 10)));
        v /= 10;
    } while (v > 0);
    while (int(digits.size()) <= scale) {
        digits.push_back('0');
    }
    std::reverse(digits.begin(), digits.end());
    std::string r = coef < 0 ? "-" : "";
    r.append(digits, 0, digits.size() - size_t(scale));
    if (scale > 0) {
        r.push_back('.');
        r.append(digits, digits.size() - size_t(scale));
    }
    return r;
}

double Numeric::to_double() const noexcept
{
    switch (kind) {
        case Kind::nan: return std::nan("");
        case Kind::pinf: return HUGE_VAL;
        case Kind::ninf: return -HUGE_VAL;
        case Kind::finite: break;
    }
    return std::strtod(text().c_str(), nullptr);
}

Expected<int64_t> Numeric::to_int64(std::string_view type) const
{
    if (kind == Kind::nan) {
        return sql_error("0A000", std::string("cannot convert NaN to ") + std::string(type));
    }
    if (is_inf()) {
        return sql_error("0A000", std::string("cannot convert infinity to ") + std::string(type));
    }
    if (!is_long) {
        const i128 r = scale == 0 ? coef : div_round(coef, P10.v[scale]);
        if (r <= i128(INT64_MAX) && r >= i128(INT64_MIN)) {
            return int64_t(r);
        }
    }
    else {
        clear_port_error();
        Var v;
        to_var(*this, v);
        pgn::round_var(v.p(), 0);
        int64 r;
        if (pgn::numericvar_to_int64(v.p(), &r)) {
            return int64_t(r);
        }
    }
    return sql_error("22003", std::string(type) + " out of range");
}

std::optional<i128> Numeric::integral() const noexcept
{
    if (!is_short()) {
        return std::nullopt;
    }
    if (coef % P10.v[scale] != 0) {
        return std::nullopt;
    }
    return coef / P10.v[scale];
}

int Numeric::sign() const noexcept
{
    switch (kind) {
        case Kind::nan: return 0;
        case Kind::pinf: return 1;
        case Kind::ninf: return -1;
        case Kind::finite: break;
    }
    if (is_long) {
        return lng.size > 4 ? (negative ? -1 : 1) : 0;
    }
    return coef < 0 ? -1 : coef > 0;
}

Numeric Numeric::normalized() const noexcept
{
    if (!is_short()) {
        return *this;
    }
    Numeric r = *this;
    while (r.scale > 0 && r.coef % 10 == 0) {
        r.coef /= 10;
        r.scale--;
    }
    return r;
}

Numeric own(Numeric a, TextPool& pool)
{
    if (a.kind == Numeric::Kind::finite && a.is_long) {
        const std::string_view kept = pool.keep(std::string(a.lng.bytes, a.lng.size));
        a.lng = Numeric::Long{kept.data(), uint32_t(kept.size())};
    }
    return a;
}

// ---- arithmetic

Expected<Numeric> add(Numeric a, Numeric b, TextPool& pool)
{
    // The short form first, the operand of the smaller scale scaled up (none
    // at equal scales, a sum's usual case).
    if (a.is_short() && b.is_short() && fast()) {
        i128 x = a.coef, y = b.coef, c;
        int s = a.scale;
        bool ok = true;
        if (a.scale < b.scale) {
            s = b.scale;
            auto u = scale_up(x, s - a.scale);
            ok = bool(u);
            x = u.value_or(0);
        }
        else if (b.scale < a.scale) {
            auto u = scale_up(y, s - b.scale);
            ok = bool(u);
            y = u.value_or(0);
        }
        if (ok && !__builtin_add_overflow(x, y, &c) && iabs(c) < LIMIT) {
            return Numeric{c, s};
        }
    }
    if (a.is_special() || b.is_special()) {
        if (a.is_nan() || b.is_nan()) return Numeric::nan();
        if (a.kind == Numeric::Kind::pinf) return b.kind == Numeric::Kind::ninf ? Numeric::nan() : Numeric::pinf();
        if (a.kind == Numeric::Kind::ninf) return b.kind == Numeric::Kind::pinf ? Numeric::nan() : Numeric::ninf();
        return b;
    }
    return binary(a, b, pool, [](Var& x, Var& y, Var& r) { pgn::add_var(x.p(), y.p(), r.p()); });
}

Expected<Numeric> sub(Numeric a, Numeric b, TextPool& pool)
{
    return add(a, neg(b), pool);
}

Expected<Numeric> mul(Numeric a, Numeric b, TextPool& pool)
{
    if (a.is_special() || b.is_special()) {
        if (a.is_nan() || b.is_nan()) return Numeric::nan();
        // An infinity times a value of sign s: NaN for 0, else the product's sign.
        const int s = a.sign() * b.sign();
        if (s == 0) return Numeric::nan();
        return s > 0 ? Numeric::pinf() : Numeric::ninf();
    }
    if (fast() && a.is_short() && b.is_short()) {
        i128 c;
        const int s = a.scale + b.scale;
        // Coefficients of 64 bits multiply without the 128-bit overflow check.
        const bool narrow = a.coef == i128(int64_t(a.coef)) && b.coef == i128(int64_t(b.coef));
        const bool fits = narrow ? (c = i128(int64_t(a.coef)) * int64_t(b.coef), true)
                                 : !__builtin_mul_overflow(a.coef, b.coef, &c);
        if (s <= Numeric::MAX_DIGITS && fits && iabs(c) < LIMIT) {
            return Numeric{c, s};
        }
    }
    return binary(a, b, pool, [](Var& x, Var& y, Var& r) {
        pgn::mul_var(x.p(), y.p(), r.p(), x->dscale + y->dscale);
        if (r->dscale > NUMERIC_DSCALE_MAX) {
            pgn::round_var(r.p(), NUMERIC_DSCALE_MAX);
        }
    });
}

Expected<Numeric> div(Numeric a, Numeric b, TextPool& pool)
{
    if (a.is_special() || b.is_special()) {
        if (a.is_nan() || b.is_nan()) return Numeric::nan();
        if (a.is_inf()) {
            if (b.is_special()) return Numeric::nan();
            const int s = b.sign();
            if (s == 0) return division_by_zero();
            return (s > 0) == (a.kind == Numeric::Kind::pinf) ? Numeric::pinf() : Numeric::ninf();
        }
        return Numeric::of_int(0);
    }
    if (b.sign() == 0) {
        return division_by_zero();
    }
    return binary(a, b, pool, [](Var& x, Var& y, Var& r) {
        const int rscale = pgn::select_div_scale(x.p(), y.p());
        pgn::div_var(x.p(), y.p(), r.p(), rscale, true, true);
    });
}

Expected<Numeric> div_trunc(Numeric a, Numeric b, TextPool& pool)
{
    if (a.is_special() || b.is_special()) {
        if (a.is_nan() || b.is_nan()) return Numeric::nan();
        if (a.is_inf()) {
            if (b.is_special()) return Numeric::nan();
            const int s = b.sign();
            if (s == 0) return division_by_zero();
            return (s > 0) == (a.kind == Numeric::Kind::pinf) ? Numeric::pinf() : Numeric::ninf();
        }
        return Numeric::of_int(0);
    }
    if (b.sign() == 0) {
        return division_by_zero();
    }
    return binary(a, b, pool, [](Var& x, Var& y, Var& r) {
        pgn::div_var(x.p(), y.p(), r.p(), 0, false, true);
    });
}

Expected<Numeric> mod(Numeric a, Numeric b, TextPool& pool)
{
    if (a.is_special() || b.is_special()) {
        if (a.is_nan() || b.is_nan()) return Numeric::nan();
        if (a.is_inf()) {
            if (b.sign() == 0 && !b.is_special()) return division_by_zero();
            return Numeric::nan();
        }
        return a;
    }
    if (b.sign() == 0) {
        return division_by_zero();
    }
    if (fast() && a.is_short() && b.is_short()) {
        const int s = std::max(a.scale, b.scale);
        auto x = scale_up(a.coef, s - a.scale);
        auto y = scale_up(b.coef, s - b.scale);
        if (x && y) {
            return Numeric{*x % *y, s};
        }
    }
    return binary(a, b, pool, [](Var& x, Var& y, Var& r) { pgn::mod_var(x.p(), y.p(), r.p()); });
}

Expected<Numeric> power_of(Numeric a, Numeric b, TextPool& pool)
{
    using K = Numeric::Kind;
    if (a.is_special() || b.is_special()) {
        if (a.is_nan()) {
            return !b.is_special() && b.sign() == 0 ? Numeric::of_int(1) : Numeric::nan();
        }
        if (b.is_nan()) {
            return !a.is_special() && compare(a, Numeric::of_int(1)) == 0 ? Numeric::of_int(1) : Numeric::nan();
        }
        const int s1 = a.sign(), s2 = b.sign();
        if (s1 == 0 && s2 < 0) {
            return sql_error("2201F", "zero raised to a negative power is undefined");
        }
        // numeric_is_integral: an infinity is; a finite value without fraction digits.
        bool integral_b = true;
        if (!b.is_special()) {
            Var y;
            to_var(b, y);
            integral_b = y->ndigits == 0 || y->ndigits <= y->weight + 1;
        }
        if (s1 < 0 && !integral_b) {
            return sql_error("2201F", "a negative number raised to a non-integer power yields a complex result");
        }
        if (!a.is_special() && compare(a, Numeric::of_int(1)) == 0) return Numeric::of_int(1);
        if (s2 == 0) return Numeric::of_int(1);
        if (s1 == 0 && s2 > 0) return Numeric::of_int(0);
        if (b.is_inf()) {
            bool abs_gt_one = true;
            if (!a.is_special()) {
                if (compare(a, Numeric::of_int(-1)) == 0) return Numeric::of_int(1);
                abs_gt_one = compare(abs(a), Numeric::of_int(1)) > 0;
            }
            return abs_gt_one == (s2 > 0) ? Numeric::pinf() : Numeric::of_int(0);
        }
        if (a.kind == K::pinf) {
            return s2 > 0 ? Numeric::pinf() : Numeric::of_int(0);
        }
        // a is -Infinity, b finite non-zero.
        if (s2 < 0) return Numeric::of_int(0);
        Var y;
        to_var(b, y);
        const bool odd = y->ndigits > 0 && y->ndigits == y->weight + 1 && (y->digits[y->ndigits - 1] & 1);
        return odd ? Numeric::ninf() : Numeric::pinf();
    }
    if (a.sign() == 0 && b.sign() < 0) {
        return sql_error("2201F", "zero raised to a negative power is undefined");
    }
    return binary(a, b, pool, [](Var& x, Var& y, Var& r) { pgn::power_var(x.p(), y.p(), r.p()); });
}

Expected<Numeric> sqrt_of(Numeric a, TextPool& pool)
{
    if (a.is_special()) {
        if (a.kind == Numeric::Kind::ninf) {
            return sql_error("2201F", "cannot take square root of a negative number");
        }
        return a;
    }
    return unary(a, pool, [](Var& x, Var& r) {
        const int sweight = x->weight * DEC_DIGITS / 2 + 1;
        int rscale = NUMERIC_MIN_SIG_DIGITS - sweight;
        rscale = std::max(rscale, x->dscale);
        rscale = std::max(rscale, NUMERIC_MIN_DISPLAY_SCALE);
        rscale = std::min(rscale, NUMERIC_MAX_DISPLAY_SCALE);
        pgn::sqrt_var(x.p(), r.p(), rscale);
    });
}

Expected<Numeric> exp_of(Numeric a, TextPool& pool)
{
    if (a.is_special()) {
        if (a.kind == Numeric::Kind::ninf) return Numeric::of_int(0);
        return a;
    }
    return unary(a, pool, [](Var& x, Var& r) {
        double val = pgn::numericvar_to_double_no_overflow(x.p());
        val *= 0.434294481903252;
        val = std::max(val, double(-NUMERIC_MAX_RESULT_SCALE));
        val = std::min(val, double(NUMERIC_MAX_RESULT_SCALE));
        int rscale = NUMERIC_MIN_SIG_DIGITS - int(val);
        rscale = std::max(rscale, x->dscale);
        rscale = std::max(rscale, NUMERIC_MIN_DISPLAY_SCALE);
        rscale = std::min(rscale, NUMERIC_MAX_DISPLAY_SCALE);
        pgn::exp_var(x.p(), r.p(), rscale);
    });
}

Expected<Numeric> ln_of(Numeric a, TextPool& pool)
{
    if (a.is_special()) {
        if (a.kind == Numeric::Kind::ninf) {
            return sql_error("2201E", "cannot take logarithm of a negative number");
        }
        return a;
    }
    return unary(a, pool, [](Var& x, Var& r) {
        const int ln_dweight = pgn::estimate_ln_dweight(x.p());
        int rscale = NUMERIC_MIN_SIG_DIGITS - ln_dweight;
        rscale = std::max(rscale, x->dscale);
        rscale = std::max(rscale, NUMERIC_MIN_DISPLAY_SCALE);
        rscale = std::min(rscale, NUMERIC_MAX_DISPLAY_SCALE);
        pgn::ln_var(x.p(), r.p(), rscale);
    });
}

Expected<Numeric> log_of(Numeric base, Numeric a, TextPool& pool)
{
    if (base.is_special() || a.is_special()) {
        if (base.is_nan() || a.is_nan()) return Numeric::nan();
        const int s1 = base.sign(), s2 = a.sign();
        if (s1 < 0 || s2 < 0) return sql_error("2201E", "cannot take logarithm of a negative number");
        if (s1 == 0 || s2 == 0) return sql_error("2201E", "cannot take logarithm of zero");
        if (base.kind == Numeric::Kind::pinf) {
            return a.kind == Numeric::Kind::pinf ? Numeric::nan() : Numeric::of_int(0);
        }
        return Numeric::pinf();
    }
    return binary(base, a, pool, [](Var& x, Var& y, Var& r) { pgn::log_var(x.p(), y.p(), r.p()); });
}

Expected<Numeric> gcd(Numeric a, Numeric b, TextPool& pool)
{
    if (a.is_special() || b.is_special()) return Numeric::nan();
    return binary(a, b, pool, [](Var& x, Var& y, Var& r) { pgn::gcd_var(x.p(), y.p(), r.p()); });
}

Expected<Numeric> lcm(Numeric a, Numeric b, TextPool& pool)
{
    if (a.is_special() || b.is_special()) return Numeric::nan();
    return binary(a, b, pool, [](Var& x, Var& y, Var& r) {
        if (x->ndigits == 0 || y->ndigits == 0) {
            pgn::set_var_from_var(&pgn::const_zero, r.p());
        }
        else {
            pgn::gcd_var(x.p(), y.p(), r.p());
            pgn::div_var(x.p(), r.p(), r.p(), 0, false, true);
            pgn::mul_var(y.p(), r.p(), r.p(), y->dscale);
            r->sign = NUMERIC_POS;
        }
        r->dscale = std::max(x->dscale, y->dscale);
    });
}

Expected<Numeric> factorial(int64_t n, TextPool& pool)
{
    if (n < 0) return sql_error("22003", "factorial of a negative number is undefined");
    if (n <= 1) return Numeric::of_int(1);
    if (n > 32177) return sql_error("22003", "value overflows numeric format");
    clear_port_error();
    Var r, f;
    pgn::int64_to_numericvar(n, r.p());
    for (int64_t k = n - 1; k > 1; k--) {
        pgn::int64_to_numericvar(k, f.p());
        pgn::mul_var(r.p(), f.p(), r.p(), 0);
    }
    return from_var(r, pool);
}

Expected<Numeric> round(Numeric a, int32_t scale, TextPool& pool)
{
    if (a.is_special()) return a;
    scale = std::max(scale, -(NUMERIC_WEIGHT_MAX + 1) * DEC_DIGITS - 1);
    scale = std::min(scale, NUMERIC_DSCALE_MAX);
    if (fast() && a.is_short() && scale >= a.scale && scale <= Numeric::MAX_DIGITS) {
        if (auto c = scale_up(a.coef, scale - a.scale)) return Numeric{*c, scale};
    }
    if (fast() && a.is_short() && scale >= 0 && scale < a.scale) {
        return Numeric{div_round(a.coef, P10.v[a.scale - scale]), scale};
    }
    return unary(a, pool, [scale](Var& x, Var& r) {
        pgn::set_var_from_var(x.p(), r.p());
        pgn::round_var(r.p(), scale);
        if (scale < 0) r->dscale = 0;
    });
}

Expected<Numeric> trunc(Numeric a, int32_t scale, TextPool& pool)
{
    if (a.is_special()) return a;
    scale = std::max(scale, -(NUMERIC_WEIGHT_MAX + 1) * DEC_DIGITS);
    scale = std::min(scale, NUMERIC_DSCALE_MAX);
    if (fast() && a.is_short() && scale >= 0 && scale < a.scale) {
        return Numeric{a.coef / P10.v[a.scale - scale], scale};
    }
    return unary(a, pool, [scale](Var& x, Var& r) {
        pgn::set_var_from_var(x.p(), r.p());
        pgn::trunc_var(r.p(), scale);
        if (scale < 0) r->dscale = 0;
    });
}

Expected<Numeric> ceil(Numeric a, TextPool& pool)
{
    if (a.is_special()) return a;
    return unary(a, pool, [](Var& x, Var& r) { pgn::ceil_var(x.p(), r.p()); });
}

Expected<Numeric> floor(Numeric a, TextPool& pool)
{
    if (a.is_special()) return a;
    return unary(a, pool, [](Var& x, Var& r) { pgn::floor_var(x.p(), r.p()); });
}

Expected<Numeric> trim_scale(Numeric a, TextPool& pool)
{
    if (a.is_special()) return a;
    if (a.is_short()) return a.normalized();
    return unary(a, pool, [](Var& x, Var& r) {
        pgn::set_var_from_var(x.p(), r.p());
        r->dscale = get_min_scale(r.v);
    });
}

Expected<Numeric> apply_typmod(Numeric a, int32_t precision, int32_t scale, TextPool& pool)
{
    if (a.is_nan()) return a;
    if (a.is_inf()) {
        // apply_typmod_special's.
        return sql_error_detail("22003", "numeric field overflow",
                                std::format("A field with precision {}, scale {} cannot hold an infinite value.", precision, scale));
    }
    if (fast() && a.is_short() && scale >= 0 && scale <= precision && scale <= Numeric::MAX_DIGITS) {
        Numeric r = a;
        if (scale >= a.scale) {
            auto c = scale_up(a.coef, scale - a.scale);
            if (c) r = Numeric{*c, scale};
            else r.is_long = true;   // past the short form: the long path decides
        }
        else {
            r = Numeric{div_round(a.coef, P10.v[a.scale - scale]), scale};
        }
        if (!r.is_long) {
            // At most precision - scale digits before the point.
            int ip = 0;
            for (i128 v = iabs(r.coef) / P10.v[scale]; v > 0; v /= 10) ip++;
            if (ip <= precision - scale) {
                return r;
            }
            // Too many digits: the long path reports it, with its detail.
        }
    }
    const int32_t typmod = ((precision << 16) | (scale & 0x7ff)) + VARHDRSZ;
    clear_port_error();
    Var v;
    to_var(a, v);
    if (!pgn::apply_typmod(v.p(), typmod, nullptr)) {
        return *port_error();
    }
    return from_var(v, pool);
}

Expected<Numeric> accum_add(Numeric sum, Numeric x, TextPool& pool)
{
    if (sum.is_special() || x.is_special() || (sum.is_short() && x.is_short() && fast())) {
        return add(sum, x, pool);   // a sum of short values stays in range
    }
    clear_port_error();
    Var a, b, r;
    to_var(sum, a);
    to_var(x, b);
    pgn::add_var(a.p(), b.p(), r.p());
    return from_var(r, pool, false);
}

Expected<Numeric> accum_add_square(Numeric sum2, Numeric x, TextPool& pool)
{
    if (sum2.is_special() || x.is_special()) {
        LOGOS_TRY(auto sq, mul(x, x, pool));
        return add(sum2, sq, pool);
    }
    // do_numeric_accum's: the square exact, at twice x's scale.
    clear_port_error();
    Var a, b, sq, r;
    to_var(x, a);
    to_var(sum2, b);
    pgn::mul_var(a.p(), a.p(), sq.p(), a->dscale * 2);
    pgn::add_var(b.p(), sq.p(), r.p());
    return from_var(r, pool, false);
}

Expected<Numeric> checked(Numeric a, TextPool& pool)
{
    if (!a.is_long || a.is_special()) return a;
    Var v;
    to_var(a, v);
    return from_var(v, pool);
}

Expected<Numeric> variance(int64_t n, Numeric sum_x, Numeric sum_x2, bool sample, bool root, TextPool& pool)
{
    if (sum_x.is_special() || sum_x2.is_special()) return Numeric::nan();
    clear_port_error();
    Var vn, sx, sx2, vn1;
    pgn::int64_to_numericvar(n, vn.p());
    to_var(sum_x, sx);
    to_var(sum_x2, sx2);
    pgn::sub_var(vn.p(), &pgn::const_one, vn1.p());
    int rscale = sx->dscale * 2;
    pgn::mul_var(sx.p(), sx.p(), sx.p(), rscale);
    pgn::mul_var(vn.p(), sx2.p(), sx2.p(), rscale);
    pgn::sub_var(sx2.p(), sx.p(), sx2.p());
    if (pgn::cmp_var(sx2.p(), &pgn::const_zero) <= 0) {
        return Numeric::of_int(0);
    }
    if (sample) pgn::mul_var(vn.p(), vn1.p(), vn1.p(), 0);
    else pgn::mul_var(vn.p(), vn.p(), vn1.p(), 0);
    rscale = pgn::select_div_scale(sx2.p(), vn1.p());
    pgn::div_var(sx2.p(), vn1.p(), sx.p(), rscale, true, true);
    if (root) pgn::sqrt_var(sx.p(), sx.p(), rscale);
    return from_var(sx, pool);
}

std::optional<int32_t> scale_of(Numeric a) noexcept
{
    if (a.is_special()) return std::nullopt;
    return a.scale;
}

std::optional<int32_t> min_scale_of(Numeric a) noexcept
{
    if (a.is_special()) return std::nullopt;
    if (a.is_short()) return a.normalized().scale;
    Var v;
    to_var(a, v);
    return get_min_scale(v.v);
}

Numeric neg(Numeric a) noexcept
{
    switch (a.kind) {
        case Numeric::Kind::pinf: return Numeric::ninf();
        case Numeric::Kind::ninf: return Numeric::pinf();
        case Numeric::Kind::nan: return a;
        case Numeric::Kind::finite: break;
    }
    if (a.is_long) {
        a.negative = a.sign() != 0 && !a.negative;
        return a;
    }
    a.coef = -a.coef;
    return a;
}

Numeric abs(Numeric a) noexcept
{
    if (a.kind == Numeric::Kind::ninf) return Numeric::pinf();
    if (a.is_special()) return a;
    if (a.is_long) {
        a.negative = false;
        return a;
    }
    a.coef = iabs(a.coef);
    return a;
}

Numeric sign_of(Numeric a) noexcept
{
    if (a.is_nan()) return a;
    return Numeric::of_int(a.sign());
}

int compare(Numeric a, Numeric b) noexcept
{
    if (a.is_special() || b.is_special()) {
        const int x = sign_rank(a), y = sign_rank(b);
        if (x != y) return x < y ? -1 : 1;
        if (x != 1) return 0;
    }
    if (a.is_short() && b.is_short()) {
        if (a.scale == b.scale) {
            return a.coef < b.coef ? -1 : a.coef > b.coef;
        }
        const bool a_low = a.scale < b.scale;
        const Numeric& lo = a_low ? a : b;
        auto up = scale_up(lo.coef, std::max(a.scale, b.scale) - lo.scale);
        if (up) {
            const i128 x = a_low ? *up : a.coef;
            const i128 y = a_low ? b.coef : *up;
            return x < y ? -1 : x > y;
        }
    }
    Var x, y;
    to_var(a, x);
    to_var(b, y);
    return pgn::cmp_var(x.p(), y.p());
}

uint64_t hash(Numeric a) noexcept
{
    switch (a.kind) {
        case Numeric::Kind::nan: return 0x6e616e6e616e6e61ull;
        case Numeric::Kind::pinf: return 0x2b696e662b696e66ull;
        case Numeric::Kind::ninf: return 0x2d696e662d696e66ull;
        case Numeric::Kind::finite: break;
    }
    Numeric n = a.normalized();
    if (a.is_long) {
        // A long value equal to a short one (1.000…0 past 38 zeros) hashes as it.
        Var v;
        to_var(a, v);
        v->dscale = get_min_scale(v.v);
        if (auto c = var_to_short(v.v)) {
            n = Numeric{*c, v->dscale};
        }
        else {
            uint64_t h = 0xcbf29ce484222325ull ^ (a.negative ? 1 : 0);
            for (uint32_t i = 0; i < a.lng.size; i++) {
                h = (h ^ uint8_t(a.lng.bytes[i])) * 0x100000001b3ull;
            }
            return h;
        }
    }
    const auto lo = uint64_t(n.coef), hi = uint64_t(n.coef >> 64);
    uint64_t h = lo * 0x9e3779b97f4a7c15ull ^ (hi + 0x632be59bd9b4e019ull) ^ uint64_t(n.scale) * 0x94d049bb133111ebull;
    h ^= h >> 31;
    return h * 0xbf58476d1ce4e5b9ull;
}

}

namespace memoria::sql {

// ── Writ's Numeric (docs/sql-json-design.md, R2) ─────────────────────────────

void numeric_writ_bytes(const Numeric& a, std::string& out)
{
    const size_t at = out.size();
    out.resize(at + NumericWritHeader, '\0');
    out[at] = char(a.kind);
    if (a.is_special()) return;
    Var v;
    to_var(a, v);
    out[at + 1] = char(v->sign == NUMERIC_NEG);
    const int32_t dscale = v->dscale, weight = v->ndigits ? v->weight : 0;
    std::memcpy(out.data() + at + 4, &dscale, 4);
    std::memcpy(out.data() + at + 8, &weight, 4);
    out.append(reinterpret_cast<const char*>(v->digits), size_t(v->ndigits) * 2);
}

const char* numeric_writ_check(const uint8_t* p, uint32_t len) noexcept
{
    if (len < NumericWritHeader || (len - NumericWritHeader) % 2) return "a numeric's bytes of a wrong length";
    if (p[0] > uint8_t(Numeric::Kind::ninf) || p[1] > 1 || p[2] || p[3]) return "a numeric's header";
    if (p[0] != uint8_t(Numeric::Kind::finite)) {
        return len == NumericWritHeader && !p[1] ? nullptr : "a special numeric with digits";
    }
    int32_t dscale;
    std::memcpy(&dscale, p + 4, 4);
    if (dscale < 0) return "a numeric's negative display scale";
    const uint32_t n = (len - NumericWritHeader) / 2;
    for (uint32_t i = 0; i < n; i++) {
        int16_t d;
        std::memcpy(&d, p + NumericWritHeader + 2 * i, 2);
        if (d < 0 || d > 9999) return "a numeric's digit out of 0..9999";
        if (d == 0 && (i == 0 || i == n - 1)) return "a numeric's leading or trailing zero digit";
    }
    if (n == 0 && p[1]) return "a negative zero numeric";
    return nullptr;
}

Numeric numeric_of_writ(const uint8_t* p, uint32_t len) noexcept
{
    const auto kind = Numeric::Kind(p[0]);
    if (kind != Numeric::Kind::finite) {
        Numeric n;
        n.kind = kind;
        return n;
    }
    Numeric n;
    std::memcpy(&n.scale, p + 4, 4);
    n.is_long = true;
    n.negative = p[1] != 0;
    // The long form's bytes are the weight, then the digits: the image's.
    n.lng = Numeric::Long{reinterpret_cast<const char*>(p + 8), len - 8};
    if (len == NumericWritHeader) {
        return Numeric{0, n.scale};
    }
    Var v;
    to_var(n, v);
    if (auto c = var_to_short(v.v)) return Numeric{*c, n.scale};
    return n;
}

}
