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

#include <memoria/sql/numeric.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace memoria::sql {

namespace {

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

constexpr i128 LIMIT = pow10(38);   // |coef| < 10^38

i128 iabs(i128 v) noexcept { return v < 0 ? -v : v; }

Unexpected overflow()
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "numeric field overflow (SQLSTATE 22003)");
}

Expected<i128> checked(i128 v)
{
    if (iabs(v) >= LIMIT) {
        return overflow();
    }
    return v;
}

// coef × 10^n, checked.
Expected<i128> scale_up(i128 coef, int n)
{
    if (n > 38) {
        if (coef == 0) return i128{0};
        return overflow();
    }
    i128 r;
    if (__builtin_mul_overflow(coef, P10.v[n], &r)) {
        return overflow();
    }
    return checked(r);
}

// q = round(num / den), half away from zero.
i128 div_round(i128 num, i128 den) noexcept
{
    i128 q = num / den;
    const i128 r = num % den;
    if (iabs(r) * 2 >= iabs(den)) {
        q += ((num < 0) != (den < 0)) ? -1 : 1;
    }
    return q;
}

// PostgreSQL's base-10000 weight and first digit of a value (select_div_scale).
void ndigit_info(Numeric a, int& weight, int& first) noexcept
{
    weight = 0;
    first = 0;
    const i128 v = iabs(a.coef);
    if (v == 0) {
        return;
    }
    const i128 ip = v / P10.v[a.scale];
    if (ip > 0) {
        int g = 0;
        i128 t = ip;
        i128 top = 0;
        while (t > 0) {
            top = t;
            t /= 10000;
            g++;
        }
        weight = g - 1;
        first = int(top % 10000 == top ? top : top % 10000);
        return;
    }
    const int pad = (4 - a.scale % 4) % 4;
    const int groups = (a.scale + pad) / 4;
    i128 f = (v % P10.v[a.scale]);
    // f × 10^pad may pass 10^38 only past the scale limit: the scale is ≤ 38.
    i128 fp = f;
    for (int i = 0; i < pad; i++) {
        fp *= 10;
    }
    for (int k = 0; k < groups; k++) {
        i128 d = fp;
        for (int j = 0; j < groups - 1 - k; j++) {
            d /= 10000;
        }
        d %= 10000;
        if (d != 0) {
            weight = -(k + 1);
            first = int(d);
            return;
        }
    }
}

}

std::optional<Numeric> Numeric::parse(std::string_view s)
{
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n')) i++;
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n')) s.remove_suffix(1);
    bool neg = false;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
        neg = s[i] == '-';
        i++;
    }
    i128 coef = 0;
    int digits = 0, frac = 0;
    bool any = false, point = false;
    for (; i < s.size(); i++) {
        const char c = s[i];
        if (c >= '0' && c <= '9') {
            any = true;
            if (coef == 0 && c == '0' && !point) {
                continue;
            }
            if (digits >= 38) {
                return std::nullopt;
            }
            coef = coef * 10 + (c - '0');
            if (coef != 0) digits++;
            if (point) frac++;
        }
        else if (c == '.' && !point) {
            point = true;
        }
        else {
            break;
        }
    }
    if (!any) {
        return std::nullopt;
    }
    int exp = 0;
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        bool eneg = false;
        if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
            eneg = s[i] == '-';
            i++;
        }
        if (i >= s.size()) return std::nullopt;
        int e = 0;
        for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; i++) {
            e = e * 10 + (s[i] - '0');
            if (e > 1000) return std::nullopt;
        }
        exp = eneg ? -e : e;
    }
    if (i != s.size()) {
        return std::nullopt;
    }
    int scale = frac - exp;
    if (scale < 0) {
        auto up = scale_up(coef, -scale);
        if (!up) return std::nullopt;
        coef = *up;
        scale = 0;
    }
    if (scale > MAX_DIGITS) {
        return std::nullopt;
    }
    return Numeric{neg ? -coef : coef, scale};
}

Expected<Numeric> Numeric::of_double(double v)
{
    if (!std::isfinite(v)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "cannot convert {} to numeric (SQLSTATE 22003)",
                          std::isnan(v) ? "NaN" : "infinity");
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.15g", v);
    auto n = parse(buf);
    if (!n) {
        return overflow();
    }
    return *n;
}

std::string Numeric::text() const
{
    i128 v = iabs(coef);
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
    return std::strtod(text().c_str(), nullptr);
}

Expected<int64_t> Numeric::to_int64() const
{
    const i128 r = scale == 0 ? coef : div_round(coef, P10.v[scale]);
    if (r > i128(INT64_MAX) || r < i128(INT64_MIN)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "bigint out of range (SQLSTATE 22003)");
    }
    return int64_t(r);
}

Expected<Numeric> Numeric::rescale(int32_t s) const
{
    if (s == scale) {
        return *this;
    }
    if (s > scale) {
        LOGOS_TRY(auto c, scale_up(coef, s - scale));
        return Numeric{c, s};
    }
    return Numeric{div_round(coef, P10.v[scale - s]), s};
}

Numeric Numeric::normalized() const noexcept
{
    Numeric r = *this;
    while (r.scale > 0 && r.coef % 10 == 0) {
        r.coef /= 10;
        r.scale--;
    }
    return r;
}

Expected<Numeric> add(Numeric a, Numeric b)
{
    const int s = std::max(a.scale, b.scale);
    LOGOS_TRY(auto x, a.rescale(s));
    LOGOS_TRY(auto y, b.rescale(s));
    LOGOS_TRY(auto c, checked(x.coef + y.coef));
    return Numeric{c, s};
}

Expected<Numeric> sub(Numeric a, Numeric b)
{
    return add(a, neg(b));
}

Expected<Numeric> mul(Numeric a, Numeric b)
{
    i128 c;
    if (__builtin_mul_overflow(a.coef, b.coef, &c)) {
        return overflow();
    }
    int s = a.scale + b.scale;
    // Exact, as PostgreSQL, while the digits fit; a scale past 38 is rounded.
    while (s > Numeric::MAX_DIGITS) {
        c = div_round(c, 10);
        s--;
    }
    LOGOS_TRY(auto r, checked(c));
    return Numeric{r, s};
}

Expected<Numeric> div(Numeric a, Numeric b)
{
    if (b.coef == 0) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "division by zero (SQLSTATE 22012)");
    }
    int w1, f1, w2, f2;
    ndigit_info(a, w1, f1);
    ndigit_info(b, w2, f2);
    int qweight = w1 - w2;
    if (f1 <= f2) {
        qweight--;
    }
    int rscale = 16 - qweight * 4;
    rscale = std::max({rscale, a.scale, b.scale, 0});
    rscale = std::min(rscale, Numeric::MAX_DIGITS);
    // a / b at rscale: a.coef × 10^(rscale − a.scale + b.scale) / b.coef.
    const int e = rscale - a.scale + b.scale;
    i128 num = a.coef, den = b.coef;
    if (e >= 0) {
        // Scaled past 128 bits: then the quotient does not fit either, unless
        // the divisor is large; reduce the divisor's digits first.
        i128 r;
        int k = e;
        while (k > 0 && __builtin_mul_overflow(num, P10.v[1], &r) == false && iabs(r) < LIMIT * 10) {
            num = r;
            k--;
        }
        if (k > 0) {
            // Remaining scale on the quotient: q = round(num / den) × 10^k needs
            // the digits; compute num/den then scale with the remainder's digits.
            i128 q = num / den;
            i128 rem = num % den;
            for (; k > 0; k--) {
                i128 qq, rr;
                if (__builtin_mul_overflow(q, i128(10), &qq) || __builtin_mul_overflow(rem, i128(10), &rr)) {
                    return overflow();
                }
                q = qq + rr / den;
                rem = rr % den;
            }
            if (iabs(rem) * 2 >= iabs(den)) {
                q += ((num < 0) != (den < 0)) ? -1 : 1;
            }
            LOGOS_TRY(auto c, checked(q));
            return Numeric{c, rscale};
        }
    }
    else {
        LOGOS_TRY(auto d, scale_up(den, -e));
        den = d;
    }
    LOGOS_TRY(auto c, checked(div_round(num, den)));
    return Numeric{c, rscale};
}

Expected<Numeric> mod(Numeric a, Numeric b)
{
    if (b.coef == 0) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "division by zero (SQLSTATE 22012)");
    }
    const int s = std::max(a.scale, b.scale);
    LOGOS_TRY(auto x, a.rescale(s));
    LOGOS_TRY(auto y, b.rescale(s));
    return Numeric{x.coef % y.coef, s};
}

Numeric neg(Numeric a) noexcept { return Numeric{-a.coef, a.scale}; }
Numeric abs(Numeric a) noexcept { return Numeric{iabs(a.coef), a.scale}; }

int compare(Numeric a, Numeric b) noexcept
{
    if (a.scale == b.scale) {
        return a.coef < b.coef ? -1 : a.coef > b.coef;
    }
    const bool a_low = a.scale < b.scale;
    Numeric& lo = a_low ? a : b;
    const int s = std::max(a.scale, b.scale);
    auto up = scale_up(lo.coef, s - lo.scale);
    if (!up) {
        // The lower-scale side is beyond the other's range: its sign decides.
        const int sg = lo.sign();
        return a_low ? sg : -sg;
    }
    const i128 x = a_low ? *up : a.coef;
    const i128 y = a_low ? b.coef : *up;
    return x < y ? -1 : x > y;
}

uint64_t hash(Numeric a) noexcept
{
    const Numeric n = a.normalized();
    const auto lo = uint64_t(n.coef), hi = uint64_t(n.coef >> 64);
    uint64_t h = lo * 0x9e3779b97f4a7c15ull ^ (hi + 0x632be59bd9b4e019ull) ^ uint64_t(n.scale) * 0x94d049bb133111ebull;
    h ^= h >> 31;
    return h * 0xbf58476d1ce4e5b9ull;
}

}
