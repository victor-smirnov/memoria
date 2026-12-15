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
#include <memoria/sql/array.hpp>
#include <memoria/sql/record.hpp>

#include <memoria/sql/md5.hpp>
#include <memoria/fibers/fibers.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <unistd.h>
#include <functional>
#include <memory>
#include <cmath>
#include <random>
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

Expected<bool> like(std::string_view s, std::string_view p, std::string_view esc, bool fold)
{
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
        const std::span<const SqlType> vt(e.sub->types.data(), k);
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

bool all_digits(std::string_view s)
{
    return !s.empty() && std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; });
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
            auto ty = type_of_oid(oid);
            return ty ? type_name(*ty) : std::string{};
        }
        case TypeId::regproc:
            for (const auto& p: pg_procs()) {
                if (p.oid == oid) return std::string(p.name);
            }
            if (auto f = st.function_of_pg_oid(oid)) return sql_ident(f->name);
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
                    for (uint64_t sc: ctx.st->search_schema_oids()) {
                        fs = ctx.st->functions(sc, n);
                        if (!fs.empty()) break;
                    }
                }
                if (fs.size() > 1) return sql_error("42725", std::format("more than one function named \"{}\"", text));
                if (fs.size() == 1) return made(ctx.st->pg_oid(fs[0]->oid));
            }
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
            for (size_t i = 1; i < e.args.size(); i++) {
                LOGOS_TRY(auto v, eval(*e.args[i], row, ctx));
                if (v.null) {
                    null_seen = true;
                }
                else if (compare(x, v) == 0) {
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
            LOGOS_TRY(bool r, like(s.s, p.s, esc, e.flag));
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
                    const int c = compare(x, y[0]);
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
            for (Value v: *arr) {
                if (v.null) {
                    unknown = true;
                    continue;
                }
                if (e.index != 0) {
                    // ~, LIKE and their kin (Q-R22).
                    bool b;
                    if (e.index & AnyMatchRegex) {
                        LOGOS_TRY(b, pgre::matches(x.s, v.s, pgre::flag::ADVANCED | ((e.index & AnyMatchFold) ? pgre::flag::ICASE : 0), &ctx));
                    }
                    else {
                        LOGOS_TRY(b, like(x.s, v.s, "\\", (e.index & AnyMatchFold) != 0));
                    }
                    if (e.index & AnyMatchNot) b = !b;
                    if (b != all) return Value::of_bool(b);
                    continue;
                }
                const int c = compare(x, v);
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
            return ctx.session->call_function(*e.ufn, std::span<const Value>(args, n), ctx);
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
            add(x, e.fn != Fn::array_prepend);
            add(y, e.fn != Fn::array_append);
            return std::move(b).value(ctx.pool);
        }
        case Fn::array_position: {
            LOGOS_TRY(auto x, eval(*e.args[0], row, ctx));
            LOGOS_TRY(auto y, eval(*e.args[1], row, ctx));
            if (x.null) return Value::null_of(TypeId::int4);
            auto arr = ArrayView::of(x.s);
            int64_t i = 0;
            for (Value v: *arr) {
                i++;
                if (v.null ? y.null : (!y.null && compare(v, y) == 0)) return Value::of_int(TypeId::int4, i);
            }
            return Value::null_of(TypeId::int4);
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
            auto push = [&](std::string_view part) {
                if (!nul.null && part == nul.s) b.push(Value::null_of(TypeId::text));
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
                        const auto f = s.find(d.s, at);
                        push(s.substr(at, f == std::string_view::npos ? std::string_view::npos : f - at));
                        if (f == std::string_view::npos) break;
                        at = f + d.s.size();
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
            auto ty = type_of_oid(uint32_t(o.i));
            if (!ty) return Value::of_text(TypeId::text, "???");
            SqlType st = *ty;
            const int32_t tm = m.null ? -1 : int32_t(m.i);
            st.mod = -1;
            const TypeId base = st.id == TypeId::array ? st.elem : st.id;
            if (tm >= 0) {
                if (base == TypeId::varchar || base == TypeId::bpchar || base == TypeId::numeric) st.mod = tm - 4;   // VARHDRSZ
                else if (is_datetime(base) || base == TypeId::interval) st.mod = tm;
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
                if (best.null || (e.fn == Fn::greatest ? compare(v, best) > 0 : compare(v, best) < 0)) best = v;
            }
            return best;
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
        case Fn::json_fn: {
            // jsonb_set_lax, json(b)_build_object, _array and SQL/JSON's constructors
            // (their flags after a NULL value) are not strict.
            const auto jf = JsonFn(e.args[0]->val.i);
            if (jf != JsonFn::set_lax && jf != JsonFn::build_object && jf != JsonFn::build_array && jf != JsonFn::sql_object
                && jf != JsonFn::sql_array && jf != JsonFn::parse && jf != JsonFn::is_json) {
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
            return pgre::call(e.fn, std::span<const Value>(xs, n), ctx);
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
        LOGOS_TRY(auto r, ctx.session->set_config(av[0].s, v, local));
        return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
    }
    if (any_null) return Value::null_of(e.type.id);
    const Value& a = av[0];
    const Value& b = av[1];
    const TypeId t = e.type.id;

    switch (e.fn) {
        case Fn::json_fn:
            return json_call(JsonFn(a.i), std::span<const Value>(av + 1, n - 1), e.type, ctx.pool, JsonEnv{&ctx.zone(), ctx.notices});
        case Fn::subscript: {
            auto arr = ArrayView::of(a.s);
            if (b.i < 1 || size_t(b.i) > arr->size()) return Value::null_of(t);
            return (*arr)[size_t(b.i - 1)];
        }
        case Fn::array_slice: {
            auto arr = ArrayView::of(a.s);
            const int64_t lo = std::max<int64_t>(av[1].i, 1);
            const int64_t hi = std::min<int64_t>(av[2].i, int64_t(arr->size()));
            ArrayBuilder r(arr->elem());
            int64_t i = 0;
            for (Value v: *arr) {
                i++;
                if (i >= lo && i <= hi) r.push(v);
            }
            return std::move(r).value(ctx.pool);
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
            const size_t len = ArrayView::of(a.s)->size();
            if (b.i != 1 || len == 0) return Value::null_of(TypeId::int4);
            return Value::of_int(TypeId::int4, e.fn == Fn::array_lower ? 1 : int64_t(len));
        }
        case Fn::cardinality: return Value::of_int(TypeId::int4, int64_t(ArrayView::of(a.s)->size()));
        case Fn::array_ndims:
            if (ArrayView::of(a.s)->size() == 0) return Value::null_of(TypeId::int4);
            return Value::of_int(TypeId::int4, 1);
        case Fn::session_fact: {
            const auto f = SessionFact(a.i);
            auto setting = [&](std::string_view n) -> Expected<std::string> {
                if (!ctx.session) return sql_error("0A000", "no session here");
                return ctx.session->show(n);
            };
            switch (f) {
                case SessionFact::user: {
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
                    LOGOS_TRY(auto user, setting("session_authorization"));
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
        case Fn::listening_channels: {
            if (!ctx.session) return sql_error("0A000", "no session here");
            ArrayBuilder r(TypeId::text);
            for (const auto& c: ctx.session->listening_channels()) r.push(Value::of_text(TypeId::text, ctx.pool.keep(c)));
            return std::move(r).value(ctx.pool);
        }
        case Fn::set_config: {
            // is_local: the transaction's, as SET LOCAL.
            if (!ctx.session) return sql_error("0A000", "no session here");
            LOGOS_TRY(auto v, ctx.session->set_config(a.s, b.s, e.args.size() > 2 && av[2].b));
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(v)));
        }
        case Fn::reg_in: return reg_in(a, t, ctx);
        case Fn::to_reg: {
            // A name of no object is NULL, as an invalid name (PostgreSQL 16+).
            auto r = reg_in(a, t, ctx);
            if (!r) {
                const auto state = sqlstate(r.error());
                if (state.starts_with("42") || state.starts_with("3F") || state.starts_with("22")) return Value::null_of(t);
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
            if (a.i != 10) return Value::of_text(TypeId::name, ctx.pool.keep(std::format("unknown (OID={})", uint32_t(a.i))));
            if (!ctx.session) return sql_error("0A000", "no session here");
            LOGOS_TRY(auto u, ctx.session->show("session_authorization"));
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
        case Fn::is_other_temp_schema: {
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            const auto rid = ctx.st->rid_of_pg_oid(uint32_t(a.i));
            return Value::of_bool(rid && ctx.st->other_temp(ctx.st->schema_name(*rid)));
        }
        case Fn::type_is_visible: return type_of_oid(uint32_t(a.i)) ? Value::of_bool(true) : Value::null_of(TypeId::boolean);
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
                    const auto path = ctx.st->search_schema_oids();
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
            else {
                found = oid == 100 || oid == 950 || oid == 951 || oid == 962;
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
        case Fn::eq: return Value::of_bool(compare(a, b) == 0);
        case Fn::ne: return Value::of_bool(compare(a, b) != 0);
        case Fn::lt: return Value::of_bool(compare(a, b) < 0);
        case Fn::le: return Value::of_bool(compare(a, b) <= 0);
        case Fn::gt: return Value::of_bool(compare(a, b) > 0);
        case Fn::ge: return Value::of_bool(compare(a, b) >= 0);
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
            for (size_t q; (q = a.s.find(from, p)) != std::string_view::npos; p = q + from.size()) {
                r.append(a.s.substr(p, q - p));
                r.append(to);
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
                for (size_t q; (q = a.s.find(b.s, p)) != std::string_view::npos; p = q + b.s.size()) {
                    parts.push_back(a.s.substr(p, q - p));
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
            std::string r(a.s);
            bool word = false;
            for (char& c: r) {
                const bool alnum = std::isalnum(static_cast<unsigned char>(c));
                if (alnum) c = char(word ? std::tolower(static_cast<unsigned char>(c)) : std::toupper(static_cast<unsigned char>(c)));
                word = alnum;
            }
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(r)));
        }
        case Fn::md5: return Value::of_text(TypeId::text, ctx.pool.keep(md5_hex(a.s)));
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
        case Fn::time_pl_iv: return Value::of_int(TypeId::time, time_plus(a.i, b.iv));
        case Fn::time_mi_iv: return Value::of_int(TypeId::time, time_plus(a.i, Interval{-b.iv.us, 0, 0}));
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
            if ((kind == 'd' && !date_finite(b.i)) || ((kind == 's' || kind == 'z') && !ts_finite(b.i))) {
                LOGOS_TRY(int sign, infinite_part(a.s, kind, b.i < 0));
                if (sign == 0) return Value::null_of(e.fn == Fn::extract ? TypeId::numeric : TypeId::float8);
                if (e.fn == Fn::extract) return sql_error("0A000", "numeric infinity is not supported: extract of an infinite value");
                return Value::of_float(TypeId::float8, sign * std::numeric_limits<double>::infinity());
            }
            LOGOS_TRY(auto x, extract_field(a.s, kind, b.i, b.iv));
            if (e.fn == Fn::extract) return Value::of_numeric(x);
            return Value::of_float(TypeId::float8, x.to_double());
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
        case Fn::starts_with: return Value::of_bool(a.s.starts_with(b.s));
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
        case Fn::cbrt: return Value::of_float(TypeId::float8, std::cbrt(a.f));
        case Fn::degrees: return Value::of_float(TypeId::float8, a.f * (180.0 / M_PI));
        case Fn::radians: return Value::of_float(TypeId::float8, a.f * (M_PI / 180.0));
        case Fn::pi: return Value::of_float(TypeId::float8, M_PI);
        case Fn::random: return Value::of_float(TypeId::float8, random_unit());
        case Fn::regex:
        case Fn::regex_i: {
            // PostgreSQL's textregexeq / texticregexeq (docs/sql-regex-design.md).
            LOGOS_TRY(bool m, pgre::matches(a.s, b.s, pgre::flag::ADVANCED | (e.fn == Fn::regex_i ? pgre::flag::ICASE : 0), &ctx));
            return Value::of_bool(m);
        }
        case Fn::position: {
            const auto p = a.s.find(b.s);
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
