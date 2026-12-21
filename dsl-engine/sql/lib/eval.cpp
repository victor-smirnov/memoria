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

// Expressions (docs/sql-engine-design.md, 6.1): PostgreSQL's semantics of the
// operators and functions of the subset, three-valued logic, the integer
// widths' overflow, and subqueries evaluated per frame of correlation, cached
// by the frame's values.

#include "engine.hpp"
#include "external_sort.hpp"
#include "formatting.hpp"
#include "pg_regex.hpp"
#include "pg_trgm.hpp"
#include "pg_tsearch.hpp"
#include "pg_varbit.hpp"
#include "ts_objects.hpp"
#include <memoria/sql/array.hpp>
#include <memoria/sql/enum.hpp>
#include <memoria/sql/range.hpp>
#include <memoria/sql/collation.hpp>
#include <memoria/sql/record.hpp>

#include <memoria/sql/md5.hpp>
#include <memoria/core/tools/sha2.hpp>
#include <memoria/core/tools/sha256.hpp>
#include <memoria/fibers/fibers.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <unistd.h>
#include <functional>
#include <memory>
#include <cmath>
#include <random>
#include <atomic>
#include <ctime>

#include <sys/random.h>
#include <format>
#include <limits>
#include <string>
#include <unordered_map>

namespace memoria::sql {

const TimeZone& Ctx::zone()
{
    if (!zone_) {
        if (session) {
            if (auto t = session->show("TimeZone")) {
                if (auto z = TimeZone::parse(*t)) zone_ = std::move(*z);
            }
        }
        if (!zone_) zone_ = TimeZone::utc();
    }
    return *zone_;
}

namespace {

// PostgreSQL's width_bucket_numeric and width_bucket_float8: the bucket of
// `x` among `count` equal ones from b1 (inclusive) to b2 (exclusive), 0 below
// them, count + 1 above (NaN above).
Expected<Value> width_bucket(const Value& x, const Value& b1, const Value& b2, int64_t count, TextPool& pool)
{
    const auto bad = [](std::string_view m) { return sql_error("2201G", std::string(m)); };
    if (count <= 0) return bad("count must be greater than zero");
    const auto over = [&]() -> Expected<Value> {
        if (count >= INT32_MAX) return sql_error("22003", "integer out of range");
        return Value::of_int(TypeId::int4, count + 1);
    };
    if (x.type == TypeId::numeric) {
        if (b1.n.is_nan() || b2.n.is_nan()) return bad("lower and upper bounds cannot be NaN");
        if (b1.n.is_inf() || b2.n.is_inf()) return bad("lower and upper bounds must be finite");
        const int c = compare(b1.n, b2.n);
        if (c == 0) return bad("lower bound cannot equal upper bound");
        const int lo = compare(x.n, b1.n), hi = compare(x.n, b2.n);
        if (c < 0 ? lo < 0 : lo > 0) return Value::of_int(TypeId::int4, 0);
        if (c < 0 ? hi >= 0 : hi <= 0) return over();
        // ((x - b1) * count) / (b2 - b1) + 1, the quotient truncated.
        LOGOS_TRY(auto d, sub(x.n, b1.n, pool));
        LOGOS_TRY(auto w, sub(b2.n, b1.n, pool));
        LOGOS_TRY(auto p, mul(d, Numeric::of_int(count), pool));
        LOGOS_TRY(auto q, div_trunc(p, w, pool));
        LOGOS_TRY(auto r, q.to_int64("integer"));
        if (r + 1 > INT32_MAX) return sql_error("22003", "integer out of range");
        return Value::of_int(TypeId::int4, r + 1);
    }
    const double v = x.f, l = b1.f, h = b2.f;
    if (std::isnan(l) || std::isnan(h)) return bad("lower and upper bounds cannot be NaN");
    if (std::isinf(l) || std::isinf(h)) return bad("lower and upper bounds must be finite");
    if (l == h) return bad("lower bound cannot equal upper bound");
    const bool up = l < h;
    if (up ? (std::isnan(v) || v >= h) : (v <= h)) return over();
    if (up ? v < l : (std::isnan(v) || v > l)) return Value::of_int(TypeId::int4, 0);
    // The quotient is in [0, 1]; a width past DBL_MAX halves every input.
    const double q = !std::isinf(h - l) ? (v - l) / (h - l) : (v / 2 - l / 2) / (h / 2 - l / 2);
    int64_t r = int64_t(int32_t(double(count) * q));
    if (r >= count) r = count - 1;
    return Value::of_int(TypeId::int4, r + 1);
}


// now(): the clock at the statement's first call, a timestamptz.
int64_t now_of(Ctx& ctx)
{
    if (ctx.now == INT64_MIN) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        ctx.now = int64_t(us) + UNIX_EPOCH_DAYS * USECS_PER_DAY;
    }
    if (ctx.stmt_now == INT64_MIN) ctx.stmt_now = ctx.now;
    return ctx.now;
}

std::string float_text_of(double d)
{
    return std::format("{}", d);
}

Unexpected out_of_range(TypeId t)
{
    return sql_error("22003", std::format("{} out of range", t == TypeId::int2 ? "smallint" : t == TypeId::int4 ? "integer" : "bigint"));
}

Expected<Value> int_result(TypeId t, __int128 x)
{
    const __int128 lo = t == TypeId::int2 ? INT16_MIN : t == TypeId::int4 ? INT32_MIN : INT64_MIN;
    const __int128 hi = t == TypeId::int2 ? INT16_MAX : t == TypeId::int4 ? INT32_MAX : INT64_MAX;
    if (x < lo || x > hi) {
        return out_of_range(t);
    }
    return Value::of_int(t, int64_t(x));
}

Value float_result(TypeId t, double x)
{
    return Value::of_float(t, t == TypeId::float4 ? double(float(x)) : x);
}

// PostgreSQL's float_overflow_error / float_underflow_error (Q-R6): a result
// infinite of finite operands, or zero of nonzero ones (`zero_ok`: an add's).
Expected<Value> checked_float(TypeId t, double x, double a, double b, bool zero_ok)
{
    const double r = t == TypeId::float4 ? double(float(x)) : x;
    if (std::isinf(r) && std::isfinite(a) && std::isfinite(b)) {
        return sql_error("22003", "value out of range: overflow");
    }
    if (r == 0 && !zero_ok && a != 0 && std::isfinite(b) && b != 0) {
        return sql_error("22003", "value out of range: underflow");
    }
    return Value::of_float(t, r);
}

// PostgreSQL's largest value, MaxAllocSize (1 GB - 1): a string longer is
// 54000 before it is made (Q-R8: lpad of 2^31 ended in std::bad_alloc).
constexpr size_t MaxValueBytes = (size_t(1) << 30) - 1;

Unexpected too_long()
{
    return sql_error("54000", std::format("requested length too large: the largest value is {} bytes", MaxValueBytes));
}

Unexpected div_zero()
{
    return sql_error("22012", "division by zero");
}

Expected<Value> arith(Fn fn, TypeId t, const Value& a, const Value& b, TextPool& pool)
{
    if (is_integer(t)) {
        const __int128 x = a.i, y = b.i;
        switch (fn) {
            case Fn::add: return int_result(t, x + y);
            case Fn::sub: return int_result(t, x - y);
            case Fn::mul: return int_result(t, x * y);
            case Fn::div:
                if (y == 0) return div_zero();
                return int_result(t, x / y);
            case Fn::mod:
                if (y == 0) return div_zero();
                return int_result(t, x % y);
            default: break;
        }
    }
    else if (is_float(t)) {
        switch (fn) {
            case Fn::add: return checked_float(t, a.f + b.f, a.f, b.f, true);
            case Fn::sub: return checked_float(t, a.f - b.f, a.f, b.f, true);
            case Fn::mul: return checked_float(t, a.f * b.f, a.f, b.f, false);
            case Fn::div:
                if (b.f == 0 && !std::isnan(a.f)) return div_zero();   // float8_div: NaN / 0 is NaN (Q-R34)
                return checked_float(t, a.f / b.f, a.f, std::isinf(b.f) ? b.f : 1.0, false);
            case Fn::pow: {
                // PostgreSQL's dpow: a NaN argument first, NaN unless 1 ^ y or
                // x ^ 0 (Q-R34: (-2) ^ NaN was 2201F).
                if (std::isnan(a.f)) return float_result(t, b.f == 0 ? 1.0 : a.f);
                if (std::isnan(b.f)) return float_result(t, a.f == 1.0 ? 1.0 : b.f);
                if (a.f == 0 && b.f < 0) {
                    return sql_error("2201F", "zero raised to a negative power is undefined");
                }
                if (a.f < 0 && std::floor(b.f) != b.f) {
                    return sql_error("2201F", "a negative number raised to a non-integer power yields a complex result");
                }
                const double r = std::pow(a.f, b.f);
                if (std::isinf(r) && std::isfinite(a.f) && std::isfinite(b.f)) {
                    return sql_error("22003", "value out of range: overflow");
                }
                if (r == 0 && a.f != 0 && std::isfinite(a.f) && std::isfinite(b.f)) {
                    return sql_error("22003", "value out of range: underflow");
                }
                return float_result(t, r);
            }
            default: break;
        }
    }
    else if (t == TypeId::numeric) {
        Expected<Numeric> r = Numeric{};
        switch (fn) {
            case Fn::add: r = add(a.n, b.n, pool); break;
            case Fn::sub: r = sub(a.n, b.n, pool); break;
            case Fn::mul: r = mul(a.n, b.n, pool); break;
            case Fn::div: r = div(a.n, b.n, pool); break;
            case Fn::mod: r = mod(a.n, b.n, pool); break;
            case Fn::pow: r = power_of(a.n, b.n, pool); break;
            default: break;
        }
        LOGOS_TRY(auto n, std::move(r));
        return Value::of_numeric(n);
    }
    return sql_error("XX000", "an arithmetic of an unexpected type");
}

size_t utf8_length(std::string_view s)
{
    size_t n = 0;
    for (unsigned char c: s) {
        n += (c & 0xC0) != 0x80;
    }
    return n;
}

// The byte offset of the character `i` (0-based), or s.size().
size_t utf8_offset(std::string_view s, int64_t i)
{
    size_t p = 0;
    while (i > 0 && p < s.size()) {
        p++;
        while (p < s.size() && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) p++;
        i--;
    }
    return p;
}

std::string_view rtrim_sp(std::string_view s)
{
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    return s;
}

// LIKE: PostgreSQL's MatchText (like_match.c). '%' any run, '_' one character,
// the escape (one character, maybe multibyte; empty: none) before a literal
// one; a pattern whose match reaches a trailing escape is 22025. ILIKE folds
// the compared characters (the C locale's: ASCII), never the escape (Q-R22:
// the pattern was folded first, an escape 'X' lost; '%' as the escape was
// still a wildcard; a multibyte escape refused).
enum class LikeResult : int8_t { no, yes, abort, trailing_escape, too_deep };

LikeResult like_match(std::string_view t, std::string_view p, std::string_view esc, bool fold)
{
    auto char_len = [](std::string_view x, size_t i) {
        size_t n = 1;
        while (i + n < x.size() && (static_cast<unsigned char>(x[i + n]) & 0xC0) == 0x80) n++;
        return n;
    };
    auto byte = [fold](char c) {
        return fold && c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c;
    };
    auto is_esc = [&](size_t pi) { return !esc.empty() && p.substr(pi, esc.size()) == esc; };
    if (p.size() == 1 && p[0] == '%' && !is_esc(0)) return LikeResult::yes;
    if (stack_too_deep()) return LikeResult::too_deep;
    size_t ti = 0, pi = 0;
    while (ti < t.size() && pi < p.size()) {
        if (is_esc(pi)) {
            pi += esc.size();
            if (pi >= p.size()) return LikeResult::trailing_escape;
            if (byte(p[pi]) != byte(t[ti])) return LikeResult::no;
        }
        else if (p[pi] == '%') {
            pi++;
            while (pi < p.size()) {
                if (is_esc(pi)) break;
                if (p[pi] == '%') {
                    pi++;
                }
                else if (p[pi] == '_') {
                    if (ti >= t.size()) return LikeResult::abort;
                    ti += char_len(t, ti);
                    pi++;
                }
                else {
                    break;
                }
            }
            if (pi >= p.size()) return LikeResult::yes;
            char first;
            if (is_esc(pi)) {
                if (pi + esc.size() >= p.size()) return LikeResult::trailing_escape;
                first = byte(p[pi + esc.size()]);
            }
            else {
                first = byte(p[pi]);
            }
            while (ti < t.size()) {
                if (byte(t[ti]) == first) {
                    const auto r = like_match(t.substr(ti), p.substr(pi), esc, fold);
                    if (r != LikeResult::no) return r;
                }
                ti += char_len(t, ti);
            }
            return LikeResult::abort;
        }
        else if (p[pi] == '_') {
            ti += char_len(t, ti);
            pi++;
            continue;
        }
        else if (byte(p[pi]) != byte(t[ti])) {
            return LikeResult::no;
        }
        // A byte at a time: a multibyte character's bytes compare in turn.
        ti++;
        pi++;
    }
    if (ti < t.size()) return LikeResult::no;
    while (pi < p.size() && p[pi] == '%' && !is_esc(pi)) pi++;
    return pi >= p.size() ? LikeResult::yes : LikeResult::abort;
}

// G15b: LIKE under a nondeterministic collation (PostgreSQL's MatchText's
// nondeterministic branch): a pattern's run of literal characters matches a
// substring of the text equal to it under the collation, each such substring
// tried in turn (SQL's: by substrings between the wildcards, not by characters).
LikeResult like_nondet(std::string_view t, std::string_view p, std::string_view esc, uint16_t coll)
{
    auto char_len = [](std::string_view s, size_t i) {
        size_t n = 1;
        while (i + n < s.size() && (uint8_t(s[i + n]) & 0xC0) == 0x80) n++;
        return n;
    };
    auto is_esc = [&](std::string_view q, size_t i) { return !esc.empty() && q.substr(i, esc.size()) == esc; };
    if (p.size() == 1 && p[0] == '%' && !is_esc(p, 0)) return LikeResult::yes;
    if (stack_too_deep()) return LikeResult::too_deep;
    size_t ti = 0, pi = 0;
    while (ti < t.size() && pi < p.size()) {
        if (p[pi] == '%' && !is_esc(p, pi)) {
            pi++;
            while (pi < p.size() && !is_esc(p, pi)) {
                if (p[pi] == '%') pi++;
                else if (p[pi] == '_') {
                    if (ti >= t.size()) return LikeResult::abort;
                    ti += char_len(t, ti);
                    pi++;
                }
                else break;
            }
            if (pi >= p.size()) return LikeResult::yes;
            if (is_esc(p, pi) && pi + esc.size() >= p.size()) return LikeResult::trailing_escape;
            while (ti < t.size()) {
                const auto r = like_nondet(t.substr(ti), p.substr(pi), esc, coll);
                if (r != LikeResult::no) return r;
                ti += char_len(t, ti);
            }
            return LikeResult::abort;
        }
        if (p[pi] == '_' && !is_esc(p, pi)) {
            ti += char_len(t, ti);
            pi++;
            continue;
        }
        // The literal run (escapes removed) up to the next wildcard.
        std::string sub;
        size_t p1 = pi;
        while (p1 < p.size()) {
            if (is_esc(p, p1)) {
                p1 += esc.size();
                if (p1 >= p.size()) return LikeResult::trailing_escape;
                const size_t n = char_len(p, p1);
                sub.append(p.substr(p1, n));
                p1 += n;
                continue;
            }
            if (p[p1] == '_' || p[p1] == '%') break;
            sub += p[p1++];
        }
        const std::string_view rest_t = t.substr(ti), rest_p = p.substr(p1);
        if (rest_p.empty()) return collate_compare(coll, sub, rest_t) == 0 ? LikeResult::yes : LikeResult::no;
        for (size_t t1 = 0;; t1 += char_len(rest_t, t1)) {
            if (collate_compare(coll, sub, rest_t.substr(0, t1)) == 0) {
                const auto r = like_nondet(rest_t.substr(t1), rest_p, esc, coll);
                if (r == LikeResult::yes || r == LikeResult::trailing_escape || r == LikeResult::too_deep) return r;
            }
            if (t1 >= rest_t.size()) return LikeResult::no;
        }
    }
    if (ti < t.size()) return LikeResult::no;
    while (pi < p.size() && p[pi] == '%' && !is_esc(p, pi)) pi++;
    return pi >= p.size() ? LikeResult::yes : LikeResult::abort;
}

Expected<bool> like(std::string_view s, std::string_view p, std::string_view esc, bool fold, uint16_t coll = 0)
{
    if (collate_nondeterministic(coll)) [[unlikely]] {
        if (fold) return sql_error("0A000", "nondeterministic collations are not supported for ILIKE");
        switch (like_nondet(s, p, esc, coll)) {
            case LikeResult::yes: return true;
            case LikeResult::trailing_escape: return sql_error("22025", "LIKE pattern must not end with escape character");
            case LikeResult::too_deep: return stack_depth_error();
            default: return false;
        }
    }
    std::string ls, lp;
    if (fold && ctype_collation(coll)) {
        // G15: ILIKE under a collation: Generic_Text_IC_like's, the text and
        // the pattern lowered by its case mapping (ICU's, Unicode's), then LIKE.
        if (coll == CollIndeterminate) {
            return sql_error_detail_hint("42P22", "could not determine which collation to use for ILIKE", "",
                                         "Use the COLLATE clause to set the collation explicitly.");
        }
        if (collation_desc(ctype_collation(coll)).casing != 'a') {
            ls = collate_case(ctype_collation(coll), s, 'l');
            lp = collate_case(ctype_collation(coll), p, 'l');
            s = ls;
            p = lp;
            fold = false;
        }
    }
    switch (like_match(s, p, esc, fold)) {
        case LikeResult::yes: return true;
        case LikeResult::trailing_escape: return sql_error("22025", "LIKE pattern must not end with escape character");
        case LikeResult::too_deep: return stack_depth_error();
        default: return false;
    }
}

std::string lower_ascii(std::string_view s)
{
    std::string r(s);
    for (auto& c: r) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    return r;
}


}

Expected<void> check_regex(std::string_view pattern, int cflags)
{
    LOGOS_TRY_VOID(pgre::compile(pattern, cflags));
    return {};
}

Value own(const Value& v, TextPool& pool)
{
    if (!v.null && has_bytes(v.type)) {
        Value r = v;
        r.s = pool.keep(std::string(v.s));
        return r;
    }
    if (!v.null && v.type == TypeId::numeric && v.n.is_long && v.n.kind == Numeric::Kind::finite) {
        // A long numeric's digits are bytes too (SS4c: a window's max of one
        // viewed its state's buffer, freed at the next partition).
        Value r = v;
        const std::string_view b = pool.keep(std::string(v.n.lng.bytes, v.n.lng.size));
        r.n.lng.bytes = b.data();
        return r;
    }
    return v;
}

namespace {

Expected<SubResult*> sub_result(const BExpr& e, RowRef row, Ctx& ctx)
{
    Row key;
    key.reserve(e.args.size());
    std::vector<SqlType> types;
    for (const auto& a: e.args) {
        LOGOS_TRY(auto v, eval(*a, row, ctx));
        key.push_back(v);
    }
    auto [cit, fresh_cache] = ctx.subs.try_emplace(&e);
    auto& cache = cit->second;
    auto key_types = [&]() {
        if (types.empty()) {
            for (const auto& a: e.args) types.push_back(a->type);
        }
        return std::span<const SqlType>(types);
    };
    if (fresh_cache) {
        cache.keys = RowSet(key_types());
    }
    if (const int64_t f = cache.keys.find(key); f >= 0) {
        return cache.results[size_t(f)].get();
    }
    // SS4e (docs/session-store-design.md 5.3): a cache past work_mem is
    // emptied, never while one of its results is being made.
    if (ctx.work_mem > 0 && cache.running == 0 &&
        int64_t(cache.bytes + cache.keys.rows().bytes() + cache.keys.size() * 16) > ctx.work_mem) {
        cache.keys = RowSet(key_types());
        cache.results.clear();
        cache.pool = TextPool();
        cache.bytes = 0;
    }
    LOGOS_TRY(auto found, cache.keys.find_or_insert(key));
    (void)found;
    auto& r = *cache.results.emplace_back(std::make_unique<SubResult>());
    cache.running++;
    ctx.corr.push_back(key.data());
    Expected<bool> run_r = true;
    size_t rows = 0;
    if (e.kind == BK::exists) {
        run_r = run(*e.sub, ctx, [&](RowRef) -> Expected<bool> {
            r.exists = true;
            return false;
        });
    }
    else if (e.kind == BK::array_sub && e.sub->types[0].id == TypeId::array) {
        // G12: subarrays stacked (accumArrayResultArr's checks).
        std::string acc;
        run_r = run(*e.sub, ctx, [&](RowRef x) -> Expected<bool> {
            LOGOS_TRY_VOID(array_agg_array_push(acc, x[0]));
            return true;
        });
        if (acc.empty()) acc = ArrayBuilder(e.type.elem).finish();
        r.scalar = Value::of_text(TypeId::array, cache.pool.keep(std::move(acc)));
    }
    else if (e.kind == BK::array_sub) {
        ArrayBuilder b(e.type.elem);
        run_r = run(*e.sub, ctx, [&](RowRef x) -> Expected<bool> {
            b.push(x[0]);
            return true;
        });
        r.scalar = std::move(b).value(cache.pool);
    }
    else if (e.kind == BK::scalar_sub) {
        r.scalar = Value::null_of(e.type.id);
        run_r = run(*e.sub, ctx, [&](RowRef x) -> Expected<bool> {
            if (++rows > 1) {
                return sql_error("21000", "more than one row returned by a subquery used as an expression");
            }
            r.scalar = own(x[0], cache.pool);
            return true;
        });
    }
    else {
        // IN's values: a set, past work_mem a HashedSpill (SS4e).
        const size_t k = e.items.empty() ? 1 : e.items.size();
        std::vector<SqlType> vtypes(e.sub->types.begin(), e.sub->types.begin() + ptrdiff_t(k));
        // G15b: x IN (subquery) compares by the comparison's collation (a
        // nondeterministic one's equality: the set's).
        if (e.items.empty() && collate_nondeterministic(e.coll) && collatable(vtypes[0])) vtypes[0].coll = e.coll;
        const std::span<const SqlType> vt(vtypes);
        r.set = RowSet(vt);
        auto put = [&](RowRef x) -> Expected<void> {
            if (r.big) return r.big->add(x);
            LOGOS_TRY(bool added, r.set.insert(x));
            if (added && ctx.work_mem > 0 && (r.set.size() & 1023) == 0 &&
                int64_t(r.set.rows().bytes() + r.set.size() * 16) > ctx.work_mem) {
                r.big = std::make_shared<HashedSpill>(vt, ctx);
                Row y(k);
                for (size_t i = 0; i < r.set.size(); i++) {
                    r.set.rows().decode(i, y);
                    LOGOS_TRY_VOID(r.big->add(y));
                }
                r.set = RowSet(vt);
            }
            return {};
        };
        if (!e.items.empty()) {
            run_r = run(*e.sub, ctx, [&](RowRef x) -> Expected<bool> {
                bool nulls = false;
                for (size_t i = 0; i < k; i++) nulls |= x[i].null;
                if (nulls) {
                    Row p(k);
                    for (size_t i = 0; i < k; i++) p[i] = own(x[i], cache.pool);
                    r.partial.push_back(std::move(p));
                    return true;
                }
                LOGOS_TRY_VOID(put(x.first(k)));
                return true;
            });
        }
        else {
            run_r = run(*e.sub, ctx, [&](RowRef x) -> Expected<bool> {
                if (x[0].null) {
                    r.has_null = true;
                    return true;
                }
                LOGOS_TRY_VOID(put(x.first(1)));
                return true;
            });
        }
        if (run_r && r.big) {
            run_r = [&]() -> Expected<bool> {
                LOGOS_TRY_VOID(r.big->seal());
                return true;
            }();
        }
    }
    ctx.corr.pop_back();
    cache.running--;
    LOGOS_TRY(bool ran, std::move(run_r));
    (void)ran;
    r.done = true;
    cache.bytes += sizeof(SubResult) + r.scalar.s.size() + r.set.rows().bytes() + r.set.size() * 16 +
                   r.partial.size() * (e.items.size() * sizeof(Value) + 32);
    return &r;
}

// IN's values of a result, in memory or past work_mem in a HashedSpill (SS4e).
[[gnu::always_inline]] inline uint64_t in_size(const SubResult& r) noexcept
{
    return r.big ? r.big->size() : r.set.size();
}

[[gnu::always_inline]] inline Expected<bool> in_contains(SubResult& r, RowRef x)
{
    if (r.big) [[unlikely]] return r.big->contains(x);
    return r.set.find(x) >= 0;
}

// Each value (row) until `fn` gives false; false then.
Expected<bool> in_each(SubResult& r, size_t k, const std::function<Expected<bool> (RowRef)>& fn)
{
    if (r.big) return r.big->each(fn);
    Row y(k);
    for (size_t i = 0; i < r.set.size(); i++) {
        r.set.rows().decode(i, y);
        LOGOS_TRY(bool m, fn(y));
        if (!m) return false;
    }
    return true;
}

}

Expected<bool> eval_pred(const BExpr& e, RowRef row, Ctx& ctx)
{
    LOGOS_TRY(auto v, eval(e, row, ctx));
    return !v.null && v.b;
}

// A qualified name's parts as PostgreSQL's identifiers: split at dots outside
// quotes, unquoted parts in lower case.
std::vector<std::string> name_parts(std::string_view text)
{
    std::vector<std::string> parts(1);
    bool quoted = false;
    for (size_t i = 0; i < text.size(); i++) {
        const char c = text[i];
        if (c == '"') {
            if (quoted && i + 1 < text.size() && text[i + 1] == '"') {
                parts.back() += '"';
                i++;
            }
            else {
                quoted = !quoted;
            }
        }
        else if (c == '.' && !quoted) {
            parts.emplace_back();
        }
        else {
            parts.back() += quoted ? c : char(std::tolower(uint8_t(c)));
        }
    }
    return parts;
}

namespace {

// PostgreSQL's hash_bytes and hash_bytes_extended (src/common/hashfn.c, Bob
// Jenkins' lookup3 as PostgreSQL has it: the lowest byte of c is not the
// tail's), for hashtext and hashtextextended. Their values are PostgreSQL's:
// another program's advisory lock of hashtext('name') takes the same key.
struct Lookup3 {
    uint32_t a, b, c;
    static constexpr uint32_t rot(uint32_t x, int k) noexcept { return (x << k) | (x >> (32 - k)); }
    void mix() noexcept
    {
        a -= c; a ^= rot(c, 4);  c += b;
        b -= a; b ^= rot(a, 6);  a += c;
        c -= b; c ^= rot(b, 8);  b += a;
        a -= c; a ^= rot(c, 16); c += b;
        b -= a; b ^= rot(a, 19); a += c;
        c -= b; c ^= rot(b, 4);  b += a;
    }
    void final() noexcept
    {
        c ^= b; c -= rot(b, 14);
        a ^= c; a -= rot(c, 11);
        b ^= a; b -= rot(a, 25);
        c ^= b; c -= rot(b, 16);
        a ^= c; a -= rot(c, 4);
        b ^= a; b -= rot(a, 14);
        c ^= b; c -= rot(b, 24);
    }
    // The bytes after the initial values (and the seed's mix).
    void bytes(std::string_view s) noexcept
    {
        const auto* k = reinterpret_cast<const uint8_t*>(s.data());
        size_t len = s.size();
        auto word = [](const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; };
        while (len >= 12) {
            a += word(k);
            b += word(k + 4);
            c += word(k + 8);
            mix();
            k += 12;
            len -= 12;
        }
        switch (len) {
            case 11: c += uint32_t(k[10]) << 24; [[fallthrough]];
            case 10: c += uint32_t(k[9]) << 16; [[fallthrough]];
            case 9: c += uint32_t(k[8]) << 8; [[fallthrough]];
            case 8: b += uint32_t(k[7]) << 24; [[fallthrough]];
            case 7: b += uint32_t(k[6]) << 16; [[fallthrough]];
            case 6: b += uint32_t(k[5]) << 8; [[fallthrough]];
            case 5: b += k[4]; [[fallthrough]];
            case 4: a += uint32_t(k[3]) << 24; [[fallthrough]];
            case 3: a += uint32_t(k[2]) << 16; [[fallthrough]];
            case 2: a += uint32_t(k[1]) << 8; [[fallthrough]];
            case 1: a += k[0]; [[fallthrough]];
            default: break;
        }
        final();
    }
};

uint32_t pg_hash_bytes(std::string_view s) noexcept
{
    const uint32_t init = 0x9e3779b9u + uint32_t(s.size()) + 3923095u;
    Lookup3 h{init, init, init};
    h.bytes(s);
    return h.c;
}

uint64_t pg_hash_bytes_extended(std::string_view s, uint64_t seed) noexcept
{
    const uint32_t init = 0x9e3779b9u + uint32_t(s.size()) + 3923095u;
    Lookup3 h{init, init, init};
    if (seed != 0) {
        h.a += uint32_t(seed >> 32);
        h.b += uint32_t(seed);
        h.mix();
    }
    h.bytes(s);
    return uint64_t(h.b) << 32 | h.c;
}

// hash_bytes_uint32_extended (src/common/hashfn.c): hashint4extended's.
uint64_t pg_hash_u32_extended(uint32_t k, uint64_t seed) noexcept
{
    const uint32_t init = 0x9e3779b9u + uint32_t(sizeof(uint32_t)) + 3923095u;
    Lookup3 h{init, init, init};
    if (seed != 0) {
        h.a += uint32_t(seed >> 32);
        h.b += uint32_t(seed);
        h.mix();
    }
    h.a += k;
    h.final();
    return uint64_t(h.b) << 32 | h.c;
}

bool all_digits(std::string_view s)
{
    return !s.empty() && std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; });
}

constexpr uint32_t CstringOid = 2275;

// G17: the function `name` of these input argument types in schema `schema`, or
// by the search path (schema empty): its OID, 0 when there is none. The types'
// built-in input functions take a cstring.
uint32_t find_procedure(Storage& st, std::string_view schema, std::string_view name, std::span<const uint32_t> args)
{
    std::vector<uint64_t> schemas;
    if (!schema.empty()) {
        auto o = st.schema_oid(schema);
        if (!o) return 0;
        schemas.push_back(*o);
    }
    else {
        schemas = st.function_schema_oids();
    }
    for (uint64_t sc: schemas) {
        if (sc == PgCatalogOid && args.size() == 1 && args[0] == CstringOid) {
            for (const auto& p: pg_procs()) {
                if (p.name == name) return p.oid;
            }
        }
        for (const auto& f: st.functions(sc, name)) {
            if (std::ranges::equal(fn_signature_oids(st, *f), args)) return st.pg_oid(f->oid);
        }
    }
    return 0;
}

std::string reg_out(TypeId t, uint32_t oid, Storage& st);

// G17: regprocedure's text, PostgreSQL's format_procedure: the name, qualified
// when the search path would not find the function by it and its types, then
// the input arguments' types.
std::string procedure_out(uint32_t oid, Storage& st)
{
    for (const auto& p: pg_procs()) {
        if (p.oid == oid) return std::string(p.name) + "(cstring)";
    }
    auto f = st.function_of_pg_oid(oid);
    if (!f) return {};
    const auto args = fn_signature_oids(st, *f);
    std::string r = find_procedure(st, {}, f->name, args) == oid ? sql_ident(f->name)
                                                                  : sql_ident(st.schema_name(f->schema)) + "." + sql_ident(f->name);
    r += '(';
    for (size_t i = 0; i < args.size(); i++) {
        if (i) r += ',';
        // A type regtype does not name (a table's row type, G17): its OID.
        auto n = reg_out(TypeId::regtype, args[i], st);
        r += n.empty() ? std::to_string(args[i]) : n;
    }
    return r + ')';
}

// The name a reg type shows for an OID (empty: none of that OID).
std::string reg_out(TypeId t, uint32_t oid, Storage& st)
{
    switch (t) {
        case TypeId::regclass:
            if (const auto* found = relation_ref(st, oid)) {
                const auto& r = *found;
                // Qualified when the search path would not find it by its name.
                const auto schema = st.schema_name(r.schema);
                const auto& path = st.search_path();
                const bool on_path = r.schema == PgCatalogOid || std::ranges::find(path, schema) != path.end();
                if (st.resolve({}, r.name) == rel_key(r.schema, r.name) || (r.kind == 'i' && on_path && st.resolve({}, r.name).empty())) {
                    return sql_ident(r.name);
                }
                return sql_ident(schema) + "." + sql_ident(r.name);
            }
            return {};
        case TypeId::regnamespace: {
            const auto rid = st.rid_of_pg_oid(oid);
            if (!rid || st.schema_name(*rid).empty()) return {};
            return sql_ident(st.schema_name(*rid));
        }
        case TypeId::regtype: {
            if (auto p = pseudo_type_name(oid); !p.empty()) return std::string(p);
            if (auto u = st.user_type_of_pg_oid(oid); u && u->kind == 'd') {   // G3b
                return visible_type_name(u->shown.empty() ? u->name : u->shown, u->schema == PublicOid);
            }
            auto ty = st.type_of_pg_oid(oid);
            return ty ? type_name(*ty) : std::string{};
        }
        case TypeId::regproc:
            for (const auto& p: pg_procs()) {
                if (p.oid == oid) return std::string(p.name);
            }
            if (oid == 3752) return "tsvector_update_trigger";          // FTS2: the built-in triggers' (Trigger::builtin)
            if (oid == 3753) return "tsvector_update_trigger_column";
            if (auto f = st.function_of_pg_oid(oid)) return sql_ident(f->name);
            return {};
        case TypeId::regprocedure: return procedure_out(oid, st);
        case TypeId::regconfig:   // FTS2, FTS3: qualified unless visible
            if (st.ts().object('c', oid)) return st.ts().shown('c', oid);
            return {};
        case TypeId::regdictionary:
            if (st.ts().object('d', oid)) return st.ts().shown('d', oid);
            return {};
        default: return {};
    }
}

}

// A value to a reg type: an OID (a number, an oid, another reg type) gets its
// name; a name is looked up, PostgreSQL's errors when it is not there.
Expected<Value> reg_in(const Value& v, TypeId t, Ctx& ctx)
{
    if (!ctx.st) return sql_error("0A000", "no catalog here");
    auto& st = *ctx.st;
    auto made = [&](uint32_t oid) {
        return Value::of_text(t, ctx.pool.keep(make_reg(oid, oid ? reg_out(t, oid, st) : std::string("-"))));
    };
    if (is_integer(v.type) || v.type == TypeId::oid) return made(uint32_t(v.i));
    if (is_reg(v.type)) return made(reg_oid(v.s));
    // PostgreSQL's: blanks around the name are not its (Q-R19).
    std::string_view text = v.s;
    while (!text.empty() && std::isspace(uint8_t(text.front()))) text.remove_prefix(1);
    while (!text.empty() && std::isspace(uint8_t(text.back()))) text.remove_suffix(1);
    if (all_digits(text)) return made(uint32_t(std::strtoull(std::string(text).c_str(), nullptr, 10)));
    if (text == "-") return Value::of_text(t, ctx.pool.keep(make_reg(0, "-")));
    auto parts = name_parts(text);
    switch (t) {
        case TypeId::regclass: {
            if (parts.size() > 2) return sql_error("42601", std::format("improper relation name (too many dotted names): {}", text));
            if (parts.size() == 2 && ctx.session) {
                // H-R5: LookupExplicitNamespace's USAGE (to_regclass's too).
                if (auto o = st.schema_oid(parts[0]); o && *o != PgCatalogOid) {
                    LOGOS_TRY_VOID(ctx.session->check_privilege(*o, 'n', priv::usage, "schema", parts[0]));
                }
            }
            const auto key = parts.size() == 2 ? st.resolve(parts[0], parts[1]) : st.resolve({}, parts[0]);
            if (!key.empty()) {
                if (const auto* r = relation_ref_by_key(st, key)) return made(uint32_t(r->oid));
            }
            // A unique key's index has no object of its own yet (P-d): by its
            // name in the named schema, or in the search path's order.
            std::vector<uint64_t> schemas;
            if (parts.size() == 2) {
                if (auto o = st.schema_oid(parts[0])) schemas.push_back(*o);
            }
            else {
                schemas.push_back(PgCatalogOid);
                for (const auto& p: st.search_path()) {
                    if (auto o = st.schema_oid(p)) schemas.push_back(*o);
                }
            }
            for (uint64_t sc: schemas) {
                if (const auto* r = relation_ref_by_key(st, rel_key(sc, parts.back()))) return made(uint32_t(r->oid));
            }
            return sql_error("42P01", std::format("relation \"{}\" does not exist", text));
        }
        case TypeId::regconfig: case TypeId::regdictionary: {
            // FTS2: regconfigin, regdictionaryin (FTS3: the database's by the search path too).
            if (parts.empty() || parts.size() > 2) return sql_error("42601", "improper qualified name (too many dotted names): " + std::string(text));
            const std::string_view schema = parts.size() == 2 ? std::string_view(parts[0]) : std::string_view();
            const bool cfg = t == TypeId::regconfig;
            if (auto o = st.ts().oid_of(cfg ? 'c' : 'd', schema, parts.back())) return made(*o);
            return sql_error("42704", std::format("text search {} \"{}\" does not exist", cfg ? "configuration" : "dictionary", text));
        }
        case TypeId::regnamespace: {
            if (parts.size() != 1) return sql_error("42601", std::format("invalid name syntax"));
            if (auto o = st.schema_oid(parts[0])) return made(st.pg_oid(*o));
            return sql_error("3F000", std::format("schema \"{}\" does not exist", text));
        }
        case TypeId::regtype: {
            std::string n(text);
            if (n.starts_with("pg_catalog.")) n = n.substr(11);
            // A type's modifiers name the type (Q-R19: 'varchar(10)' refused).
            if (const auto open = n.find('('); open != std::string::npos) {
                if (const auto close = n.find(')', open); close != std::string::npos) {
                    n = n.substr(0, open) + n.substr(close + 1);
                    while (!n.empty() && n.back() == ' ') n.pop_back();
                    if (const auto sp = n.find(" ["); sp != std::string::npos) n.erase(sp, 1);
                }
            }
            if (auto ty = type_of_name(n)) return made(pg_type_oid(*ty));
            if (auto po = pseudo_type_oid(n)) return made(po);
            {
                // A user type (G3), its array.
                std::string_view un = text;
                bool array = un.ends_with("[]");
                if (array) un.remove_suffix(2);
                auto up = name_parts(un);
                if (!array && !up.empty() && up.back().starts_with("_") && !st.user_type(up.size() == 2 ? up[0] : std::string(), up.back())) {
                    up.back().erase(0, 1);   // _name: the array's (pg_type's typname)
                    array = true;
                }
                if (up.size() <= 2) {
                    if (auto d = st.user_type_def(up.size() == 2 ? up[0] : std::string(), up.back()); d && d->kind == 'd') {
                        // A domain's own OID (G3b), its array's.
                        return made(array ? st.key_pg_oid(d->oid, 'a') : st.pg_oid(d->oid));
                    }
                    if (auto u = st.user_type(up.size() == 2 ? up[0] : std::string(), up.back())) {
                        return made(pg_type_oid(array ? SqlType::array_of(*u) : *u));
                    }
                }
            }
            return sql_error("42704", std::format("type \"{}\" does not exist", text));
        }
        case TypeId::regproc: {
            const auto& n = parts.back();
            if (parts.size() > 2) {
                return sql_error("42883", std::format("function \"{}\" does not exist", text));
            }
            for (const auto& p: pg_procs()) {
                if (p.name == n && (parts.size() == 1 || parts[0] == "pg_catalog")) return made(p.oid);
            }
            // A user function (docs/sql-functions-design.md): one of the name.
            if (ctx.st) {
                std::vector<FunctionP> fs;
                if (parts.size() == 2) {
                    if (auto sc = ctx.st->schema_oid(parts[0])) fs = ctx.st->functions(*sc, n);
                }
                else {
                    for (uint64_t sc: ctx.st->function_schema_oids()) {
                        fs = ctx.st->functions(sc, n);
                        if (!fs.empty()) break;
                    }
                }
                if (fs.size() > 1) return sql_error("42725", std::format("more than one function named \"{}\"", text));
                if (fs.size() == 1) return made(ctx.st->pg_oid(fs[0]->oid));
            }
            return sql_error("42883", std::format("function \"{}\" does not exist", text));
        }
        case TypeId::regprocedure: {
            // PostgreSQL's parseNameAndArgTypes: the name up to the first
            // parenthesis outside quotes, then the types between it and the last.
            size_t open = std::string_view::npos;
            bool quoted = false;
            for (size_t i = 0; i < text.size(); i++) {
                if (text[i] == '"') quoted = !quoted;
                else if (text[i] == '(' && !quoted) {
                    open = i;
                    break;
                }
            }
            if (open == std::string_view::npos) return sql_error("22P02", "expected a left parenthesis");
            std::string_view inside = text.substr(open + 1);
            while (!inside.empty() && std::isspace(uint8_t(inside.back()))) inside.remove_suffix(1);
            if (!inside.ends_with(')')) return sql_error("22P02", "expected a right parenthesis");
            inside.remove_suffix(1);
            std::string_view fname = text.substr(0, open);
            while (!fname.empty() && std::isspace(uint8_t(fname.back()))) fname.remove_suffix(1);
            auto np = name_parts(fname);
            if (np.empty() || np.back().empty()) return sql_error("42601", "invalid name syntax");
            if (np.size() > 3) return sql_error("42601", std::format("improper qualified name (too many dotted names): {}", fname));
            if (np.size() == 3) return sql_error("0A000", std::format("cross-database references are not implemented: {}", fname));
            // The types: split at commas outside quotes and parentheses (numeric(10,2)).
            std::vector<uint32_t> args;
            std::vector<std::string_view> items;
            {
                int depth = 0;
                bool q = false;
                size_t from = 0;
                for (size_t i = 0; i <= inside.size(); i++) {
                    const char c = i < inside.size() ? inside[i] : ',';
                    if (c == '"') q = !q;
                    else if (!q && c == '(') depth++;
                    else if (!q && c == ')') depth--;
                    else if (!q && depth == 0 && c == ',') {
                        items.push_back(inside.substr(from, i - from));
                        from = i + 1;
                    }
                }
            }
            const bool none = items.size() == 1 && std::ranges::all_of(items[0], [](char c) { return std::isspace(uint8_t(c)); });
            if (!none) {
                for (auto item: items) {
                    while (!item.empty() && std::isspace(uint8_t(item.front()))) item.remove_prefix(1);
                    while (!item.empty() && std::isspace(uint8_t(item.back()))) item.remove_suffix(1);
                    if (item.empty()) return sql_error("42601", "syntax error at or near \")\"");
                    LOGOS_TRY(auto ty, reg_in(Value::of_text(TypeId::text, item), TypeId::regtype, ctx));
                    args.push_back(reg_oid(ty.s));
                }
            }
            const auto oid = find_procedure(st, np.size() == 2 ? np[0] : std::string(), np.back(), args);
            if (oid) return made(oid);
            return sql_error("42883", std::format("function \"{}\" does not exist", text));
        }
        default: break;
    }
    return sql_error("XX000", "not a reg type");
}

// JSON_TABLE's rows (J4.3): PostgreSQL's JsonTablePlanState machine (jsonpath_exec.c,
// JsonTablePlanNextRow): a scan's row its item's and its NESTED plan's next row (none:
// NULLs, an outer join's); a sibling join's rows the left's, then the right's.
Expected<std::vector<std::vector<Value>>> json_table_rows(const JsonTableSpec& spec, std::span<const Value> args, Ctx& ctx)
{
    std::vector<std::vector<Value>> out;
    if (args.empty() || args[0].null) return out;
    LOGOS_TRY(auto vars, json_path_vars(spec.names, args.subspan(1)));
    jsonpath::Env penv;
    penv.zone = &ctx.zone();
    penv.notices = ctx.notices;
    penv.datetime_vars = &vars.datetimes;
    struct State {
        const JsonTablePlan* plan{};
        State* parent{};
        std::vector<std::string> found;
        size_t iter{};
        bool has{};          // current's set
        std::string current;
        int32_t ordinal{};
        std::unique_ptr<State> nested, left, right;
    };
    std::vector<State*> colstate(spec.cols.size());
    std::function<std::unique_ptr<State>(const JsonTablePlan&, State*)> init = [&](const JsonTablePlan& p, State* parent) {
        auto st = std::make_unique<State>();
        st->plan = &p;
        st->parent = parent;
        if (p.scan) {
            for (size_t c: p.cols) colstate[c] = st.get();
            if (p.child) st->nested = init(*p.child, st.get());
        }
        else {
            st->left = init(*p.left, parent);
            st->right = init(*p.right, parent);
        }
        return st;
    };
    auto reset = [&](State& st, std::string_view item) -> Expected<void> {
        st.found.clear();
        auto run = jsonpath::run(item, st.plan->path.s, vars.image, spec.error_on_error, jsonpath::Want::items, penv);
        if (!run) return Unexpected(std::move(run.error()));
        if (run->status != jsonpath::Run::Status::error) st.found = std::move(run->items);
        st.iter = 0;
        st.has = false;
        st.current.clear();
        st.ordinal = 0;
        return {};
    };
    std::function<Expected<void>(State&)> reset_nested = [&](State& st) -> Expected<void> {
        if (st.plan->scan) {
            if (st.parent->has) return reset(st, st.parent->current);
            return {};
        }
        LOGOS_TRY_VOID(reset_nested(*st.left));
        return reset_nested(*st.right);
    };
    std::function<Expected<bool>(State&)> next = [&](State& st) -> Expected<bool> {
        if (!st.plan->scan) {
            LOGOS_TRY(bool l, next(*st.left));
            if (l) return true;
            return next(*st.right);
        }
        if (st.has && st.nested) {
            LOGOS_TRY(bool n, next(*st.nested));
            if (n) return true;
        }
        if (st.iter >= st.found.size()) {
            st.has = false;
            st.current.clear();
            return false;
        }
        st.current = std::move(st.found[st.iter++]);
        st.has = true;
        st.ordinal++;
        if (st.nested) {
            LOGOS_TRY_VOID(reset_nested(*st.nested));
            LOGOS_TRY(bool ignored, next(*st.nested));
            (void)ignored;
        }
        return true;
    };
    auto root = init(*spec.root, nullptr);
    LOGOS_TRY_VOID(reset(*root, args[0].s));
    // A column's row: the item (jsonb), PASSING's values.
    std::vector<Value> crow(1 + args.size() - 1);
    for (size_t i = 1; i < args.size(); i++) crow[i] = args[i];
    while (true) {
        LOGOS_TRY(bool more, next(*root));
        if (!more) break;
        std::vector<Value> row(spec.cols.size());
        for (size_t c = 0; c < spec.cols.size(); c++) {
            const State& st = *colstate[c];
            if (!st.has) {
                row[c] = Value::null_of(spec.cols[c] ? spec.cols[c]->type.id : TypeId::int4);
                continue;
            }
            if (!spec.cols[c]) {
                row[c] = Value::of_int(TypeId::int4, st.ordinal);
                continue;
            }
            crow[0] = Value::of_text(TypeId::jsonb, st.current);   // the results copy what they keep
            LOGOS_TRY(row[c], eval(*spec.cols[c], RowRef(crow), ctx));
        }
        out.push_back(std::move(row));
    }
    return out;
}

// JSON_EXISTS, JSON_VALUE, JSON_QUERY (J4.2): ExecEvalJsonExprPath and its behaviors.
Expected<Value> eval_json_expr(const BExpr& e, RowRef row, Ctx& ctx)
{
    using B = JsonExprSpec::B;
    const auto& sp = *e.jspec;
    LOGOS_TRY(auto item, eval(*e.args[0], row, ctx));
    LOGOS_TRY(auto path, eval(*e.args[1], row, ctx));
    std::vector<Value> vars;
    for (size_t i = 2; i < e.args.size(); i++) {
        LOGOS_TRY(auto v, eval(*e.args[i], row, ctx));
        vars.push_back(v);
    }
    if (item.null || path.null) return Value::null_of(e.type.id);
    const JsonEnv env{&ctx.zone(), ctx.notices};
    LOGOS_TRY(auto r, json_expr_run(uint8_t(sp.op), sp.wrapper, sp.omit_quotes, sp.on_error == B::error, item, path, sp.names, vars,
                                    e.type, ctx.pool, env, sp.column));
    // A behavior's value: its constant's, its DEFAULT's (a jsonb one made the type).
    auto behave = [&](B b, const BExprP& def, bool as_json, std::string_view clause) -> Expected<Value> {
        auto from_json = [&](std::string_view image, std::string_view what) -> Expected<Value> {
            LOGOS_TRY(auto c, json_expr_coerce(image, sp.omit_quotes, e.type, ctx.pool));
            if (c.k == JsonExprOut::K::error) {
                return sql_error_detail_hint("42804", std::format("could not coerce {} expression ({}) to the RETURNING type", clause, what),
                                             sql_message(*c.error), "");
            }
            return c.v;
        };
        switch (b) {
            case B::null_: case B::unknown: return Value::null_of(e.type.id);
            case B::true_: case B::false_: {
                auto c = json_bool_as(b == B::true_, e.type, ctx.pool);
                if (c.k == JsonExprOut::K::error) {
                    return sql_error_detail_hint("42804", std::format("could not coerce {} expression ({}) to the RETURNING type", clause,
                                                                      b == B::true_ ? "TRUE" : "FALSE"),
                                                 sql_message(*c.error), "");
                }
                return c.v;
            }
            case B::empty_array: case B::empty_object: {
                LOGOS_TRY(auto image, jsonb_in(b == B::empty_array ? "[]" : "{}"));
                return from_json(image, b == B::empty_array ? "EMPTY ARRAY" : "EMPTY OBJECT");
            }
            case B::default_: {
                LOGOS_TRY(auto v, eval(*def, row, ctx));
                if (v.null || !as_json) return v.null ? Value::null_of(e.type.id) : v;
                return from_json(v.s, "DEFAULT");
            }
            case B::error: break;
        }
        return Value::null_of(e.type.id);
    };
    switch (r.k) {
        case JsonExprOut::K::value: return r.v;
        case JsonExprOut::K::empty:
            if (sp.on_empty == B::error) {
                if (!sp.column.empty()) {
                    return sql_error("22035", std::format("no SQL/JSON item found for specified path of column \"{}\"", sp.column));
                }
                return sql_error("22035", "no SQL/JSON item found for specified path");
            }
            return behave(sp.on_empty, e.lhs, sp.empty_json, "ON EMPTY");
        case JsonExprOut::K::error:
            if (sp.on_error == B::error) return Unexpected(std::move(*r.error));
            return behave(sp.on_error, e.else_, sp.error_json, "ON ERROR");
    }
    return Value::null_of(e.type.id);
}

namespace {

// pg_sleep's and pg_terminate_backend's wait (P-R10): till `until` or done(),
// the statement's interrupt polled every 10 ms; the thread's other fibers run
// meanwhile (its statement state kept aside). True: done() came.
template <typename Done>
Expected<bool> wait_polling(Ctx& ctx, std::chrono::steady_clock::time_point until, Done&& done)
{
    using namespace std::chrono;
    while (true) {
        if (done()) return true;
        const auto now = steady_clock::now();
        if (now >= until) return false;
        {
            StackSuspend suspend;
            fibers::this_fiber::sleep_for(std::min<steady_clock::duration>(until - now, milliseconds(10)));
        }
        LOGOS_TRY_VOID(ctx.poll_interrupt());
    }
}

}

// quote_ident's: a name that is not a plain lower-case word, or a keyword that
// is not unreserved, quoted (PostgreSQL 19's list; Q-R36: by this grammar's,
// 90 words differed).
std::string quote_ident_text(std::string_view s)
{
    static constexpr std::string_view quoted[] = {
                "all", "analyse", "analyze", "and", "any", "array", "as", "asc", "asymmetric",
                "authorization", "between", "bigint", "binary", "bit", "boolean", "both", "case",
                "cast", "char", "character", "check", "coalesce", "collate", "collation", "column",
                "concurrently", "constraint", "create", "cross", "current_catalog", "current_date",
                "current_role", "current_schema", "current_time", "current_timestamp",
                "current_user", "dec", "decimal", "default", "deferrable", "desc", "distinct", "do",
                "else", "end", "except", "exists", "extract", "false", "fetch", "float", "for",
                "foreign", "freeze", "from", "full", "grant", "greatest", "group", "grouping",
                "having", "ilike", "in", "initially", "inner", "inout", "int", "integer",
                "intersect", "interval", "into", "is", "isnull", "join", "json", "json_array",
                "json_arrayagg", "json_exists", "json_object", "json_objectagg", "json_query",
                "json_scalar", "json_serialize", "json_table", "json_value", "lateral", "leading",
                "least", "left", "like", "limit", "localtime", "localtimestamp", "merge_action",
                "national", "natural", "nchar", "none", "normalize", "not", "notnull", "null",
                "nullif", "numeric", "offset", "on", "only", "or", "order", "out", "outer",
                "overlaps", "overlay", "placing", "position", "precision", "primary", "real",
                "references", "returning", "right", "row", "select", "session_user", "setof",
                "similar", "smallint", "some", "substring", "symmetric", "system_user", "table",
                "tablesample", "then", "time", "timestamp", "to", "trailing", "treat", "trim",
                "true", "union", "unique", "user", "using", "values", "varchar", "variadic",
                "verbose", "when", "where", "window", "with", "xmlattributes", "xmlconcat",
                "xmlelement", "xmlexists", "xmlforest", "xmlnamespaces", "xmlparse", "xmlpi",
                "xmlroot", "xmlserialize", "xmltable"};
    std::string q = sql_ident(s);
    if (q.size() == s.size() && std::ranges::binary_search(quoted, s)) q = "\"" + q + "\"";
    return q;
}

// quote_literal's: quotes doubled; with a backslash, backslashes doubled and E'...'.
std::string quote_literal_text(std::string_view s)
{
    std::string r;
    const bool bs = s.find('\\') != std::string_view::npos;
    if (bs) r += 'E';
    r += '\'';
    for (char c: s) {
        if (c == '\'' || (bs && c == '\\')) r += c;
        r += c;
    }
    r += '\'';
    return r;
}

// The text of a value as format() and the quote functions see it (its type's output).
std::string text_of_value(const Value& v)
{
    if (is_string(v.type)) return std::string(v.s);
    auto t = format(v);
    return t ? *t : std::string();
}

// format(): PostgreSQL's text_format (%[n$][-][width|*[n$]]{s,I,L}, %%).
Expected<std::string> format_text(std::string_view f, std::span<const Value> args)
{
    std::string out;
    size_t next = 0;   // the next argument (0-based)
    auto bad = [](std::string_view m) { return sql_error("22023", std::string(m)); };
    auto number = [&](size_t& i, int64_t& n) -> bool {
        if (i >= f.size() || !std::isdigit(uint8_t(f[i]))) return false;
        n = 0;
        while (i < f.size() && std::isdigit(uint8_t(f[i]))) {
            n = n * 10 + (f[i] - '0');
            if (n > INT32_MAX) n = INT32_MAX;
            i++;
        }
        return true;
    };
    for (size_t i = 0; i < f.size(); i++) {
        if (f[i] != '%') {
            out += f[i];
            continue;
        }
        i++;
        if (i >= f.size()) return bad("unterminated format() type specifier");
        if (f[i] == '%') {
            out += '%';
            continue;
        }
        // [argpos$]
        int64_t argpos = -1, width = -1;
        bool left = false;
        {
            size_t j = i;
            int64_t n;
            if (number(j, n)) {
                if (j < f.size() && f[j] == '$') {
                    if (n == 0) return bad("format specifies argument 0, but arguments are numbered from 1");
                    argpos = n;
                    i = j + 1;
                }
                else {
                    width = n;
                    i = j;
                }
            }
        }
        if (width < 0) {
            while (i < f.size() && f[i] == '-') {
                left = true;
                i++;
            }
            if (i < f.size() && f[i] == '*') {
                i++;
                size_t j = i;
                int64_t n;
                size_t wa = next;
                if (number(j, n)) {
                    if (j >= f.size() || f[j] != '$') return bad("unterminated format() type specifier");
                    if (n == 0) return bad("format specifies argument 0, but arguments are numbered from 1");
                    wa = size_t(n - 1);
                    i = j + 1;
                }
                if (wa >= args.size()) return bad("too few arguments for format()");
                next = wa + 1;
                const Value& wv = args[wa];
                if (wv.null) width = 0;
                else {
                    int64_t w = 0;
                    if (is_integer(wv.type)) w = wv.i;
                    else {
                        auto t = text_of_value(wv);
                        w = std::atoll(t.c_str());
                    }
                    if (w < 0) {
                        left = true;
                        w = -w;
                    }
                    width = w;
                }
            }
            else {
                size_t j = i;
                int64_t n;
                if (number(j, n)) {
                    width = n;
                    i = j;
                }
            }
        }
        if (i >= f.size()) return bad("unterminated format() type specifier");
        const char t = f[i];
        if (t != 's' && t != 'I' && t != 'L') {
            return sql_error_detail_hint("22023", std::format("unrecognized format() type specifier \"{}\"", t), "",
                                         "For a single \"%\" use \"%%\".");
        }
        const size_t ai = argpos > 0 ? size_t(argpos - 1) : next;
        if (ai >= args.size()) return bad("too few arguments for format()");
        next = ai + 1;
        const Value& v = args[ai];
        std::string piece;
        if (t == 's') {
            if (!v.null) piece = text_of_value(v);
        }
        else if (t == 'I') {
            if (v.null) return sql_error("22004", "null values cannot be formatted as an SQL identifier");
            piece = quote_ident_text(text_of_value(v));
        }
        else {
            piece = v.null ? std::string("NULL") : quote_literal_text(text_of_value(v));
        }
        if (width > 0) {
            // Characters, not bytes (UTF-8).
            size_t chars = 0;
            for (char c: piece) chars += (uint8_t(c) & 0xC0) != 0x80;
            if (size_t(width) > chars) {
                std::string pad(size_t(width) - chars, ' ');
                piece = left ? piece + pad : pad + piece;
            }
        }
        out += piece;
        if (out.size() > MaxValueBytes) return sql_error("54000", "requested length too large");
    }
    return out;
}

// random()'s [0, 1). Out of eval: std::random_device is 5000 bytes, and a
// local of eval's switch is a part of every eval's frame (K-R10: a
// PL/pgSQL recursion's depth was 108 calls for its 6.4 kB frames).
[[gnu::noinline, gnu::cold]] double random_unit() noexcept
{
    thread_local std::mt19937_64 gen{std::random_device{}()};
    return double(gen() >> 11) * 0x1.0p-53;
}

// G12: the first dimension's items in `order` (array_sort's, array_shuffle's,
// array_sample's): their count the first length; its lower bound kept or 1.
std::string array_items_in(const ArrayView& a, std::span<const uint32_t> order, bool keep_lb)
{
    ArrayShape sh = a.shape();
    const size_t per = a.size() / sh.dims[0];
    std::vector<Value> vs;
    vs.reserve(a.size());
    for (Value v: a) vs.push_back(v);
    ArrayBuilder r(a.elem());
    for (uint32_t k: order) {
        for (size_t j = 0; j < per; j++) r.push(vs[k * per + j]);
    }
    sh.dims[0] = uint32_t(order.size());
    if (!keep_lb) sh.lbs[0] = 1;
    if (order.empty()) return ArrayBuilder(a.elem()).finish();
    r.set_shape(sh);
    return std::move(r).finish();
}

// array_sort's order: the items' (an element, or a subarray compared as
// arrays are); NULLs first or last.
std::vector<uint32_t> array_sort_order(const ArrayView& a, bool desc, bool nulls_first, uint16_t coll = 0)
{
    const ArrayShape sh = a.shape();
    const size_t per = a.size() / sh.dims[0];
    std::vector<Value> vs;
    vs.reserve(a.size());
    for (Value v: a) vs.push_back(v);
    std::vector<uint32_t> order(sh.dims[0]);
    for (uint32_t i = 0; i < order.size(); i++) order[i] = i;
    auto cmp_items = [&](uint32_t x, uint32_t y) -> int {
        for (size_t j = 0; j < per; j++) {
            const Value& u = vs[x * per + j];
            const Value& v = vs[y * per + j];
            if (u.null || v.null) {
                if (u.null && v.null) continue;
                if (per == 1) return (u.null == nulls_first) ? -1 : 1;
                return (u.null ? 1 : -1) * (desc ? -1 : 1);   // array_cmp's: NULL after every value
            }
            if (int c = compare(u, v, coll)) return desc ? -c : c;   // G15: by the collation
        }
        return 0;
    };
    std::stable_sort(order.begin(), order.end(), [&](uint32_t x, uint32_t y) { return cmp_items(x, y) < 0; });
    return order;
}

// G5: a uuid's bytes. Version 4: random (the kernel's, as pg_strong_random);
// version 7 (RFC 9562, PostgreSQL 18's generate_uuidv7): Unix milliseconds,
// 12 bits of the millisecond's fraction, increasing in the process (a step of
// 245 ns at least), random.
[[gnu::noinline, gnu::cold]] std::string uuid_bytes(int version, int64_t shift_us, bool shifted)
{
    std::string b(16, '\0');
    for (size_t got = 0; got < 16;) {
        const ssize_t n = getrandom(b.data() + got, 16 - got, 0);
        if (n > 0) got += size_t(n);
    }
    if (version == 7) {
        static std::atomic<int64_t> last{0};
        timespec ts{};
        clock_gettime(CLOCK_REALTIME, &ts);
        int64_t ns = int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
        for (int64_t prev = last.load(std::memory_order_relaxed);;) {
            if (ns <= prev) ns = prev + 245;
            if (last.compare_exchange_weak(prev, ns, std::memory_order_relaxed)) break;
        }
        int64_t us = ns / 1000;
        if (shifted) us += shift_us;
        const int64_t ms = us >= 0 ? us / 1000 : -((-us + 999) / 1000);
        const int64_t sub_ns = (us - ms * 1000) * 1000 + ns % 1000;
        const auto sub = uint32_t(sub_ns * 4096 / 1000000);
        for (int i = 0; i < 6; i++) b[size_t(i)] = char(uint64_t(ms) >> (40 - 8 * i));
        b[6] = char(0x70 | (sub >> 8));
        b[7] = char(sub & 0xff);
    }
    else {
        b[6] = char((uint8_t(b[6]) & 0x0f) | 0x40);
    }
    b[8] = char((uint8_t(b[8]) & 0x3f) | 0x80);
    return b;
}

// G5 (F59): the error of an SQL function PostgreSQL would inline. Its
// "statement 1" line goes; an error the plan's constant folding would have
// raised (the arguments constants, or an inner function's folding) has "SQL
// function \"f\" during inlining"; arguments of constants and the calling
// function's parameters, a provisional line (the caller's call decides); others,
// none (the inlined body runs in the statement).
[[gnu::noinline, gnu::cold]] Unexpected inlined_error(const BExpr& e, Error&& err, Ctx& ctx)
{
    const Function& f = *e.ufn;
    if (!ctx.session->inlinable(f)) return Unexpected(std::move(err));
    std::vector<std::string> lines;
    {
        const std::string c = sql_context_raw(err);
        for (size_t i = 0; i < c.size();) {
            size_t end = c.find('\n', i);
            if (end == std::string::npos) end = c.size();
            lines.push_back(c.substr(i, end - i));
            i = end + 1;
        }
    }
    const std::string own = std::format("SQL function \"{}\" statement 1", f.name);
    if (lines.empty() || lines.back() != own) return Unexpected(std::move(err));
    lines.pop_back();
    const std::string inl = std::format("SQL function \"{}\" during inlining", f.name);
    auto constant = [](this auto& self, const BExpr& x) -> bool {
        if (x.kind == BK::constant) return true;
        return x.kind == BK::cast && !x.args.empty() && self(*x.args[0]);
    };
    auto param = [&](const BExpr& x) { return x.kind == BK::param || (x.kind == BK::cast && !x.args.empty() && x.args[0]->kind == BK::param); };
    bool consts = true, params = true;
    for (const auto& a: e.args) {
        consts = consts && constant(*a);
        params = params && (constant(*a) || param(*a));
    }
    const bool folded = !lines.empty() && lines.back().ends_with(" during inlining") && lines.back()[0] != '\x03';
    // H-R4: an error of a function the body calls (its own CONTEXT lines, not
    // an inlined one's) is the folding's only when the body is immutable
    // (eval_const_expressions evaluates immutable functions alone).
    const bool called = std::ranges::any_of(lines, [](const std::string& l) { return !l.ends_with(" during inlining"); });
    if (consts && !folded && called && !ctx.session->inlined_immutable(f)) consts = false;
    if (folded || consts) {
        for (auto& l: lines) {
            if (!l.empty() && l[0] == '\x03') l.erase(0, 1);
        }
        lines.push_back(inl);
    }
    else if (params) {
        lines.push_back("\x03" + inl);
    }
    else {
        std::erase_if(lines, [](const std::string& l) { return !l.empty() && l[0] == '\x03'; });
    }
    std::string c;
    for (const auto& l: lines) c += (c.empty() ? "" : "\n") + l;
    return Unexpected(with_context_replaced(std::move(err), c));
}

namespace {

// G14: Fn::range_fn's operations on ranges and multiranges (strict).
Expected<Value> range_call(RangeFn f, std::span<const Value> av, SqlType t, TextPool& pool)
{
    const Value& x = av[0];
    const bool multi = x.type == TypeId::multirange;
    auto bytes = [&](Expected<std::string> b) -> Expected<Value> {
        LOGOS_TRY(auto s, std::move(b));
        return Value::of_text(t.id, pool.keep(std::move(s)));
    };
    if (int32_t(f) >= int32_t(RangeFn::range_pred)) {
        return Value::of_bool(range_predicate(RangePred(int32_t(f) - int32_t(RangeFn::range_pred)), x, av[1]));
    }
    // A multirange's bounds: its first range's lower, its last's upper.
    Range r;
    if (multi) {
        const auto rs = multirange_ranges(x.s);
        if (rs.empty()) r.empty = true;
        else {
            r.lo = range_of(rs.front()).lo;
            r.hi = range_of(rs.back()).hi;
        }
    }
    else if (f <= RangeFn::upper_inf) r = range_of(x.s);
    switch (f) {
        case RangeFn::lower:
            if (r.empty || r.lo.inf) return Value::null_of(t.id);
            return r.lo.v;
        case RangeFn::upper:
            if (r.empty || r.hi.inf) return Value::null_of(t.id);
            return r.hi.v;
        case RangeFn::isempty: return Value::of_bool(r.empty);
        case RangeFn::lower_inc: return Value::of_bool(!r.empty && r.lo.inc);
        case RangeFn::upper_inc: return Value::of_bool(!r.empty && r.hi.inc);
        case RangeFn::lower_inf: return Value::of_bool(!r.empty && r.lo.inf);
        case RangeFn::upper_inf: return Value::of_bool(!r.empty && r.hi.inf);
        case RangeFn::merge:
            if (multi) return bytes(multirange_span(x.s));
            return bytes(range_union(x.s, av[1].s, true));
        case RangeFn::union_:
            if (multi) return bytes(multirange_setop('+', x.s, av[1].s));
            return bytes(range_union(x.s, av[1].s, false));
        case RangeFn::intersect:
            if (multi) return bytes(multirange_setop('*', x.s, av[1].s));
            return bytes(range_intersect(x.s, av[1].s));
        case RangeFn::minus:
            if (multi) return bytes(multirange_setop('-', x.s, av[1].s));
            return bytes(range_minus(x.s, av[1].s));
        case RangeFn::to_multirange: {
            const std::string one(x.s);
            return bytes(make_multirange(range_subtype(x.s), range_discrete(x.s), std::span(&one, 1)));
        }
        case RangeFn::to_array: {
            ArrayBuilder ab(TypeId::range);
            for (auto one: multirange_ranges(x.s)) ab.push(Value::of_text(TypeId::range, one));
            return std::move(ab).value(pool);
        }
        case RangeFn::minus_multi: {
            // range_minus_multi: the pieces of x - y (none, one or two), in order;
            // multirange_minus_multi: x - y, none when empty.
            if (multi) {
                ArrayBuilder ab(TypeId::multirange);
                const std::string m = multirange_setop('-', x.s, av[1].s);
                if (!multirange_ranges(m).empty()) ab.push(Value::of_text(TypeId::multirange, m));
                return std::move(ab).value(pool);
            }
            const std::string one(x.s);
            const std::string m = multirange_setop('-', make_multirange(range_subtype(x.s), range_discrete(x.s), std::span(&one, 1)),
                                                   [&] {
                                                       const std::string o(av[1].s);
                                                       return make_multirange(range_subtype(o), range_discrete(o), std::span(&o, 1));
                                                   }());
            ArrayBuilder ab(TypeId::range);
            for (auto piece: multirange_ranges(m)) ab.push(Value::of_text(TypeId::range, piece));
            return std::move(ab).value(pool);
        }
        case RangeFn::cmp: return Value::of_int(TypeId::int4, compare(x, av[1]));
        case RangeFn::from_array: {
            std::vector<std::string> rs;
            if (auto a = ArrayView::of(x.s)) {
                for (Value one: *a) {
                    if (one.null) return sql_error("22004", "multirange values cannot contain null members");
                    rs.emplace_back(one.s);
                }
            }
            const auto& d = range_desc(t.mod);
            return bytes(make_multirange(d.subtype.id, d.discrete, rs));
        }
        case RangeFn::range_pred: break;
    }
    return sql_error("XX000", "unknown range operation");
}

}

// G15: a collation-sensitive operation on strings under a collation the binder
// could not determine (PostgreSQL's check_collation_set).
Expected<void> collation_known(uint16_t coll, const Value& v, std::string_view what)
{
    if (coll != CollIndeterminate || !is_string(v.type)) return {};
    return sql_error_detail_hint("42P22", std::format("could not determine which collation to use for {}", what), "",
                                 "Use the COLLATE clause to set the collation explicitly.");
}

namespace {

// PostgreSQL's trigonometric functions (ported from PostgreSQL 19.0's
// src/backend/utils/adt/float.c, PostgreSQL License, NOTICE; its degree variants exact
// at 30, 45, 60, 90 degrees): op the index of sin, cos, tan, cot, asin,
// acos, atan, atan2, sind, ..., atan2d, sinh, cosh, tanh, asinh, acosh, atanh.
namespace trig {

volatile double c_thirty = 30.0, c_forty_five = 45.0, c_sixty = 60.0, c_one_half = 0.5, c_one = 1.0;
constexpr double RadiansPerDegree = 0.0174532925199432957692;

struct Consts {
    double sin_30, one_minus_cos_60, asin_0_5, acos_0_5, atan_1_0, tan_45, cot_45;
};

double sind_0_to_30(const Consts& k, double x)
{
    volatile double sin_x = std::sin(x * RadiansPerDegree);
    return (sin_x / k.sin_30) / 2.0;
}

double cosd_0_to_60(const Consts& k, double x)
{
    volatile double one_minus_cos_x = 1.0 - std::cos(x * RadiansPerDegree);
    return 1.0 - (one_minus_cos_x / k.one_minus_cos_60) / 2.0;
}

double sind_q1(const Consts& k, double x) { return x <= 30.0 ? sind_0_to_30(k, x) : cosd_0_to_60(k, 90.0 - x); }
double cosd_q1(const Consts& k, double x) { return x <= 60.0 ? cosd_0_to_60(k, x) : sind_0_to_30(k, 90.0 - x); }

const Consts& consts()
{
    static const Consts k = [] {
        Consts c{};
        c.sin_30 = std::sin(c_thirty * RadiansPerDegree);
        c.one_minus_cos_60 = 1.0 - std::cos(c_sixty * RadiansPerDegree);
        c.asin_0_5 = std::asin(c_one_half);
        c.acos_0_5 = std::acos(c_one_half);
        c.atan_1_0 = std::atan(c_one);
        c.tan_45 = sind_q1(c, c_forty_five) / cosd_q1(c, c_forty_five);
        c.cot_45 = cosd_q1(c, c_forty_five) / sind_q1(c, c_forty_five);
        return c;
    }();
    return k;
}

double asind_q1(const Consts& k, double x)
{
    if (x <= 0.5) {
        volatile double asin_x = std::asin(x);
        return (asin_x / k.asin_0_5) * 30.0;
    }
    volatile double acos_x = std::acos(x);
    return 90.0 - (acos_x / k.acos_0_5) * 60.0;
}

double acosd_q1(const Consts& k, double x)
{
    if (x <= 0.5) {
        volatile double asin_x = std::asin(x);
        return 90.0 - (asin_x / k.asin_0_5) * 30.0;
    }
    volatile double acos_x = std::acos(x);
    return (acos_x / k.acos_0_5) * 60.0;
}

}   // namespace trig

Expected<double> pg_trig(int op, double x, double y)
{
    using namespace trig;
    auto out_of_range = [] { return sql_error("22003", "input is out of range"); };
    auto overflow = [] { return sql_error("22003", "value out of range: overflow"); };
    auto checked = [&](double r) -> Expected<double> {
        if (std::isinf(r)) return overflow();
        return r;
    };
    const double nan = std::numeric_limits<double>::quiet_NaN();
    // The degrees' sign and quadrant: x reduced into [0, 90].
    auto reduce = [](double& v, int& sign, bool flip_lo, bool flip_mid, bool flip_hi) {
        v = std::fmod(v, 360.0);
        if (v < 0.0) {
            v = -v;
            if (flip_lo) sign = -sign;
        }
        if (v > 180.0) {
            v = 360.0 - v;
            if (flip_mid) sign = -sign;
        }
        if (v > 90.0) {
            v = 180.0 - v;
            if (flip_hi) sign = -sign;
        }
    };
    switch (op) {
        case 0: case 1: case 2: case 3: {   // sin, cos, tan, cot
            if (std::isnan(x)) return nan;
            if (std::isinf(x)) return out_of_range();
            if (op == 0) return checked(std::sin(x));
            if (op == 1) return checked(std::cos(x));
            if (op == 2) return std::tan(x);
            return 1.0 / std::tan(x);
        }
        case 4: case 5:   // asin, acos
            if (std::isnan(x)) return nan;
            if (x < -1.0 || x > 1.0) return out_of_range();
            return checked(op == 4 ? std::asin(x) : std::acos(x));
        case 6:
            if (std::isnan(x)) return nan;
            return checked(std::atan(x));
        case 7:
            if (std::isnan(x) || std::isnan(y)) return nan;
            return checked(std::atan2(x, y));
        case 8: case 9: case 10: case 11: {   // sind, cosd, tand, cotd
            if (std::isnan(x)) return nan;
            if (std::isinf(x)) return out_of_range();
            const Consts& k = consts();
            int sign = 1;
            if (op == 8) {
                reduce(x, sign, true, true, false);
                return checked(sign * sind_q1(k, x));
            }
            if (op == 9) {
                reduce(x, sign, false, false, true);
                return checked(sign * cosd_q1(k, x));
            }
            reduce(x, sign, true, true, true);
            double r;
            if (op == 10) {
                volatile double t = sind_q1(k, x) / cosd_q1(k, x);
                r = sign * (t / k.tan_45);
            }
            else {
                volatile double t = cosd_q1(k, x) / sind_q1(k, x);
                r = sign * (t / k.cot_45);
            }
            return r == 0.0 ? 0.0 : r;   // no -0
        }
        case 12: case 13: {   // asind, acosd
            if (std::isnan(x)) return nan;
            const Consts& k = consts();
            if (x < -1.0 || x > 1.0) return out_of_range();
            if (op == 12) return checked(x >= 0.0 ? asind_q1(k, x) : -asind_q1(k, -x));
            return checked(x >= 0.0 ? acosd_q1(k, x) : 90.0 + asind_q1(k, -x));
        }
        case 14: case 15: {   // atand, atan2d
            if (std::isnan(x) || (op == 15 && std::isnan(y))) return nan;
            const Consts& k = consts();
            volatile double t = op == 14 ? std::atan(x) : std::atan2(x, y);
            return checked((t / k.atan_1_0) * 45.0);
        }
        case 16: {   // sinh
            errno = 0;
            double r = std::sinh(x);
            if (errno == ERANGE) r = x < 0 ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
            return r;
        }
        case 17: {   // cosh
            errno = 0;
            double r = std::cosh(x);
            if (errno == ERANGE) r = std::numeric_limits<double>::infinity();
            if (r == 0.0) return sql_error("22003", "value out of range: underflow");
            return r;
        }
        case 18: return checked(std::tanh(x));
        case 19: return std::asinh(x);
        case 20:
            if (x < 1.0) return out_of_range();
            return std::acosh(x);
        default:   // atanh
            if (x < -1.0 || x > 1.0) return out_of_range();
            if (x == -1.0) return -std::numeric_limits<double>::infinity();
            if (x == 1.0) return std::numeric_limits<double>::infinity();
            return std::atanh(x);
    }
}

// N-R5: satisfies_hash_partition(parent, modulus, remainder, keys...)
// (partbounds.c's): the keys' row hash, remainder of the modulus.
Expected<Value> satisfies_hash_partition(const BExpr& e, const Value& parent, RowRef row, Ctx& ctx)
{
    LOGOS_TRY(auto m, eval(*e.args[2], row, ctx));
    LOGOS_TRY(auto r, eval(*e.args[3], row, ctx));
    if (parent.null || m.null || r.null) return Value::of_bool(false);
    auto value_error = [](std::string msg) { return sql_error("22023", std::move(msg)); };
    if (m.i <= 0) return value_error("modulus for hash partition must be an integer value greater than zero");
    if (r.i < 0) return value_error("remainder for hash partition must be an integer value greater than or equal to zero");
    if (r.i >= m.i) return value_error("remainder for hash partition must be less than modulus");
    auto rid = ctx.st->rid_of_pg_oid(uint32_t(parent.i));
    std::shared_ptr<const PartTree> tree;
    if (rid) { LOGOS_TRY(tree, partition_tree(*ctx.st, *rid)); }
    const PartNode* node = nullptr;
    if (tree) {
        if (auto it = tree->nodes.find(*rid); it != tree->nodes.end()) node = it->second;
    }
    if (!node || node->strategy != 'h') {
        if (rid) return value_error(std::format("\"{}\" is not a hash partitioned table", ctx.st->object_named(*rid).value_or(std::pair<std::string, std::string>{}).second));
        // A catalog's relation (regclass names it unqualified).
        LOGOS_TRY(auto name, reg_in(Value::of_int(TypeId::oid, parent.i), TypeId::regclass, ctx));
        const std::string_view shown = name.null ? std::string_view() : reg_name(name.s);
        if (shown.empty() || std::ranges::all_of(shown, [](char c) { return c >= '0' && c <= '9'; })) {
            return sql_error("XX000", std::format("could not open relation with OID {}", parent.i));
        }
        return value_error(std::format("\"{}\" is not a hash partitioned table", shown));
    }
    const size_t nargs = e.args.size() - 4;
    if (node->keys.size() != nargs) {
        return value_error(std::format("number of partitioning columns ({}) does not match number of partition keys provided ({})", node->keys.size(), nargs));
    }
    std::vector<Value> keys(nargs);
    for (size_t i = 0; i < nargs; i++) {
        const SqlType at = e.args[i + 4]->type;
        if (at.id != node->keys[i].type.id) {
            return value_error(std::format("column {} of the partition key has type {}, but supplied value is of type {}", i + 1,
                                           type_name(node->keys[i].type), type_name(at)));
        }
        LOGOS_TRY(keys[i], eval(*e.args[i + 4], row, ctx));
    }
    LOGOS_TRY(const uint64_t h, partition_row_hash(keys));
    return Value::of_bool(h % uint64_t(m.i) == uint64_t(r.i));
}

}

Expected<Value> eval(const BExpr& e, RowRef row, Ctx& ctx)
{
    if (stack_too_deep()) [[unlikely]] return stack_depth_error();
    switch (e.kind) {
        case BK::constant: return e.val;
        case BK::column: return row[size_t(e.index)];
        case BK::outer: return ctx.corr.back()[size_t(e.index)];
        case BK::param: {
            if (size_t(e.index) >= ctx.params.size()) {
                return sql_error("08P01", std::format("there is no parameter ${}", e.index + 1));
            }
            return ctx.params[size_t(e.index)];
        }
        case BK::agg: return sql_error("XX000", "an aggregate out of its query");
        case BK::dl: return eval_dl(e, row, ctx);
        case BK::json_expr: return eval_json_expr(e, row, ctx);
        case BK::case_: {
            for (size_t i = 0; i + 1 < e.args.size(); i += 2) {
                LOGOS_TRY(bool c, eval_pred(*e.args[i], row, ctx));
                if (c) {
                    return eval(*e.args[i + 1], row, ctx);
                }
            }
            if (e.else_) {
                return eval(*e.else_, row, ctx);
            }
            return Value::null_of(e.type.id);
        }
        case BK::cast: {
            LOGOS_TRY(auto v, eval(*e.args[0], row, ctx));
            if (v.null) {
                return Value::null_of(e.type.id);
            }
            return cast(v, e.type, ctx.pool, e.flag);
        }
        case BK::is_null: {
            LOGOS_TRY(auto v, eval(*e.args[0], row, ctx));
            if (!v.null && v.type == TypeId::record) {
                // PostgreSQL's for a row: IS NULL when every field is null,
                // IS NOT NULL when none is (Q-R6).
                const auto fields = record_fields(v.s);
                bool all = true, none = true;
                for (const auto& f: fields) {
                    all &= f.null;
                    none &= !f.null;
                }
                return Value::of_bool(e.negated ? none : all);
            }
            return Value::of_bool(v.null != e.negated);
        }
        case BK::is_bool: {
            LOGOS_TRY(auto v, eval(*e.args[0], row, ctx));
            const bool r = !v.null && v.b == e.flag;
            return Value::of_bool(r != e.negated);
        }
        case BK::is_distinct: {
            LOGOS_TRY(auto a, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto b, eval(*e.args[1], row, ctx));
            bool distinct;
            if (a.null || b.null) distinct = a.null != b.null;
            else distinct = compare(a, b) != 0;
            return Value::of_bool(distinct != e.negated);
        }
        case BK::in_list: {
            LOGOS_TRY(auto x, eval(*e.args[0], row, ctx));
            if (x.null) {
                return Value::null_of(TypeId::boolean);
            }
            bool null_seen = false;
            // H-R10: a nondeterministic collation's equality ('apple' IN ('APPLE')
            // under a case-insensitive one); a deterministic one's is the bytes'.
            const bool nd = e.coll && collate_nondeterministic(e.coll);
            for (size_t i = 1; i < e.args.size(); i++) {
                LOGOS_TRY(auto v, eval(*e.args[i], row, ctx));
                if (v.null) {
                    null_seen = true;
                }
                else if ((nd ? compare(x, v, e.coll) : compare(x, v)) == 0) {
                    return Value::of_bool(!e.negated);
                }
            }
            if (null_seen) {
                return Value::null_of(TypeId::boolean);
            }
            return Value::of_bool(e.negated);
        }
        case BK::like: {
            LOGOS_TRY(auto s, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto p, eval(*e.args[1], row, ctx));
            std::string_view esc = "\\";
            if (e.args.size() > 2) {
                LOGOS_TRY(auto ev, eval(*e.args[2], row, ctx));
                // like_escape(pattern, escape) is strict: a NULL pattern is
                // NULL before the escape is checked (Q-R22).
                if (ev.null || p.null) return Value::null_of(TypeId::boolean);
                if (std::ranges::count_if(ev.s, [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }) > 1) {
                    return sql_error_detail_hint("22025", "invalid escape string", "", "Escape string must be empty or one character.");
                }
                esc = ev.s;
            }
            if (s.null || p.null) {
                return Value::null_of(TypeId::boolean);
            }
            LOGOS_TRY(bool r, like(s.s, p.s, esc, e.flag, e.coll));
            return Value::of_bool(r != e.negated);
        }
        case BK::exists: {
            LOGOS_TRY(auto* r, sub_result(e, row, ctx));
            return Value::of_bool(r->exists);
        }
        case BK::scalar_sub: {
            LOGOS_TRY(auto* r, sub_result(e, row, ctx));
            return r->scalar;
        }
        case BK::in_sub: {
            if (!e.items.empty()) {
                // A row value's IN (8.2.3 of SQL: three-valued equality of rows).
                const size_t k = e.items.size();
                Row xs(k);
                bool nulls = false;
                for (size_t i = 0; i < k; i++) {
                    LOGOS_TRY(xs[i], eval(*e.items[i], row, ctx));
                    nulls |= xs[i].null;
                }
                LOGOS_TRY(auto* r, sub_result(e, row, ctx));
                if (!nulls) {
                    LOGOS_TRY(bool in, in_contains(*r, RowRef(xs.data(), k)));
                    if (in) return Value::of_bool(!e.negated);
                }
                bool unknown = false;
                auto check = [&](RowRef y) {
                    bool u = false;
                    for (size_t i = 0; i < k; i++) {
                        if (xs[i].null || y[i].null) u = true;
                        else if (compare(xs[i], y[i]) != 0) return;
                    }
                    unknown |= u;
                };
                for (const auto& p: r->partial) check(RowRef(p.data(), k));
                if (nulls && !unknown) {
                    LOGOS_TRY(bool all, in_each(*r, k, [&](RowRef y) -> Expected<bool> {
                        check(y);
                        return !unknown;
                    }));
                    (void)all;
                }
                if (unknown) return Value::null_of(TypeId::boolean);
                return Value::of_bool(e.negated);
            }
            LOGOS_TRY(auto x, eval(*e.lhs, row, ctx));
            LOGOS_TRY(auto* r, sub_result(e, row, ctx));
            if (e.flag) {
                // x op ANY (negated: ALL) of the subquery's values.
                const bool all = e.negated;
                if (in_size(*r) == 0 && !r->has_null) return Value::of_bool(all);
                if (x.null) return Value::null_of(TypeId::boolean);
                std::optional<bool> decided;
                LOGOS_TRY(bool through, in_each(*r, 1, [&](RowRef y) -> Expected<bool> {
                    const int c = e.coll ? compare(x, y[0], e.coll) : compare(x, y[0]);
                    bool b = false;
                    switch (e.fn) {
                        case Fn::eq: b = c == 0; break;
                        case Fn::ne: b = c != 0; break;
                        case Fn::lt: b = c < 0; break;
                        case Fn::le: b = c <= 0; break;
                        case Fn::gt: b = c > 0; break;
                        default: b = c >= 0; break;
                    }
                    if (all && !b) decided = false;
                    if (!all && b) decided = true;
                    return !decided;
                }));
                (void)through;
                if (decided) return Value::of_bool(*decided);
                if (r->has_null) return Value::null_of(TypeId::boolean);
                return Value::of_bool(all);
            }
            if (in_size(*r) == 0 && !r->has_null) {
                return Value::of_bool(e.negated);
            }
            if (x.null) {
                return Value::null_of(TypeId::boolean);
            }
            LOGOS_TRY(bool in, in_contains(*r, RowRef(&x, 1)));
            if (in) {
                return Value::of_bool(!e.negated);
            }
            if (r->has_null) {
                return Value::null_of(TypeId::boolean);
            }
            return Value::of_bool(e.negated);
        }
        case BK::any_array: {
            // x op ANY (a): true when an element gives true; NULL when none
            // does and an element or x is NULL. ALL: the dual.
            LOGOS_TRY(auto x, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto av, eval(*e.args[1], row, ctx));
            if (av.null) return Value::null_of(TypeId::boolean);
            auto arr = ArrayView::of(av.s);
            const bool all = e.negated;
            if (!arr || arr->size() == 0) return Value::of_bool(all);
            if (x.null) return Value::null_of(TypeId::boolean);
            bool unknown = false;
            if (e.fn == Fn::ts_fn) {
                // FTS2: tsvector @@ ANY (tsquery[]) (the binder's any_all_rest):
                // the operator's function an element.
                const int sig = int(e.args[2]->val.i);
                for (Value v: *arr) {
                    if (v.null) {
                        unknown = true;
                        continue;
                    }
                    const Value pair[2] = {x, v};
                    LOGOS_TRY(auto r, tsearch::call(sig, pair, ctx));
                    if (r.null) unknown = true;
                    else if (r.b != all) return Value::of_bool(r.b);
                }
                return unknown ? Value::null_of(TypeId::boolean) : Value::of_bool(all);
            }
            for (Value v: *arr) {
                if (v.null) {
                    unknown = true;
                    continue;
                }
                if (e.index != 0) {
                    // ~, LIKE and their kin (Q-R22).
                    bool b;
                    if (e.index & AnyMatchRegex) {
                        pgre::CollationScope coll_scope(e.coll);   // G15
                        LOGOS_TRY(b, pgre::matches(x.s, v.s, pgre::flag::ADVANCED | ((e.index & AnyMatchFold) ? pgre::flag::ICASE : 0), &ctx));
                    }
                    else {
                        LOGOS_TRY(b, like(x.s, v.s, "\\", (e.index & AnyMatchFold) != 0, e.coll));
                    }
                    if (e.index & AnyMatchNot) b = !b;
                    if (b != all) return Value::of_bool(b);
                    continue;
                }
                if (e.coll) { LOGOS_TRY_VOID(collation_known(e.coll, x, "string comparison")); }
                const int c = e.coll ? compare(x, v, e.coll) : compare(x, v);
                bool b = false;
                switch (e.fn) {
                    case Fn::eq: b = c == 0; break;
                    case Fn::ne: b = c != 0; break;
                    case Fn::lt: b = c < 0; break;
                    case Fn::le: b = c <= 0; break;
                    case Fn::gt: b = c > 0; break;
                    default: b = c >= 0; break;
                }
                if (b != all) return Value::of_bool(b);
            }
            if (unknown) return Value::null_of(TypeId::boolean);
            return Value::of_bool(all);
        }
        case BK::array_sub: {
            LOGOS_TRY(auto* r, sub_result(e, row, ctx));
            return r->scalar;
        }
        case BK::call: break;
    }

    // Calls.
    switch (e.fn) {
        case Fn::user: {
            // docs/sql-functions-design.md: the session runs its body.
            Value av[16];
            std::vector<Value> more;
            const size_t n = e.args.size();
            Value* args = av;
            if (n > std::size(av)) {
                more.resize(n);
                args = more.data();
            }
            for (size_t i = 0; i < n; i++) {
                LOGOS_TRY(args[i], eval(*e.args[i], row, ctx));
                if (args[i].null && e.ufn->strict) return Value::null_of(e.type.id);
            }
            if (!ctx.session) return sql_error("0A000", std::format("function {} is called where no session runs it", e.ufn->name));
            auto r = ctx.session->call_function(*e.ufn, std::span<const Value>(args, n), ctx);
            if (!r && e.ufn->language == "sql") [[unlikely]] return inlined_error(e, std::move(r.error()), ctx);
            return r;
        }
        case Fn::and_: {
            LOGOS_TRY(auto a, eval(*e.args[0], row, ctx));
            if (!a.null && !a.b) return Value::of_bool(false);
            LOGOS_TRY(auto b, eval(*e.args[1], row, ctx));
            if (!b.null && !b.b) return Value::of_bool(false);
            if (a.null || b.null) return Value::null_of(TypeId::boolean);
            return Value::of_bool(true);
        }
        case Fn::or_: {
            LOGOS_TRY(auto a, eval(*e.args[0], row, ctx));
            if (!a.null && a.b) return Value::of_bool(true);
            LOGOS_TRY(auto b, eval(*e.args[1], row, ctx));
            if (!b.null && b.b) return Value::of_bool(true);
            if (a.null || b.null) return Value::null_of(TypeId::boolean);
            return Value::of_bool(false);
        }
        case Fn::not_: {
            LOGOS_TRY(auto a, eval(*e.args[0], row, ctx));
            if (a.null) return a;
            return Value::of_bool(!a.b);
        }
        case Fn::partition_info: {
            // P1b: pg_get_partkeydef, pg_get_partition_constraintdef, pg_partition_root.
            LOGOS_TRY(auto o, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto op, eval(*e.args[1], row, ctx));
            if (op.i == 4) return satisfies_hash_partition(e, o, row, ctx);
            if (o.null) return Value::null_of(e.type.id);
            auto rid = ctx.st->rid_of_pg_oid(uint32_t(o.i));
            if (!rid) return Value::null_of(e.type.id);
            LOGOS_TRY(auto tree, partition_tree(*ctx.st, *rid));
            if (!tree) return Value::null_of(e.type.id);
            if (op.i == 2) return reg_in(Value::of_int(TypeId::oid, int64_t(ctx.st->pg_oid(tree->root->oid))), TypeId::regclass, ctx);
            if (op.i == 3) {   // tableoid: the row's leaf partition
                Row r(e.args.size() - 2);
                for (size_t i = 0; i < r.size(); i++) {
                    LOGOS_TRY(r[i], eval(*e.args[i + 2], row, ctx));
                }
                Row scratch;   // (E4: the scanned relation's row as the root's)
                LOGOS_TRY(uint64_t leaf, partition_route(*tree, rel_row(*tree, *rid, tree->root->oid, r, scratch), ctx));
                return leaf ? Value::of_int(TypeId::oid, int64_t(ctx.st->pg_oid(leaf))) : o;
            }
            if (op.i == 0) {
                auto n = tree->nodes.find(*rid);
                if (n == tree->nodes.end()) return Value::null_of(e.type.id);
                return Value::of_text(TypeId::text, ctx.pool.keep(partition_key_text(*n->second)));
            }
            auto t = partition_constraint_text(*ctx.st, *tree, *rid);
            if (!t) return Value::null_of(e.type.id);
            return Value::of_text(TypeId::text, ctx.pool.keep(*t));
        }
        case Fn::coalesce: {
            for (const auto& a: e.args) {
                LOGOS_TRY(auto v, eval(*a, row, ctx));
                if (!v.null) return v;
            }
            return Value::null_of(e.type.id);
        }
        case Fn::format_fn: {
            LOGOS_TRY(auto fv, eval(*e.args[0], row, ctx));
            if (fv.null) return Value::null_of(TypeId::text);
            std::vector<Value> vs;
            for (size_t i = 1; i < e.args.size(); i++) {
                LOGOS_TRY(auto v, eval(*e.args[i], row, ctx));
                vs.push_back(v);
            }
            LOGOS_TRY(auto r, format_text(fv.s, vs));
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
        }
        case Fn::quote_literal:
        case Fn::quote_nullable: {
            LOGOS_TRY(auto v, eval(*e.args[0], row, ctx));
            if (v.null) return e.fn == Fn::quote_literal ? Value::null_of(TypeId::text) : Value::of_text(TypeId::text, "NULL");
            return Value::of_text(TypeId::text, ctx.pool.keep(quote_literal_text(text_of_value(v))));
        }
        case Fn::concat_fn:
        case Fn::concat_ws: {
            // NULLs are skipped; concat_ws's separator NULL: NULL.
            std::string r;
            std::string_view sep;
            bool first = true;
            for (size_t i = 0; i < e.args.size(); i++) {
                LOGOS_TRY(auto v, eval(*e.args[i], row, ctx));
                if (e.fn == Fn::concat_ws && i == 0) {
                    if (v.null) return Value::null_of(TypeId::text);
                    sep = v.s;
                    continue;
                }
                if (v.null) continue;
                if (!first) r.append(sep);
                first = false;
                if (is_string(v.type)) {
                    r.append(v.s);
                }
                else if (auto t = format(v)) {
                    r.append(*t);   // the type's output: true is 't', as PostgreSQL's
                }
            }
            if (r.size() > MaxValueBytes) return too_long();
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
        }
        case Fn::record_ctor: {
            std::vector<Value> fields;
            fields.reserve(e.args.size());
            for (const auto& a: e.args) {
                LOGOS_TRY(auto v, eval(*a, row, ctx));
                fields.push_back(v);
            }
            return Value::of_text(TypeId::record, ctx.pool.keep(make_record(fields)));
        }
        case Fn::record_field: {
            LOGOS_TRY(auto r, eval(*e.args[0], row, ctx));
            const SqlType ft = e.type;
            if (r.null) return Value::null_of(ft.id);
            const auto fields = record_fields(r.s);
            const size_t i = size_t(e.args[1]->val.i);
            if (i >= fields.size() || fields[i].null) return Value::null_of(ft.id);
            return fields[i];
        }
        case Fn::array_ctor: {
            if (!e.args.empty() && e.args[0]->type.id == TypeId::array) {   // G12: ARRAY[subarray, ...]
                std::vector<Value> subs;
                subs.reserve(e.args.size());
                for (const auto& a: e.args) {
                    LOGOS_TRY(auto v, eval(*a, row, ctx));
                    subs.push_back(v);
                }
                LOGOS_TRY(auto bytes, stack_arrays(e.type.elem, subs));
                return Value::of_text(TypeId::array, ctx.pool.keep(std::move(bytes)));
            }
            ArrayBuilder b(e.type.elem);
            for (const auto& a: e.args) {
                LOGOS_TRY(auto v, eval(*a, row, ctx));
                b.push(v);
            }
            return std::move(b).value(ctx.pool);
        }
        case Fn::array_append:
        case Fn::array_prepend:
        case Fn::array_cat: {
            // PostgreSQL's: a NULL array is an empty one here; a NULL element is
            // an element.
            LOGOS_TRY(auto x, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto y, eval(*e.args[1], row, ctx));
            ArrayBuilder b(e.type.elem);
            auto add = [&](const Value& v, bool is_array) {
                if (!is_array) {
                    b.push(v);
                    return;
                }
                if (v.null) return;
                if (auto arr = ArrayView::of(v.s)) {
                    for (Value w: *arr) b.push(w);
                }
            };
            if (e.fn == Fn::array_cat && x.null && y.null) return Value::null_of(TypeId::array);
            // G12: the shapes (array_cat's, array_append's, array_prepend's).
            if (e.fn == Fn::array_cat && (x.null || y.null)) return x.null ? y : x;
            if (e.fn == Fn::array_cat) {
                LOGOS_TRY(auto bytes, concat_arrays(x.s, y.s));
                return Value::of_text(TypeId::array, ctx.pool.keep(std::move(bytes)));
            }
            const Value& arr = e.fn == Fn::array_append ? x : y;
            if (!arr.null) {
                LOGOS_TRY(auto bytes, push_array(arr.s, e.fn == Fn::array_append ? y : x, e.fn == Fn::array_prepend));
                return Value::of_text(TypeId::array, ctx.pool.keep(std::move(bytes)));
            }
            (void)add;
            ArrayBuilder one(e.type.elem);
            one.push(e.fn == Fn::array_append ? y : x);
            return std::move(one).value(ctx.pool);
        }
        case Fn::array_position:
        case Fn::array_positions: {
            // Not strict (a NULL element is looked for); one dimension (G12).
            LOGOS_TRY(auto x, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto y, eval(*e.args[1], row, ctx));
            Value from = Value::null_of(TypeId::int4);
            if (e.args.size() > 2) {
                LOGOS_TRY(from, eval(*e.args[2], row, ctx));
                if (from.null) return sql_error("22004", "initial position must not be null");
            }
            if (x.null) return Value::null_of(e.type.id);
            auto arr = ArrayView::of(x.s);
            if (arr->ndim() > 1) return sql_error("0A000", "searching for elements in multidimensional arrays is not supported");
            const int64_t lb = arr->ndim() ? arr->shape().lbs[0] : 1;
            ArrayBuilder all(TypeId::int4);
            int64_t i = lb - 1;
            for (Value v: *arr) {
                i++;
                if (!from.null && i < from.i) continue;
                if (v.null ? y.null : (!y.null && compare(v, y) == 0)) {
                    if (e.fn == Fn::array_position) return Value::of_int(TypeId::int4, i);
                    all.push(Value::of_int(TypeId::int4, i));
                }
            }
            if (e.fn == Fn::array_positions) return std::move(all).value(ctx.pool);
            return Value::null_of(TypeId::int4);
        }
        case Fn::array_remove:
        case Fn::array_replace: {
            // Not strict in the element: PostgreSQL's array_replace_internal.
            LOGOS_TRY(auto x, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto y, eval(*e.args[1], row, ctx));
            Value to = Value::null_of(e.type.elem);
            if (e.fn == Fn::array_replace) {
                LOGOS_TRY(to, eval(*e.args[2], row, ctx));
            }
            if (x.null) return x;
            auto arr = ArrayView::of(x.s);
            if (e.fn == Fn::array_remove && arr->ndim() > 1) {
                return sql_error("0A000", "removing elements from multidimensional arrays is not supported");
            }
            ArrayBuilder b(arr->elem());
            for (Value v: *arr) {
                const bool hit = v.null ? y.null : (!y.null && compare(v, y) == 0);
                if (!hit) b.push(v);
                else if (e.fn == Fn::array_replace) b.push(to);
            }
            ArrayShape sh = arr->shape();
            if (e.fn == Fn::array_remove && sh.ndim == 1) {
                if (b.size() == 0) sh = ArrayShape{};
                else sh.dims[0] = uint32_t(b.size());
            }
            b.set_shape(sh);
            return std::move(b).value(ctx.pool);
        }
        case Fn::array_fill: {
            // array_fill(v, dims[, lbounds]): not strict in v.
            LOGOS_TRY(auto v, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto d, eval(*e.args[1], row, ctx));
            Value l = Value::null_of(TypeId::array);
            if (e.args.size() > 2) {
                LOGOS_TRY(l, eval(*e.args[2], row, ctx));
            }
            if (d.null || (e.args.size() > 2 && l.null)) {
                return sql_error("22004", "dimension array or low bound array cannot be null");
            }
            auto dv = ArrayView::of(d.s);
            std::optional<ArrayView> lv;
            if (!l.null) lv = ArrayView::of(l.s);
            if (dv->ndim() > 1 || (lv && lv->ndim() > 1)) {
                return sql_error_detail("2202E", "wrong number of array subscripts", "Dimension array must be one dimensional.");
            }
            if (lv && lv->size() != dv->size()) {
                return sql_error_detail("2202E", "wrong number of array subscripts", "Low bound array has different size than dimensions array.");
            }
            if (dv->size() > size_t(MaxArrayDims)) {
                return sql_error("54000", std::format("number of array dimensions ({}) exceeds the maximum allowed ({})", dv->size(), MaxArrayDims));
            }
            ArrayShape sh;
            sh.ndim = int(dv->size());
            uint64_t count = sh.ndim ? 1 : 0;
            for (int k = 0; k < sh.ndim; k++) {
                const Value dk = (*dv)[size_t(k)];
                const Value lk = lv ? (*lv)[size_t(k)] : Value::of_int(TypeId::int4, 1);
                if (dk.null || lk.null) return sql_error("22004", "dimension values cannot be null");
                if (dk.i < 0) return sql_error("54000", std::format("array size exceeds the maximum allowed ({})", MaxArrayItems));
                sh.dims[k] = uint32_t(dk.i);
                sh.lbs[k] = int32_t(lk.i);
                if (int64_t(lk.i) + dk.i - 1 > INT32_MAX) return sql_error("54000", "array upper bound is too large: " + std::to_string(int64_t(lk.i) + dk.i - 1));
                count *= uint64_t(dk.i);
                if (count > MaxArrayItems) return sql_error("54000", std::format("array size exceeds the maximum allowed ({})", MaxArrayItems));
            }
            ArrayBuilder b(e.type.elem);
            for (uint64_t k = 0; k < count; k++) b.push(v);
            if (count == 0) sh = ArrayShape{};
            b.set_shape(sh);
            return std::move(b).value(ctx.pool);
        }
        case Fn::array_to_string: {
            LOGOS_TRY(auto x, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto d, eval(*e.args[1], row, ctx));
            Value nul = Value::null_of(TypeId::text);
            if (e.args.size() > 2) {
                LOGOS_TRY(nul, eval(*e.args[2], row, ctx));
            }
            if (x.null || d.null) return Value::null_of(TypeId::text);
            std::string r;
            bool first = true;
            for (Value v: *ArrayView::of(x.s)) {
                if (v.null && nul.null) continue;
                if (!first) r.append(d.s);
                first = false;
                if (v.null) r.append(nul.s);
                else r.append(format(v).value_or(""));
            }
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
        }
        case Fn::string_to_array: {
            LOGOS_TRY(auto x, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto d, eval(*e.args[1], row, ctx));
            Value nul = Value::null_of(TypeId::text);
            if (e.args.size() > 2) {
                LOGOS_TRY(nul, eval(*e.args[2], row, ctx));
            }
            if (x.null) return Value::null_of(TypeId::array);
            ArrayBuilder b(TypeId::text);
            const bool nd = collate_nondeterministic(e.coll);   // G15b: matches by the collation
            auto push = [&](std::string_view part) {
                if (!nul.null && (nd ? collate_equal(e.coll, part, nul.s) : part == nul.s)) b.push(Value::null_of(TypeId::text));
                else b.push(Value::of_text(TypeId::text, part));
            };
            const std::string_view s = x.s;
            if (!s.empty()) {
                if (d.null) {
                    // Each character an element.
                    for (size_t i = 0; i < s.size();) {
                        size_t len = 1;
                        while (i + len < s.size() && (uint8_t(s[i + len]) & 0xC0) == 0x80) len++;
                        push(s.substr(i, len));
                        i += len;
                    }
                }
                else if (d.s.empty()) {
                    push(s);
                }
                else {
                    size_t at = 0;
                    while (true) {
                        const auto [f, len] = nd ? collate_find(e.coll, s, d.s, at, true) : std::pair{s.find(d.s, at), d.s.size()};
                        push(s.substr(at, f == std::string_view::npos ? std::string_view::npos : f - at));
                        if (f == std::string_view::npos) break;
                        at = f + len;
                    }
                }
            }
            return std::move(b).value(ctx.pool);
        }
        case Fn::format_type: {
            // PostgreSQL's: NULL for a NULL type, ??? for an unknown one; the
            // modifier's (typmod) NULL or -1: none.
            LOGOS_TRY(auto o, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto m, eval(*e.args[1], row, ctx));
            if (o.null) return Value::null_of(TypeId::text);
            if (auto p = pseudo_type_name(uint32_t(o.i)); !p.empty()) return Value::of_text(TypeId::text, p);
            if (ctx.st) {
                // A domain's name (G3b), its array's; no modifier of its own.
                for (const auto& u: ctx.st->user_types()) {
                    if (u->kind != 'd') continue;
                    const auto n = visible_type_name(u->shown.empty() ? u->name : u->shown, u->schema == PublicOid);
                    if (ctx.st->pg_oid(u->oid) == uint32_t(o.i)) return Value::of_text(TypeId::text, ctx.pool.keep(n));
                    if (ctx.st->key_pg_oid(u->oid, 'a') == uint32_t(o.i)) return Value::of_text(TypeId::text, ctx.pool.keep(n + "[]"));
                }
            }
            auto ty = ctx.st ? ctx.st->type_of_pg_oid(uint32_t(o.i)) : type_of_oid(uint32_t(o.i));
            if (!ty) return Value::of_text(TypeId::text, "???");
            SqlType st = unmodified(*ty);
            const int32_t tm = m.null ? -1 : int32_t(m.i);
            const TypeId base = st.id == TypeId::array ? st.elem : st.id;
            if (tm >= 0) {
                if (base == TypeId::varchar || base == TypeId::bpchar || base == TypeId::numeric) st.mod = tm - 4;   // VARHDRSZ
                else if (is_datetime(base) || base == TypeId::interval || is_bitstring(base)) st.mod = tm;
            }
            if (base == TypeId::bit && st.mod < 0 && !m.null) {
                // PB3: format_type's: bit with typmod -1 is not bit (bit(1)), "bit" quoted.
                return Value::of_text(TypeId::text, ctx.pool.keep(std::string("\"bit\"") + (st.id == TypeId::array ? "[]" : "")));
            }
            if (base == TypeId::bpchar && st.mod < 0) {
                // PostgreSQL's: "character" is character(1); a modifier given as
                // -1 is bpchar, none character.
                const char* n = m.null ? "character" : "bpchar";
                return Value::of_text(TypeId::text, ctx.pool.keep(std::string(n) + (st.id == TypeId::array ? "[]" : "")));
            }
            return Value::of_text(TypeId::text, ctx.pool.keep(type_name(st)));
        }
        case Fn::greatest:
        case Fn::least: {
            Value best = Value::null_of(e.type.id);
            for (const auto& a: e.args) {
                LOGOS_TRY(auto v, eval(*a, row, ctx));
                if (v.null) continue;
                if (!best.null && e.coll) { LOGOS_TRY_VOID(collation_known(e.coll, v, "string comparison")); }
                if (best.null || (e.fn == Fn::greatest ? compare(v, best, e.coll) > 0 : compare(v, best, e.coll) < 0)) best = v;
            }
            return best;
        }
        case Fn::branch_create: {
            // Not strict: a NULL `at` is the session's branch's head.
            if (!ctx.st) return sql_error("0A000", "no store here");
            LOGOS_TRY(auto nm, eval(*e.args[0], row, ctx));
            if (nm.null) return sql_error("22004", "memoria_branch: the branch's name is NULL");
            std::string at;
            if (e.args.size() > 1) {
                LOGOS_TRY(auto v, eval(*e.args[1], row, ctx));
                if (!v.null) at = std::string(v.s);
            }
            LOGOS_TRY_VOID(ctx.st->create_branch(std::string(nm.s), at));
            return Value::of_int(TypeId::int4, 0);
        }
        case Fn::record_set: {
            // Not strict: a NULL record's fields are NULL (PostgreSQL's).
            LOGOS_TRY(auto r, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto i, eval(*e.args[1], row, ctx));
            LOGOS_TRY(auto v, eval(*e.args[2], row, ctx));
            std::vector<Value> fs;
            if (r.null) {
                for (const auto& f: record_shape_fields(e.type.mod)) fs.push_back(Value::null_of(f.type.id));
            }
            else {
                fs = record_fields(r.s);
            }
            fs.at(size_t(i.i)) = v;
            return Value::of_text(TypeId::record, ctx.pool.keep(make_record(fs)));
        }
        case Fn::domain_check: {
            if (e.index) {
                // H-R3: an array of the domain: each element its value.
                LOGOS_TRY(auto a, eval(*e.args[0], row, ctx));
                if (!a.null) {
                    auto av = ArrayView::of(a.s);
                    if (av) {
                        for (Value x: *av) {
                            if (x.null) {
                                if (e.flag) return about(sql_error("23502", std::format("domain {} does not allow null values", e.name)), domain_object(e.name));
                                continue;
                            }
                            const Value one[1] = {x};
                            for (size_t i = 1; i < e.args.size(); i++) {
                                LOGOS_TRY(auto ok, eval(*e.args[i], RowRef(one), ctx));
                                if (!ok.null && !ok.b) {
                                    return about(sql_error("23514", std::format("value for domain {} violates check constraint \"{}\"", e.name,
                                                                                e.items[i - 1]->val.s)),
                                                 domain_object(e.name, e.items[i - 1]->val.s));
                                }
                            }
                        }
                    }
                }
                return e.index == 2 ? Value::of_bool(true) : a;
            }
            // Not strict: NULL is the domain's NOT NULL's.
            LOGOS_TRY(auto v, eval(*e.args[0], row, ctx));
            if (v.null) {
                if (e.flag) return about(sql_error("23502", std::format("domain {} does not allow null values", e.name)), domain_object(e.name));
                return v;
            }
            const Value one[1] = {v};
            for (size_t i = 1; i < e.args.size(); i++) {
                LOGOS_TRY(auto ok, eval(*e.args[i], RowRef(one), ctx));
                if (!ok.null && !ok.b) {
                    return about(sql_error("23514", std::format("value for domain {} violates check constraint \"{}\"", e.name,
                                                                e.items[i - 1]->val.s)),
                                 domain_object(e.name, e.items[i - 1]->val.s));
                }
            }
            return v;
        }
        case Fn::range_ctor: {
            // G14: not strict: a NULL bound is infinite (range_constructor2/3).
            LOGOS_TRY(auto lo, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto hi, eval(*e.args[1], row, ctx));
            std::pair<bool, bool> inc{true, false};
            if (e.args.size() > 2) {
                LOGOS_TRY(auto f, eval(*e.args[2], row, ctx));
                if (f.null) return sql_error("22004", "range constructor flags argument must not be null");
                LOGOS_TRY(inc, range_flags(f.s));
            }
            const auto& d = range_desc(e.type.mod);
            RangeCollScope coll_scope(d.subtype.coll);   // G15
            Range r;
            r.lo = RangeBound{lo, lo.null, inc.first};
            r.hi = RangeBound{hi, hi.null, inc.second};
            LOGOS_TRY(auto bytes, make_range(d.subtype.id, d.discrete, r));
            return Value::of_text(TypeId::range, ctx.pool.keep(std::move(bytes)));
        }
        case Fn::multirange_ctor: {
            // G14: multirange(VARIADIC ranges): no NULL member.
            std::vector<std::string> rs;
            for (const auto& a: e.args) {
                LOGOS_TRY(auto v, eval(*a, row, ctx));
                if (v.null) return sql_error("22004", "multirange values cannot contain null members");
                rs.emplace_back(v.s);
            }
            const auto& d = range_desc(e.type.mod);
            return Value::of_text(TypeId::multirange, ctx.pool.keep(make_multirange(d.subtype.id, d.discrete, rs)));
        }
        case Fn::enum_range: {
            // Not strict: a NULL bound is open (enum_range_bounds).
            LOGOS_TRY(auto lo, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto hi, eval(*e.args[1], row, ctx));
            const auto& d = enum_desc(e.args[0]->type.mod);
            ArrayBuilder ab(TypeId::enum_);
            for (const auto& l: d.labels) {
                if (!lo.null && l.key < enum_key(lo.s)) continue;
                if (!hi.null && l.key > enum_key(hi.s)) continue;
                ab.push(Value::of_text(TypeId::enum_, l.value));
            }
            return std::move(ab).value(ctx.pool);
        }
        case Fn::notify: {
            // Not strict, PostgreSQL's: a NULL channel is an empty one, a NULL payload empty.
            if (!ctx.session) return sql_error("0A000", "no session here");
            LOGOS_TRY(auto ch, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto pl, eval(*e.args[1], row, ctx));
            LOGOS_TRY_VOID(ctx.session->notify(ch.null ? std::string_view{} : std::string_view(ch.s),
                                               pl.null ? std::string_view{} : std::string_view(pl.s)));
            return Value::of_text(TypeId::text, "");
        }
        case Fn::valid_or_false: {
            auto r = eval(*e.args[0], row, ctx);
            if (r) return Value::of_bool(true);
            if (sqlstate(r.error()).starts_with("22")) return Value::of_bool(false);
            return Unexpected(std::move(r.error()));
        }
        case Fn::json_fn: {
            // jsonb_set_lax, json(b)_build_object, _array and SQL/JSON's constructors
            // (their flags after a NULL value) are not strict.
            const auto jf = JsonFn(e.args[0]->val.i);
            if (jf != JsonFn::set_lax && jf != JsonFn::build_object && jf != JsonFn::build_array && jf != JsonFn::sql_object
                && jf != JsonFn::sql_array && jf != JsonFn::parse && jf != JsonFn::is_json && jf != JsonFn::populate_record) {
                break;
            }
            std::vector<Value> xs(e.args.size() - 1);
            for (size_t i = 0; i < xs.size(); i++) {
                LOGOS_TRY(xs[i], eval(*e.args[i + 1], row, ctx));
            }
            return json_call(jf, xs, e.type, ctx.pool, JsonEnv{&ctx.zone(), ctx.notices});
        }
        case Fn::regexp_match: case Fn::regexp_replace: case Fn::regexp_split: case Fn::regexp_split_table: case Fn::regexp_like:
        case Fn::regexp_count: case Fn::regexp_instr: case Fn::regexp_substr:
        case Fn::regex_substring: case Fn::similar_to_escape: case Fn::similar_escape: {
            // Strict, up to 7 arguments (regexp_instr's): pg_regex.cpp's (R2).
            Value xs[7];
            const size_t n = std::min<size_t>(e.args.size(), 7);
            bool null = false;
            for (size_t i = 0; i < n; i++) {
                LOGOS_TRY(xs[i], eval(*e.args[i], row, ctx));
                null |= xs[i].null;
            }
            // similar_escape: a NULL escape is the default one.
            if (e.fn == Fn::similar_escape && !xs[0].null && xs[1].null) {
                return pgre::call(Fn::similar_to_escape, std::span<const Value>(xs, 1), ctx);
            }
            if (null) return Value::null_of(e.type.id);
            pgre::CollationScope coll_scope(e.coll);   // G15
            return pgre::call(e.fn, std::span<const Value>(xs, n), ctx);
        }
        case Fn::trgm_similarity: case Fn::trgm_word_similarity: case Fn::trgm_strict_word_similarity:
        case Fn::trgm_similarity_dist: case Fn::trgm_similarity_op: case Fn::trgm_word_similarity_op:
        case Fn::trgm_word_similarity_commutator_op: case Fn::trgm_word_similarity_dist_op:
        case Fn::trgm_word_similarity_dist_commutator_op: case Fn::trgm_strict_word_similarity_op:
        case Fn::trgm_strict_word_similarity_commutator_op: case Fn::trgm_strict_word_similarity_dist_op:
        case Fn::trgm_strict_word_similarity_dist_commutator_op: case Fn::trgm_show_limit: case Fn::trgm_set_limit:
        case Fn::trgm_show: {
            // R1: pg_trgm's (pg_trgm.cpp), strict.
            Value xs[2];
            const size_t n = std::min<size_t>(e.args.size(), 2);
            for (size_t i = 0; i < n; i++) {
                LOGOS_TRY(xs[i], eval(*e.args[i], row, ctx));
                if (xs[i].null) return Value::null_of(e.type.id);
            }
            return trgm::call(e.fn, std::span<const Value>(xs, n), ctx);
        }
        case Fn::array_set:
        case Fn::array_set_slice: {
            // G12: SET a[i][j] = v, a[lo:hi] = array (assign_array's).
            LOGOS_TRY(auto base, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto v, eval(*e.args[1], row, ctx));
            const bool slice = e.fn == Fn::array_set_slice;
            int64_t lo[MaxArrayDims], hi[MaxArrayDims];
            const size_t k = std::min((e.args.size() - 2) / (slice ? 2 : 1), size_t(MaxArrayDims));
            for (size_t i = 0; i < k; i++) {
                for (int w = 0; w < (slice ? 2 : 1); w++) {
                    LOGOS_TRY(auto x, eval(*e.args[2 + i * (slice ? 2 : 1) + size_t(w)], row, ctx));
                    if (x.null) return sql_error("22004", "array subscript in assignment must not be null");
                    (w ? hi : lo)[i] = x.i;
                }
            }
            LOGOS_TRY(auto r, assign_array(base, e.type.elem, slice, std::span<const int64_t>(lo, k), std::span<const int64_t>(hi, slice ? k : 0), v));
            if (!r) return base;
            return Value::of_text(TypeId::array, ctx.pool.keep(std::move(*r)));
        }
        case Fn::subscript:
        case Fn::array_slice: {
            // G12: a[i][j]... (one index a dimension), a[lo:hi][...] (pairs): a
            // NULL anywhere NULL (array_get_element's, array_get_slice's).
            LOGOS_TRY(auto x, eval(*e.args[0], row, ctx));
            int64_t idx[2 * MaxArrayDims];
            const size_t k = std::min(e.args.size() - 1, size_t(2 * MaxArrayDims));
            bool null = x.null;
            for (size_t i = 0; i < k; i++) {
                LOGOS_TRY(auto v, eval(*e.args[i + 1], row, ctx));
                null |= v.null;
                idx[i] = v.i;
            }
            if (null) return Value::null_of(e.type.id);
            auto arr = ArrayView::of(x.s);
            if (e.fn == Fn::subscript) {
                auto v = array_element(*arr, std::span<const int64_t>(idx, k));
                return v ? *v : Value::null_of(e.type.id);
            }
            int64_t lo[MaxArrayDims], hi[MaxArrayDims];
            for (size_t i = 0; i < k / 2; i++) lo[i] = idx[2 * i], hi[i] = idx[2 * i + 1];
            return Value::of_text(TypeId::array, ctx.pool.keep(array_slice(*arr, std::span<const int64_t>(lo, k / 2),
                                                                             std::span<const int64_t>(hi, k / 2))));
        }
        case Fn::make_interval: {
            // H-R6: PostgreSQL's make_interval: any overflow, an infinite or
            // NaN secs, a result equal to an infinity: 22008.
            auto range = [] { return sql_error("22008", "interval out of range"); };
            // Seven arguments, past the strict path's six.
            Value av[7];
            bool null = false;
            for (size_t i = 0; i < 7; i++) {   // all first, as the strict path's
                LOGOS_TRY(av[i], eval(*e.args[i], row, ctx));
                null = null || av[i].null;
            }
            if (null) return Value::null_of(TypeId::interval);
            const Value& a = av[0];
            const Value& b = av[1];
            const double secs = av[6].f;
            if (std::isinf(secs) || std::isnan(secs)) return range();
            const int64_t months = int64_t(int32_t(a.i)) * 12 + b.i, days = av[2].i * 7 + av[3].i;
            if (months < INT32_MIN || months > INT32_MAX || days < INT32_MIN || days > INT32_MAX) return range();
            const double us = std::rint(secs * double(USECS_PER_SEC));
            if (!(us >= -9223372036854775808.0 && us < 9223372036854775808.0)) return range();
            const __int128 t = __int128(av[4].i) * USECS_PER_HOUR + __int128(av[5].i) * USECS_PER_MINUTE + int64_t(us);
            if (t < INT64_MIN || t > INT64_MAX) return range();
            const Interval r{int64_t(t), int32_t(days), int32_t(months)};
            if (!iv_finite(r)) return range();
            return Value::of_interval(r);
        }
        default: break;
    }

    // Strict functions: NULL in, NULL out, every argument evaluated first, as
    // PostgreSQL's (Q-R12: `x + y*2` with x NULL hid y*2's overflow).
    Value av[6];
    const size_t n = e.args.size();
    bool any_null = false;
    for (size_t i = 0; i < n && i < 6; i++) {
        LOGOS_TRY(av[i], eval(*e.args[i], row, ctx));
        if (av[i].null && !(e.fn == Fn::nullif && i == 1)) any_null = true;
    }
    if (any_null && e.fn == Fn::set_config) {
        // Not strict, PostgreSQL's: no name 22004; no value the default's
        // (RESET); is_local NULL false (Q-R27: NULL).
        if (av[0].null) return sql_error("22004", "SET requires parameter name");
        if (!ctx.session) return sql_error("0A000", "no session here");
        const bool local = n > 2 && !av[2].null && av[2].b;
        std::optional<std::string_view> v;
        if (!av[1].null) v = av[1].s;
        ctx.trgm_limits_read = false;   // R2: pg_trgm's thresholds read again
        LOGOS_TRY(auto r, ctx.session->set_config(av[0].s, v, local));
        return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
    }
    if (any_null) return Value::null_of(e.type.id);
    const Value& a = av[0];
    const Value& b = av[1];
    const TypeId t = e.type.id;

    switch (e.fn) {
        case Fn::ts_fn: return tsearch::call(int(a.i), std::span<const Value>(av + 1, n - 1), ctx);
        case Fn::bit_fn: return varbit::call(varbit::Op(a.i), std::span<const Value>(av + 1, n - 1), ctx);
        case Fn::json_fn:
            return json_call(JsonFn(a.i), std::span<const Value>(av + 1, n - 1), e.type, ctx.pool, JsonEnv{&ctx.zone(), ctx.notices});
        case Fn::range_fn: {
            // G15: the range type's collation (its subtype's COLLATE).
            uint16_t rc = 0;
            for (size_t i = 1; i < e.args.size() && !rc; i++) {
                const auto& at = e.args[i]->type;
                if (at.id == TypeId::range || at.id == TypeId::multirange) rc = range_desc(at.mod).subtype.coll;
            }
            if (!rc && (e.type.id == TypeId::range || e.type.id == TypeId::multirange)) rc = range_desc(e.type.mod).subtype.coll;
            RangeCollScope coll_scope(rc);
            return range_call(RangeFn(a.i), std::span<const Value>(av + 1, n - 1), e.type, ctx.pool);
        }
        case Fn::array_contains:
        case Fn::array_overlap: {
            // @>: each element of b is in a; &&: one is. NULLs match nothing.
            auto x = ArrayView::of(a.s), y = ArrayView::of(b.s);
            auto in_x = [&](const Value& v) {
                if (v.null) return false;
                for (Value w: *x) {
                    if (!w.null && compare(v, w) == 0) return true;
                }
                return false;
            };
            if (e.fn == Fn::array_overlap) {
                for (Value v: *y) {
                    if (in_x(v)) return Value::of_bool(true);
                }
                return Value::of_bool(false);
            }
            for (Value v: *y) {
                if (!in_x(v)) return Value::of_bool(false);
            }
            return Value::of_bool(true);
        }
        case Fn::array_length:
        case Fn::array_lower:
        case Fn::array_upper: {
            const ArrayShape sh = ArrayView::of(a.s)->shape();
            if (b.i < 1 || b.i > sh.ndim) return Value::null_of(TypeId::int4);
            const int d = int(b.i - 1);
            const int64_t r = e.fn == Fn::array_lower ? sh.lbs[d] : e.fn == Fn::array_length ? int64_t(sh.dims[d])
                                                                   : int64_t(sh.lbs[d]) + sh.dims[d] - 1;
            return Value::of_int(TypeId::int4, r);
        }
        case Fn::cardinality: return Value::of_int(TypeId::int4, int64_t(ArrayView::of(a.s)->size()));
        case Fn::array_ndims: {
            const int nd = ArrayView::of(a.s)->ndim();
            if (nd == 0) return Value::null_of(TypeId::int4);
            return Value::of_int(TypeId::int4, nd);
        }
        case Fn::array_dims: {
            const ArrayShape sh = ArrayView::of(a.s)->shape();
            if (sh.ndim == 0) return Value::null_of(TypeId::text);
            return Value::of_text(TypeId::text, ctx.pool.keep(array_dims_text(sh)));
        }
        case Fn::trim_array: {
            // The first dimension's last n removed (array_get_slice's).
            auto arr = ArrayView::of(a.s);
            const ArrayShape sh = arr->shape();
            const int64_t len = sh.ndim ? sh.dims[0] : 0;
            if (b.i < 0 || b.i > len) {
                return sql_error("2202E", std::format("number of elements to trim must be between 0 and {}", len));
            }
            if (sh.ndim == 0) return a;
            const int64_t lo = sh.lbs[0], hi = sh.lbs[0] + len - 1 - b.i;
            return Value::of_text(TypeId::array, ctx.pool.keep(array_slice(*arr, std::span<const int64_t>(&lo, 1), std::span<const int64_t>(&hi, 1))));
        }
        case Fn::array_sort: {
            auto arr = ArrayView::of(a.s);
            const ArrayShape sh = arr->shape();
            if (sh.ndim == 0 || sh.dims[0] < 2) return a;
            const bool desc = e.args.size() > 1 && b.b;
            const bool nulls_first = e.args.size() > 2 ? av[2].b : desc;
            const auto order = array_sort_order(*arr, desc, nulls_first, e.coll);
            return Value::of_text(TypeId::array, ctx.pool.keep(array_items_in(*arr, order, true)));
        }
        case Fn::array_shuffle:
        case Fn::array_sample: {
            // The first dimension's items, n of them, in a random order (array_shuffle_n's).
            auto arr = ArrayView::of(a.s);
            const ArrayShape sh = arr->shape();
            const int64_t items = sh.ndim ? sh.dims[0] : 0;
            int64_t n = items;
            if (e.fn == Fn::array_sample) {
                if (b.i < 0 || b.i > items) return sql_error("22023", std::format("sample size must be between 0 and {}", items));
                n = b.i;
            }
            if (items == 0 || n == 0) return Value::of_text(TypeId::array, ctx.pool.keep(ArrayBuilder(arr->elem()).finish()));
            std::vector<uint32_t> order(static_cast<size_t>(items));
            for (uint32_t i = 0; i < order.size(); i++) order[i] = i;
            for (int64_t i = 0; i < n; i++) {
                const int64_t j = i + int64_t(random_unit() * double(items - i));
                std::swap(order[size_t(i)], order[size_t(std::min(j, items - 1))]);
            }
            order.resize(size_t(n));
            return Value::of_text(TypeId::array, ctx.pool.keep(array_items_in(*arr, order, e.fn == Fn::array_shuffle)));
        }
        case Fn::width_bucket_array: {
            // The count of thresholds at or below the operand (width_bucket_array's search).
            auto arr = ArrayView::of(b.s);
            if (arr->ndim() > 1) return sql_error("2202E", "thresholds must be one-dimensional array");
            std::vector<Value> ts;
            for (Value t: *arr) {
                if (t.null) return sql_error("22004", "thresholds array must not contain NULLs");
                ts.push_back(t);
            }
            size_t left = 0, right = ts.size();
            while (left < right) {
                const size_t mid = (left + right) / 2;
                if (compare(a, ts[mid]) < 0) right = mid;
                else left = mid + 1;
            }
            return Value::of_int(TypeId::int4, int64_t(left));
        }
        case Fn::array_reverse: {
            // The first dimension's order reversed, the shape kept.
            auto arr = ArrayView::of(a.s);
            const ArrayShape sh = arr->shape();
            if (sh.ndim == 0) return a;
            const size_t stride = arr->size() / sh.dims[0];
            std::vector<Value> vs;
            vs.reserve(arr->size());
            for (Value v: *arr) vs.push_back(v);
            ArrayBuilder r(arr->elem());
            for (size_t k = sh.dims[0]; k-- > 0;) {
                for (size_t j = 0; j < stride; j++) r.push(vs[k * stride + j]);
            }
            r.set_shape(sh);
            return std::move(r).value(ctx.pool);
        }
        case Fn::has_privilege: {
            // G7b: has_*_privilege (what, user, object, [column,] privileges).
            if (!ctx.session) return sql_error("0A000", "no session here");
            Session::PrivAsk q;
            q.what = char(a.i);
            if (b.type == TypeId::oid || is_integer(b.type) || is_reg(b.type)) q.user_oid = uint32_t(is_reg(b.type) ? reg_oid(b.s) : b.i);
            else if (!b.s.empty()) q.user = std::string(b.s);
            const Value& o = av[2];
            const TypeId rel_t = q.what == 'T' ? TypeId::regtype : q.what == 'n' ? TypeId::regnamespace : TypeId::regclass;
            if (o.type == TypeId::oid || is_integer(o.type) || is_reg(o.type)) {
                q.oid = uint32_t(is_reg(o.type) ? reg_oid(o.s) : o.i);
            }
            else if (q.what == 't' || q.what == 'c' || q.what == 'a' || q.what == 's' || q.what == 'T') {
                LOGOS_TRY(auto r, reg_in(o, rel_t, ctx));
                q.oid = reg_oid(r.s);
            }
            else {
                q.name = std::string(o.s);
            }
            size_t pi = 3;
            if (q.what == 'c') {
                const Value& c = av[3];
                if (is_integer(c.type)) q.attnum = int32_t(c.i);
                else q.column = std::string(c.s);
                pi = 4;
            }
            q.privs = std::string(av[pi].s);
            LOGOS_TRY(auto r, ctx.session->has_privilege(q));
            return r ? Value::of_bool(*r) : Value::null_of(TypeId::boolean);
        }
        case Fn::acl_default_fn: {
            // acldefault(kind, owner): the owner's defaults, the owner by its OID.
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            const char k = a.s.empty() ? ' ' : a.s[0];
            static constexpr std::string_view kinds = "csfTlnd";
            if (kinds.find(k) == std::string_view::npos && k != 'r' && k != 'S' && k != 'F' && k != 'L' && k != 'p') {
                return sql_error("XX000", std::format("unrecognized object type abbreviation: {}", k));
            }
            const char kind = k == 'S' ? 's' : k;
            auto items = acl_default(kind == 'p' ? 'f' : kind, 0);
            std::string owner;
            if (b.i == 10) owner = ctx.session ? ctx.session->login_user() : std::string("memoria");
            else {
                auto r = ctx.st->role_of_oid(uint32_t(b.i));
                owner = r ? r->name : std::to_string(b.i);
            }
            if (b.i == 10 && ctx.st->role(owner)) owner = "postgres";
            ArrayBuilder ab(TypeId::aclitem);
            std::vector<std::string> texts;
            for (const auto& x: items) texts.push_back(aclitem_text(x, [&](uint64_t) { return owner; }));
            for (const auto& x: texts) ab.push(Value::of_text(TypeId::aclitem, x));
            return std::move(ab).value(ctx.pool);
        }
        case Fn::makeaclitem: {
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            auto name = [&](int64_t oid) -> Expected<std::string> {
                if (oid == 0) return std::string();
                if (oid == 10) {
                    std::string l = ctx.session ? ctx.session->login_user() : std::string("memoria");
                    return ctx.st->bootstrap_name(l);
                }
                auto r = ctx.st->role_of_oid(uint32_t(oid));
                if (!r) return sql_error("42704", std::format("role with OID {} does not exist", oid));
                return r->name;
            };
            LOGOS_TRY(auto ge, name(a.i));
            LOGOS_TRY(auto gr, name(b.i));
            uint32_t bits = 0;
            const std::string p = lower_ascii(av[2].s);
            for (size_t at = 0;;) {
                const auto comma = p.find(',', at);
                std::string w = p.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
                while (!w.empty() && w.front() == ' ') w.erase(0, 1);
                while (!w.empty() && w.back() == ' ') w.pop_back();
                const uint32_t x = priv_of_word(w);
                if (!x) return sql_error("22023", std::format("unrecognized privilege type: \"{}\"", w));
                bits |= x;
                if (comma == std::string::npos) break;
                at = comma + 1;
            }
            const AclItem it{a.i ? uint64_t(1) : AclPublic, 2, bits, av[3].b ? bits : 0};
            auto text = aclitem_text(it, [&](uint64_t r) { return r == 1 ? ge : gr; });
            return Value::of_text(TypeId::aclitem, ctx.pool.keep(std::move(text)));
        }
        case Fn::aclcontains: {
            // An item of the array with the grantee and grantor, its privileges among the item's.
            auto av0 = ArrayView::of(a.s);
            if (!av0) return Value::of_bool(false);
            LOGOS_TRY(auto want, split_aclitem(b.s));
            for (const Value x: *av0) {
                if (x.null) continue;
                auto have = split_aclitem(x.s);
                if (!have) continue;
                if (have->grantee == want.grantee && have->grantor == want.grantor && (want.privs & ~have->privs) == 0
                    && (want.grants & ~have->grants) == 0) {
                    return Value::of_bool(true);
                }
            }
            return Value::of_bool(false);
        }
        case Fn::pg_has_role: {
            if (!ctx.session) return sql_error("0A000", "no session here");
            const Value& u = a;
            const Value& r = b;
            const Value& pv = av[2];
            if (u.null || r.null || pv.null) return Value::null_of(TypeId::boolean);
            auto name = [&](const Value& v) -> Expected<std::string> {
                if (v.type != TypeId::oid && v.type != TypeId::int4 && v.type != TypeId::int8) return std::string(v.s);
                if (v.i == 10) return ctx.session->login_user();
                auto ro = ctx.st ? ctx.st->role_of_oid(uint32_t(v.i)) : nullptr;
                if (!ro) return sql_error("42704", std::format("role with OID {} does not exist", v.i));
                return ro->name;
            };
            LOGOS_TRY(auto un, name(u));
            LOGOS_TRY(auto rn, name(r));
            const std::string p = lower_ascii(pv.s);
            // PostgreSQL's: any of the listed privileges ('a': MEMBER WITH ADMIN
            // OPTION, an explicit grant's; pg_database_owner's implicit member
            // has none).
            std::string hows;
            for (size_t at = 0;;) {
                const auto comma = p.find(',', at);
                std::string w = p.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
                while (!w.empty() && w.front() == ' ') w.erase(0, 1);
                while (!w.empty() && w.back() == ' ') w.pop_back();
                bool admin = false;
                if (w.ends_with(" with admin option") || w.ends_with(" with grant option")) {
                    w.resize(w.size() - 18);
                    while (!w.empty() && w.back() == ' ') w.pop_back();
                    admin = true;
                }
                if (w == "member" || w == "usage" || w == "set") hows += admin ? 'a' : w[0] == 'm' ? 'm' : w[0];
                else {
                    // As written (the text's own case, its spaces trimmed).
                    std::string shown(pv.s.substr(at, comma == std::string::npos ? std::string::npos : comma - at));
                    while (!shown.empty() && shown.front() == ' ') shown.erase(0, 1);
                    while (!shown.empty() && shown.back() == ' ') shown.pop_back();
                    return sql_error("22023", std::format("unrecognized privilege type: \"{}\"", shown));
                }
                if (comma == std::string::npos) break;
                at = comma + 1;
            }
            if (un.empty()) {
                LOGOS_TRY(un, ctx.session->show("role"));
                if (un == "none") { LOGOS_TRY(un, ctx.session->show("session_authorization")); }
            }
            for (char how: hows) {
                LOGOS_TRY(bool ok, ctx.session->has_role(un, rn, how));
                if (ok) return Value::of_bool(true);
            }
            return Value::of_bool(false);
        }
        case Fn::session_fact: {
            const auto f = SessionFact(a.i);
            auto setting = [&](std::string_view n) -> Expected<std::string> {
                if (!ctx.session) return sql_error("0A000", "no session here");
                return ctx.session->show(n);
            };
            switch (f) {
                case SessionFact::user: {
                    // G7: SET ROLE's role, else the session user.
                    LOGOS_TRY(auto r, setting("role"));
                    if (r == "none") { LOGOS_TRY(r, setting("session_authorization")); }
                    return Value::of_text(TypeId::name, ctx.pool.keep(std::move(r)));
                }
                case SessionFact::rls_applies: {   // G16
                    if (!ctx.session) return Value::of_bool(false);
                    const int64_t as = av[2].i;
                    LOGOS_TRY(bool on, ctx.session->rls_applies(uint64_t(av[1].i), as < 0 ? std::nullopt : std::optional<uint64_t>(uint64_t(as))));
                    return Value::of_bool(on);
                }
                case SessionFact::rls_active: {
                    if (!ctx.session || !ctx.st) return Value::of_bool(false);
                    const Value& o = av[1];
                    uint32_t oid = 0;
                    if (o.type == TypeId::oid || is_integer(o.type) || is_reg(o.type)) oid = uint32_t(is_reg(o.type) ? reg_oid(o.s) : o.i);
                    else {
                        LOGOS_TRY(auto r, reg_in(o, TypeId::regclass, ctx));
                        oid = reg_oid(r.s);
                    }
                    auto rid = ctx.st->rid_of_pg_oid(oid);
                    if (!rid) return Value::of_bool(false);
                    LOGOS_TRY(bool on, ctx.session->rls_applies(*rid, std::nullopt, true));
                    return Value::of_bool(on);
                }
                case SessionFact::rls_member: {
                    if (!ctx.session) return Value::of_bool(true);
                    const int64_t as = av[1].i;
                    std::vector<uint64_t> roles;
                    for (size_t k = 2; k < e.args.size(); k++) roles.push_back(uint64_t(e.args[k]->val.i));   // constants (rls_member_expr)
                    return Value::of_bool(ctx.session->rls_member(roles, as < 0 ? std::nullopt : std::optional<uint64_t>(uint64_t(as))));
                }
                case SessionFact::session_user: {
                    LOGOS_TRY(auto u, setting("session_authorization"));
                    return Value::of_text(TypeId::name, ctx.pool.keep(std::move(u)));
                }
                case SessionFact::database: {
                    // The file's name without its extension; "memory" in memory.
                    std::string d = ctx.st ? database_name(*ctx.st) : std::string("memory");
                    return Value::of_text(TypeId::name, ctx.pool.keep(std::move(d)));
                }
                case SessionFact::version:
                    return Value::of_text(TypeId::text, "PostgreSQL 17.0 (Memoria SQL)");
                case SessionFact::schema:
                case SessionFact::schemas: {
                    // The search path's schemas that exist, "$user" the user's;
                    // with implicit ones, pg_catalog first unless the path has it.
                    LOGOS_TRY(auto user, setting("role"));
                    if (user == "none") { LOGOS_TRY(user, setting("session_authorization")); }
                    std::vector<std::string> found;
                    const bool implicit = f == SessionFact::schemas && b.b;
                    // The session's temporary schema, once made: "pg_temp" its
                    // name, first of the implicit ones unless the path names it
                    // (PostgreSQL's; Q-R26: left out, "pg_temp" printed).
                    const auto& path = ctx.st->search_path();
                    const auto tmp = ctx.st->temp();
                    const std::string temp_name = tmp ? tmp->name : std::string();
                    if (implicit && !temp_name.empty() && std::ranges::find(path, std::string_view("pg_temp")) == path.end()) {
                        found.push_back(temp_name);
                    }
                    if (implicit && std::ranges::find(path, std::string_view("pg_catalog")) == path.end()) found.push_back("pg_catalog");
                    for (const auto& s: path) {
                        if (s == "pg_temp") {
                            if (!temp_name.empty() && std::ranges::find(found, temp_name) == found.end()) found.push_back(temp_name);
                            continue;
                        }
                        const std::string n = s == "$user" ? user : s;
                        // Once each (Q-R27: a path naming one twice listed it twice).
                        if (ctx.st->schema_oid(n) && std::ranges::find(found, n) == found.end()) found.push_back(n);
                    }
                    if (f == SessionFact::schema) {
                        if (found.empty()) return Value::null_of(TypeId::name);
                        return Value::of_text(TypeId::name, ctx.pool.keep(found[0]));
                    }
                    ArrayBuilder r(TypeId::name);
                    for (const auto& n: found) r.push(Value::of_text(TypeId::name, n));
                    return std::move(r).value(ctx.pool);
                }
            }
            return Value::null_of(t);
        }
        case Fn::current_setting: {
            if (!ctx.session) return sql_error("0A000", "no session here");
            if (n == 2 && b.b) {
                // missing_ok: an unknown name's NULL.
                auto v = ctx.session->show(a.s);
                if (!v) return Value::null_of(TypeId::text);
                return Value::of_text(TypeId::text, ctx.pool.keep(std::move(*v)));
            }
            LOGOS_TRY(auto v, ctx.session->show(a.s));
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(v)));
        }
        case Fn::set_domains: {
            if (!ctx.session) return sql_error("0A000", "no session here");
            LOGOS_TRY(auto v, ctx.session->set_domains(a.s));
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(v)));
        }
        case Fn::backend_thread:
            return Value::of_int(TypeId::int4, ctx.session ? ctx.session->thread() : -1);
        case Fn::branch_delete: {
            if (!ctx.st) return sql_error("0A000", "no store here");
            const std::string name(a.s);
            LOGOS_TRY_VOID(ctx.st->delete_branch(name, ctx.session ? ctx.session->branch_in_use(name) : std::nullopt));
            if (ctx.session) ctx.session->branch_deleted(name);
            return Value::of_int(TypeId::int4, 0);
        }
        case Fn::branch_checkout: {
            if (!ctx.session) return sql_error("0A000", "no session here");
            LOGOS_TRY_VOID(ctx.session->checkout(a.s));
            return Value::of_int(TypeId::int4, 0);
        }
        case Fn::branch_reset: {
            if (!ctx.st) return sql_error("0A000", "no store here");
            const std::string name(a.s);
            LOGOS_TRY_VOID(ctx.st->reset_branch(name, b.s, ctx.session ? ctx.session->branch_in_use(name) : std::nullopt));
            return Value::of_int(TypeId::int4, 0);
        }
        case Fn::current_point: {
            if (!ctx.st) return sql_error("0A000", "no store here");
            // A point is its sequence number (G-R3: as text, '9' > '16').
            auto p = ctx.st->current_point();
            if (!p) return Value::null_of(TypeId::int8);
            return Value::of_int(TypeId::int8, int64_t(std::stoull(*p)));
        }
        case Fn::active_branch:
            if (!ctx.st) return sql_error("0A000", "no store here");
            return Value::of_text(TypeId::text, ctx.pool.keep(ctx.st->branch()));
        case Fn::nextval: case Fn::currval: case Fn::setval: case Fn::seq_last_value: {
            // docs/sql-sequences-design.md, SQ1.
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            auto& st = *ctx.st;
            auto q = st.sequence_of_pg_oid(uint32_t(a.i));
            if (!q) {
                if (const auto* r = relation_ref(st, uint64_t(a.i))) {
                    return sql_error("42809", std::format("\"{}\" is not a sequence", r->name));
                }
                return sql_error("XX000", std::format("could not open relation with OID {}", uint32_t(a.i)));
            }
            const bool changes = e.fn == Fn::nextval || e.fn == Fn::setval;
            if (e.fn != Fn::seq_last_value && st.has_roles() && ctx.session) [[unlikely]] {
                // G7b2: nextval USAGE or UPDATE, currval SELECT or USAGE, setval UPDATE.
                const uint32_t want = e.fn == Fn::nextval ? priv::usage | priv::update
                                    : e.fn == Fn::currval ? priv::select | priv::usage : priv::update;
                LOGOS_TRY_VOID(ctx.session->check_privilege(q->oid, 's', want, "sequence", q->name));
            }
            if (changes && ctx.session && !ctx.read_only) {
                auto ro = ctx.session->show("transaction_read_only");
                ctx.read_only = ro && *ro == "on";
            }
            if (changes && ctx.read_only.value_or(false) && !Storage::is_temp_schema(st.schema_name(q->schema))) {
                {
                    return sql_error("25006", std::format("cannot execute {}() in a read-only transaction",
                                                          e.fn == Fn::nextval ? "nextval" : "setval"));
                }
            }
            switch (e.fn) {
                case Fn::nextval: {
                    LOGOS_TRY(int64_t v, st.nextval(*q));
                    return Value::of_int(TypeId::int8, v);
                }
                case Fn::currval: {
                    auto v = st.currval(q->oid);
                    if (!v) {
                        return sql_error("55000", std::format("currval of sequence \"{}\" is not yet defined in this session", q->name));
                    }
                    return Value::of_int(TypeId::int8, *v);
                }
                case Fn::setval: {
                    const bool called = n > 2 ? av[2].b : true;
                    LOGOS_TRY_VOID(st.setval(*q, b.i, called, true));
                    return Value::of_int(TypeId::int8, b.i);
                }
                default: {
                    LOGOS_TRY(auto v, st.sequence_value(*q));
                    if (!v.called) return Value::null_of(TypeId::int8);
                    return Value::of_int(TypeId::int8, v.last);
                }
            }
        }
        case Fn::serial_sequence: {
            // The sequence the column owns (SQ2): its qualified name; NULL
            // when none. The table's name as regclass input, the column's
            // as written (PostgreSQL's: case kept).
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            auto& st = *ctx.st;
            const auto parts = name_parts(a.s);
            if (parts.empty() || parts.size() > 2) return sql_error("42601", std::format("improper relation name (too many dotted names): {}", a.s));
            const auto key = parts.size() == 2 ? st.resolve(parts[0], parts[1]) : st.resolve({}, parts[0]);
            if (key.empty()) return sql_error("42P01", std::format("relation \"{}\" does not exist", a.s));
            auto t = st.table(key);
            if (!t) return Value::null_of(TypeId::text);
            const int i = t->find(b.s);
            if (i < 0) return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", b.s, t->name));
            const int16_t attnum = attnum_of(*t, size_t(i));
            for (const auto& q: st.contents().sequences) {
                if (q->owner == t->oid && q->owner_col == attnum) {
                    return Value::of_text(TypeId::text, ctx.pool.keep(sql_ident(st.schema_name(q->schema)) + "." + sql_ident(q->name)));
                }
            }
            return Value::null_of(TypeId::text);
        }
        case Fn::lastval: {
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            auto lv = ctx.st->lastval();
            // Its sequence dropped since: none (PostgreSQL's).
            bool there = false;
            if (lv) {
                for (const auto& q: ctx.st->contents().sequences) there |= q->oid == lv->first;
            }
            if (!there) return sql_error("55000", "lastval is not yet defined in this session");
            return Value::of_int(TypeId::int8, lv->second);
        }
        case Fn::sleep: {
            // PostgreSQL's: no positive time (NaN, negative) no wait. The
            // thread's other fibers run meanwhile; a cancel, the statement's
            // timeout end it.
            if (!(a.f > 0)) return Value::of_text(TypeId::text, "");
            const double secs = std::min(a.f, 1e9);
            const auto until = std::chrono::steady_clock::now()
                + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(secs));
            LOGOS_TRY_VOID(wait_polling(ctx, until, [] { return false; }));
            return Value::of_text(TypeId::text, "");
        }
        case Fn::advisory: {
            // G13: advisory locks (docs/sql-pg-gaps-design.md).
            if (!ctx.session) return sql_error("0A000", "advisory locks need a session");
            const int64_t flags = a.i;
            const auto done = [&](bool ok) { return flags & (AdvTry | AdvUnlock) ? Value::of_bool(ok) : Value::of_text(TypeId::text, ""); };
            if (flags & AdvAll) {
                ctx.session->advisory_unlock_all();
                return done(true);
            }
            AdvisoryKey k;
            if (n == 2) k = {uint32_t(uint64_t(b.i) >> 32), uint32_t(uint64_t(b.i)), 1};
            else k = {uint32_t(int32_t(b.i)), uint32_t(int32_t(av[2].i)), 2};
            const bool excl = flags & AdvExcl;
            if (flags & AdvUnlock) {
                const bool ok = ctx.session->advisory_unlock(k, excl);
                if (!ok && ctx.notices) {
                    ctx.notices->push_back(Notice{"WARNING", "01000", std::format("you don't own a lock of type {}", excl ? "ExclusiveLock" : "ShareLock"), {}});
                }
                return done(ok);
            }
            const bool xact = flags & AdvXact;
            if (flags & AdvTry) {
                LOGOS_TRY(bool ok, ctx.session->advisory_take(k, excl, xact, false));
                return done(ok);
            }
            LOGOS_TRY(bool got, ctx.session->advisory_take(k, excl, xact, true));
            if (got) return done(true);
            // Waiting: polled (pg_sleep's wait); lock_timeout; after
            // deadlock_timeout, the waits-for cycle through this wait looked for once.
            using namespace std::chrono;
            const auto [deadlock_after, lock_timeout] = ctx.session->advisory_timeouts();
            const auto start = steady_clock::now();
            const auto until = lock_timeout.count() > 0 ? start + lock_timeout : steady_clock::time_point::max();
            bool checked = false;
            Expected<bool> took = false;
            auto w = wait_polling(ctx, until, [&] {
                took = ctx.session->advisory_take(k, excl, xact, true);
                if (!took || *took) return true;
                if (!checked && steady_clock::now() - start >= deadlock_after) {
                    checked = true;
                    if (auto cycle = ctx.session->advisory_deadlock(k); !cycle.empty()) {
                        took = sql_error_detail_hint("40P01", "deadlock detected", cycle, "See server log for query details.");
                        return true;
                    }
                }
                return false;
            });
            if (!w || !*w || !took || !*took) {
                ctx.session->advisory_unwait(k);
                if (!w) return Unexpected(std::move(w.error()));
                if (!took) return Unexpected(std::move(took.error()));
                return sql_error("55P03", "canceling statement due to lock timeout");
            }
            return done(true);
        }
        case Fn::cancel_backend: case Fn::terminate_backend: {
            if (!ctx.session) return sql_error("0A000", "no session here");
            const bool terminate = e.fn == Fn::terminate_backend;
            const int32_t pid = int32_t(a.i);
            const int64_t timeout = terminate && n > 1 ? b.i : 0;
            if (timeout < 0) return sql_error("22023", "\"timeout\" must not be negative");
            LOGOS_TRY(bool found, ctx.session->signal_backend(pid, terminate));
            if (!found) {
                if (ctx.notices) {
                    ctx.notices->push_back(Notice{"WARNING", "01000", std::format("PID {} is not a PostgreSQL backend process", pid), {}});
                }
                return Value::of_bool(false);
            }
            if (timeout > 0) {
                // Its end awaited: gone from the sessions.
                const auto gone = [&] {
                    for (const auto& s: ctx.session->activity()) {
                        if (s->pid == pid) return false;
                    }
                    return true;
                };
                LOGOS_TRY(bool ended, wait_polling(ctx, std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout), gone));
                if (!ended) {
                    if (ctx.notices) {
                        ctx.notices->push_back(Notice{"WARNING", "01000",
                            std::format("backend with PID {} did not terminate within {} milliseconds", pid, timeout), {}});
                    }
                    return Value::of_bool(false);
                }
            }
            return Value::of_bool(true);
        }
        case Fn::trigger_depth: return Value::of_int(TypeId::int4, ctx.session ? ctx.session->trigger_depth : 0);
        case Fn::backend_pid:
            return Value::of_int(TypeId::int4, ctx.session ? ctx.session->backend_pid() : int32_t(::getpid()));
        case Fn::export_snapshot: {
            if (!ctx.session) return sql_error("0A000", "no session here");
            LOGOS_TRY(auto id, ctx.session->export_snapshot());
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(id)));
        }
        case Fn::reload_conf: {
            if (!ctx.session) return Value::of_bool(true);
            LOGOS_TRY(bool ok, ctx.session->reload_conf());
            return Value::of_bool(ok);
        }
        case Fn::listening_channels: {
            if (!ctx.session) return sql_error("0A000", "no session here");
            ArrayBuilder r(TypeId::text);
            for (const auto& c: ctx.session->listening_channels()) r.push(Value::of_text(TypeId::text, ctx.pool.keep(c)));
            return std::move(r).value(ctx.pool);
        }
        case Fn::set_config: {
            // is_local: the transaction's, as SET LOCAL.
            if (!ctx.session) return sql_error("0A000", "no session here");
            ctx.trgm_limits_read = false;   // R2: pg_trgm's thresholds read again
            LOGOS_TRY(auto v, ctx.session->set_config(a.s, b.s, e.args.size() > 2 && av[2].b));
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(v)));
        }
        case Fn::reg_in: return reg_in(a, t, ctx);
        case Fn::to_reg: {
            // A name of no object is NULL, as an invalid name (PostgreSQL 16+).
            auto r = reg_in(a, t, ctx);
            if (!r) {
                const auto state = sqlstate(r.error());
                // G17: regprocedure's qualified name too long or across databases
                // stays an error (PostgreSQL's DeconstructQualifiedName).
                if (t == TypeId::regprocedure && (state == "0A000" || sql_message(r.error()).starts_with("improper"))) return r;
                if (state != "42501" && (state.starts_with("42") || state.starts_with("3F") || state.starts_with("22"))) return Value::null_of(t);
            }
            return r;
        }
        case Fn::input_is_valid: case Fn::input_error_info: {
            const SqlType ty = e.args[1]->type;
            // A string's modifier as its input takes it (varchar(3)'s length: an error,
            // not the cast's cut).
            auto r = cast(Value::of_text(is_string(ty.id) ? TypeId::text : TypeId::unknown, a.s), ty, ctx.pool, true);
            if (e.fn == Fn::input_is_valid) return Value::of_bool(bool(r));
            const auto text_or_null = [&](std::string s) {
                return s.empty() ? Value::null_of(TypeId::text) : Value::of_text(TypeId::text, ctx.pool.keep(std::move(s)));
            };
            std::vector<Value> fs(4, Value::null_of(TypeId::text));
            if (!r) {
                fs = {text_or_null(sql_message(r.error())), text_or_null(sql_detail(r.error())), text_or_null(sql_hint(r.error())),
                      text_or_null(sqlstate(r.error()))};
            }
            return Value::of_text(TypeId::record, ctx.pool.keep(make_record(fs)));
        }
        case Fn::quote_ident: {
            std::string q = quote_ident_text(a.s);
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(q)));
        }
        case Fn::description_fn: {
            // G10: the comment kept by COMMENT ON.
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            const int64_t which = a.i;
            if (n < 2 || b.null) return Value::null_of(TypeId::text);
            int64_t classoid = 0, subid = 0;
            if (n > 2) {
                const Value& c = av[2];
                if (c.null) return Value::null_of(TypeId::text);
                if (which == 1) subid = c.i;
                else {
                    static constexpr std::pair<std::string_view, int64_t> cats[] = {
                        {"pg_class", 1259}, {"pg_namespace", 2615}, {"pg_proc", 1255}, {"pg_type", 1247},
                        {"pg_constraint", 2606}, {"pg_trigger", 2620}, {"pg_authid", 1260}, {"pg_database", 1262},
                        {"pg_collation", 3456}, {"pg_policy", 3256}, {"pg_ts_dict", 3600}, {"pg_ts_parser", 3601},
                        {"pg_ts_config", 3602}, {"pg_ts_template", 3764}, {"pg_extension", 3079}};
                    classoid = -1;
                    for (const auto& [nm, o]: cats) {
                        if (c.s == nm) classoid = o;
                    }
                    if (classoid < 0) return Value::null_of(TypeId::text);
                }
            }
            if (which == 1) classoid = 1259;
            auto d = description_of(*ctx.st, b.i, classoid, subid, which == 2);
            if (!d) return Value::null_of(TypeId::text);
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(*d)));
        }
        case Fn::pg_get_indexdef: {
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            auto d = index_definition(*ctx.st, uint64_t(a.i), n > 1 ? int(b.i) : 0);
            if (!d) return Value::null_of(TypeId::text);
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(*d)));
        }
        case Fn::get_viewdef: {
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            auto d = view_definition_of(*ctx.st, uint64_t(a.i));
            if (!d) return Value::null_of(TypeId::text);
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(*d)));
        }
        case Fn::encoding_to_char:
            return Value::of_text(TypeId::name, a.i == 6 ? "UTF8" : a.i == 0 ? "SQL_ASCII" : "");
        case Fn::get_userbyid: {
            // PostgreSQL's text for an OID of no role.
            if (a.i == 6171) return Value::of_text(TypeId::name, "pg_database_owner");
            if (a.i != 10) {
                // G7: a role's.
                if (auto r = ctx.st ? ctx.st->role_of_oid(uint32_t(a.i)) : nullptr) return Value::of_text(TypeId::name, ctx.pool.keep(r->name));
                return Value::of_text(TypeId::name, ctx.pool.keep(std::format("unknown (OID={})", uint32_t(a.i))));
            }
            if (!ctx.session) return sql_error("0A000", "no session here");
            // The bootstrap superuser (R1): the starting user, "postgres" when a role has its name.
            std::string u = ctx.session->login_user();
            if (ctx.st) u = ctx.st->bootstrap_name(u);
            return Value::of_text(TypeId::name, ctx.pool.keep(std::move(u)));
        }
        case Fn::table_is_visible: {
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            // Visible: the first schema of the search path with a relation of
            // its name is its own (a key's index has no object a name resolves to).
            const auto* r = relation_ref(*ctx.st, uint64_t(a.i));
            if (!r) return Value::null_of(TypeId::boolean);
            for (uint64_t s: ctx.st->search_schema_oids()) {
                if (relation_ref_by_key(*ctx.st, rel_key(s, r->name))) return Value::of_bool(s == r->schema);
            }
            return Value::of_bool(false);
        }
        case Fn::relation_is_updatable:
        case Fn::column_is_updatable: {   // P1a: PostgreSQL's relation_is_updatable
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            const auto* r = relation_ref(*ctx.st, uint64_t(a.i));
            const bool col = e.fn == Fn::column_is_updatable;
            if (!r) return col ? Value::of_bool(false) : Value::of_int(TypeId::int4, 0);
            const bool triggers = av[col ? 2 : 1].b;
            if (!col) return Value::of_int(TypeId::int4, relation_updatable_events(*ctx.st, rel_key(r->schema, r->name), triggers, nullptr));
            const std::vector<int> cols{int(b.i) - 1};
            const int ev = relation_updatable_events(*ctx.st, rel_key(r->schema, r->name), triggers, &cols);
            return Value::of_bool((ev & (8 | 4)) == (8 | 4));
        }
        case Fn::is_other_temp_schema: {
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            const auto rid = ctx.st->rid_of_pg_oid(uint32_t(a.i));
            return Value::of_bool(rid && ctx.st->other_temp(ctx.st->schema_name(*rid)));
        }
        case Fn::type_is_visible: {
            const bool there = ctx.st ? bool(ctx.st->type_of_pg_oid(uint32_t(a.i))) : bool(type_of_oid(uint32_t(a.i)));
            return there ? Value::of_bool(true) : Value::null_of(TypeId::boolean);
        }
        case Fn::pg_get_triggerdef: {
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            const auto rid = ctx.st->rid_of_pg_oid(uint32_t(a.i));
            if (!rid) return Value::null_of(TypeId::text);
            const bool pretty = n > 1 && !b.null && b.b;
            for (const auto& t: ctx.st->contents().tables) {
                for (const auto& tr: t->triggers) {
                    if (tr.oid == *rid) return Value::of_text(TypeId::text, ctx.pool.keep(trigger_def(*ctx.st, *t, tr, pretty)));
                }
            }
            for (const auto* v: ctx.st->contents().views) {
                for (const auto& tr: v->triggers) {
                    if (tr.oid != *rid) continue;
                    Table t;   // (its name and schema, trigger_def's)
                    t.name = v->name;
                    t.schema = v->schema;
                    t.oid = v->oid;
                    return Value::of_text(TypeId::text, ctx.pool.keep(trigger_def(*ctx.st, t, tr, pretty)));
                }
            }
            return Value::null_of(TypeId::text);
        }
        case Fn::pg_get_constraintdef: {
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            auto d = constraint_definition(*ctx.st, uint64_t(a.i));
            if (!d) return Value::null_of(TypeId::text);
            // pretty (psql's \d): a CHECK's expression without the parentheses
            // around its whole (pg_get_constraintdef's PRETTYFLAG_PAREN).
            if (n > 1 && !b.null && b.b && d->starts_with("CHECK ((") && d->ends_with("))")) {
                const std::string_view x(d->data() + 7, d->size() - 8);   // "(...)"
                int depth = 0;
                bool whole = true;
                for (size_t i = 0; i < x.size() && whole; i++) {
                    const char c = x[i];
                    if (c == '\'' || c == '"') {
                        for (i++; i < x.size() && x[i] != c; i++) {}
                        continue;
                    }
                    if (c == '(') depth++;
                    else if (c == ')' && --depth == 0 && i + 1 < x.size()) whole = false;
                }
                if (whole) *d = "CHECK (" + std::string(x.substr(1, x.size() - 2)) + ")";
            }
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(*d)));
        }
        case Fn::function_args: {
            if (ctx.st) {
                if (auto f = ctx.st->function_of_pg_oid(uint32_t(a.i))) {
                    const bool identity = n > 1 && b.i == 1;
                    return Value::of_text(TypeId::text, ctx.pool.keep(function_args_text(*f, true, !identity, !identity)));
                }
            }
            // The catalog's functions are the types' input functions, of a cstring.
            for (const auto& p: pg_procs()) {
                if (p.oid == uint32_t(a.i)) return Value::of_text(TypeId::text, "cstring");
            }
            return Value::null_of(TypeId::text);
        }
        case Fn::object_visible: {
            const uint32_t oid = uint32_t(a.i);
            bool found = false;
            if (b.i == 0) {
                for (const auto& p: pg_procs()) found |= p.oid == oid;
                if (auto f = found ? nullptr : ctx.st->function_of_pg_oid(oid)) {
                    // FunctionIsVisible: its schema on the path, no function of
                    // its name and inputs in one before.
                    const auto path = ctx.st->function_schema_oids();
                    const auto id = function_identity(*f);
                    bool vis = false;
                    for (uint64_t sc: path) {
                        if (sc == f->schema) {
                            vis = true;
                            break;
                        }
                        if (std::ranges::any_of(ctx.st->functions(sc, f->name), [&](const auto& g) { return function_identity(*g) == id; })) break;
                    }
                    return Value::of_bool(vis);
                }
            }
            else if (b.i == 1) {
                found = oid == 100 || oid == 950 || oid == 951 || oid == 962;
            }
            else {
                // TSConfigIsVisible's and the like: the name finds the object by the path.
                const char k = char(b.i);
                auto o = ctx.st->ts().object(k, oid);
                if (!o) return Value::null_of(TypeId::boolean);
                return Value::of_bool(ctx.st->ts().oid_of(k, {}, o->name) == oid);
            }
            return found ? Value::of_bool(true) : Value::null_of(TypeId::boolean);
        }
        case Fn::size_pretty: {
            // PostgreSQL's pg_size_pretty(bigint): a unit while the size is below
            // its limit, halves rounded away from zero.
            struct Unit { const char* name; int64_t limit; bool round; int bits; };
            static constexpr Unit units[] = {{"bytes", 10 * 1024, false, 0}, {"kB", 20 * 1024 - 1, true, 10},
                                             {"MB", 20 * 1024 - 1, true, 20}, {"GB", 20 * 1024 - 1, true, 30},
                                             {"TB", 20 * 1024 - 1, true, 40}, {"PB", 20 * 1024 - 1, true, 50}};
            int64_t size = a.i;
            const size_t n = std::size(units);
            for (size_t u = 0; u < n; u++) {
                const uint64_t abs_size = size < 0 ? 0 - uint64_t(size) : uint64_t(size);
                if (u + 1 == n || abs_size < uint64_t(units[u].limit)) {
                    if (units[u].round) size = (size + (size < 0 ? -1 : 1)) / 2;
                    return Value::of_text(TypeId::text, ctx.pool.keep(std::format("{} {}", size, units[u].name)));
                }
                const int bits = units[u + 1].bits - units[u].bits - (units[u + 1].round ? 1 : 0) + (units[u].round ? 1 : 0);
                size /= int64_t(1) << bits;
            }
            return Value::null_of(TypeId::text);
        }
        case Fn::functiondef: {
            if (!ctx.st) return Value::null_of(TypeId::text);
            auto f = ctx.st->function_of_pg_oid(uint32_t(a.i));
            if (!f) return Value::null_of(TypeId::text);
            return Value::of_text(TypeId::text, ctx.pool.keep(function_definition(*f, ctx.st->schema_name(f->schema))));
        }
        case Fn::function_sqlbody: {
            if (!ctx.st) return Value::null_of(TypeId::text);
            auto f = ctx.st->function_of_pg_oid(uint32_t(a.i));
            if (!f || (f->body_kind != 'r' && f->body_kind != 'a')) return Value::null_of(TypeId::text);
            return Value::of_text(TypeId::text, ctx.pool.keep(function_sqlbody(*f)));
        }
        case Fn::function_result: {
            if (ctx.st) {
                if (auto f = ctx.st->function_of_pg_oid(uint32_t(a.i))) {
                    if (f->kind == 'p') return Value::null_of(TypeId::text);
                    std::string r;
                    if (f->returns_table) {
                        r = "TABLE(";
                        bool first = true;
                        for (const auto& x: f->args) {
                            if (x.mode != 't') continue;
                            r += std::string(first ? "" : ", ") + sql_ident(x.name) + " " + x.type_name;
                            first = false;
                        }
                        r += ")";
                    }
                    else {
                        std::string tn = f->ret_name;
                        std::erase(tn, '"');
                        if (tn.starts_with("public.")) tn = tn.substr(7);
                        r = (f->setof ? "SETOF " : "") + tn;
                    }
                    return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
                }
            }
            // The catalog's functions are the types' input functions.
            for (const auto& p: pg_procs()) {
                if (p.oid != uint32_t(a.i)) continue;
                if (p.oid == 750) return Value::of_text(TypeId::text, "anyarray");
                for (uint32_t o = 1; o < 5000; o++) {
                    auto t = type_of_oid(o);
                    if (t && t->id != TypeId::array && pg_type_input(*t).oid == p.oid) {
                        return Value::of_text(TypeId::text, ctx.pool.keep(type_name(*t)));
                    }
                }
            }
            return Value::null_of(TypeId::text);
        }
        case Fn::bit_and: return Value::of_int(t, a.i & b.i);
        case Fn::bit_or: return Value::of_int(t, a.i | b.i);
        case Fn::bit_xor: return Value::of_int(t, a.i ^ b.i);
        case Fn::bit_not: return Value::of_int(t, ~a.i);
        case Fn::bit_shl:
        case Fn::bit_shr: {
            // PostgreSQL's: C's shift in the type's width (the count taken
            // modulo the width, as the machine does); >> keeps the sign.
            // int2's operand is promoted to C's int: its count modulo 32
            // (Q-R13: modulo 16, 3::int2 << -7 was 1536, PostgreSQL's 0).
            const int w = t == TypeId::int2 ? 16 : t == TypeId::int4 ? 32 : 64;
            const int k = int(b.i & (w == 64 ? 63 : 31));
            if (e.fn == Fn::bit_shr) {
                const int64_t r = a.i >> k;
                return Value::of_int(t, w == 16 ? int16_t(r) : r);
            }
            const uint64_t r = uint64_t(a.i) << k;
            if (w == 16) return Value::of_int(t, int16_t(uint16_t(r)));
            if (w == 32) return Value::of_int(t, int32_t(uint32_t(r)));
            return Value::of_int(t, int64_t(r));
        }
        case Fn::eq: case Fn::ne: case Fn::lt: case Fn::le: case Fn::gt: case Fn::ge: {
            int c;
            if (e.coll == 0) [[likely]] {
                c = compare(a, b);
            }
            else {
                // G15: under the comparison's collation.
                LOGOS_TRY_VOID(collation_known(e.coll, a, "string comparison"));
                c = compare(a, b, e.coll);
            }
            switch (e.fn) {
                case Fn::eq: return Value::of_bool(c == 0);
                case Fn::ne: return Value::of_bool(c != 0);
                case Fn::lt: return Value::of_bool(c < 0);
                case Fn::le: return Value::of_bool(c <= 0);
                case Fn::gt: return Value::of_bool(c > 0);
                default: return Value::of_bool(c >= 0);
            }
        }
        case Fn::add: case Fn::sub: case Fn::mul: case Fn::div: case Fn::mod: case Fn::pow:
            return arith(e.fn, t, a, b, ctx.pool);
        case Fn::neg:
            if (is_integer(t)) return int_result(t, -__int128(a.i));
            if (is_float(t)) return Value::of_float(t, -a.f);
            return Value::of_numeric(neg(a.n));
        case Fn::abs:
            if (is_integer(t)) return int_result(t, a.i < 0 ? -__int128(a.i) : __int128(a.i));
            if (is_float(t)) return Value::of_float(t, std::fabs(a.f));
            return Value::of_numeric(abs(a.n));
        case Fn::sign:
            if (t == TypeId::numeric) return Value::of_numeric(sign_of(a.n));
            return Value::of_float(t, a.f > 0 ? 1.0 : a.f < 0 ? -1.0 : 0.0);
        case Fn::round:
        case Fn::trunc: {
            if (t == TypeId::numeric) {
                const int32_t scale = n > 1 ? int32_t(b.i) : 0;
                LOGOS_TRY(auto r, e.fn == Fn::trunc ? trunc(a.n, scale, ctx.pool) : round(a.n, scale, ctx.pool));
                return Value::of_numeric(r);
            }
            return Value::of_float(t, e.fn == Fn::round ? std::rint(a.f) : std::trunc(a.f));
        }
        case Fn::ceil:
        case Fn::floor: {
            if (t == TypeId::numeric) {
                LOGOS_TRY(auto r, e.fn == Fn::ceil ? ceil(a.n, ctx.pool) : floor(a.n, ctx.pool));
                return Value::of_numeric(r);
            }
            return Value::of_float(t, e.fn == Fn::ceil ? std::ceil(a.f) : std::floor(a.f));
        }
        case Fn::sqrt:
        case Fn::exp:
        case Fn::ln: {
            if (t == TypeId::numeric) {
                LOGOS_TRY(auto n, e.fn == Fn::sqrt ? sqrt_of(a.n, ctx.pool) : e.fn == Fn::exp ? exp_of(a.n, ctx.pool)
                                                                             : ln_of(a.n, ctx.pool));
                return Value::of_numeric(n);
            }
            const double x = a.f;
            if (e.fn == Fn::sqrt && x < 0) return sql_error("2201F", "cannot take square root of a negative number");
            if (e.fn == Fn::ln && x <= 0) {
                return sql_error("2201E", x == 0 ? "cannot take logarithm of zero" : "cannot take logarithm of a negative number");
            }
            const double r = e.fn == Fn::sqrt ? std::sqrt(x) : e.fn == Fn::exp ? std::exp(x) : std::log(x);
            if (e.fn == Fn::exp && std::isfinite(x)) {
                // PostgreSQL's dexp: overflow and underflow are errors (Q-R6).
                if (std::isinf(r)) return sql_error("22003", "value out of range: overflow");
                if (r == 0) return sql_error("22003", "value out of range: underflow");
            }
            return Value::of_float(t, r);
        }
        case Fn::concat:
            if (a.s.size() + b.s.size() > MaxValueBytes) return too_long();
            return Value::of_text(TypeId::text, ctx.pool.keep(std::string(a.s) + std::string(b.s)));
        case Fn::length: {
            const auto s = e.args[0]->type.id == TypeId::bpchar ? rtrim_sp(a.s) : a.s;
            return Value::of_int(TypeId::int4, int64_t(utf8_length(s)));
        }
        case Fn::lower:
        case Fn::upper: {
            if (const uint16_t cc = ctype_collation(e.coll)) {
                // G15: the collation's case mapping (PostgreSQL's str_tolower / str_toupper).
                if (e.coll == CollIndeterminate) {
                    return sql_error_detail_hint("42P22", std::format("could not determine which collation to use for {}() function",
                                                                      e.fn == Fn::lower ? "lower" : "upper"),
                                                 "", "Use the COLLATE clause to set the collation explicitly.");
                }
                return Value::of_text(TypeId::text, ctx.pool.keep(collate_case(cc, a.s, e.fn == Fn::lower ? 'l' : 'u')));
            }
            std::string r(a.s);
            for (auto& c: r) {
                if (e.fn == Fn::lower && c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
                if (e.fn == Fn::upper && c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
            }
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
        }
        case Fn::substr: {
            // PostgreSQL: characters [from, from + len) of a 1-based string.
            const int64_t from = b.i;
            int64_t end = std::numeric_limits<int64_t>::max();
            if (n > 2) {
                if (av[2].i < 0) return sql_error("22011", "negative substring length not allowed");
                end = from + av[2].i;
            }
            const int64_t s0 = std::max<int64_t>(from, 1);
            if (end <= s0) return Value::of_text(TypeId::text, std::string_view{});
            const size_t p0 = utf8_offset(a.s, s0 - 1);
            const size_t p1 = end == std::numeric_limits<int64_t>::max() ? a.s.size() : utf8_offset(a.s, end - 1);
            return Value::of_text(TypeId::text, a.s.substr(p0, p1 - p0));
        }
        case Fn::name_byte: {
            // PostgreSQL's name is char[64]: name[i] is its byte i, "\0" past the
            // text (an empty "char"), NULL out of [0, 63].
            if (b.i < 0 || b.i >= 64) return Value::null_of(TypeId::char_);
            const size_t i = size_t(b.i);
            return Value::of_text(TypeId::char_, i < a.s.size() ? a.s.substr(i, 1) : std::string_view{});
        }
        case Fn::bytea_substr: {
            // PostgreSQL: bytes [from, from + len) of 1-based bytes.
            const int64_t from = b.i;
            int64_t end = std::numeric_limits<int64_t>::max();
            if (n > 2) {
                if (av[2].i < 0) return sql_error("22011", "negative substring length not allowed");
                end = from + av[2].i;
            }
            const int64_t s0 = std::max<int64_t>(from, 1);
            const int64_t e0 = std::min<int64_t>(end, int64_t(a.s.size()) + 1);
            if (e0 <= s0) return Value::of_text(TypeId::bytea, std::string_view{});
            return Value::of_text(TypeId::bytea, a.s.substr(size_t(s0 - 1), size_t(e0 - s0)));
        }
        case Fn::replace: {
            const auto from = av[1].s, to = av[2].s;
            if (from.empty()) return a;
            std::string r;
            size_t p = 0;
            const bool nd = collate_nondeterministic(e.coll);   // G15b
            for (;;) {
                const auto [q, len] = nd ? collate_find(e.coll, a.s, from, p, true) : std::pair{a.s.find(from, p), from.size()};
                if (q == std::string_view::npos) break;
                r.append(a.s.substr(p, q - p));
                r.append(to);
                p = q + len;
            }
            r.append(a.s.substr(p));
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
        }
        case Fn::ltrim:
        case Fn::rtrim:
        case Fn::btrim: {
            const std::string_view chars = n > 1 ? b.s : std::string_view(" ");
            return Value::of_text(TypeId::text, trim_chars(a.s, chars, e.fn != Fn::rtrim, e.fn != Fn::ltrim));
        }
        case Fn::split_part: {
            const int64_t k = av[2].i;
            if (k == 0) return sql_error("22023", "field position must not be zero");
            std::vector<std::string_view> parts;
            if (b.s.empty()) {
                parts.push_back(a.s);
            }
            else {
                size_t p = 0;
                const bool nd = collate_nondeterministic(e.coll);   // G15b
                for (;;) {
                    const auto [q, len] = nd ? collate_find(e.coll, a.s, b.s, p, true) : std::pair{a.s.find(b.s, p), b.s.size()};
                    if (q == std::string_view::npos) break;
                    parts.push_back(a.s.substr(p, q - p));
                    p = q + len;
                }
                parts.push_back(a.s.substr(p));
            }
            const int64_t m = int64_t(parts.size());
            const int64_t i = k > 0 ? k - 1 : m + k;
            if (i < 0 || i >= m) return Value::of_text(TypeId::text, std::string_view{});
            return Value::of_text(TypeId::text, parts[size_t(i)]);
        }
        case Fn::left:
        case Fn::right: {
            const int64_t len = int64_t(utf8_length(a.s));
            int64_t k = b.i < 0 ? std::max<int64_t>(0, len + b.i) : std::min<int64_t>(b.i, len);
            if (e.fn == Fn::left) return Value::of_text(TypeId::text, a.s.substr(0, utf8_offset(a.s, k)));
            return Value::of_text(TypeId::text, a.s.substr(utf8_offset(a.s, len - k)));
        }
        case Fn::repeat: {
            if (b.i <= 0) return Value::of_text(TypeId::text, std::string_view{});
            if (a.s.size() * size_t(b.i) > MaxValueBytes) return too_long();
            std::string r;
            r.reserve(a.s.size() * size_t(b.i));
            for (int64_t i = 0; i < b.i; i++) r.append(a.s);
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
        }
        case Fn::sha256: case Fn::sha224: case Fn::sha384: case Fn::sha512: {
            auto bytes = [&](const auto& d) {
                return Value::of_text(TypeId::bytea, ctx.pool.keep(std::string(reinterpret_cast<const char*>(d.data()), d.size())));
            };
            if (e.fn == Fn::sha256) return bytes(Sha256::hash(a.s));
            if (e.fn == Fn::sha224) return bytes(Sha224::hash(a.s));
            if (e.fn == Fn::sha384) return bytes(Sha384::hash(a.s));
            return bytes(Sha512::hash(a.s));
        }
        case Fn::translate: {
            // PostgreSQL's: a character of `from` becomes the one at its place in
            // `to` (its first place when repeated), or goes when `to` is shorter.
            auto chars = [](std::string_view s) {
                std::vector<std::string_view> r;
                for (size_t i = 0; i < s.size();) {
                    size_t j = i + 1;
                    while (j < s.size() && (static_cast<unsigned char>(s[j]) & 0xC0) == 0x80) j++;
                    r.push_back(s.substr(i, j - i));
                    i = j;
                }
                return r;
            };
            const auto from = chars(b.s), to = chars(av[2].s);
            std::string r;
            r.reserve(a.s.size());
            for (auto c: chars(a.s)) {
                const auto it = std::ranges::find(from, c);
                if (it == from.end()) r.append(c);
                else if (size_t k = size_t(it - from.begin()); k < to.size()) r.append(to[k]);
            }
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
        }
        case Fn::reverse: {
            std::string r;
            r.reserve(a.s.size());
            size_t end = a.s.size();
            while (end > 0) {
                size_t start = end - 1;
                while (start > 0 && (static_cast<unsigned char>(a.s[start]) & 0xC0) == 0x80) start--;
                r.append(a.s.substr(start, end - start));
                end = start;
            }
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
        }
        case Fn::initcap: {
            if (const uint16_t cc = ctype_collation(e.coll)) {
                if (e.coll == CollIndeterminate) {
                    return sql_error_detail_hint("42P22", "could not determine which collation to use for initcap() function", "",
                                                 "Use the COLLATE clause to set the collation explicitly.");
                }
                return Value::of_text(TypeId::text, ctx.pool.keep(collate_case(cc, a.s, 't')));
            }
            std::string r(a.s);
            bool word = false;
            for (char& c: r) {
                const bool alnum = std::isalnum(static_cast<unsigned char>(c));
                if (alnum) c = char(word ? std::tolower(static_cast<unsigned char>(c)) : std::toupper(static_cast<unsigned char>(c)));
                word = alnum;
            }
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
        }
        case Fn::normalize_fn: {
            std::string form;
            for (char ch: b.s) form += char(std::tolower(uint8_t(ch)));
            auto r = unicode_normalize(a.s, form);
            if (!r) return Unexpected(std::move(r.error()));
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(*r)));
        }
        case Fn::convert_enc: {
            // G15: UTF8 (its spellings) is the engine's encoding; another is not converted to.
            std::string enc;
            for (char ch: b.s) {
                if (ch != '-' && ch != '_') enc += char(std::toupper(uint8_t(ch)));
            }
            const bool to = av[2].b;
            if (enc != "UTF8" && enc != "UNICODE") {
                static constexpr std::string_view known[] = {"SQLASCII", "LATIN1", "LATIN2", "LATIN9", "WIN1251", "WIN1252", "KOI8R", "EUCJP", "SJIS", "GBK", "BIG5"};
                if (std::ranges::find(known, enc) == std::end(known)) {
                    return sql_error("22023", std::format("invalid {} encoding name \"{}\"", to ? "destination" : "source", b.s));
                }
                return sql_error("0A000", std::format("conversion to or from encoding \"{}\" is not supported", b.s));
            }
            if (to) return Value::of_text(TypeId::bytea, a.s);
            for (size_t i = 0; i < a.s.size();) {
                const auto c = uint8_t(a.s[i]);
                const size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
                bool ok = n && c != 0 && i + n <= a.s.size() && !(c == 0xC0 || c == 0xC1 || c > 0xF4);
                for (size_t k = 1; ok && k < n; k++) ok = (uint8_t(a.s[i + k]) & 0xC0) == 0x80;
                if (!ok) {
                    std::string bytes;
                    for (size_t k = i; k < a.s.size() && k < i + std::max<size_t>(n, 1); k++) bytes += std::format("{}0x{:02x}", k > i ? " " : "", uint8_t(a.s[k]));
                    return sql_error("22021", std::format("invalid byte sequence for encoding \"UTF8\": {}", bytes));
                }
                i += n;
            }
            return Value::of_text(TypeId::text, a.s);
        }
        case Fn::casefold: {
            // G15: PostgreSQL 18's casefold, by the collation's case mapping.
            if (e.coll == CollIndeterminate) {
                return sql_error_detail_hint("42P22", "could not determine which collation to use for casefold() function", "",
                                             "Use the COLLATE clause to set the collation explicitly.");
            }
            return Value::of_text(TypeId::text, ctx.pool.keep(collate_case(ctype_collation(e.coll), a.s, 'f')));
        }
        case Fn::md5: return Value::of_text(TypeId::text, ctx.pool.keep(md5_hex(a.s)));
        case Fn::hashtext: return Value::of_int(TypeId::int4, int32_t(pg_hash_bytes(a.s)));
        case Fn::hashtextextended: return Value::of_int(TypeId::int8, int64_t(pg_hash_bytes_extended(a.s, uint64_t(b.i))));
        // ---- R5: dates, times, intervals, bytes
        case Fn::now_fn:
        case Fn::stmt_now: {
            int64_t x = now_of(ctx);
            if (e.fn == Fn::stmt_now) x = ctx.stmt_now;
            if (t == TypeId::date) return Value::of_int(t, x >= 0 ? x / USECS_PER_DAY : -((-x + USECS_PER_DAY - 1) / USECS_PER_DAY));
            if (t == TypeId::time) return Value::of_int(t, ((x % USECS_PER_DAY) + USECS_PER_DAY) % USECS_PER_DAY);   // LOCALTIME
            return Value::of_int(t, x);
        }
        case Fn::date_pli:
        case Fn::date_mii: {
            if (!date_finite(a.i)) return Value::of_int(TypeId::date, a.i);
            const int64_t d = e.fn == Fn::date_pli ? a.i + b.i : a.i - b.i;
            if (d < -2451545 || d >= 2147483494LL - 2451545) return sql_error("22008", "date out of range");
            return Value::of_int(TypeId::date, d);
        }
        case Fn::date_mi:
            if (!date_finite(a.i) || !date_finite(b.i)) return sql_error("22008", "cannot subtract infinite dates");
            return Value::of_int(TypeId::int4, a.i - b.i);
        case Fn::ts_pl_iv: {
            LOGOS_TRY(auto x, timestamp_plus(a.i, b.iv));
            return Value::of_int(t, x);
        }
        case Fn::ts_mi_iv: {
            LOGOS_TRY(auto nb, interval_neg(b.iv));
            LOGOS_TRY(auto x, timestamp_plus(a.i, nb));
            return Value::of_int(t, x);
        }
        case Fn::ts_mi: {
            LOGOS_TRY(auto x, timestamp_minus(a.i, b.i));
            return Value::of_interval(x);
        }
        case Fn::date_pl_time:
            if (!date_finite(a.i)) return Value::of_int(TypeId::timestamp, a.i == DATE_NOEND ? TS_NOEND : TS_NOBEGIN);
            if (!ts_valid(a.i * USECS_PER_DAY + b.i)) return sql_error("22008", "timestamp out of range");   // Q-R35
            return Value::of_int(TypeId::timestamp, a.i * USECS_PER_DAY + b.i);
        case Fn::time_pl_iv:
            if (!iv_finite(b.iv)) return sql_error("22008", "cannot add infinite interval to time");
            return Value::of_int(TypeId::time, time_plus(a.i, b.iv));
        case Fn::time_mi_iv:
            if (!iv_finite(b.iv)) return sql_error("22008", "cannot subtract infinite interval from time");
            return Value::of_int(TypeId::time, time_plus(a.i, Interval{-b.iv.us, 0, 0}));
        case Fn::isfinite_fn:
            switch (a.type) {
                case TypeId::date: return Value::of_bool(date_finite(a.i));
                case TypeId::interval: return Value::of_bool(iv_finite(a.iv));
                default: return Value::of_bool(ts_finite(a.i));
            }
        case Fn::time_mi: return Value::of_interval(Interval{a.i - b.i, 0, 0});
        case Fn::iv_pl: {
            LOGOS_TRY(auto x, interval_plus(a.iv, b.iv));
            return Value::of_interval(x);
        }
        case Fn::iv_mi: {
            LOGOS_TRY(auto nb, interval_neg(b.iv));
            LOGOS_TRY(auto x, interval_plus(a.iv, nb));
            return Value::of_interval(x);
        }
        case Fn::iv_neg: {
            LOGOS_TRY(auto x, interval_neg(a.iv));
            return Value::of_interval(x);
        }
        case Fn::iv_mul: {
            LOGOS_TRY(auto x, interval_mul(a.iv, b.f));
            return Value::of_interval(x);
        }
        case Fn::iv_div: {
            LOGOS_TRY(auto x, interval_div(a.iv, b.f));
            return Value::of_interval(x);
        }
        case Fn::extract:
        case Fn::date_part: {
            char kind = 'i';
            switch (b.type) {
                case TypeId::date: kind = 'd'; break;
                case TypeId::time: kind = 't'; break;
                case TypeId::timestamp: kind = 's'; break;
                case TypeId::timestamptz: kind = 'z'; break;
                default: break;
            }
            if ((kind == 'd' && !date_finite(b.i)) || ((kind == 's' || kind == 'z') && !ts_finite(b.i))
                || (kind == 'i' && !iv_finite(b.iv))) {
                LOGOS_TRY(int sign, infinite_part(a.s, kind, kind == 'i' ? iv_nobegin(b.iv) : b.i < 0));
                if (sign == 0) return Value::null_of(e.fn == Fn::extract ? TypeId::numeric : TypeId::float8);
                if (e.fn == Fn::extract) return sql_error("0A000", "numeric infinity is not supported: extract of an infinite value");
                return Value::of_float(TypeId::float8, sign * std::numeric_limits<double>::infinity());
            }
            LOGOS_TRY(auto x, extract_field(a.s, kind, b.i, b.iv));
            if (e.fn == Fn::extract) return Value::of_numeric(x);
            return Value::of_float(TypeId::float8, x.to_double());
        }
        case Fn::timezone_fn: {
            // G9: a timestamp read in the zone (a timestamptz made), a
            // timestamptz shown in it (a timestamp made); the infinite ones kept.
            const size_t na = e.args.size();
            const Value& x = av[na - 1];
            const bool to_tz = x.type == TypeId::timestamp;
            const TypeId rt = to_tz ? TypeId::timestamptz : TypeId::timestamp;
            if (!ts_finite(x.i)) return Value::of_int(rt, x.i);
            int64_t r = 0;
            if (na == 2 && av[0].type == TypeId::interval) {
                const Interval& iv = av[0].iv;
                if (iv.months || iv.days) {
                    return sql_error("22023", std::format("interval time zone \"{}\" must not include months or days", format_interval(iv)));
                }
                r = to_tz ? x.i - iv.us : x.i + iv.us;
            }
            else {
                std::optional<TimeZone> named;
                if (na == 2) {
                    LOGOS_TRY(named, TimeZone::named(av[0].s, x.i));
                }
                const TimeZone& z = named ? *named : ctx.zone();
                r = to_tz ? x.i - int64_t(z.offset_for_local(x.i)) * USECS_PER_SEC
                          : x.i + int64_t(z.offset_at(x.i)) * USECS_PER_SEC;
            }
            if (!ts_valid(r) || !ts_finite(r)) return sql_error("22008", "timestamp out of range");
            return Value::of_int(rt, r);
        }
        case Fn::date_trunc: {
            if (b.type == TypeId::interval) {
                LOGOS_TRY(auto x, trunc_interval(a.s, b.iv));
                return Value::of_interval(x);
            }
            LOGOS_TRY(auto x, trunc_timestamp(a.s, b.type == TypeId::timestamptz ? 'z' : 's', b.i));
            return Value::of_int(b.type, x);
        }
        case Fn::make_date: {
            int64_t y = a.i;
            if (y == 0) return sql_error("22008", std::format("date field value out of range: {}-{:02}-{:02}", a.i, b.i, av[2].i));
            if (y < 0) y++;   // -1 is 1 BC
            if (b.i < 1 || b.i > 12 || av[2].i < 1 || av[2].i > days_in_month(y, int(b.i))) {
                return sql_error("22008", std::format("date field value out of range: {}-{:02}-{:02}", a.i, b.i, av[2].i));
            }
            const int64_t days = days_of(y, int(b.i), int(av[2].i));
            // PostgreSQL's range, both ends (Q-R13: a day before julian day 0).
            if (!date_valid(days)) return sql_error("22008", std::format("date out of range: {}-{:02}-{:02}", a.i, b.i, av[2].i));
            return Value::of_int(TypeId::date, days);
        }
        case Fn::make_time: {
            const double sec = av[2].f;
            if (a.i < 0 || a.i > 24 || b.i < 0 || b.i > 59 || !(sec >= 0) || sec > 60
                || (a.i == 24 && (b.i || sec > 0))) {
                return sql_error("22008", std::format("time field value out of range: {}:{:02}:{}", a.i, b.i,
                                                      float_text_of(sec)));
            }
            return Value::of_int(TypeId::time, a.i * USECS_PER_HOUR + b.i * USECS_PER_MINUTE
                                                   + int64_t(std::rint(sec * double(USECS_PER_SEC))));
        }
        case Fn::make_timestamp: {
            int64_t y = a.i;
            const double sec = av[5].f;
            if (y == 0 || b.i < 1 || b.i > 12 || av[2].i < 1 || av[2].i > days_in_month(y < 0 ? y + 1 : y, int(b.i))
                || av[3].i < 0 || av[3].i > 24 || av[4].i < 0 || av[4].i > 59 || !(sec >= 0) || sec > 60) {
                return sql_error("22008", std::format("date field value out of range: {}-{:02}-{:02}", a.i, b.i, av[2].i));
            }
            if (y < 0) y++;
            const int64_t us = days_of(y, int(b.i), int(av[2].i)) * USECS_PER_DAY + av[3].i * USECS_PER_HOUR
                               + av[4].i * USECS_PER_MINUTE + int64_t(std::rint(sec * double(USECS_PER_SEC)));
            if (!ts_valid(us)) {   // Q-R35: 294277-01-01 was taken
                char secs[32];   // PostgreSQL's %02g
                std::snprintf(secs, sizeof secs, "%02g", sec);
                return sql_error("22008", std::format("timestamp out of range: {}-{:02}-{:02} {}:{:02}:{}", a.i, b.i, av[2].i, av[3].i, av[4].i, secs));
            }
            return Value::of_int(t, us);
        }
        case Fn::to_timestamp: {
            if (std::isinf(a.f)) return Value::of_int(TypeId::timestamptz, a.f > 0 ? TS_NOEND : TS_NOBEGIN);
            if (std::isnan(a.f)) return sql_error("22008", "timestamp cannot be NaN");
            const double us = std::rint(a.f * double(USECS_PER_SEC)) + double(UNIX_EPOCH_DAYS * USECS_PER_DAY);
            if (us < -9.2e18 || us > 9.2e18 || !ts_valid(int64_t(us))) {
                return sql_error("22008", std::format("timestamp out of range: \"{}\"", float_text_of(a.f)));
            }
            return Value::of_int(TypeId::timestamptz, int64_t(us));
        }
        case Fn::to_timestamp_fmt: {
            LOGOS_TRY(auto x, to_timestamp_fmt(a.s, b.s, ctx.zone()));
            return Value::of_int(TypeId::timestamptz, x);
        }
        case Fn::to_date_fmt: {
            LOGOS_TRY(auto x, to_date_fmt(a.s, b.s));
            return Value::of_int(TypeId::date, x);
        }
        case Fn::to_char_fn: {
            std::optional<std::string> r;
            if (a.type == TypeId::interval) {
                if (!iv_finite(a.iv)) return Value::null_of(TypeId::text);   // G9: PostgreSQL 17's
                LOGOS_TRY(r, to_char_interval(a.iv, b.s));
            }
            else if (a.type == TypeId::timestamptz) {
                LOGOS_TRY(r, to_char_timestamptz(a.i, b.s, ctx.zone()));
            }
            else {
                LOGOS_TRY(r, to_char_timestamp(a.i, b.s));
            }
            if (!r) return Value::null_of(TypeId::text);
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(*r)));
        }
        case Fn::xid_age:   // PB5: TransactionIdIsNormal's (3 and on) 0, a permanent one's INT_MAX
            return Value::of_int(TypeId::int4, uint32_t(a.i) < 3 ? int64_t(INT32_MAX) : 0);
        case Fn::age: {
            int64_t from = b.i;
            if (n == 1) {
                // age(x): from today's midnight.
                const int64_t now = now_of(ctx);
                from = now - (now % USECS_PER_DAY + USECS_PER_DAY) % USECS_PER_DAY;
                LOGOS_TRY(auto x, sql::age(from, a.i));
                return Value::of_interval(x);
            }
            LOGOS_TRY(auto x, sql::age(a.i, from));
            return Value::of_interval(x);
        }
        case Fn::date_bin: {
            // H-R6: PostgreSQL's timestamp_bin and timestamptz_bin (both in
            // UTC microseconds).
            const Interval st = a.iv;
            const int64_t x = b.i, origin = av[2].i;
            if (!ts_finite(x)) return Value::of_int(t, x);
            if (!ts_finite(origin)) return sql_error("22008", "origin out of range");
            if (!iv_finite(st)) return sql_error("22008", "timestamps cannot be binned into infinite intervals");
            if (st.months) return sql_error("0A000", "timestamps cannot be binned into intervals containing months or years");
            const __int128 su = __int128(st.days) * USECS_PER_DAY + st.us;
            if (su < INT64_MIN || su > INT64_MAX) return sql_error("22008", "interval out of range");
            if (su <= 0) return sql_error("22008", "stride must be greater than zero");
            const __int128 diff = __int128(x) - origin;
            if (diff < INT64_MIN || diff > INT64_MAX) return sql_error("22008", "interval out of range");
            const __int128 mod = diff % su;
            __int128 r = origin + (diff - mod);
            if (mod < 0) {
                r -= su;
                if (r < INT64_MIN || !ts_valid(int64_t(r))) return sql_error("22008", "timestamp out of range");
            }
            return Value::of_int(t, int64_t(r));
        }
        case Fn::justify_days: {
            LOGOS_TRY(auto r, sql::justify_days(a.iv));
            return Value::of_interval(r);
        }
        case Fn::justify_hours: {
            LOGOS_TRY(auto r, sql::justify_hours(a.iv));
            return Value::of_interval(r);
        }
        case Fn::justify_interval: {
            LOGOS_TRY(auto r, sql::justify_interval(a.iv));
            return Value::of_interval(r);
        }
        case Fn::bytea_concat: return Value::of_text(TypeId::bytea, ctx.pool.keep(std::string(a.s) + std::string(b.s)));
        case Fn::octet_length: return Value::of_int(TypeId::int4, int64_t(a.s.size()));
        case Fn::relation_size: {
            if (!ctx.st) return sql_error("0A000", "no relations here");
            if (a.type == TypeId::oid) {
                // By OID, PostgreSQL's: NULL for no relation; a view has no storage,
                // nor a key's index that is the table's own order (T-f).
                if (const auto* found = relation_ref(*ctx.st, uint64_t(a.i))) {
                    const auto& r = *found;
                    const auto key = r.kind == 'v' ? std::string() : ctx.st->resolve(ctx.st->schema_name(r.schema), r.name);
                    if (key.empty()) return Value::of_int(TypeId::int8, 0);
                    LOGOS_TRY(auto bytes, ctx.st->relation_size(key, RelPart(b.i)));
                    return Value::of_int(TypeId::int8, bytes);
                }
                return Value::null_of(TypeId::int8);
            }
            // A name as PostgreSQL's regclass reads one: schema.name or by the path.
            const auto dot = a.s.find('.');
            const auto schema = dot == std::string_view::npos ? std::string_view{} : a.s.substr(0, dot);
            const auto name = dot == std::string_view::npos ? a.s : a.s.substr(dot + 1);
            const auto key = ctx.st->resolve(schema, name);
            if (key.empty()) return sql_error("42P01", std::format("relation \"{}\" does not exist", a.s));
            LOGOS_TRY(auto bytes, ctx.st->relation_size(key, RelPart(b.i)));
            return Value::of_int(TypeId::int8, bytes);
        }
        case Fn::database_size: {
            // PostgreSQL's pg_database_size: a name not there is 3D000, an OID
            // not there NULL. A server's databases, else this one (its file's
            // bytes; 0 in memory).
            std::vector<Session::DatabaseActivity> dbs;
            if (ctx.session) dbs = ctx.session->databases(false);
            if (dbs.empty() && ctx.st) {
                std::error_code ec;
                const auto n = ctx.st->path().empty() ? 0 : std::filesystem::file_size(ctx.st->path(), ec);
                dbs.push_back({database_name(*ctx.st), ctx.st->database_oid(), {}, ec ? 0 : int64_t(n)});
            }
            for (const auto& d: dbs) {
                if (a.type == TypeId::oid ? d.oid == uint64_t(a.i) : d.name == a.s) return Value::of_int(TypeId::int8, d.bytes);
            }
            if (a.type == TypeId::oid) return Value::null_of(TypeId::int8);
            return sql_error("3D000", std::format("database \"{}\" does not exist", a.s));
        }
        case Fn::encode: {
            LOGOS_TRY(auto x, encode_bytes(a.s, b.s));
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(x)));
        }
        case Fn::decode: {
            LOGOS_TRY(auto x, decode_bytes(a.s, b.s));
            return Value::of_text(TypeId::bytea, ctx.pool.keep(std::move(x)));
        }
        case Fn::get_byte: {
            if (b.i < 0 || b.i >= int64_t(a.s.size())) {
                return sql_error("2202E", std::format("index {} out of valid range, 0..{}", b.i, int64_t(a.s.size()) - 1));
            }
            return Value::of_int(TypeId::int4, int64_t(static_cast<unsigned char>(a.s[size_t(b.i)])));
        }
        case Fn::ascii: {
            if (a.s.empty()) return Value::of_int(TypeId::int4, 0);
            const auto c0 = static_cast<unsigned char>(a.s[0]);
            uint32_t cp = c0;
            size_t len = c0 < 0x80 ? 1 : c0 < 0xE0 ? 2 : c0 < 0xF0 ? 3 : 4;
            if (len > 1) {
                cp = c0 & (0xFF >> (len + 1));
                for (size_t i = 1; i < len && i < a.s.size(); i++) cp = cp << 6 | (static_cast<unsigned char>(a.s[i]) & 0x3F);
            }
            return Value::of_int(TypeId::int4, int64_t(cp));
        }
        case Fn::chr: {
            const int64_t cp = a.i;
            if (cp == 0) return sql_error("54000", "null character not permitted");
            if (cp < 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
                return sql_error("54000", "requested character too large for encoding: " + std::to_string(cp));
            }
            std::string r;
            const auto u = uint32_t(cp);
            if (u < 0x80) r.push_back(char(u));
            else if (u < 0x800) { r.push_back(char(0xC0 | u >> 6)); r.push_back(char(0x80 | (u & 0x3F))); }
            else if (u < 0x10000) {
                r.push_back(char(0xE0 | u >> 12)); r.push_back(char(0x80 | (u >> 6 & 0x3F))); r.push_back(char(0x80 | (u & 0x3F)));
            }
            else {
                r.push_back(char(0xF0 | u >> 18)); r.push_back(char(0x80 | (u >> 12 & 0x3F)));
                r.push_back(char(0x80 | (u >> 6 & 0x3F))); r.push_back(char(0x80 | (u & 0x3F)));
            }
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
        }
        case Fn::starts_with:
            if (collate_nondeterministic(e.coll)) return sql_error("0A000", "nondeterministic collations are not supported for substring searches");
            return Value::of_bool(a.s.starts_with(b.s));
        case Fn::lpad:
        case Fn::rpad: {
            const std::string_view fill = n > 2 ? av[2].s : std::string_view(" ");
            const int64_t want = std::max<int64_t>(b.i, 0);
            const int64_t len = int64_t(utf8_length(a.s));
            if (len >= want || fill.empty()) return Value::of_text(TypeId::text, a.s.substr(0, utf8_offset(a.s, want)));
            // PostgreSQL's bound: the characters at the encoding's widest.
            if (uint64_t(want) * 4 > MaxValueBytes) return too_long();
            std::string pad;
            const int64_t fl = int64_t(utf8_length(fill));
            for (int64_t k = 0; k < want - len; k++) {
                const int64_t c = k % fl;
                const size_t p0 = utf8_offset(fill, c), p1 = utf8_offset(fill, c + 1);
                pad.append(fill.substr(p0, p1 - p0));
            }
            std::string r = e.fn == Fn::lpad ? pad + std::string(a.s) : std::string(a.s) + pad;
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
        }
        case Fn::to_hex: {
            const uint64_t x = a.type == TypeId::int8 ? uint64_t(a.i) : uint64_t(uint32_t(int32_t(a.i)));
            return Value::of_text(TypeId::text, ctx.pool.keep(std::format("{:x}", x)));
        }
        case Fn::div_int: {
            LOGOS_TRY(auto q, div_trunc(a.n, b.n, ctx.pool));
            return Value::of_numeric(q);
        }
        case Fn::gcd:
        case Fn::lcm: {
            if (t == TypeId::numeric) {
                LOGOS_TRY(auto r, e.fn == Fn::gcd ? gcd(a.n, b.n, ctx.pool) : lcm(a.n, b.n, ctx.pool));
                return Value::of_numeric(r);
            }
            auto g = [](uint64_t x, uint64_t y) { while (y) { const uint64_t t = x % y; x = y; y = t; } return x; };
            const uint64_t x = a.i < 0 ? uint64_t(0) - uint64_t(a.i) : uint64_t(a.i);
            const uint64_t y = b.i < 0 ? uint64_t(0) - uint64_t(b.i) : uint64_t(b.i);
            const uint64_t d = g(x, y);
            const uint64_t lim = t == TypeId::int8 ? uint64_t(INT64_MAX) : uint64_t(INT32_MAX);
            if (e.fn == Fn::gcd) {
                if (d > lim) return sql_error("22003", std::format("{} out of range", t == TypeId::int8 ? "bigint" : "integer"));
                return Value::of_int(t, int64_t(d));
            }
            if (x == 0 || y == 0) return Value::of_int(t, 0);
            const unsigned __int128 l = (unsigned __int128)(x / d) * y;
            if (l > lim) return sql_error("22003", std::format("{} out of range", t == TypeId::int8 ? "bigint" : "integer"));
            return Value::of_int(t, int64_t(l));
        }
        case Fn::log:
        case Fn::log_base: {
            if (t == TypeId::numeric) {
                LOGOS_TRY(auto r, e.fn == Fn::log ? log_of(Numeric::of_int(10), a.n, ctx.pool) : log_of(a.n, b.n, ctx.pool));
                return Value::of_numeric(r);
            }
            const double x = e.fn == Fn::log ? a.f : b.f;
            if (x <= 0) return sql_error("2201E", x == 0 ? "cannot take logarithm of zero" : "cannot take logarithm of a negative number");
            if (e.fn == Fn::log) return Value::of_float(TypeId::float8, std::log10(x));
            if (a.f <= 0) return sql_error("2201E", a.f == 0 ? "cannot take logarithm of zero" : "cannot take logarithm of a negative number");
            if (a.f == 1) return sql_error("22012", "division by zero");
            return Value::of_float(TypeId::float8, std::log(x) / std::log(a.f));
        }
        case Fn::scale:
        case Fn::min_scale: {
            const auto s = e.fn == Fn::scale ? scale_of(a.n) : min_scale_of(a.n);
            return s ? Value::of_int(TypeId::int4, *s) : Value::null_of(TypeId::int4);
        }
        case Fn::trim_scale: {
            LOGOS_TRY(auto r, trim_scale(a.n, ctx.pool));
            return Value::of_numeric(r);
        }
        case Fn::factorial: {
            LOGOS_TRY(auto r, factorial(a.i, ctx.pool));
            return Value::of_numeric(r);
        }
        case Fn::width_bucket: return width_bucket(av[0], av[1], av[2], av[3].i, ctx.pool);
        case Fn::grouping_bits: {
            int64_t r = 0;
            // The indexes are constants: read past av's few slots.
            for (size_t i = 1; i < e.args.size(); i++) r = (r << 1) | (av[0].i >> e.args[i]->val.i & 1);
            return Value::of_int(TypeId::int4, r);
        }
        case Fn::trig: {
            LOGOS_TRY(double r, pg_trig(int(a.i), b.f, e.args.size() > 2 ? av[2].f : 0.0));
            return Value::of_float(TypeId::float8, r);
        }
        case Fn::cbrt: return Value::of_float(TypeId::float8, std::cbrt(a.f));
        case Fn::degrees: return Value::of_float(TypeId::float8, a.f * (180.0 / M_PI));
        case Fn::radians: return Value::of_float(TypeId::float8, a.f * (M_PI / 180.0));
        case Fn::pi: return Value::of_float(TypeId::float8, M_PI);
        case Fn::random: return Value::of_float(TypeId::float8, random_unit());
        case Fn::uuid_random: return Value::of_text(TypeId::uuid, ctx.pool.keep(uuid_bytes(4, 0, false)));
        case Fn::uuidv7: {
            if (e.args.empty()) return Value::of_text(TypeId::uuid, ctx.pool.keep(uuid_bytes(7, 0, false)));
            // uuidv7_interval: now plus the interval, as timestamptz + interval.
            constexpr int64_t Epoch = UNIX_EPOCH_DAYS * USECS_PER_DAY;
            timespec ts{};
            clock_gettime(CLOCK_REALTIME, &ts);
            const int64_t now = int64_t(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000 + Epoch;   // UNIX_EPOCH_DAYS: negative
            LOGOS_TRY(auto x, timestamp_plus(now, a.iv));
            return Value::of_text(TypeId::uuid, ctx.pool.keep(uuid_bytes(7, x - now, true)));
        }
        case Fn::uuid_version: {
            if ((uint8_t(a.s[8]) & 0xc0) != 0x80) return Value::null_of(TypeId::int2);   // not RFC 9562's variant
            return Value::of_int(TypeId::int2, uint8_t(a.s[6]) >> 4);
        }
        case Fn::uuid_time: {
            // uuid_extract_timestamp: versions 1 (100 ns from 1582-10-15) and 7 (Unix ms).
            constexpr int64_t Epoch = UNIX_EPOCH_DAYS * USECS_PER_DAY;
            const auto* u = reinterpret_cast<const uint8_t*>(a.s.data());
            if ((u[8] & 0xc0) != 0x80) return Value::null_of(TypeId::timestamptz);
            const int version = u[6] >> 4;
            if (version == 7) {
                int64_t ms = 0;
                for (int i = 0; i < 6; i++) ms = ms << 8 | u[i];
                return Value::of_int(TypeId::timestamptz, ms * 1000 + Epoch);
            }
            if (version == 1) {
                const uint64_t tms = (uint64_t(u[6] & 0x0f) << 56) | (uint64_t(u[7]) << 48) | (uint64_t(u[4]) << 40)
                                     | (uint64_t(u[5]) << 32) | (uint64_t(u[0]) << 24) | (uint64_t(u[1]) << 16)
                                     | (uint64_t(u[2]) << 8) | uint64_t(u[3]);
                constexpr int64_t GregorianToUnixUs = 12219292800LL * 1000000;
                return Value::of_int(TypeId::timestamptz, int64_t(tms / 10) - GregorianToUnixUs + Epoch);
            }
            return Value::null_of(TypeId::timestamptz);
        }
        case Fn::regex:
        case Fn::regex_i: {
            // PostgreSQL's textregexeq / texticregexeq (docs/sql-regex-design.md).
            pgre::CollationScope coll_scope(e.coll);   // G15
            LOGOS_TRY(bool m, pgre::matches(a.s, b.s, pgre::flag::ADVANCED | (e.fn == Fn::regex_i ? pgre::flag::ICASE : 0), &ctx));
            return Value::of_bool(m);
        }
        case Fn::position: {
            const auto p = a.type != TypeId::bytea && !b.s.empty() && collate_nondeterministic(e.coll)
                         ? collate_find(e.coll, a.s, b.s, 0, false).first : a.s.find(b.s);   // G15b
            if (p == std::string_view::npos) return Value::of_int(TypeId::int4, 0);
            if (a.type == TypeId::bytea) return Value::of_int(TypeId::int4, int64_t(p) + 1);
            return Value::of_int(TypeId::int4, int64_t(utf8_length(a.s.substr(0, p)) + 1));
        }
        case Fn::nullif: {
            if (!b.null && compare(a, b) == 0) return Value::null_of(t);
            return n > 2 ? av[2] : a;   // the first argument unpromoted (binder)
        }
        default: break;
    }
    return sql_error("XX000", "a function of no implementation");
}

}

namespace memoria::sql {

std::vector<RecordField> options_table_columns()
{
    return {{"option_name", SqlType{TypeId::text}}, {"option_value", SqlType{TypeId::text}}};
}

std::vector<std::vector<Value>> options_table_rows(const Value& opts, TextPool& pool)
{
    std::vector<std::vector<Value>> rows;
    auto av = ArrayView::of(opts.s);
    if (opts.null || !av) return rows;
    for (const Value x: *av) {
        if (x.null) continue;
        const std::string_view s = x.s;
        const auto eq = s.find('=');
        if (eq == std::string_view::npos) {
            rows.push_back({Value::of_text(TypeId::text, pool.keep(std::string(s))), Value::null_of(TypeId::text)});
            continue;
        }
        rows.push_back({Value::of_text(TypeId::text, pool.keep(std::string(s.substr(0, eq)))),
                        Value::of_text(TypeId::text, pool.keep(std::string(s.substr(eq + 1))))});
    }
    return rows;
}

std::vector<RecordField> aclexplode_columns()
{
    return {{"grantor", SqlType{TypeId::oid}}, {"grantee", SqlType{TypeId::oid}}, {"privilege_type", SqlType{TypeId::text}},
            {"is_grantable", SqlType{TypeId::boolean}}};
}

Expected<std::vector<std::vector<Value>>> aclexplode_rows(const Value& acl, Ctx& ctx)
{
    std::vector<std::vector<Value>> rows;
    auto av = ArrayView::of(acl.s);
    if (!av) return rows;
    // A role's OID by its name in the item: PUBLIC 0, the bootstrap superuser 10.
    const std::string boot = ctx.st ? ctx.st->bootstrap_name(ctx.session ? ctx.session->login_user() : std::string("memoria"))
                                    : std::string("postgres");
    auto oid_of = [&](const std::string& name) -> Expected<int64_t> {
        if (name.empty()) return int64_t(0);
        if (ctx.st) {
            if (auto r = ctx.st->role(name)) return int64_t(ctx.st->role_oid(r->oid));
        }
        if (name == boot || !ctx.st) return int64_t(10);
        return sql_error("42704", std::format("role \"{}\" does not exist", name));
    };
    for (const Value x: *av) {
        if (x.null) continue;
        LOGOS_TRY(auto it, split_aclitem(x.s));
        LOGOS_TRY(const int64_t grantee, oid_of(it.grantee));
        LOGOS_TRY(const int64_t grantor, oid_of(it.grantor.value_or(boot)));
        for (uint32_t bit = 1; bit && bit <= it.privs; bit <<= 1) {
            if (!(it.privs & bit)) continue;
            rows.push_back({Value::of_int(TypeId::oid, grantor), Value::of_int(TypeId::oid, grantee),
                            Value::of_text(TypeId::text, priv_word(bit)), Value::of_bool((it.grants & bit) != 0)});
        }
    }
    return rows;
}

bool function_on_path(Storage& st, const Function& f)
{
    return find_procedure(st, {}, f.name, fn_signature_oids(st, f)) == st.pg_oid(f.oid);
}

}  // namespace memoria::sql

namespace memoria::sql {

uint64_t pg_hash_any_extended(std::string_view s, uint64_t seed) noexcept { return pg_hash_bytes_extended(s, seed); }
uint64_t pg_hash_uint32_extended(uint32_t k, uint64_t seed) noexcept { return pg_hash_u32_extended(k, seed); }

}   // namespace memoria::sql
