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
#include <memoria/sql/array.hpp>
#include <memoria/sql/record.hpp>

#include <algorithm>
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

// PostgreSQL's float8out / float4out: the shortest text that reads back,
// exponential below 1e-4 and from 1e15 (1e6 for real).
std::string float_text(double d, bool single)
{
    if (std::isnan(d)) return "NaN";
    if (std::isinf(d)) return d > 0 ? "Infinity" : "-Infinity";
    if (d == 0) return std::signbit(d) ? "-0" : "0";
    char buf[64];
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
    int exp = std::atoi(std::string(t.substr(e + 1)).c_str());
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
        case TypeId::name: return "name";
        case TypeId::record: return "record";
        case TypeId::regclass: return "regclass";
        case TypeId::regproc: return "regproc";
        case TypeId::regtype: return "regtype";
        case TypeId::regnamespace: return "regnamespace";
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

Expected<Numeric> apply_numeric_mod(Numeric n, int32_t mod)
{
    if (mod < 0) {
        return n;
    }
    const int p = mod >> 16, sc = mod & 0xFFFF;
    LOGOS_TRY(auto r, n.rescale(sc));
    // Digits before the point at most p − s.
    Numeric whole = r;
    whole.coef = r.coef < 0 ? -r.coef : r.coef;
    int ipdigits = 0;
    for (i128 v = whole.coef; v > 0; v /= 10) ipdigits++;
    ipdigits -= sc;
    if (ipdigits > p - sc) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "numeric field overflow (SQLSTATE 22003)");
    }
    return r;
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

Expected<int64_t> check_range(TypeId t, int64_t v)
{
    if (t == TypeId::int2 && (v < INT16_MIN || v > INT16_MAX)) return out_of_range(t);
    if (t == TypeId::int4 && (v < INT32_MIN || v > INT32_MAX)) return out_of_range(t);
    return v;
}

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
        case TypeId::oid: return std::to_string(uint32_t(v.i));
        case TypeId::name: return std::string(v.s);
        case TypeId::regclass: case TypeId::regproc: case TypeId::regtype: case TypeId::regnamespace: {
            const auto n = reg_name(v.s);
            return n.empty() ? std::to_string(reg_oid(v.s)) : std::string(n);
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
        case TypeId::oid: return a.i < b.i ? -1 : a.i > b.i;
        case TypeId::regclass: case TypeId::regproc: case TypeId::regtype: case TypeId::regnamespace:
            return compare_regs(a.s, b.s);
        case TypeId::array: return compare_arrays(a.s, b.s);
        case TypeId::record: return compare_records(a.s, b.s);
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
        case TypeId::oid: return mix(uint64_t(v.i));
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
            const auto s = trim(text);
            int64_t v{};
            const char* b = s.data();
            if (!s.empty() && s[0] == '+') b++;
            auto r = std::from_chars(b, s.data() + s.size(), v);
            if (s.empty() || r.ptr != s.data() + s.size()) {
                return invalid_input(t.id, text);
            }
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
            if (errno == ERANGE && std::isinf(d)) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "\"{}\" is out of range for type {} (SQLSTATE 22003)",
                                  text, type_word(t.id));
            }
            return Value::of_float(t.id, t.id == TypeId::float4 ? double(float(d)) : d);
        }
        case TypeId::numeric: {
            auto n = Numeric::parse(text);
            if (!n) {
                return invalid_input(t.id, text);
            }
            LOGOS_TRY(auto r, apply_numeric_mod(*n, t.mod));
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
            LOGOS_TRY(auto x, parse_interval(text));
            x.us = round_time(x.us, t.mod);
            return Value::of_interval(x);
        }
        case TypeId::bytea: {
            LOGOS_TRY(auto b, parse_bytea(text));
            return Value::of_text(t.id, pool.keep(std::move(b)));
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
        case TypeId::regclass: case TypeId::regproc: case TypeId::regtype: case TypeId::regnamespace: {
            // A number only: a name is looked up in the catalog where the
            // statement runs (the binder's Fn::reg_in).
            LOGOS_TRY(auto o, parse_value(text, SqlType{TypeId::oid}, pool));
            return Value::of_text(t.id, pool.keep(make_reg(uint32_t(o.i), {})));
        }
        case TypeId::array: return parse_array(text, t.element(), pool);
        case TypeId::record:
            return make_error(ErrorCode::INVALID_ARGUMENT, "input of anonymous composite types is not implemented (SQLSTATE 0A000)");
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
        return parse_value(from == TypeId::bpchar ? rtrim_spaces(v.s) : v.s, to, pool);
    }
    if (to.id == TypeId::array) {
        if (from == TypeId::array) return cast_array(v.s, to.element(), pool, assignment);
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
    if (from == to.id && (is_datetime(from) || from == TypeId::interval)) {
        Value r = v;
        if (from == TypeId::interval) r.iv.us = round_time(r.iv.us, to.mod);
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
                if (x < INT64_MIN || x > INT64_MAX) return make_error(ErrorCode::INVALID_ARGUMENT, "date out of range for timestamp (SQLSTATE 22008)");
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
        case TypeId::int2:
        case TypeId::int4:
        case TypeId::int8: {
            if (is_integer(from)) {
                LOGOS_TRY(auto x, check_range(to.id, v.i));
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
            else if (from == TypeId::numeric) d = v.n.to_double();
            else break;
            if (to.id == TypeId::float4) {
                // PostgreSQL's float84: rounded to float, then checked.
                const float r = float(d);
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
                LOGOS_TRY(auto x, Numeric::of_double(v.f));
                n = x;
            }
            else if (from == TypeId::numeric) n = v.n;
            else break;
            LOGOS_TRY(auto r, apply_numeric_mod(n, to.mod));
            return Value::of_numeric(r);
        }
        default:
            break;
    }
    if (from == TypeId::bytea && to.id == TypeId::bytea) return v;
    return make_error(ErrorCode::INVALID_ARGUMENT, "cannot cast type {} to {} (SQLSTATE 42846)",
                      type_name(SqlType{from}), type_name(to));
}

}
