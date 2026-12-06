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
#include <memoria/sql/array.hpp>
#include <memoria/sql/record.hpp>

#include <memoria/sql/md5.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <cmath>
#include <format>
#include <limits>
#include <regex>
#include <string>
#include <unordered_map>

namespace memoria::sql {

namespace {

// A regular expression compiled once per pattern (a statement's are few): the
// ECMAScript grammar as the approximation of PostgreSQL's ARE (docs 6.6).
Expected<const std::regex*> cached_regex(std::string_view pattern, bool icase)
{
    static thread_local std::unordered_map<std::string, std::regex> cache[2];
    auto& c = cache[icase];
    std::string key(pattern);
    if (auto it = c.find(key); it != c.end()) return &it->second;
    if (c.size() >= 256) c.clear();
    try {
        auto flags = std::regex::ECMAScript | (icase ? std::regex::icase : std::regex::ECMAScript);
        auto [it, ok] = c.emplace(key, std::regex(key, flags));
        return &it->second;
    }
    catch (const std::regex_error& e) {
        return sql_error("2201B", std::format("invalid regular expression: {}", e.what()));
    }
}

// now(): the clock at the statement's first call, a timestamptz.
int64_t now_of(Ctx& ctx)
{
    if (ctx.now == INT64_MIN) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        ctx.now = int64_t(us) + UNIX_EPOCH_DAYS * USECS_PER_DAY;
    }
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

Unexpected div_zero()
{
    return sql_error("22012", "division by zero");
}

Expected<Value> arith(Fn fn, TypeId t, const Value& a, const Value& b)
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
            case Fn::add: return float_result(t, a.f + b.f);
            case Fn::sub: return float_result(t, a.f - b.f);
            case Fn::mul: return float_result(t, a.f * b.f);
            case Fn::div:
                if (b.f == 0) return div_zero();
                return float_result(t, a.f / b.f);
            case Fn::pow: {
                if (a.f == 0 && b.f < 0) {
                    return sql_error("2201F", "zero raised to a negative power is undefined");
                }
                if (a.f < 0 && std::floor(b.f) != b.f) {
                    return sql_error("2201F", "a negative number raised to a non-integer power yields a complex result");
                }
                return float_result(t, std::pow(a.f, b.f));
            }
            default: break;
        }
    }
    else if (t == TypeId::numeric) {
        Expected<Numeric> r = Numeric{};
        switch (fn) {
            case Fn::add: r = add(a.n, b.n); break;
            case Fn::sub: r = sub(a.n, b.n); break;
            case Fn::mul: r = mul(a.n, b.n); break;
            case Fn::div: r = div(a.n, b.n); break;
            case Fn::mod: r = mod(a.n, b.n); break;
            case Fn::pow: {
                auto n = Numeric::of_double(std::pow(a.n.to_double(), b.n.to_double()));
                if (!n) return sql_error("22003", "value overflows numeric format");
                return Value::of_numeric(n->rescale(std::max(16, std::max(a.n.scale, b.n.scale))).value_or(*n));
            }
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

// LIKE: '%' any run, '_' one character, the escape before a literal one.
bool like(std::string_view s, std::string_view p, char esc, bool has_esc)
{
    size_t si = 0, pi = 0, star_p = std::string_view::npos, star_s = 0;
    auto char_len = [](std::string_view x, size_t i) {
        size_t n = 1;
        while (i + n < x.size() && (static_cast<unsigned char>(x[i + n]) & 0xC0) == 0x80) n++;
        return n;
    };
    while (si < s.size()) {
        if (pi < p.size() && p[pi] == '%') {
            star_p = pi++;
            star_s = si;
            continue;
        }
        if (pi < p.size()) {
            if (has_esc && p[pi] == esc && pi + 1 < p.size()) {
                const size_t n = char_len(p, pi + 1);
                if (s.substr(si, n) == p.substr(pi + 1, n)) {
                    si += n;
                    pi += 1 + n;
                    continue;
                }
            }
            else if (p[pi] == '_') {
                si += char_len(s, si);
                pi++;
                continue;
            }
            else {
                const size_t n = char_len(p, pi);
                if (s.substr(si, n) == p.substr(pi, n)) {
                    si += n;
                    pi += n;
                    continue;
                }
            }
        }
        if (star_p == std::string_view::npos) {
            return false;
        }
        pi = star_p + 1;
        star_s += char_len(s, star_s);
        si = star_s;
    }
    while (pi < p.size() && p[pi] == '%') pi++;
    return pi == p.size();
}

std::string lower_ascii(std::string_view s)
{
    std::string r(s);
    for (auto& c: r) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    return r;
}

Expected<Numeric> numeric_round(Numeric n, int32_t scale, bool truncate)
{
    if (scale >= n.scale) {
        return n.rescale(scale);
    }
    if (truncate) {
        // Toward zero: drop the digits.
        Numeric r = n;
        __int128 p = 1;
        for (int32_t i = scale; i < n.scale; i++) p *= 10;
        r.coef = n.coef / p;
        r.scale = scale;
        if (scale < 0) {
            for (int32_t i = scale; i < 0; i++) r.coef *= 10;
            r.scale = 0;
        }
        return r;
    }
    if (scale < 0) {
        LOGOS_TRY(auto r, n.rescale(0));
        __int128 p = 1;
        for (int32_t i = scale; i < 0; i++) p *= 10;
        const __int128 q = r.coef / p, rem = r.coef % p;
        __int128 c = q;
        if (rem * 2 >= p) c++;
        else if (rem * 2 <= -p) c--;
        r.coef = c * p;
        return r;
    }
    return n.rescale(scale);
}

}

Value own(const Value& v, TextPool& pool)
{
    if (!v.null && has_bytes(v.type)) {
        Value r = v;
        r.s = pool.keep(std::string(v.s));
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
    if (fresh_cache) {
        for (const auto& a: e.args) types.push_back(a->type);
        cache.keys = RowSet(types);
    }
    LOGOS_TRY(auto found, cache.keys.find_or_insert(key));
    if (!found.second) {
        return cache.results[found.first].get();
    }
    auto& r = *cache.results.emplace_back(std::make_unique<SubResult>());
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
    else if (!e.items.empty()) {
        const size_t k = e.items.size();
        r.set = RowSet(std::span<const SqlType>(e.sub->types.data(), k));
        run_r = run(*e.sub, ctx, [&](RowRef x) -> Expected<bool> {
            bool nulls = false;
            for (size_t i = 0; i < k; i++) nulls |= x[i].null;
            if (nulls) {
                Row p(k);
                for (size_t i = 0; i < k; i++) p[i] = own(x[i], cache.pool);
                r.partial.push_back(std::move(p));
                return true;
            }
            LOGOS_TRY(bool added, r.set.insert(x.first(k)));
            (void)added;
            return true;
        });
    }
    else {
        r.set = RowSet(std::span<const SqlType>(&e.sub->types[0], 1));
        run_r = run(*e.sub, ctx, [&](RowRef x) -> Expected<bool> {
            if (x[0].null) {
                r.has_null = true;
                return true;
            }
            LOGOS_TRY(bool added, r.set.insert(x.first(1)));
            (void)added;
            return true;
        });
    }
    ctx.corr.pop_back();
    LOGOS_TRY(bool ran, std::move(run_r));
    (void)ran;
    r.done = true;
    return &r;
}

}

Expected<bool> eval_pred(const BExpr& e, RowRef row, Ctx& ctx)
{
    LOGOS_TRY(auto v, eval(e, row, ctx));
    return !v.null && v.b;
}

namespace {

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

bool all_digits(std::string_view s)
{
    return !s.empty() && std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; });
}

// The name a reg type shows for an OID (empty: none of that OID).
std::string reg_out(TypeId t, uint32_t oid, Storage& st)
{
    switch (t) {
        case TypeId::regclass:
            for (const auto& r: relation_refs(st)) {
                if (r.oid != oid) continue;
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
            auto ty = type_of_oid(oid);
            return ty ? type_name(*ty) : std::string{};
        }
        case TypeId::regproc:
            for (const auto& p: pg_procs()) {
                if (p.oid == oid) return std::string(p.name);
            }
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
    const std::string_view text = v.s;
    if (all_digits(text)) return made(uint32_t(std::strtoull(std::string(text).c_str(), nullptr, 10)));
    if (text == "-") return Value::of_text(t, ctx.pool.keep(make_reg(0, "-")));
    auto parts = name_parts(text);
    switch (t) {
        case TypeId::regclass: {
            if (parts.size() > 2) return sql_error("42601", std::format("improper relation name (too many dotted names): {}", text));
            const auto key = parts.size() == 2 ? st.resolve(parts[0], parts[1]) : st.resolve({}, parts[0]);
            const auto refs = relation_refs(st);
            for (const auto& r: refs) {
                if (!key.empty() && rel_key(r.schema, r.name) == key) return made(uint32_t(r.oid));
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
                for (const auto& r: refs) {
                    if (r.schema == sc && r.name == parts.back()) return made(uint32_t(r.oid));
                }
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
            if (auto ty = type_of_name(n)) return made(pg_type_oid(*ty));
            return sql_error("42704", std::format("type \"{}\" does not exist", text));
        }
        case TypeId::regproc: {
            const auto& n = parts.back();
            if (parts.size() > 2 || (parts.size() == 2 && parts[0] != "pg_catalog")) {
                return sql_error("42883", std::format("function \"{}\" does not exist", text));
            }
            for (const auto& p: pg_procs()) {
                if (p.name == n) return made(p.oid);
            }
            return sql_error("42883", std::format("function \"{}\" does not exist", text));
        }
        default: break;
    }
    return sql_error("XX000", "not a reg type");
}

Expected<Value> eval(const BExpr& e, RowRef row, Ctx& ctx)
{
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
            char esc = '\\';
            bool has_esc = true;
            if (e.args.size() > 2) {
                LOGOS_TRY(auto ev, eval(*e.args[2], row, ctx));
                if (ev.null) return Value::null_of(TypeId::boolean);
                if (ev.s.size() > 1) {
                    return sql_error("22025", "invalid escape string");
                }
                has_esc = !ev.s.empty();
                esc = has_esc ? ev.s[0] : 0;
            }
            if (s.null || p.null) {
                return Value::null_of(TypeId::boolean);
            }
            bool r;
            if (e.flag) r = like(lower_ascii(s.s), lower_ascii(p.s), esc, has_esc);
            else r = like(s.s, p.s, esc, has_esc);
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
                if (!nulls && r->set.find(RowRef(xs.data(), k)) >= 0) return Value::of_bool(!e.negated);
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
                    Row y(k);
                    for (size_t i = 0; i < r->set.size() && !unknown; i++) {
                        r->set.rows().decode(i, y);
                        check(RowRef(y.data(), k));
                    }
                }
                if (unknown) return Value::null_of(TypeId::boolean);
                return Value::of_bool(e.negated);
            }
            LOGOS_TRY(auto x, eval(*e.lhs, row, ctx));
            LOGOS_TRY(auto* r, sub_result(e, row, ctx));
            if (e.flag) {
                // x op ANY (negated: ALL) of the subquery's values.
                const bool all = e.negated;
                if (r->set.size() == 0 && !r->has_null) return Value::of_bool(all);
                if (x.null) return Value::null_of(TypeId::boolean);
                Value v;
                for (size_t i = 0; i < r->set.size(); i++) {
                    r->set.rows().decode(i, std::span<Value>(&v, 1));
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
                    if (all && !b) return Value::of_bool(false);
                    if (!all && b) return Value::of_bool(true);
                }
                if (r->has_null) return Value::null_of(TypeId::boolean);
                return Value::of_bool(all);
            }
            if (r->set.size() == 0 && !r->has_null) {
                return Value::of_bool(e.negated);
            }
            if (x.null) {
                return Value::null_of(TypeId::boolean);
            }
            if (r->set.find(RowRef(&x, 1)) >= 0) {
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
        default: break;
    }

    // Strict functions: NULL in, NULL out.
    Value av[6];
    const size_t n = e.args.size();
    for (size_t i = 0; i < n && i < 6; i++) {
        LOGOS_TRY(av[i], eval(*e.args[i], row, ctx));
        if (av[i].null) {
            if (e.fn == Fn::nullif && i == 1) break;
            return Value::null_of(e.type.id);
        }
    }
    const Value& a = av[0];
    const Value& b = av[1];
    const TypeId t = e.type.id;

    switch (e.fn) {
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
                    const auto& path = ctx.st->search_path();
                    if (implicit && std::ranges::find(path, std::string_view("pg_catalog")) == path.end()) found.push_back("pg_catalog");
                    for (const auto& s: path) {
                        const std::string n = s == "$user" ? user : s;
                        if (ctx.st->schema_oid(n)) found.push_back(n);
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
        case Fn::set_config: {
            // is_local's undoing at the transaction's end is not had: as SET.
            if (!ctx.session) return sql_error("0A000", "no session here");
            LOGOS_TRY_VOID(ctx.session->set(a.s, b.s));
            LOGOS_TRY(auto v, ctx.session->show(a.s));
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(v)));
        }
        case Fn::reg_in: return reg_in(a, t, ctx);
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
            const auto refs = relation_refs(*ctx.st);
            for (const auto& r: refs) {
                if (r.oid != uint64_t(a.i)) continue;
                for (uint64_t s: ctx.st->search_schema_oids()) {
                    for (const auto& o: refs) {
                        if (o.schema == s && o.name == r.name) return Value::of_bool(s == r.schema);
                    }
                }
                return Value::of_bool(false);
            }
            return Value::null_of(TypeId::boolean);
        }
        case Fn::type_is_visible: return type_of_oid(uint32_t(a.i)) ? Value::of_bool(true) : Value::null_of(TypeId::boolean);
        case Fn::pg_get_constraintdef: {
            if (!ctx.st) return sql_error("0A000", "no catalog here");
            auto d = constraint_definition(*ctx.st, uint64_t(a.i));
            if (!d) return Value::null_of(TypeId::text);
            return Value::of_text(TypeId::text, ctx.pool.keep(std::move(*d)));
        }
        case Fn::function_args: {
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
        case Fn::function_result: {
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
            const int w = t == TypeId::int2 ? 16 : t == TypeId::int4 ? 32 : 64;
            const int k = int(b.i & (w - 1));
            if (e.fn == Fn::bit_shr) return Value::of_int(t, a.i >> k);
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
            return arith(e.fn, t, a, b);
        case Fn::neg:
            if (is_integer(t)) return int_result(t, -__int128(a.i));
            if (is_float(t)) return Value::of_float(t, -a.f);
            return Value::of_numeric(neg(a.n));
        case Fn::abs:
            if (is_integer(t)) return int_result(t, a.i < 0 ? -__int128(a.i) : __int128(a.i));
            if (is_float(t)) return Value::of_float(t, std::fabs(a.f));
            return Value::of_numeric(abs(a.n));
        case Fn::sign:
            if (t == TypeId::numeric) return Value::of_numeric(Numeric::of_int(a.n.sign()));
            return Value::of_float(t, a.f > 0 ? 1.0 : a.f < 0 ? -1.0 : 0.0);
        case Fn::round:
        case Fn::trunc: {
            if (t == TypeId::numeric) {
                const int32_t scale = n > 1 ? int32_t(b.i) : 0;
                LOGOS_TRY(auto r, numeric_round(a.n, scale, e.fn == Fn::trunc));
                return Value::of_numeric(r);
            }
            return Value::of_float(t, e.fn == Fn::round ? std::rint(a.f) : std::trunc(a.f));
        }
        case Fn::ceil:
        case Fn::floor: {
            if (t == TypeId::numeric) {
                LOGOS_TRY(auto r, numeric_round(a.n, 0, true));
                if (e.fn == Fn::ceil && compare(r, a.n) < 0) {
                    LOGOS_TRY(r, add(r, Numeric::of_int(1)));
                }
                if (e.fn == Fn::floor && compare(r, a.n) > 0) {
                    LOGOS_TRY(r, sub(r, Numeric::of_int(1)));
                }
                return Value::of_numeric(r);
            }
            return Value::of_float(t, e.fn == Fn::ceil ? std::ceil(a.f) : std::floor(a.f));
        }
        case Fn::sqrt:
        case Fn::exp:
        case Fn::ln: {
            const double x = t == TypeId::numeric ? a.n.to_double() : a.f;
            if (e.fn == Fn::sqrt && x < 0) return sql_error("2201F", "cannot take square root of a negative number");
            if (e.fn == Fn::ln && x <= 0) {
                return sql_error("2201E", x == 0 ? "cannot take logarithm of zero" : "cannot take logarithm of a negative number");
            }
            const double r = e.fn == Fn::sqrt ? std::sqrt(x) : e.fn == Fn::exp ? std::exp(x) : std::log(x);
            if (t == TypeId::numeric) {
                auto nr = Numeric::of_double(r);
                if (!nr) return sql_error("22003", "value overflows numeric format");
                return Value::of_numeric(*nr);
            }
            return Value::of_float(t, r);
        }
        case Fn::concat: return Value::of_text(TypeId::text, ctx.pool.keep(std::string(a.s) + std::string(b.s)));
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
            std::string_view s = a.s;
            if (e.fn != Fn::rtrim) {
                while (!s.empty() && chars.find(s.front()) != std::string_view::npos) s.remove_prefix(1);
            }
            if (e.fn != Fn::ltrim) {
                while (!s.empty() && chars.find(s.back()) != std::string_view::npos) s.remove_suffix(1);
            }
            return Value::of_text(TypeId::text, s);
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
            if (a.s.size() * size_t(b.i) > (size_t(1) << 30)) return sql_error("54000", "requested length too large");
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
        case Fn::now_fn: {
            const int64_t x = now_of(ctx);
            if (t == TypeId::date) return Value::of_int(t, x >= 0 ? x / USECS_PER_DAY : -((-x + USECS_PER_DAY - 1) / USECS_PER_DAY));
            return Value::of_int(t, x);
        }
        case Fn::date_pli:
        case Fn::date_mii: {
            if (!date_finite(a.i)) return Value::of_int(TypeId::date, a.i);
            const int64_t d = e.fn == Fn::date_pli ? a.i + b.i : a.i - b.i;
            if (d < -2451545 || d > 2147483494LL - 2451545) return sql_error("22008", "date out of range");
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
            return Value::of_int(TypeId::date, days_of(y, int(b.i), int(av[2].i)));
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
            return Value::of_int(t, us);
        }
        case Fn::to_timestamp: {
            if (std::isinf(a.f)) return Value::of_int(TypeId::timestamptz, a.f > 0 ? TS_NOEND : TS_NOBEGIN);
            if (std::isnan(a.f)) return sql_error("22008", "timestamp cannot be NaN");
            const double us = std::rint(a.f * double(USECS_PER_SEC)) + double(UNIX_EPOCH_DAYS * USECS_PER_DAY);
            if (us < -9.2e18 || us > 9.2e18) return sql_error("22008", std::format("timestamp out of range: \"{}\"", a.f));
            return Value::of_int(TypeId::timestamptz, int64_t(us));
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
        case Fn::justify_days: return Value::of_interval(sql::justify_days(a.iv));
        case Fn::justify_hours: return Value::of_interval(sql::justify_hours(a.iv));
        case Fn::justify_interval: return Value::of_interval(sql::justify_interval(a.iv));
        case Fn::bytea_concat: return Value::of_text(TypeId::bytea, ctx.pool.keep(std::string(a.s) + std::string(b.s)));
        case Fn::octet_length: return Value::of_int(TypeId::int4, int64_t(a.s.size()));
        case Fn::relation_size: {
            if (!ctx.st) return sql_error("0A000", "no relations here");
            if (a.type == TypeId::oid) {
                // By OID, PostgreSQL's: NULL for no relation; a view has no storage,
                // nor a key's index that is the table's own order (T-f).
                for (const auto& r: relation_refs(*ctx.st)) {
                    if (r.oid != uint64_t(a.i)) continue;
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
            if (b.n.sign() == 0) return sql_error("22012", "division by zero");
            LOGOS_TRY(auto q, div(a.n, b.n));
            LOGOS_TRY(auto r, q.rescale(q.scale));
            // Truncated toward zero, scale 0.
            Numeric t = r;
            while (t.scale > 0) {
                t.coef /= 10;
                t.scale--;
            }
            return Value::of_numeric(t);
        }
        case Fn::gcd:
        case Fn::lcm: {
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
            const double x = e.fn == Fn::log ? a.f : b.f;
            if (x <= 0) return sql_error("2201E", x == 0 ? "cannot take logarithm of zero" : "cannot take logarithm of a negative number");
            if (e.fn == Fn::log) return Value::of_float(TypeId::float8, std::log10(x));
            if (a.f <= 0) return sql_error("2201E", a.f == 0 ? "cannot take logarithm of zero" : "cannot take logarithm of a negative number");
            if (a.f == 1) return sql_error("22012", "division by zero");
            return Value::of_float(TypeId::float8, std::log(x) / std::log(a.f));
        }
        case Fn::cbrt: return Value::of_float(TypeId::float8, std::cbrt(a.f));
        case Fn::degrees: return Value::of_float(TypeId::float8, a.f * (180.0 / M_PI));
        case Fn::radians: return Value::of_float(TypeId::float8, a.f * (M_PI / 180.0));
        case Fn::pi: return Value::of_float(TypeId::float8, M_PI);
        case Fn::regex:
        case Fn::regex_i: {
            LOGOS_TRY(const std::regex* re, cached_regex(b.s, e.fn == Fn::regex_i));
            return Value::of_bool(std::regex_search(a.s.begin(), a.s.end(), *re));
        }
        case Fn::position: {
            const auto p = a.s.find(b.s);
            if (p == std::string_view::npos) return Value::of_int(TypeId::int4, 0);
            return Value::of_int(TypeId::int4, int64_t(utf8_length(a.s.substr(0, p)) + 1));
        }
        case Fn::nullif: {
            if (!b.null && compare(a, b) == 0) return Value::null_of(t);
            return a;
        }
        default: break;
    }
    return sql_error("XX000", "a function of no implementation");
}

}
