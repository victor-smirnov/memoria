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

#include <memoria/sql/value.hpp>
#include <memoria/sql/collation.hpp>
#include <memoria/sql/datetime.hpp>
#include <memoria/sql/array.hpp>
#include <memoria/sql/record.hpp>
#include <memoria/sql/enum.hpp>
#include <memoria/sql/range.hpp>
#include <memoria/sql/json.hpp>
#include <memoria/sql/acl.hpp>
#include <memoria/sql/database.hpp>
#include "tsearch_types.hpp"
#include "varbit_types.hpp"

#include <algorithm>
#include <cstdio>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>

namespace memoria::sql {

namespace {

std::string_view trim(std::string_view s) noexcept
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

std::string_view rtrim_spaces(std::string_view s) noexcept
{
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    return s;
}

size_t utf8_length(std::string_view s) noexcept
{
    size_t n = 0;
    for (unsigned char c: s) {
        n += (c & 0xC0) != 0x80;
    }
    return n;
}

// The first `n` characters of `s`.
std::string_view utf8_prefix(std::string_view s, size_t n) noexcept
{
    size_t chars = 0;
    for (size_t i = 0; i < s.size(); i++) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) {
            if (chars == n) {
                return s.substr(0, i);
            }
            chars++;
        }
    }
    return s;
}

thread_local int tl_extra_float_digits = 1;   // F66: the thread's extra_float_digits

// PostgreSQL's float8out / float4out: the shortest text that reads back,
// exponential below 1e-4 and from 1e15 (1e6 for real); with extra_float_digits
// 0 or below, `%.*g` of DBL_DIG (FLT_DIG) plus it.
std::string float_text(double d, bool single)
{
    if (std::isnan(d)) return "NaN";
    if (std::isinf(d)) return d > 0 ? "Infinity" : "-Infinity";
    if (d == 0) return std::signbit(d) ? "-0" : "0";
    char buf[64];
    if (tl_extra_float_digits <= 0) {
        const int digits = std::max(1, (single ? 6 : 15) + tl_extra_float_digits);
        if (single) std::snprintf(buf, sizeof(buf), "%.*g", digits, double(float(d)));
        else std::snprintf(buf, sizeof(buf), "%.*g", digits, d);
        return buf;
    }
    auto r = single ? std::to_chars(buf, buf + sizeof(buf), float(d), std::chars_format::scientific)
                    : std::to_chars(buf, buf + sizeof(buf), d, std::chars_format::scientific);
    std::string_view t(buf, size_t(r.ptr - buf));
    const bool neg = t.front() == '-';
    if (neg) t.remove_prefix(1);
    const size_t e = t.find('e');
    std::string digits;
    for (char c: t.substr(0, e)) {
        if (c != '.') digits.push_back(c);
    }
    // to_chars' exponent: a sign, then digits ("e+05", "e-07").
    std::string_view et = t.substr(e + 1);
    const bool eneg = !et.empty() && et.front() == '-';
    if (!et.empty() && (et.front() == '-' || et.front() == '+')) et.remove_prefix(1);
    int exp = 0;
    std::from_chars(et.data(), et.data() + et.size(), exp);
    if (eneg) exp = -exp;
    std::string out = neg ? "-" : "";
    const int threshold = single ? 6 : 15;
    if (exp < -4 || exp >= threshold) {
        out += digits[0];
        if (digits.size() > 1) {
            out += '.';
            out.append(digits, 1);
        }
        out += exp < 0 ? "e-" : "e+";
        const int ae = exp < 0 ? -exp : exp;
        if (ae < 10) out += '0';
        out += std::to_string(ae);
        return out;
    }
    if (exp < 0) {
        out += "0.";
        out.append(size_t(-exp - 1), '0');
        out += digits;
        return out;
    }
    if (size_t(exp) + 1 >= digits.size()) {
        out += digits;
        out.append(size_t(exp) + 1 - digits.size(), '0');
        return out;
    }
    out.append(digits, 0, size_t(exp) + 1);
    out += '.';
    out.append(digits, size_t(exp) + 1);
    return out;
}

const char* type_word(TypeId t)
{
    switch (t) {
        case TypeId::int2: return "smallint";
        case TypeId::int4: return "integer";
        case TypeId::int8: return "bigint";
        case TypeId::ubigint: return "unsigned";
        case TypeId::float4: return "real";
        case TypeId::float8: return "double precision";
        case TypeId::numeric: return "numeric";
        case TypeId::boolean: return "boolean";
        case TypeId::date: return "date";
        case TypeId::time: return "time without time zone";
        case TypeId::timestamp: return "timestamp without time zone";
        case TypeId::timestamptz: return "timestamp with time zone";
        case TypeId::interval: return "interval";
        case TypeId::bytea: return "bytea";
        case TypeId::oid: return "oid";
        case TypeId::xid: return "xid";
        case TypeId::name: return "name";
        case TypeId::record: return "record";
        case TypeId::regclass: return "regclass";
        case TypeId::regproc: return "regproc";
        case TypeId::regtype: return "regtype";
        case TypeId::regnamespace: return "regnamespace";
        case TypeId::regconfig: return "regconfig";
        case TypeId::regdictionary: return "regdictionary";
        case TypeId::regprocedure: return "regprocedure";
        case TypeId::json: return "json";
        case TypeId::jsonb: return "jsonb";
        case TypeId::jsonpath: return "jsonpath";
        case TypeId::enum_: return "anyenum";
        case TypeId::uuid: return "uuid";
        case TypeId::tsvector: return "tsvector";
        case TypeId::tsquery: return "tsquery";
        case TypeId::aclitem: return "aclitem";
        case TypeId::char_: return "char";
        case TypeId::range: return "anyrange";
        case TypeId::multirange: return "anymultirange";
        case TypeId::bit: return "bit";
        case TypeId::varbit: return "varbit";
        default: return "text";
    }
}

Unexpected invalid_input(TypeId t, std::string_view text)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "invalid input syntax for type {}: \"{}\" (SQLSTATE 22P02)",
                      type_word(t), text);
}

Unexpected out_of_range(TypeId t)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{} out of range (SQLSTATE 22003)", type_word(t));
}

// numeric(p, s): the type modifier is p << 16 | s (s as an int16: negative
// scales).
Expected<Numeric> apply_numeric_mod(Numeric n, int32_t mod, TextPool& pool)
{
    if (mod < 0) {
        return n;
    }
    return apply_typmod(n, numeric_mod_precision(mod), numeric_mod_scale(mod), pool);
}

Expected<Value> apply_string_mod(Value v, SqlType to, TextPool& pool, bool assignment)
{
    v.type = to.id;
    if (to.mod < 0 || v.null) {
        return v;
    }
    const size_t n = size_t(to.mod);
    if (to.id == TypeId::varchar || to.id == TypeId::bpchar) {
        if (utf8_length(v.s) > n) {
            // On assignment, only trailing spaces may be cut (PostgreSQL).
            if (assignment && rtrim_spaces(v.s).size() < v.s.size() && utf8_length(rtrim_spaces(v.s)) <= n) {
                v.s = utf8_prefix(v.s, n);
            }
            else if (assignment) {
                return make_error(ErrorCode::INVALID_ARGUMENT,
                                  "value too long for type {}({}) (SQLSTATE 22001)",
                                  to.id == TypeId::varchar ? "character varying" : "character", n);
            }
            else {
                v.s = utf8_prefix(v.s, n);
            }
        }
        if (to.id == TypeId::bpchar) {
            const size_t len = utf8_length(v.s);
            if (len < n) {
                std::string padded(v.s);
                padded.append(n - len, ' ');
                v.s = pool.keep(std::move(padded));
            }
        }
    }
    return v;
}

}

// A time's fraction rounded to `mod` digits (time(p), timestamp(p), interval(p));
// an infinite timestamp kept.
int64_t round_time(int64_t us, int32_t mod) noexcept
{
    if (mod < 0 || mod >= 6 || !ts_finite(us)) return us;
    static const int64_t scale[] = {1000000, 100000, 10000, 1000, 100, 10};
    const int64_t k = scale[mod];
    const int64_t q = us >= 0 ? (us + k / 2) / k : -((-us + k / 2) / k);
    return q * k;
}

namespace {
size_t u8_len(uint8_t b) noexcept
{
    return b < 0x80 ? 1 : (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 1;
}

bool in_chars(std::string_view c, std::string_view chars) noexcept
{
    for (size_t i = 0; i < chars.size();) {
        const size_t n = std::min(u8_len(uint8_t(chars[i])), chars.size() - i);
        if (chars.substr(i, n) == c) return true;
        i += n;
    }
    return false;
}
}

std::string_view trim_chars(std::string_view s, std::string_view chars, bool left, bool right) noexcept
{
    if (left) {
        while (!s.empty()) {
            const size_t n = std::min(u8_len(uint8_t(s[0])), s.size());
            if (!in_chars(s.substr(0, n), chars)) break;
            s.remove_prefix(n);
        }
    }
    if (right) {
        while (!s.empty()) {
            size_t k = s.size() - 1;
            while (k > 0 && (uint8_t(s[k]) & 0xC0) == 0x80 && s.size() - k < 4) k--;
            if (!in_chars(s.substr(k), chars)) break;
            s.remove_suffix(s.size() - k);
        }
    }
    return s;
}

int32_t iv_mod(IvRange r, int32_t precision) noexcept
{
    if (r == IvRange::none) return precision;
    return (int32_t(r) << 16) | (precision < 0 ? 0xFFFF : precision);
}

IvRange iv_range_of(int32_t mod) noexcept
{
    return mod < 0x10000 ? IvRange::none : IvRange(mod >> 16);
}

int32_t iv_precision_of(int32_t mod) noexcept
{
    if (mod < 0x10000) return mod;
    return (mod & 0xFFFF) == 0xFFFF ? -1 : (mod & 0xFFFF);
}

namespace {
constexpr std::string_view IvRangeNames[] = {
    "", "year", "month", "day", "hour", "minute", "second", "year to month", "day to hour", "day to minute",
    "day to second", "hour to minute", "hour to second", "minute to second"};

// The range's lowest field: 1 year .. 6 second.
int lowest_field(IvRange r) noexcept
{
    switch (r) {
        case IvRange::year: return 1;
        case IvRange::month: case IvRange::year_month: return 2;
        case IvRange::day: return 3;
        case IvRange::hour: case IvRange::day_hour: return 4;
        case IvRange::minute: case IvRange::day_minute: case IvRange::hour_minute: return 5;
        default: return 6;
    }
}
}

std::string_view iv_range_name(IvRange r) noexcept
{
    const auto i = size_t(r);
    return i < std::size(IvRangeNames) ? IvRangeNames[i] : std::string_view{};
}

std::optional<IvRange> iv_range_named(std::string_view name) noexcept
{
    for (size_t i = 1; i < std::size(IvRangeNames); i++) {
        if (IvRangeNames[i] == name) return IvRange(i);
    }
    return std::nullopt;
}

Interval iv_restrict(Interval v, int32_t mod) noexcept
{
    if (!iv_finite(v)) return v;   // G9: infinity kept
    const IvRange r = iv_range_of(mod);
    if (r != IvRange::none) {
        switch (lowest_field(r)) {
            case 1: v.months = v.months / 12 * 12; v.days = 0; v.us = 0; break;
            case 2: v.days = 0; v.us = 0; break;
            case 3: v.us = 0; break;
            case 4: v.us = v.us / USECS_PER_HOUR * USECS_PER_HOUR; break;
            case 5: v.us = v.us / USECS_PER_MINUTE * USECS_PER_MINUTE; break;
            default: break;
        }
    }
    v.us = round_time(v.us, iv_precision_of(mod));
    return v;
}

std::string iv_text_for(std::string_view text, int32_t mod)
{
    const IvRange r = iv_range_of(mod);
    if (r == IvRange::none) return std::string(text);
    size_t a = 0, b = text.size();
    while (a < b && std::isspace(static_cast<unsigned char>(text[a]))) a++;
    while (b > a && std::isspace(static_cast<unsigned char>(text[b - 1]))) b--;
    const std::string_view t = text.substr(a, b - a);
    // A bare number: [+-]digits[.digits]
    size_t i = 0;
    if (i < t.size() && (t[i] == '+' || t[i] == '-')) i++;
    const size_t d0 = i;
    while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) i++;
    if (i < t.size() && t[i] == '.') {
        i++;
        while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) i++;
    }
    if (i == t.size() && i > d0) {
        static constexpr std::string_view units[] = {"", " years", " months", " days", " hours", " minutes", " seconds"};
        return std::string(t) + std::string(units[lowest_field(r)]);
    }
    // G9: DAY TO HOUR | MINUTE | SECOND's `D N`: days, then the lowest field.
    if (r == IvRange::day_hour || r == IvRange::day_minute || r == IvRange::day_second) {
        auto bare = [](std::string_view x) {
            size_t k = 0;
            if (k < x.size() && (x[k] == '+' || x[k] == '-')) k++;
            const size_t d = k;
            while (k < x.size() && std::isdigit(static_cast<unsigned char>(x[k]))) k++;
            if (k < x.size() && x[k] == '.') {
                k++;
                while (k < x.size() && std::isdigit(static_cast<unsigned char>(x[k]))) k++;
            }
            return k == x.size() && k > d;
        };
        const size_t sp = t.find(' ');
        if (sp != std::string_view::npos) {
            const std::string_view d = t.substr(0, sp);
            std::string_view n = t.substr(sp);
            while (!n.empty() && n.front() == ' ') n.remove_prefix(1);
            if (bare(d) && bare(n)) {
                static constexpr std::string_view units[] = {"", " years", " months", " days", " hours", " minutes", " seconds"};
                return std::string(d) + " days " + std::string(n) + std::string(units[lowest_field(r)]);
            }
        }
    }
    // MINUTE TO SECOND's m:s
    if (r == IvRange::minute_second && std::count(t.begin(), t.end(), ':') == 1) {
        const bool neg = !t.empty() && t[0] == '-';
        const std::string_view body = (neg || (!t.empty() && t[0] == '+')) ? t.substr(1) : t;
        return std::string(neg ? "-" : "") + "0:" + std::string(body);
    }
    return std::string(text);
}

Expected<int64_t> check_range(TypeId t, int64_t v)
{
    if (t == TypeId::int2 && (v < INT16_MIN || v > INT16_MAX)) return out_of_range(t);
    if (t == TypeId::int4 && (v < INT32_MIN || v > INT32_MAX)) return out_of_range(t);
    return v;
}

void set_extra_float_digits(int n) noexcept { tl_extra_float_digits = std::clamp(n, -15, 3); }
int extra_float_digits() noexcept { return tl_extra_float_digits; }

std::optional<std::string> format(const Value& v)
{
    if (v.null) {
        return std::nullopt;
    }
    switch (v.type) {
        case TypeId::boolean: return std::string(v.b ? "t" : "f");
        case TypeId::int2:
        case TypeId::int4:
        case TypeId::int8: return std::to_string(v.i);
        case TypeId::ubigint: return std::to_string(uint64_t(v.i));
        case TypeId::float4: return float_text(v.f, true);
        case TypeId::float8: return float_text(v.f, false);
        case TypeId::numeric: return v.n.text();
        case TypeId::unknown:
        case TypeId::text:
        case TypeId::varchar:
        case TypeId::bpchar: return std::string(v.s);
        case TypeId::date: return format_date(v.i);
        case TypeId::time: return format_time(v.i);
        case TypeId::timestamp: return format_timestamp(v.i, false);
        case TypeId::timestamptz: return format_timestamp(v.i, true);
        case TypeId::interval: return format_interval(v.iv);
        case TypeId::bytea: return format_bytea(v.s);
        case TypeId::array: return format_array(v.s);
        case TypeId::record: return format_record(v.s);
        case TypeId::oid: case TypeId::xid: return std::to_string(uint32_t(v.i));
        case TypeId::name: return std::string(v.s);
        case TypeId::json: return std::string(v.s);
        case TypeId::jsonb: {
            auto t = jsonb_out(v.s);
            return t ? std::optional<std::string>(std::move(*t)) : std::nullopt;
        }
        case TypeId::jsonpath: {
            auto t = jsonpath_out(v.s);
            return t ? std::optional<std::string>(std::move(*t)) : std::nullopt;
        }
        case TypeId::tsvector: case TypeId::tsquery: {
            auto t = v.type == TypeId::tsvector ? tsearch::vector_out(v.s) : tsearch::query_out(v.s);
            return t ? std::optional<std::string>(std::move(*t)) : std::nullopt;
        }
        case TypeId::regclass: case TypeId::regproc: case TypeId::regtype: case TypeId::regnamespace:
        case TypeId::regconfig: case TypeId::regdictionary: case TypeId::regprocedure: {
            const auto n = reg_name(v.s);
            return n.empty() ? std::to_string(reg_oid(v.s)) : std::string(n);
        }
        case TypeId::enum_: return std::string(enum_label(v.s));
        case TypeId::range: return format_range(v.s);
        case TypeId::multirange: return format_multirange(v.s);
        case TypeId::uuid: return format_uuid(v.s);
        case TypeId::bit: case TypeId::varbit: return varbit::output(v.s);
        case TypeId::aclitem: return std::string(v.s);
        case TypeId::char_: {
            // charout: a byte past ASCII as \ooo (PostgreSQL 15's).
            if (v.s.empty()) return std::string();
            const auto c = static_cast<unsigned char>(v.s[0]);
            if (c < 0x80) return std::string(1, char(c));
            return std::format("\\{}{}{}", c >> 6, (c >> 3) & 7, c & 7);
        }
    }
    return std::nullopt;
}

namespace {

// Out of line: inlined into compare and hash, they cost every call a stack
// realignment (sql_bench's group, +12 instructions a hash).
[[gnu::noinline]] int compare_regs(std::string_view a, std::string_view b) noexcept
{
    const uint32_t x = reg_oid(a), y = reg_oid(b);
    return x < y ? -1 : x > y;
}

[[gnu::noinline]] uint64_t hash_reg(std::string_view a) noexcept
{
    return hash(Value::of_int(TypeId::oid, int64_t(reg_oid(a))));
}

}

int compare(const Value& a, const Value& b) noexcept
{
    switch (a.type) {
        case TypeId::boolean: return int(a.b) - int(b.b);
        case TypeId::int2:
        case TypeId::int4:
        case TypeId::int8:
        case TypeId::date:
        case TypeId::time:
        case TypeId::timestamp:
        case TypeId::timestamptz: return a.i < b.i ? -1 : a.i > b.i;
        case TypeId::interval: return compare_intervals(a.iv, b.iv);
        case TypeId::ubigint: return uint64_t(a.i) < uint64_t(b.i) ? -1 : uint64_t(a.i) > uint64_t(b.i);
        case TypeId::float4:
        case TypeId::float8: {
            const bool an = std::isnan(a.f), bn = std::isnan(b.f);
            if (an || bn) return int(an) - int(bn);
            return a.f < b.f ? -1 : a.f > b.f;
        }
        case TypeId::numeric: return compare(a.n, b.n);
        case TypeId::oid: case TypeId::xid: return a.i < b.i ? -1 : a.i > b.i;
        case TypeId::regclass: case TypeId::regproc: case TypeId::regtype: case TypeId::regnamespace:
        case TypeId::regconfig: case TypeId::regdictionary: case TypeId::regprocedure:
            return compare_regs(a.s, b.s);
        case TypeId::array: return compare_arrays(a.s, b.s);
        case TypeId::record: return compare_records(a.s, b.s);
        case TypeId::range: return compare_ranges(a.s, b.s);
        case TypeId::multirange: return compare_multiranges(a.s, b.s);
        case TypeId::jsonb: return jsonb_compare(a.s, b.s);
        case TypeId::tsvector: return tsearch::vector_compare(a.s, b.s);
        case TypeId::tsquery: return tsearch::query_compare(a.s, b.s);
        case TypeId::bit: case TypeId::varbit: return varbit::compare(a.s, b.s);
        case TypeId::bpchar: {
            const int c = rtrim_spaces(a.s).compare(rtrim_spaces(b.s));
            return c < 0 ? -1 : c > 0;
        }
        default: {
            const int c = a.s.compare(b.s);
            return c < 0 ? -1 : c > 0;
        }
    }
}

int compare(const Value& a, const Value& b, uint16_t coll) noexcept
{
    if (coll == 0 || coll == CollIndeterminate || collation_desc(coll).bytes_order()) return compare(a, b);
    if (a.type == TypeId::array && b.type == TypeId::array && !a.null && !b.null) return compare_arrays(a.s, b.s, coll);
    if (!is_string(a.type)) return compare(a, b);
    if (a.type == TypeId::bpchar) return collate_compare(coll, rtrim_spaces(a.s), rtrim_spaces(b.s));
    return collate_compare(coll, a.s, b.s);
}

uint64_t hash(const Value& v) noexcept
{
    if (v.null) {
        return 0x6e756c6cull;
    }
    auto mix = [](uint64_t x) {
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdull;
        x ^= x >> 33;
        x *= 0xc4ceb9fe1a85ec53ull;
        return x ^ (x >> 33);
    };
    switch (v.type) {
        case TypeId::boolean: return mix(v.b ? 1 : 2);
        case TypeId::int2:
        case TypeId::int4:
        case TypeId::int8:
        case TypeId::ubigint:
        case TypeId::date:
        case TypeId::time:
        case TypeId::timestamp:
        case TypeId::timestamptz:
        case TypeId::oid: case TypeId::xid: return mix(uint64_t(v.i));
        case TypeId::interval: return hash_interval(v.iv);
        case TypeId::array: return hash_array(v.s);
        case TypeId::record: return hash_record(v.s);
        case TypeId::float4:
        case TypeId::float8: {
            double d = v.f == 0 ? 0.0 : v.f;
            if (std::isnan(d)) d = std::numeric_limits<double>::quiet_NaN();
            uint64_t w;
            std::memcpy(&w, &d, 8);
            return mix(w);
        }
        case TypeId::numeric: return hash(v.n);
        default: {
            // A reg type here, not as a case: a case of its own costs every
            // hash (sql_bench's group, +13 instructions a call).
            if (is_reg(v.type)) [[unlikely]] return hash_reg(v.s);
            if (v.type == TypeId::jsonb) [[unlikely]] return mix(jsonb_hash(v.s));
            if (is_tsearch(v.type)) [[unlikely]] return v.type == TypeId::tsvector ? tsearch::vector_hash(v.s) : tsearch::query_hash(v.s);
            if (v.type == TypeId::range) [[unlikely]] return mix(hash_range(v.s));
            if (v.type == TypeId::multirange) [[unlikely]] return mix(hash_multirange(v.s));
            const std::string_view s = v.type == TypeId::bpchar ? rtrim_spaces(v.s) : v.s;
            uint64_t h = 0xcbf29ce484222325ull;
            for (unsigned char c: s) {
                h = (h ^ c) * 0x100000001b3ull;
            }
            return mix(h);
        }
    }
}

bool same(const Value& a, const Value& b) noexcept
{
    if (a.null || b.null) {
        return a.null == b.null;
    }
    return compare(a, b) == 0;
}

namespace {

// A name: at most 63 bytes (NAMEDATALEN - 1), cut at a character's start.
std::string_view name_of(std::string_view s) noexcept
{
    if (s.size() <= 63) return s;
    size_t n = 63;
    while (n > 0 && (uint8_t(s[n]) & 0xC0) == 0x80) n--;
    return s.substr(0, n);
}

}

Expected<Value> parse_value(std::string_view text, SqlType t, TextPool& pool)
{
    switch (t.id) {
        case TypeId::range: return parse_range(text, t.mod, pool);
        case TypeId::multirange: return parse_multirange(text, t.mod, pool);
        case TypeId::enum_: {
            // enum_in's: the label as written (no trimming), the type's.
            const auto& d = enum_desc(t.mod);
            if (const auto* l = d.find(text)) {
                if (l->pending) [[unlikely]] {
                    return sql_error_detail_hint("55P04", std::format("unsafe use of new value \"{}\" of enum type {}", l->label, d.name), "",
                                                 "New enum values must be committed before they can be used.");
                }
                return Value::of_text(TypeId::enum_, l->value);
            }
            return make_error(ErrorCode::INVALID_ARGUMENT, "invalid input value for enum {}: \"{}\" (SQLSTATE 22P02)",
                              d.name, text);
        }
        case TypeId::boolean: {
            std::string s(trim(text));
            for (auto& c: s) c = char(std::tolower(static_cast<unsigned char>(c)));
            auto prefix_of = [&](std::string_view word) { return !s.empty() && word.starts_with(s); };
            if (s == "t" || s == "1" || s == "y" || prefix_of("true") || prefix_of("yes") || s == "on") return Value::of_bool(true);
            if (s == "f" || s == "0" || s == "n" || prefix_of("false") || prefix_of("no") || s == "off" || s == "of") {
                return Value::of_bool(false);
            }
            return invalid_input(t.id, text);
        }
        case TypeId::int2:
        case TypeId::int4:
        case TypeId::int8: {
            // PostgreSQL 16's pg_strtoint64_safe: a sign, 0x 0o 0b prefixes,
            // single underscores between digits (Q-R24).
            const auto s = trim(text);
            {
                // Plain decimal digits: the fast path (COPY's).
                int64_t v{};
                const char* b = s.data();
                if (!s.empty() && s[0] == '+') b++;
                auto r = std::from_chars(b, s.data() + s.size(), v);
                // ("+-1" is not a number: from_chars after the '+' took it)
                if (!s.empty() && r.ec == std::errc{} && r.ptr == s.data() + s.size() && !(b != s.data() && *b == '-')) {
                    if (!check_range(t.id, v)) {
                        return make_error(ErrorCode::INVALID_ARGUMENT, "value \"{}\" is out of range for type {} (SQLSTATE 22003)",
                                          text, type_word(t.id));
                    }
                    return Value::of_int(t.id, v);
                }
            }
            size_t i = 0;
            bool neg = false;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) neg = s[i++] == '-';
            unsigned base = 10;
            if (i + 1 < s.size() && s[i] == '0') {
                const char p = char(s[i + 1] | 0x20);
                if (p == 'x') base = 16;
                else if (p == 'o') base = 8;
                else if (p == 'b') base = 2;
                if (base != 10) i += 2;
            }
            auto digit = [&](char c) -> int {
                int d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : 99;
                return d < int(base) ? d : -1;
            };
            uint64_t mag = 0;
            bool over = false, any = false;
            while (i < s.size()) {
                if (s[i] == '_') {
                    // after a digit (or a prefix), before a digit
                    if ((base == 10 && !any) || i + 1 >= s.size() || digit(s[i + 1]) < 0) return invalid_input(t.id, text);
                    i++;
                    continue;
                }
                const int d = digit(s[i]);
                if (d < 0) return invalid_input(t.id, text);
                if (mag > (std::numeric_limits<uint64_t>::max() - unsigned(d)) / base) over = true;
                else mag = mag * base + unsigned(d);
                any = true;
                i++;
            }
            if (!any) return invalid_input(t.id, text);
            const uint64_t limit = neg ? uint64_t(1) << 63 : (uint64_t(1) << 63) - 1;
            int64_t v = 0;
            struct { std::errc ec{}; } r;
            if (over || mag > limit) r.ec = std::errc::result_out_of_range;
            else v = neg ? int64_t(0 - mag) : int64_t(mag);
            if (r.ec == std::errc::result_out_of_range) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "value \"{}\" is out of range for type {} (SQLSTATE 22003)",
                                  text, type_word(t.id));
            }
            if (!check_range(t.id, v)) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "value \"{}\" is out of range for type {} (SQLSTATE 22003)",
                                  text, type_word(t.id));
            }
            return Value::of_int(t.id, v);
        }
        case TypeId::float4:
        case TypeId::float8: {
            std::string s(trim(text));
            std::string low = s;
            for (auto& c: low) c = char(std::tolower(static_cast<unsigned char>(c)));
            if (low == "nan") return Value::of_float(t.id, std::numeric_limits<double>::quiet_NaN());
            if (low == "infinity" || low == "inf" || low == "+infinity" || low == "+inf") {
                return Value::of_float(t.id, std::numeric_limits<double>::infinity());
            }
            if (low == "-infinity" || low == "-inf") return Value::of_float(t.id, -std::numeric_limits<double>::infinity());
            char* end = nullptr;
            errno = 0;
            const double d = std::strtod(s.c_str(), &end);
            if (s.empty() || end != s.c_str() + s.size()) {
                return invalid_input(t.id, text);
            }
            // PostgreSQL's float8in / float4in: out of range above and below
            // (an underflow to zero too; float4's own range; Q-R6).
            const bool zero = d == 0;
            // float4 rounded once, from the text (Q-R13: through double, twice).
            double r = t.id == TypeId::float4 ? double(std::strtof(s.c_str(), nullptr)) : d;
            const bool range = (errno == ERANGE && (std::isinf(d) || zero))
                || (std::isinf(r) && !std::isinf(d))
                || (t.id == TypeId::float4 && r == 0 && !zero);
            if (range) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "\"{}\" is out of range for type {} (SQLSTATE 22003)",
                                  text, type_word(t.id));
            }
            return Value::of_float(t.id, r);
        }
        case TypeId::numeric: {
            LOGOS_TRY(auto n, Numeric::parse(text, pool));
            LOGOS_TRY(auto r, apply_numeric_mod(n, t.mod, pool));
            return Value::of_numeric(r);
        }
        case TypeId::unknown:
        case TypeId::text:
        case TypeId::varchar:
        case TypeId::bpchar:
            return apply_string_mod(Value::of_text(t.id == TypeId::unknown ? TypeId::text : t.id, text), t, pool, false);
        case TypeId::date: {
            LOGOS_TRY(auto d, parse_date(text));
            return Value::of_int(t.id, d);
        }
        case TypeId::time: {
            LOGOS_TRY(auto x, parse_time(text));
            return Value::of_int(t.id, round_time(x, t.mod));
        }
        case TypeId::timestamp:
        case TypeId::timestamptz: {
            LOGOS_TRY(auto x, parse_timestamp(text, t.id == TypeId::timestamptz));
            return Value::of_int(t.id, round_time(x, t.mod));
        }
        case TypeId::interval: {
            LOGOS_TRY(auto x, parse_interval(iv_range_of(t.mod) == IvRange::none ? std::string(text) : iv_text_for(text, t.mod)));
            return Value::of_interval(iv_restrict(x, t.mod));
        }
        case TypeId::bytea: {
            LOGOS_TRY(auto b, parse_bytea(text));
            return Value::of_text(t.id, pool.keep(std::move(b)));
        }
        case TypeId::xid: {
            // PB5: xidin (strtoul's: decimal, 0x hex, 0 octal; the low 32 bits).
            const auto s = trim(text);
            if (s.empty()) return invalid_input(t.id, text);
            errno = 0;
            const std::string z(s);
            char* end = nullptr;
            const unsigned long long v = std::strtoull(z.c_str(), &end, 0);
            if (end == z.c_str() || end != z.c_str() + z.size()) return invalid_input(t.id, text);   // ('-1': its bits, strtoul's)
            return Value::of_int(t.id, int64_t(uint32_t(v)));
        }
        case TypeId::oid: {
            // oidin: an unsigned 32-bit number, or a negative int4 (its bits).
            const auto s = trim(text);
            int64_t v{};
            const char* b = s.data();
            if (!s.empty() && s[0] == '+') b++;
            auto r = std::from_chars(b, s.data() + s.size(), v);
            if (s.empty() || r.ptr != s.data() + s.size()) return invalid_input(t.id, text);
            if (r.ec == std::errc::result_out_of_range || v < INT32_MIN || v > int64_t(UINT32_MAX)) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "value \"{}\" is out of range for type oid (SQLSTATE 22003)", text);
            }
            return Value::of_int(t.id, int64_t(uint32_t(v)));
        }
        case TypeId::name: return Value::of_text(t.id, name_of(text));
        case TypeId::json: {
            LOGOS_TRY_VOID(json_parse(text, nullptr, false));
            return Value::of_text(t.id, pool.keep(std::string(text)));
        }
        case TypeId::jsonb: {
            LOGOS_TRY(auto image, jsonb_in(text));
            return Value::of_text(t.id, pool.keep(std::move(image)));
        }
        case TypeId::jsonpath: {
            LOGOS_TRY(auto image, jsonpath_in(text));
            return Value::of_text(t.id, pool.keep(std::move(image)));
        }
        case TypeId::tsvector: case TypeId::tsquery: {
            LOGOS_TRY(auto image, t.id == TypeId::tsvector ? tsearch::vector_in(text) : tsearch::query_in(text));
            return Value::of_text(t.id, pool.keep(std::move(image)));
        }
        case TypeId::bit: case TypeId::varbit: {
            LOGOS_TRY(auto image, varbit::input(text, t.id == TypeId::varbit, t.mod));
            return Value::of_text(t.id, pool.keep(std::move(image)));
        }
        case TypeId::uuid: {
            auto b = parse_uuid(text);
            if (!b) return invalid_input(t.id, text);
            return Value::of_text(t.id, pool.keep(std::move(*b)));
        }
        case TypeId::char_: {
            // charin: \ooo a byte, else the first byte (none: \0).
            auto octal = [](char c) { return c >= '0' && c <= '7'; };
            if (text.size() == 4 && text[0] == '\\' && octal(text[1]) && octal(text[2]) && octal(text[3])) {
                const int b = (text[1] - '0') * 64 + (text[2] - '0') * 8 + (text[3] - '0');
                if (b > 255) return Value::of_text(t.id, pool.keep(std::string(1, char(b & 255))));
                return Value::of_text(t.id, b ? pool.keep(std::string(1, char(b))) : std::string_view());
            }
            if (text.empty() || text[0] == '\0') return Value::of_text(t.id, std::string_view());
            return Value::of_text(t.id, pool.keep(std::string(1, text[0])));
        }
        case TypeId::aclitem: {
            // G7b: its form checked (aclitemin); its roles looked up where it is shown.
            LOGOS_TRY(auto a, parse_aclitem_text(text));
            return Value::of_text(t.id, pool.keep(std::move(a)));
        }
        case TypeId::regclass: case TypeId::regproc: case TypeId::regtype: case TypeId::regnamespace:
        case TypeId::regconfig: case TypeId::regdictionary: case TypeId::regprocedure: {
            // A number only: a name is looked up in the catalog where the
            // statement runs (the binder's Fn::reg_in).
            LOGOS_TRY(auto o, parse_value(text, SqlType{TypeId::oid}, pool));
            return Value::of_text(t.id, pool.keep(make_reg(uint32_t(o.i), {})));
        }
        case TypeId::array: {
            if (!t.is_vector()) return parse_array(text, t.element(), pool);
            // int2vectorin's, oidvectorin's: the numbers apart by spaces.
            ArrayBuilder b(t.elem);
            size_t i = 0;
            while (i < text.size()) {
                while (i < text.size() && std::isspace(uint8_t(text[i]))) i++;
                const size_t j = i;
                while (i < text.size() && !std::isspace(uint8_t(text[i]))) i++;
                if (j == i) break;
                LOGOS_TRY(auto e, parse_value(text.substr(j, i - j), t.element(), pool));
                b.push(e);
            }
            auto v = array_as_vector(std::move(b).finish());
            return Value::of_text(TypeId::array, pool.keep(std::move(*v)));
        }
        case TypeId::record: {
            // G3c: a composite type's text, its fields read as their types'.
            const auto fields = record_shape_fields(t.mod);
            if (!record_shape_name(t.mod)) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "input of anonymous composite types is not implemented (SQLSTATE 0A000)");
            }
            LOGOS_TRY(auto texts, parse_record_text(text));
            if (texts.size() != fields.size()) {
                return sql_error_detail("22P02", std::format("malformed record literal: \"{}\"", text),
                                        texts.size() < fields.size() ? "Too few columns." : "Too many columns.");
            }
            std::vector<Value> vs;
            for (size_t i = 0; i < texts.size(); i++) {
                if (!texts[i]) {
                    vs.push_back(Value::null_of(fields[i].type.id));
                    continue;
                }
                LOGOS_TRY(auto v, parse_value(pool.keep(std::move(*texts[i])), fields[i].type, pool));
                vs.push_back(v);
            }
            return Value::of_text(TypeId::record, pool.keep(make_record(vs)));
        }
        case TypeId::ubigint: break;
    }
    return invalid_input(t.id, text);
}

Expected<Value> cast(const Value& v, SqlType to, TextPool& pool, bool assignment)
{
    if (v.null) {
        return Value::null_of(to.id);
    }
    const TypeId from = v.type;
    if (from == TypeId::unknown) {
        return parse_value(v.s, to, pool);
    }
    // G9: "char" and the integers (i4tochar, chartoi4: the byte signed).
    if (to.id == TypeId::char_ && is_integer(from)) {
        if (v.i < -128 || v.i > 127) return make_error(ErrorCode::INVALID_ARGUMENT, "\"char\" out of range (SQLSTATE 22003)");
        if (v.i == 0) return Value::of_text(to.id, std::string_view());
        return Value::of_text(to.id, pool.keep(std::string(1, char(int8_t(v.i)))));
    }
    if (from == TypeId::char_ && is_integer(to.id)) {
        return Value::of_int(to.id, v.s.empty() ? 0 : int64_t(int8_t(v.s[0])));
    }
    if (from == TypeId::char_ && to.id == TypeId::char_) return v;
    // H-R4: PostgreSQL 19's uuid_bytea and bytea_uuid: the 16 bytes.
    if (from == TypeId::uuid && to.id == TypeId::bytea) return Value::of_text(TypeId::bytea, v.s);
    if (from == TypeId::bytea && to.id == TypeId::uuid) {
        if (v.s.size() != 16) {
            return sql_error_detail("22P03", "invalid input length for type uuid", std::format("Expected 16 bytes, got {}.", v.s.size()));
        }
        return Value::of_text(TypeId::uuid, v.s);
    }
    if (to.id == TypeId::name) {
        if (is_string(from)) return Value::of_text(to.id, name_of(from == TypeId::bpchar ? rtrim_spaces(v.s) : v.s));
        auto s = format(v);
        return Value::of_text(to.id, name_of(pool.keep(std::move(*s))));
    }
    if (is_string(to.id)) {
        if (is_string(from)) {
            Value t = v;
            if (from == TypeId::bpchar && to.id != TypeId::bpchar) {
                t.s = rtrim_spaces(t.s);
            }
            if (from == TypeId::name) t.type = to.id;
            return apply_string_mod(t, to, pool, assignment);
        }
        auto s = format(v);
        const std::string_view kept = from == TypeId::boolean ? std::string_view(v.b ? "true" : "false")
                                                               : pool.keep(std::move(*s));
        return apply_string_mod(Value::of_text(to.id, kept), to, pool, assignment);
    }
    if (is_string(from)) {
        if ((to.id == TypeId::bit || to.id == TypeId::varbit) && to.mod >= 0) [[unlikely]] {
            // PB5: CoerceViaIO (bit_in of any length) then the length's coercion
            // (an explicit cast pads or truncates: ('x' || hex)::bit(64)).
            LOGOS_TRY(auto any, parse_value(from == TypeId::bpchar ? rtrim_spaces(v.s) : v.s, SqlType{to.id}, pool));
            LOGOS_TRY(auto image, varbit::coerce(any.s, to.id == TypeId::varbit, to.mod, !assignment));
            return Value::of_text(to.id, pool.keep(std::move(image)));
        }
        return parse_value(from == TypeId::bpchar ? rtrim_spaces(v.s) : v.s, to, pool);
    }
    if (from == TypeId::enum_ && to.id == TypeId::enum_) return v;   // one type's (the binder's)
    if (from == TypeId::range && to.id == TypeId::range) return v;   // G14: one type's (the binder's)
    if (from == TypeId::multirange && to.id == TypeId::multirange) return v;
    if (from == TypeId::range && to.id == TypeId::multirange) {
        // The range's multirange (PostgreSQL's cast by the multirange's constructor).
        const std::string r(v.s);
        return Value::of_text(to.id, pool.keep(make_multirange(range_subtype(v.s), range_discrete(v.s), std::span(&r, 1))));
    }
    if (from == TypeId::record && to.id == TypeId::record) {
        // G3c: a record to a composite type: field by field (PostgreSQL's
        // record to composite cast), its count the type's.
        const auto fields = record_shape_fields(to.mod);
        if (!record_shape_name(to.mod)) return v;
        auto vs = record_fields(v.s);
        if (vs.size() != fields.size()) {
            return sql_error_detail("42846", std::format("cannot cast type record to {}", type_name(to)),
                                    std::format("Input has too {} columns.", vs.size() < fields.size() ? "few" : "many"));
        }
        for (size_t i = 0; i < vs.size(); i++) {
            LOGOS_TRY(vs[i], cast(vs[i], fields[i].type, pool, assignment));
        }
        return Value::of_text(TypeId::record, pool.keep(make_record(vs)));
    }
    if (to.id == TypeId::array) {
        if (from == TypeId::array) {
            LOGOS_TRY(auto r, cast_array(v.s, to.element(), pool, assignment));
            const bool was = ArrayView::of(r.s) && ArrayView::of(r.s)->vector();
            if (to.is_vector() && !was) {
                // docs/sql-pg-dump-design.md: one dimension of no NULL, from 0.
                auto vec = array_as_vector(r.s);
                if (!vec) return sql_error_detail("22004", std::format("cannot cast to {}", type_name(to)), "The array must have one dimension and no NULL.");
                r.s = pool.keep(std::move(*vec));
            }
            else if (!to.is_vector() && was) {
                r.s = pool.keep(vector_as_array(r.s));
            }
            return r;
        }
        return make_error(ErrorCode::INVALID_ARGUMENT, "cannot cast type {} to {} (SQLSTATE 42846)", type_name(SqlType{from}), type_name(to));
    }
    if (to.id == TypeId::oid) {
        // PostgreSQL's integer to oid: the low 32 bits of a value in int4's or
        // oid's range.
        if (from == TypeId::oid) return v;
        if (is_integer(from)) {
            if (v.i < INT32_MIN || v.i > int64_t(UINT32_MAX)) return out_of_range(TypeId::oid);
            return Value::of_int(to.id, int64_t(uint32_t(v.i)));
        }
    }
    if (is_reg(from) && (to.id == TypeId::oid || is_integer(to.id))) {
        // A reg type is its oid (binary coercible, as PostgreSQL's).
        const Value o = Value::of_int(TypeId::oid, int64_t(reg_oid(v.s)));
        return to.id == TypeId::oid ? o : cast(o, to, pool, assignment);
    }
    if (from == TypeId::oid && is_integer(to.id)) {
        // oid to int4 keeps the bits (4294967295 is -1), as PostgreSQL's.
        const int64_t x = to.id == TypeId::int8 ? v.i : int64_t(int32_t(uint32_t(v.i)));
        LOGOS_TRY(auto y, check_range(to.id, x));
        return Value::of_int(to.id, y);
    }
    if (from == TypeId::jsonb && (is_numeric_category(to.id) || to.id == TypeId::boolean)) {
        // PostgreSQL's jsonb_numeric, jsonb_int4, jsonb_bool, ...: a scalar
        // of the kind; a JSON null is NULL.
        LOGOS_TRY(auto sc, jsonb_scalar(v.s, pool));
        if (sc.kind == "null") return Value::null_of(to.id);
        const bool fits = to.id == TypeId::boolean ? sc.kind == "boolean" : sc.kind == "numeric";
        if (!fits) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "cannot cast jsonb {} to type {} (SQLSTATE 22023)", sc.kind,
                              type_name(SqlType{to.id}));
        }
        if (to.id == TypeId::boolean) return Value::of_bool(sc.b);
        return cast(Value::of_numeric(sc.n), to, pool, assignment);
    }
    if (from == to.id && (is_datetime(from) || from == TypeId::interval)) {
        Value r = v;
        if (from == TypeId::interval) r.iv = iv_restrict(r.iv, to.mod);
        else if (from != TypeId::date) r.i = round_time(r.i, to.mod);
        return r;
    }
    switch (to.id) {
        case TypeId::date:
            if (from == TypeId::timestamp || from == TypeId::timestamptz) {
                if (!ts_finite(v.i)) return Value::of_int(to.id, v.i == TS_NOEND ? DATE_NOEND : DATE_NOBEGIN);
                return Value::of_int(to.id, v.i >= 0 ? v.i / USECS_PER_DAY : -((-v.i + USECS_PER_DAY - 1) / USECS_PER_DAY));
            }
            break;
        case TypeId::timestamp:
        case TypeId::timestamptz:
            if (from == TypeId::date) {
                if (!date_finite(v.i)) return Value::of_int(to.id, v.i == DATE_NOEND ? TS_NOEND : TS_NOBEGIN);
                const __int128 x = __int128(v.i) * USECS_PER_DAY;
                // PostgreSQL's range, not int64's (Q-R35: 294277-01-01 was taken).
                if (x < INT64_MIN || x > INT64_MAX || !ts_valid(int64_t(x))) {
                    return make_error(ErrorCode::INVALID_ARGUMENT, "date out of range for timestamp (SQLSTATE 22008)");
                }
                return Value::of_int(to.id, int64_t(x));
            }
            if (from == TypeId::timestamp || from == TypeId::timestamptz) return Value::of_int(to.id, round_time(v.i, to.mod));
            break;
        case TypeId::time:
            if (from == TypeId::timestamp || from == TypeId::timestamptz) {
                if (!ts_finite(v.i)) return Value::null_of(TypeId::time);   // PostgreSQL's timestamp_time
                int64_t t = v.i % USECS_PER_DAY;
                if (t < 0) t += USECS_PER_DAY;
                return Value::of_int(to.id, round_time(t, to.mod));
            }
            if (from == TypeId::interval) {
                int64_t t = v.iv.us % USECS_PER_DAY;
                if (t < 0) t += USECS_PER_DAY;
                return Value::of_int(to.id, t);
            }
            break;
        case TypeId::interval:
            if (from == TypeId::time) return Value::of_interval(Interval{v.i, 0, 0});
            break;
        case TypeId::boolean:
            if (from == TypeId::boolean) return v;
            if (from == TypeId::int4) return Value::of_bool(v.i != 0);
            break;
        case TypeId::bit:
        case TypeId::varbit:
            // PB3: a bit string to a length (bit(), varbit(): an explicit cast pads
            // or truncates); int4 and int8 to bit (bitfromint4, bitfromint8). In
            // the switch: off the other casts' paths.
            if (is_bitstring(from)) {
                if (to.mod < 0) return Value::of_text(to.id, v.s);
                LOGOS_TRY(auto image, varbit::coerce(v.s, to.id == TypeId::varbit, to.mod, !assignment));
                return Value::of_text(to.id, pool.keep(std::move(image)));
            }
            if (to.id == TypeId::bit && (from == TypeId::int4 || from == TypeId::int8)) {
                LOGOS_TRY(auto image, varbit::from_int(v.i, from == TypeId::int8, to.mod));
                return Value::of_text(to.id, pool.keep(std::move(image)));
            }
            break;
        case TypeId::int2:
        case TypeId::int4:
        case TypeId::int8: {
            if (is_integer(from)) {
                LOGOS_TRY(auto x, check_range(to.id, v.i));
                return Value::of_int(to.id, x);
            }
            if (from == TypeId::bit && to.id != TypeId::int2) [[unlikely]] {   // PB3: bittoint4, bittoint8
                LOGOS_TRY(auto x, varbit::to_int(v.s, to.id == TypeId::int8));
                return Value::of_int(to.id, x);
            }
            if (from == TypeId::boolean && to.id == TypeId::int4) return Value::of_int(to.id, v.b ? 1 : 0);
            if (is_float(from)) {
                if (std::isnan(v.f) || std::isinf(v.f)) return out_of_range(to.id);
                const double r = std::nearbyint(v.f);   // rint: half to even, as PostgreSQL
                if (r < -9.2233720368547758e18 || r >= 9.2233720368547758e18) return out_of_range(to.id);
                LOGOS_TRY(auto x, check_range(to.id, int64_t(r)));
                return Value::of_int(to.id, x);
            }
            if (from == TypeId::numeric) {
                if (v.n.is_special()) { LOGOS_TRY(auto never, v.n.to_int64(type_word(to.id))); (void)never; }
                auto x = v.n.to_int64();
                if (!x) return out_of_range(to.id);
                LOGOS_TRY(auto y, check_range(to.id, *x));
                return Value::of_int(to.id, y);
            }
            break;
        }
        case TypeId::float4:
        case TypeId::float8: {
            double d;
            if (is_integer(from)) d = double(v.i);
            else if (is_float(from)) d = v.f;
            else if (from == TypeId::numeric) {
                // PostgreSQL's numeric_float8 / _float4: the special values as
                // the float's, else float8in / float4in of its text.
                if (v.n.is_special()) {
                    return Value::of_float(to.id, v.n.to_double());
                }
                const std::string text = v.n.text();
                const double x = to.id == TypeId::float4 ? double(std::strtof(text.c_str(), nullptr))
                                                         : std::strtod(text.c_str(), nullptr);
                if (std::isinf(x) || (x == 0 && v.n.sign() != 0)) {
                    return make_error(ErrorCode::INVALID_ARGUMENT, "\"{}\" is out of range for type {} (SQLSTATE 22003)",
                                      text, to.id == TypeId::float4 ? "real" : "double precision");
                }
                return Value::of_float(to.id, x);
            }
            else break;
            if (to.id == TypeId::float4) {
                // PostgreSQL's float84: rounded to float, then checked; a
                // numeric's text rounded once (Q-R13: twice, through double).
                const float r = from == TypeId::numeric ? std::strtof(v.n.text().c_str(), nullptr) : float(d);
                if (std::isinf(r) && !std::isinf(d)) {
                    return make_error(ErrorCode::INVALID_ARGUMENT, "value out of range: overflow (SQLSTATE 22003)");
                }
                if (r == 0.0f && d != 0.0) {
                    return make_error(ErrorCode::INVALID_ARGUMENT, "value out of range: underflow (SQLSTATE 22003)");
                }
                d = double(r);
            }
            return Value::of_float(to.id, d);
        }
        case TypeId::numeric: {
            Numeric n;
            if (is_integer(from)) n = Numeric::of_int(v.i);
            else if (is_float(from)) {
                // float4's FLT_DIG significant digits, float8's DBL_DIG
                // (PostgreSQL's float4_numeric, float8_numeric; Q-R6).
                LOGOS_TRY(auto x, from == TypeId::float4 ? Numeric::of_double(v.f, pool, 6) : Numeric::of_double(v.f, pool));
                n = x;
            }
            else if (from == TypeId::numeric) n = v.n;
            else break;
            LOGOS_TRY(auto r, apply_numeric_mod(n, to.mod, pool));
            return Value::of_numeric(r);
        }
        default:
            break;
    }
    if ((from == TypeId::bytea || from == TypeId::json || from == TypeId::jsonb || from == TypeId::jsonpath || from == TypeId::uuid
         || from == TypeId::tsvector || from == TypeId::tsquery
         || from == TypeId::aclitem)
        && to.id == from) {
        return v;
    }
    if (from == TypeId::json && to.id == TypeId::jsonb) return parse_value(v.s, to, pool);
    if (from == TypeId::jsonb && to.id == TypeId::json) {
        LOGOS_TRY(auto t, jsonb_out(v.s));
        return Value::of_text(to.id, pool.keep(std::move(t)));
    }
    return make_error(ErrorCode::INVALID_ARGUMENT, "cannot cast type {} to {} (SQLSTATE 42846)",
                      type_name(SqlType{from}), type_name(to));
}

}
