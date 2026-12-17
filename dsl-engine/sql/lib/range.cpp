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

// G14 (docs/sql-pg-gaps-design.md): PostgreSQL 19's rangetypes.c and
// multirangetypes.c, their texts, orders and errors.

#include <memoria/sql/range.hpp>
#include <memoria/sql/array.hpp>
#include <memoria/sql/text_pool.hpp>

#include "engine.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <unordered_map>

namespace memoria::sql {

namespace {

std::mutex& descs_mutex()
{
    static std::mutex m;
    return m;
}

std::deque<RangeDesc>& descs()
{
    static std::deque<RangeDesc> all = [] {
        std::deque<RangeDesc> d;
        auto add = [&](uint32_t oid, uint32_t arr, uint32_t mr, uint32_t mr_arr, const char* name, const char* mr_name,
                       TypeId sub, bool discrete) {
            d.push_back(RangeDesc{oid, arr, mr, mr_arr, name, mr_name, SqlType{sub}, discrete});
        };
        // PostgreSQL's pg_range and pg_type (ids Int4Range ... Int8Range).
        add(3904, 3905, 4451, 6150, "int4range", "int4multirange", TypeId::int4, true);
        add(3906, 3907, 4532, 6151, "numrange", "nummultirange", TypeId::numeric, false);
        add(3908, 3909, 4533, 6152, "tsrange", "tsmultirange", TypeId::timestamp, false);
        add(3910, 3911, 4534, 6153, "tstzrange", "tstzmultirange", TypeId::timestamptz, false);
        add(3912, 3913, 4535, 6155, "daterange", "datemultirange", TypeId::date, true);
        add(3926, 3927, 4536, 6157, "int8range", "int8multirange", TypeId::int8, true);
        return d;
    }();
    return all;
}

template <typename T>
T load(const char* p) noexcept
{
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

template <typename T>
void store(std::string& out, T v)
{
    char b[sizeof v];
    std::memcpy(b, &v, sizeof v);
    out.append(b, sizeof v);
}

}

thread_local uint16_t tl_range_coll = 0;

int32_t range_type(RangeDesc d)
{
    static std::unordered_map<std::string, int32_t> ids;
    std::string key = std::format("{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}", d.oid, d.array_oid, d.mr_oid, d.mr_array_oid,
                                  d.name.size(), d.name, d.mr_name.size(), d.mr_name, int(d.subtype.id), d.subtype.mod,
                                  int(d.discrete), d.subtype.coll);
    std::lock_guard lock(descs_mutex());
    auto& all = descs();
    for (int32_t i = 0; i < BuiltinRanges; i++) {
        const auto& b = all[size_t(i)];
        if (b.oid == d.oid && b.name == d.name) return i;
    }
    auto [it, made] = ids.try_emplace(std::move(key), int32_t(all.size()));
    if (made) all.push_back(std::move(d));
    return it->second;
}

const RangeDesc& range_desc(int32_t id)
{
    static const RangeDesc none{};
    std::lock_guard lock(descs_mutex());
    auto& all = descs();
    if (id < 0 || size_t(id) >= all.size()) return none;
    return all[size_t(id)];   // a deque's elements do not move
}

std::optional<int32_t> range_of_oid(uint32_t oid, bool multi) noexcept
{
    std::lock_guard lock(descs_mutex());
    auto& all = descs();
    // The latest description of the OID (a type altered or made again).
    for (size_t i = all.size(); i-- > 0;) {
        if ((multi ? all[i].mr_oid : all[i].oid) == oid) return int32_t(i);
    }
    return std::nullopt;
}

std::optional<SqlType> builtin_range_named(std::string_view name) noexcept
{
    auto& all = descs();
    for (int32_t i = 0; i < BuiltinRanges; i++) {
        if (all[size_t(i)].name == name) return SqlType{TypeId::range, i};
        if (all[size_t(i)].mr_name == name) return SqlType{TypeId::multirange, i};
    }
    return std::nullopt;
}

std::optional<int32_t> builtin_range_of(TypeId subtype) noexcept
{
    switch (subtype) {
        case TypeId::int2:
        case TypeId::int4: return Int4Range;
        case TypeId::int8: return Int8Range;
        case TypeId::numeric: return NumRange;
        case TypeId::timestamp: return TsRange;
        case TypeId::timestamptz: return TstzRange;
        case TypeId::date: return DateRange;
        default: return std::nullopt;
    }
}

// ---- bytes

TypeId range_subtype(std::string_view b) noexcept
{
    return b.size() >= 2 ? TypeId(uint8_t(b[1])) : TypeId::unknown;
}

bool range_discrete(std::string_view b) noexcept
{
    return !b.empty() && (uint8_t(b[0]) & RangeDiscrete);
}

Range range_of(std::string_view b) noexcept
{
    Range r;
    if (b.size() < 2) {
        r.empty = true;
        return r;
    }
    const auto f = uint8_t(b[0]);
    const TypeId sub = TypeId(uint8_t(b[1]));
    if (f & RangeEmpty) {
        r.empty = true;
        return r;
    }
    size_t pos = 2, next = 0;
    r.lo.inf = f & RangeLbInf;
    r.lo.inc = f & RangeLbInc;
    r.hi.inf = f & RangeUbInf;
    r.hi.inc = f & RangeUbInc;
    if (!r.lo.inf) {
        r.lo.v = detail::get_value(b, pos, sub, next);
        pos = next;
    }
    if (!r.hi.inf) r.hi.v = detail::get_value(b, pos, sub, next);
    return r;
}

namespace {

std::string range_bytes(TypeId sub, bool discrete, const Range& r)
{
    std::string out;
    uint8_t f = discrete ? RangeDiscrete : 0;
    if (r.empty) {
        out.push_back(char(f | RangeEmpty));
        out.push_back(char(uint8_t(sub)));
        return out;
    }
    if (r.lo.inf) f |= RangeLbInf;
    else if (r.lo.inc) f |= RangeLbInc;
    if (r.hi.inf) f |= RangeUbInf;
    else if (r.hi.inc) f |= RangeUbInc;
    out.push_back(char(f));
    out.push_back(char(uint8_t(sub)));
    if (!r.lo.inf) detail::put_value(out, sub, r.lo.v);
    if (!r.hi.inf) detail::put_value(out, sub, r.hi.v);
    return out;
}

// The discrete types' canonical functions (int4range_canonical, ...): v + 1.
Expected<Value> next_of(TypeId sub, const Value& v)
{
    switch (sub) {
        case TypeId::int2:
        case TypeId::int4:
            if (v.i >= INT32_MAX) return sql_error("22003", "integer out of range");
            return Value::of_int(sub, v.i + 1);
        case TypeId::int8:
            if (v.i == INT64_MAX) return sql_error("22003", "bigint out of range");
            return Value::of_int(sub, v.i + 1);
        case TypeId::date:
            if (!date_valid(v.i + 1)) return sql_error("22008", "date out of range");
            return Value::of_int(sub, v.i + 1);
        default: return v;
    }
}

}

Expected<std::string> make_range(TypeId sub, bool discrete, Range r)
{
    if (r.lo.inf) r.lo.inc = false;
    if (r.hi.inf) r.hi.inc = false;
    if (!r.empty && !r.lo.inf && !r.hi.inf) {
        const int c = compare(r.lo.v, r.hi.v, tl_range_coll);
        if (c > 0) return sql_error("22000", "range lower bound must be less than or equal to range upper bound");
        if (c == 0 && !(r.lo.inc && r.hi.inc)) r.empty = true;
    }
    if (!r.empty && discrete) {
        // The canonical form [a, b), then range_serialize's check again.
        bool moved = false;
        // daterange_canonical: an infinite date stays as it is.
        auto steps = [&](const Value& v) { return sub != TypeId::date || date_finite(v.i); };
        if (!r.lo.inf && !r.lo.inc && steps(r.lo.v)) {
            LOGOS_TRY(r.lo.v, next_of(sub, r.lo.v));
            r.lo.inc = true;
            moved = true;
        }
        if (!r.hi.inf && r.hi.inc && steps(r.hi.v)) {
            LOGOS_TRY(r.hi.v, next_of(sub, r.hi.v));
            r.hi.inc = false;
            moved = true;
        }
        if (moved && !r.lo.inf && !r.hi.inf) {
            const int c = compare(r.lo.v, r.hi.v, tl_range_coll);
            if (c > 0) return sql_error("22000", "range lower bound must be less than or equal to range upper bound");
            if (c == 0 && !(r.lo.inc && r.hi.inc)) r.empty = true;
        }
    }
    return range_bytes(sub, discrete, r);
}

std::string empty_range(TypeId sub, bool discrete)
{
    Range r;
    r.empty = true;
    return range_bytes(sub, discrete, r);
}

// ---- order

namespace {

// range_cmp_bound_values: the values only (an infinite bound: its side's end).
int cmp_bound_values(const RangeBound& a, bool a_lower, const RangeBound& b, bool b_lower) noexcept
{
    if (a.inf && b.inf) {
        if (a_lower == b_lower) return 0;
        return a_lower ? -1 : 1;
    }
    if (a.inf) return a_lower ? -1 : 1;
    if (b.inf) return b_lower ? 1 : -1;
    return compare(a.v, b.v, tl_range_coll);
}

}

int range_cmp_bounds(const RangeBound& a, bool a_lower, const RangeBound& b, bool b_lower) noexcept
{
    if (a.inf && b.inf) {
        if (a_lower == b_lower) return 0;
        return a_lower ? -1 : 1;
    }
    if (a.inf) return a_lower ? -1 : 1;
    if (b.inf) return b_lower ? 1 : -1;
    const int c = compare(a.v, b.v, tl_range_coll);
    if (c != 0) return c;
    if (!a.inc && !b.inc) {
        if (a_lower == b_lower) return 0;
        return a_lower ? 1 : -1;
    }
    if (!a.inc) return a_lower ? 1 : -1;
    if (!b.inc) return b_lower ? -1 : 1;
    return 0;
}

int compare_ranges(std::string_view a, std::string_view b) noexcept
{
    const Range x = range_of(a), y = range_of(b);
    if (x.empty || y.empty) return int(y.empty) - int(x.empty);
    int c = range_cmp_bounds(x.lo, true, y.lo, true);
    if (c == 0) c = range_cmp_bounds(x.hi, false, y.hi, false);
    return c < 0 ? -1 : c > 0;
}

uint64_t hash_range(std::string_view a) noexcept
{
    const Range r = range_of(a);
    const uint8_t f = a.empty() ? 0 : uint8_t(uint8_t(a[0]) & ~RangeDiscrete);
    uint64_t h = 0x72616e6765ull ^ f;
    auto mix = [&](uint64_t x) {
        h ^= x + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    };
    if (!r.empty) {
        if (!r.lo.inf) mix(hash(r.lo.v));
        if (!r.hi.inf) mix(hash(r.hi.v));
    }
    return h;
}

// ---- text

namespace {

void bound_text(std::string& out, const Value& v)
{
    // range_bound_escape: quoted when empty or holding a special character.
    const std::string t = format(v).value_or("");
    bool quote = t.empty();
    for (char c: t) {
        quote |= c == '"' || c == '\\' || c == '(' || c == ')' || c == '[' || c == ']' || c == ',' || std::isspace(uint8_t(c));
    }
    if (!quote) {
        out += t;
        return;
    }
    out += '"';
    for (char c: t) {
        if (c == '"' || c == '\\') out += c;
        out += c;
    }
    out += '"';
}

}

std::string format_range(std::string_view bytes)
{
    const Range r = range_of(bytes);
    if (r.empty) return "empty";
    std::string out(1, r.lo.inc ? '[' : '(');
    if (!r.lo.inf) bound_text(out, r.lo.v);
    out += ',';
    if (!r.hi.inf) bound_text(out, r.hi.v);
    out += r.hi.inc ? ']' : ')';
    return out;
}

namespace {

bool empty_word(std::string_view s, size_t at) noexcept
{
    static constexpr std::string_view w = "empty";
    if (s.size() - at < w.size()) return false;
    for (size_t i = 0; i < w.size(); i++) {
        if (std::tolower(uint8_t(s[at + i])) != w[i]) return false;
    }
    return true;
}

}

Expected<Value> parse_range(std::string_view text, int32_t desc, TextPool& pool)
{
    const RangeDesc& d = range_desc(desc);
    RangeCollScope coll_scope(d.subtype.coll);
    auto malformed = [&](std::string_view why) {
        return sql_error_detail("22P02", std::format("malformed range literal: \"{}\"", text), why);
    };
    size_t i = 0;
    auto skip = [&] {
        while (i < text.size() && std::isspace(uint8_t(text[i]))) i++;
    };
    skip();
    if (empty_word(text, i)) {
        i += 5;
        skip();
        if (i != text.size()) return malformed("Junk after \"empty\" key word.");
        return Value::of_text(TypeId::range, pool.keep(empty_range(d.subtype.id, d.discrete)));
    }
    Range r;
    if (i < text.size() && text[i] == '[') r.lo.inc = true;
    else if (i >= text.size() || text[i] != '(') return malformed("Missing left parenthesis or bracket.");
    i++;
    // range_parse_bound: none before , ) ]: infinite.
    auto bound = [&](std::optional<std::string>& out) -> Expected<void> {
        if (i < text.size() && (text[i] == ',' || text[i] == ')' || text[i] == ']')) return {};
        std::string s;
        bool quoted = false;
        while (true) {
            if (i >= text.size()) return malformed("Unexpected end of input.");
            if (!quoted && (text[i] == ',' || text[i] == ')' || text[i] == ']')) break;
            const char c = text[i++];
            if (c == '\\') {
                if (i >= text.size()) return malformed("Unexpected end of input.");
                s += text[i++];
            }
            else if (c == '"') {
                if (!quoted) quoted = true;
                else if (i < text.size() && text[i] == '"') {
                    s += '"';
                    i++;
                }
                else quoted = false;
            }
            else s += c;
        }
        out = std::move(s);
        return {};
    };
    std::optional<std::string> lo, hi;
    LOGOS_TRY_VOID(bound(lo));
    if (i < text.size() && text[i] == ',') i++;
    else return malformed("Missing comma after lower bound.");
    LOGOS_TRY_VOID(bound(hi));
    if (i < text.size() && text[i] == ']') r.hi.inc = true;
    else if (i >= text.size() || text[i] != ')') return malformed("Too many commas.");
    i++;
    skip();
    if (i != text.size()) return malformed("Junk after right parenthesis or bracket.");
    if (lo) {
        LOGOS_TRY(r.lo.v, parse_value(*lo, d.subtype, pool));
        r.lo.inf = false;
    }
    if (hi) {
        LOGOS_TRY(r.hi.v, parse_value(*hi, d.subtype, pool));
        r.hi.inf = false;
    }
    LOGOS_TRY(auto bytes, make_range(d.subtype.id, d.discrete, r));
    return Value::of_text(TypeId::range, pool.keep(std::move(bytes)));
}

Expected<std::pair<bool, bool>> range_flags(std::string_view f)
{
    if (f.size() == 2 && (f[0] == '[' || f[0] == '(') && (f[1] == ']' || f[1] == ')')) return std::pair{f[0] == '[', f[1] == ']'};
    return sql_error_detail_hint("42601", "invalid range bound flags", "", "Valid values are \"[]\", \"[)\", \"(]\", and \"()\".");
}

// ---- operators

bool range_contains_elem(const Range& r, const Value& v) noexcept
{
    if (r.empty) return false;
    if (!r.lo.inf) {
        const int c = compare(r.lo.v, v, tl_range_coll);
        if (c > 0 || (c == 0 && !r.lo.inc)) return false;
    }
    if (!r.hi.inf) {
        const int c = compare(r.hi.v, v, tl_range_coll);
        if (c < 0 || (c == 0 && !r.hi.inc)) return false;
    }
    return true;
}

namespace {

bool contains(const Range& a, const Range& b) noexcept
{
    if (b.empty) return true;
    if (a.empty) return false;
    return range_cmp_bounds(a.lo, true, b.lo, true) <= 0 && range_cmp_bounds(a.hi, false, b.hi, false) >= 0;
}

bool overlaps(const Range& a, const Range& b) noexcept
{
    if (a.empty || b.empty) return false;
    if (range_cmp_bounds(a.lo, true, b.lo, true) >= 0 && range_cmp_bounds(a.lo, true, b.hi, false) <= 0) return true;
    if (range_cmp_bounds(b.lo, true, a.lo, true) >= 0 && range_cmp_bounds(b.lo, true, a.hi, false) <= 0) return true;
    return false;
}

// bounds_adjacent: an upper bound a and a lower bound b with nothing between.
bool bounds_adjacent(const RangeBound& a, const RangeBound& b, TypeId sub, bool discrete) noexcept
{
    const int c = cmp_bound_values(a, false, b, true);
    if (c < 0) {
        if (!discrete) return false;
        // The values between them, as a canonical range: none.
        Range between;
        between.lo = RangeBound{a.v, a.inf, !a.inc};
        between.hi = RangeBound{b.v, b.inf, !b.inc};
        auto bytes = make_range(sub, discrete, between);
        return bytes && range_of(*bytes).empty;
    }
    if (c == 0) return a.inc != b.inc;
    return false;
}

}

bool range_test(RangePred p, const Range& a, const Range& b, TypeId sub, bool discrete) noexcept
{
    switch (p) {
        case RangePred::contains: return contains(a, b);
        case RangePred::contained: return contains(b, a);
        case RangePred::overlaps: return overlaps(a, b);
        case RangePred::before:
            if (a.empty || b.empty) return false;
            return range_cmp_bounds(a.hi, false, b.lo, true) < 0;
        case RangePred::after:
            if (a.empty || b.empty) return false;
            return range_cmp_bounds(a.lo, true, b.hi, false) > 0;
        case RangePred::overleft:
            if (a.empty || b.empty) return false;
            return range_cmp_bounds(a.hi, false, b.hi, false) <= 0;
        case RangePred::overright:
            if (a.empty || b.empty) return false;
            return range_cmp_bounds(a.lo, true, b.lo, true) >= 0;
        case RangePred::adjacent:
            if (a.empty || b.empty) return false;
            return bounds_adjacent(a.hi, b.lo, sub, discrete) || bounds_adjacent(b.hi, a.lo, sub, discrete);
    }
    return false;
}

Expected<std::string> range_union(std::string_view x, std::string_view y, bool merge)
{
    const Range a = range_of(x), b = range_of(y);
    const TypeId sub = range_subtype(x);
    const bool discrete = range_discrete(x);
    if (b.empty) return std::string(x);
    if (a.empty) return std::string(y);
    if (!merge && !overlaps(a, b) && !range_test(RangePred::adjacent, a, b, sub, discrete)) {
        return sql_error("22000", "result of range union would not be contiguous");
    }
    Range r;
    r.lo = range_cmp_bounds(a.lo, true, b.lo, true) < 0 ? a.lo : b.lo;
    r.hi = range_cmp_bounds(a.hi, false, b.hi, false) > 0 ? a.hi : b.hi;
    return make_range(sub, discrete, r);
}

Expected<std::string> range_intersect(std::string_view x, std::string_view y)
{
    const Range a = range_of(x), b = range_of(y);
    const TypeId sub = range_subtype(x);
    const bool discrete = range_discrete(x);
    if (a.empty || b.empty || !overlaps(a, b)) return empty_range(sub, discrete);
    Range r;
    r.lo = range_cmp_bounds(a.lo, true, b.lo, true) >= 0 ? a.lo : b.lo;
    r.hi = range_cmp_bounds(a.hi, false, b.hi, false) <= 0 ? a.hi : b.hi;
    return make_range(sub, discrete, r);
}

Expected<std::string> range_minus(std::string_view x, std::string_view y)
{
    const Range a = range_of(x), b = range_of(y);
    const TypeId sub = range_subtype(x);
    const bool discrete = range_discrete(x);
    if (a.empty || b.empty) return std::string(x);
    const int l1l2 = range_cmp_bounds(a.lo, true, b.lo, true);
    const int l1u2 = range_cmp_bounds(a.lo, true, b.hi, false);
    const int u1l2 = range_cmp_bounds(a.hi, false, b.lo, true);
    const int u1u2 = range_cmp_bounds(a.hi, false, b.hi, false);
    if (l1l2 < 0 && u1u2 > 0) return sql_error("22000", "result of range difference would not be contiguous");
    if (l1u2 > 0 || u1l2 < 0) return std::string(x);
    if (l1l2 >= 0 && u1u2 <= 0) return empty_range(sub, discrete);
    if (l1l2 <= 0 && u1l2 >= 0 && u1u2 <= 0) {
        Range r;
        r.lo = a.lo;
        r.hi = b.lo;
        r.hi.inc = !b.lo.inc;
        return make_range(sub, discrete, r);
    }
    if (l1l2 >= 0 && u1u2 >= 0 && l1u2 <= 0) {
        Range r;
        r.lo = b.hi;
        r.lo.inc = !b.hi.inc;
        r.hi = a.hi;
        return make_range(sub, discrete, r);
    }
    return sql_error("XX000", "unexpected case in range_minus");
}

// ---- multiranges

std::string make_multirange(TypeId sub, bool discrete, std::span<const std::string> ranges)
{
    // multirange_canonicalize: sorted, the empty ones dropped, the touching ones merged.
    std::vector<std::string_view> rs;
    for (const auto& r: ranges) {
        if (!range_of(r).empty) rs.push_back(r);
    }
    std::stable_sort(rs.begin(), rs.end(), [](std::string_view a, std::string_view b) { return compare_ranges(a, b) < 0; });
    std::vector<std::string> out;
    for (auto r: rs) {
        if (!out.empty()) {
            const Range last = range_of(out.back()), cur = range_of(r);
            if (overlaps(last, cur) || range_test(RangePred::adjacent, last, cur, sub, discrete)) {
                if (auto m = range_union(out.back(), r, true)) out.back() = std::move(*m);
                continue;
            }
        }
        out.emplace_back(r);
    }
    std::string b;
    b.push_back(char(uint8_t(sub)));
    b.push_back(discrete ? 1 : 0);
    store<uint32_t>(b, uint32_t(out.size()));
    for (const auto& r: out) {
        store<uint32_t>(b, uint32_t(r.size()));
        b += r;
    }
    return b;
}

TypeId multirange_subtype(std::string_view b) noexcept
{
    return b.empty() ? TypeId::unknown : TypeId(uint8_t(b[0]));
}

bool multirange_discrete(std::string_view b) noexcept
{
    return b.size() >= 2 && b[1] != 0;
}

std::vector<std::string_view> multirange_ranges(std::string_view b)
{
    std::vector<std::string_view> r;
    if (b.size() < 6) return r;
    const auto n = load<uint32_t>(b.data() + 2);
    size_t pos = 6;
    for (uint32_t i = 0; i < n && pos + 4 <= b.size(); i++) {
        const auto len = load<uint32_t>(b.data() + pos);
        pos += 4;
        r.push_back(b.substr(pos, len));
        pos += len;
    }
    return r;
}

std::string format_multirange(std::string_view bytes)
{
    std::string out = "{";
    bool first = true;
    for (auto r: multirange_ranges(bytes)) {
        if (!first) out += ',';
        first = false;
        out += format_range(r);
    }
    return out + "}";
}

Expected<Value> parse_multirange(std::string_view text, int32_t desc, TextPool& pool)
{
    const RangeDesc& d = range_desc(desc);
    auto malformed = [&](std::string_view why) {
        return sql_error_detail("22P02", std::format("malformed multirange literal: \"{}\"", text), why);
    };
    size_t i = 0;
    auto skip = [&] {
        while (i < text.size() && std::isspace(uint8_t(text[i]))) i++;
    };
    skip();
    if (i >= text.size() || text[i] != '{') return malformed("Missing left brace.");
    i++;
    enum class S { before, in, in_esc, quoted, quoted_esc, after, done } s = S::before;
    std::vector<std::string> ranges;
    size_t start = 0, seen = 0;
    for (; s != S::done; i++) {
        if (i >= text.size()) return malformed("Unexpected end of input.");
        const char c = text[i];
        switch (s) {
            case S::before:
                if (c == '[' || c == '(') {
                    start = i;
                    s = S::in;
                }
                else if (c == '}' && seen == 0) s = S::done;
                else if (empty_word(text, i)) {
                    seen++;
                    i += 4;
                    s = S::after;
                }
                else if (!std::isspace(uint8_t(c))) return malformed("Expected range start.");
                break;
            case S::in:
                if (c == ']' || c == ')') {
                    seen++;
                    LOGOS_TRY(auto r, parse_range(text.substr(start, i + 1 - start), desc, pool));
                    ranges.emplace_back(r.s);
                    s = S::after;
                }
                else if (c == '"') s = S::quoted;
                else if (c == '\\') s = S::in_esc;
                break;
            case S::in_esc: s = S::in; break;
            case S::quoted:
                if (c == '"') {
                    if (i + 1 < text.size() && text[i + 1] == '"') i++;
                    else s = S::in;
                }
                else if (c == '\\') s = S::quoted_esc;
                break;
            case S::quoted_esc: s = S::quoted; break;
            case S::after:
                if (c == ',') s = S::before;
                else if (c == '}') s = S::done;
                else if (!std::isspace(uint8_t(c))) return malformed("Expected comma or end of multirange.");
                break;
            case S::done: break;
        }
    }
    skip();
    if (i != text.size()) return malformed("Junk after closing right brace.");
    return Value::of_text(TypeId::multirange, pool.keep(make_multirange(d.subtype.id, d.discrete, ranges)));
}

int compare_multiranges(std::string_view a, std::string_view b) noexcept
{
    const auto x = multirange_ranges(a), y = multirange_ranges(b);
    const size_t n = std::min(x.size(), y.size());
    for (size_t i = 0; i < n; i++) {
        const Range p = range_of(x[i]), q = range_of(y[i]);
        int c = range_cmp_bounds(p.lo, true, q.lo, true);
        if (c == 0) c = range_cmp_bounds(p.hi, false, q.hi, false);
        if (c != 0) return c < 0 ? -1 : 1;
    }
    return x.size() < y.size() ? -1 : x.size() > y.size();
}

uint64_t hash_multirange(std::string_view a) noexcept
{
    uint64_t h = 0x6d756c7469ull;
    for (auto r: multirange_ranges(a)) h = h * 31 + hash_range(r);
    return h;
}

std::string multirange_span(std::string_view a)
{
    const auto rs = multirange_ranges(a);
    const TypeId sub = multirange_subtype(a);
    const bool discrete = multirange_discrete(a);
    if (rs.empty()) return empty_range(sub, discrete);
    Range r;
    r.lo = range_of(rs.front()).lo;
    r.hi = range_of(rs.back()).hi;
    auto b = make_range(sub, discrete, r);
    return b ? std::move(*b) : empty_range(sub, discrete);
}

namespace {

// a - b as at most two ranges (range_split_internal's and range_minus's).
void minus_pieces(std::string_view x, std::string_view y, std::vector<std::string>& out)
{
    const Range a = range_of(x), b = range_of(y);
    const TypeId sub = range_subtype(x);
    const bool discrete = range_discrete(x);
    if (a.empty) return;
    if (b.empty || !overlaps(a, b)) {
        out.emplace_back(x);
        return;
    }
    if (range_cmp_bounds(a.lo, true, b.lo, true) < 0) {
        Range r;
        r.lo = a.lo;
        r.hi = b.lo;
        r.hi.inc = !b.lo.inc;
        if (auto m = make_range(sub, discrete, r)) out.push_back(std::move(*m));
    }
    if (range_cmp_bounds(a.hi, false, b.hi, false) > 0) {
        Range r;
        r.lo = b.hi;
        r.lo.inc = !b.hi.inc;
        r.hi = a.hi;
        if (auto m = make_range(sub, discrete, r)) out.push_back(std::move(*m));
    }
}

}

std::string multirange_setop(char op, std::string_view a, std::string_view b)
{
    const TypeId sub = multirange_subtype(a);
    const bool discrete = multirange_discrete(a);
    const auto xs = multirange_ranges(a), ys = multirange_ranges(b);
    std::vector<std::string> out;
    if (op == '+') {
        for (auto r: xs) out.emplace_back(r);
        for (auto r: ys) out.emplace_back(r);
    }
    else if (op == '*') {
        for (auto x: xs) {
            for (auto y: ys) {
                if (auto m = range_intersect(x, y)) out.push_back(std::move(*m));
            }
        }
    }
    else {
        for (auto x: xs) {
            std::vector<std::string> left{std::string(x)};
            for (auto y: ys) {
                std::vector<std::string> next;
                for (const auto& l: left) minus_pieces(l, y, next);
                left = std::move(next);
            }
            for (auto& l: left) out.push_back(std::move(l));
        }
    }
    return make_multirange(sub, discrete, out);
}

bool range_predicate(RangePred p, const Value& a, const Value& b) noexcept
{
    const bool am = a.type == TypeId::multirange, bm = b.type == TypeId::multirange;
    const bool ar = a.type == TypeId::range, br = b.type == TypeId::range;
    if (p == RangePred::contained) return range_predicate(RangePred::contains, b, a);
    if (p == RangePred::contains) {
        if (ar && !br && !bm) return range_contains_elem(range_of(a.s), b);
        if (am && !br && !bm) {
            for (auto r: multirange_ranges(a.s)) {
                if (range_contains_elem(range_of(r), b)) return true;
            }
            return false;
        }
        if (ar && br) return contains(range_of(a.s), range_of(b.s));
        if (ar && bm) {
            if (multirange_ranges(b.s).empty()) return true;
            return contains(range_of(a.s), range_of(multirange_span(b.s)));
        }
        // A multirange holds a range (a multirange's every range) when one of its ranges does.
        std::vector<std::string_view> need;
        if (br) {
            if (range_of(b.s).empty) return true;
            need.push_back(b.s);
        }
        else need = multirange_ranges(b.s);
        const auto have = multirange_ranges(a.s);
        for (auto n: need) {
            const Range q = range_of(n);
            bool found = false;
            for (auto h: have) {
                if (contains(range_of(h), q)) {
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }
        return true;
    }
    if (p == RangePred::overlaps) {
        const auto xs = am ? multirange_ranges(a.s) : std::vector<std::string_view>{a.s};
        const auto ys = bm ? multirange_ranges(b.s) : std::vector<std::string_view>{b.s};
        for (auto x: xs) {
            for (auto y: ys) {
                if (overlaps(range_of(x), range_of(y))) return true;
            }
        }
        return false;
    }
    // The others see a multirange as its span (empty: never).
    std::string sa, sb;
    std::string_view x = a.s, y = b.s;
    if (am) {
        if (multirange_ranges(a.s).empty()) return false;
        sa = multirange_span(a.s);
        x = sa;
    }
    if (bm) {
        if (multirange_ranges(b.s).empty()) return false;
        sb = multirange_span(b.s);
        y = sb;
    }
    const TypeId sub = am ? multirange_subtype(a.s) : range_subtype(a.s);
    const bool discrete = am ? multirange_discrete(a.s) : range_discrete(a.s);
    return range_test(p, range_of(x), range_of(y), sub, discrete);
}

}
