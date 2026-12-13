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

// The plan's interpreter (docs/sql-engine-design.md, 6.1 and 7): an operator
// pushes its rows into its consumer's sink; a sink answers whether it wants
// more, so LIMIT and EXISTS stop the producers. Joins build a hash table of
// their right side (its equalities' keys) or loop over it; aggregation hashes
// its groups; sort, set operations and recursion materialize. Whatever is kept
// beyond a call of a sink is kept in Writ batches (6.3): `Rows`, `RowSet`.

#include "engine.hpp"
#include "gin.hpp"
#include "pg_regex.hpp"
#include <memoria/sql/array.hpp>
#include <memoria/sql/record.hpp>
#include "relation.hpp"
#include <memoria/fibers/fibers.hpp>

#include <algorithm>
#include <cmath>
#include <vector>
#include <format>

namespace memoria::sql {

namespace {

// generate_series_step_numeric's checks: NaN and the infinities are no bound
// or step (22023).
Expected<void> series_bounds(const Numeric& from, const Numeric& to, const Numeric& step)
{
    const std::pair<const Numeric*, const char*> parts[] = {{&from, "start value"}, {&to, "stop value"}, {&step, "step size"}};
    for (const auto& [n, what]: parts) {
        if (n->is_special()) {
            return sql_error("22023", std::format("{} cannot be {}", what, n->is_nan() ? "NaN" : "infinity"));
        }
    }
    return {};
}

// An interval's direction: its span's sign (a month 30 days).
int interval_sign(Interval v) noexcept
{
    const __int128 s = interval_span(v);
    return s > 0 ? 1 : s < 0 ? -1 : 0;
}


// The non-finite inputs of an exact float sum (fsum_add).
struct FSumSpecial {
    bool any{};
    double sum{};
};

struct AggState {
    int64_t count{};
    __int128 isum{};
    Numeric nsum{};
    double fsum{};
    uint64_t usum{};    // Datalog's sum of integers: wrapping
    Value best;         // its string in the statement's pool
    Row witness;        // dl_min, dl_max: the extremum's row's witnesses
    // Q6's (6.5, R6)
    __int128 isum2{};   // variances of integers: the sum of squares (past 127 bits, the rest in nsum2)
    bool spilled{};     // nsum2 holds integer squares
    Numeric nsum2{};    // of numerics
    double fsum2{};     // of floats: Youngs-Cramer's Sxx, as PostgreSQL's float8_accum
    bool flag{};        // bool_and, bool_or
    std::string text;   // string_agg; array_agg: the array's bytes (its header kept current)
    std::string skipped;   // json_object_agg_unique_strict's: the keys of the NULLs skipped
    // Datalog's sums of floats (sum, mean): exact, Shewchuk's partials (Python's
    // math.fsum), so the result does not depend on the rows' order, which the
    // incremental mode changes (docs/sql-engine-design.md, 5.2.1, V7).
    std::vector<long double> fparts;
    FSumSpecial fspecial;
};

namespace {

// Shewchuk's partials in long double: its exponent's range (15 bits) holds
// any sum of doubles, so no partial overflows where the sum of the doubles
// does not (Q-R28: 1e308 + 9e307 - 1e308 was inf; the exact 9e307). The
// non-finite inputs are summed apart (Python's special_sum).
void fsum_add(std::vector<long double>& parts, FSumSpecial& special, double v)
{
    if (!std::isfinite(v)) {
        special.any = true;
        special.sum += v;
        return;
    }
    long double x = v;
    size_t i = 0;
    for (long double y: parts) {
        if (std::fabs(x) < std::fabs(y)) std::swap(x, y);
        const long double hi = x + y;
        const long double lo = y - (hi - x);
        if (lo != 0.0L) parts[i++] = lo;
        x = hi;
    }
    parts.resize(i);
    parts.push_back(x);
}

// The partials' sum as a double, correctly rounded (half to even): each
// long double partial split into two doubles exactly, those summed by
// Shewchuk's algorithm in double. A partial beyond the doubles' range is the
// sum's overflow (the others are below its ulp).
double fsum_result(const std::vector<long double>& lparts, const FSumSpecial& special)
{
    if (special.any) return special.sum;
    std::vector<double> parts;
    for (long double p: lparts) {
        const double d1 = double(p);
        if (std::isinf(d1)) return d1;
        const double d2 = double(p - static_cast<long double>(d1));
        for (double x: {d2, d1}) {
            if (x == 0.0) continue;
            size_t i = 0;
            for (double y: parts) {
                if (std::abs(x) < std::abs(y)) std::swap(x, y);
                const double hi = x + y;
                const double lo = y - (hi - x);
                if (lo != 0.0) parts[i++] = lo;
                x = hi;
            }
            parts.resize(i);
            parts.push_back(x);
        }
    }
    size_t n = parts.size();
    if (n == 0) return 0.0;
    double hi = parts[--n], lo = 0.0;
    while (n > 0) {
        const double x = hi;
        const double y = parts[--n];
        hi = x + y;
        lo = y - (hi - x);
        if (lo != 0.0) break;
    }
    if (n > 0 && ((lo < 0 && parts[n - 1] < 0) || (lo > 0 && parts[n - 1] > 0))) {
        const double y = lo * 2;
        const double x = hi + y;
        if (y == x - hi) hi = x;
    }
    return hi;
}

// The mean: the sum over the count; a sum beyond the doubles' range divided
// in long double (Q-R28: the mean of 1e308 and 1.7e308 was inf).
double fmean_result(const std::vector<long double>& parts, const FSumSpecial& special, int64_t count)
{
    const double sum = fsum_result(parts, special);
    if (special.any || std::isfinite(sum)) return sum / double(count);
    long double total = 0;
    for (long double p: parts) total += p;
    return double(total / static_cast<long double>(count));
}

}

// A DISTINCT aggregate's seen values: (group, value) pairs of all its groups.
struct Seen {
    RowSet set;
};

// Whether the value became the group's extremum (its witnesses are taken then).
Expected<bool> accumulate_dl(const AggSpec& a, AggState& s, const Value& v, TextPool& pool)
{
    if (a.fn == AggFn::dl_count && !a.arg) {
        s.count++;
        return false;
    }
    if (v.null) {
        return false;   // the target failed: the row is not counted
    }
    s.count++;
    switch (a.fn) {
        case AggFn::dl_count: return false;
        case AggFn::dl_sum:
            if (is_float(v.type)) fsum_add(s.fparts, s.fspecial, v.f);
            else s.usum += uint64_t(v.i);
            return false;
        case AggFn::dl_mean:
            fsum_add(s.fparts, s.fspecial, is_float(v.type) ? v.f : v.type == TypeId::ubigint ? double(uint64_t(v.i)) : double(v.i));
            return false;
        case AggFn::dl_min:
        case AggFn::dl_max: {
            // The first of equal extrema stays (Q2's, Soufflé's).
            const bool better = s.count == 1 || (a.fn == AggFn::dl_min ? compare(v, s.best) < 0 : compare(v, s.best) > 0);
            if (better) s.best = own(v, pool);
            return better;
        }
        default: return false;
    }
}

// array_agg's step: memoria/sql/array.hpp's bytes, NULLs kept, the header's
// count kept current (a window's running aggregate reads it after each row).
// Out of line: inlined, it costs every aggregate's step a longer prologue
// (sql_bench's group, +3.7 instructions a step).
[[gnu::noinline]] void array_agg_push(std::string& bytes, TypeId elem, const Value& v, int64_t count)
{
    if (bytes.empty()) {
        bytes.assign(5, '\0');
        bytes[0] = char(uint8_t(elem));
    }
    detail::put_value(bytes, elem, v);
    const auto n = uint32_t(count);
    std::memcpy(bytes.data() + 1, &n, 4);
}

Expected<void> accumulate(const AggSpec& a, AggState& s, const Value& v, Seen* seen, int64_t group, TextPool& pool,
                          const Value* v2 = nullptr, std::span<const Value> raw = {})
{
    if (a.fn == AggFn::count_star) {
        s.count++;
        return {};
    }
    if (v.null) {
        if (a.fn != AggFn::array_agg && a.fn != AggFn::json_agg && a.fn != AggFn::json_object_agg) return {};
    }
    if (a.distinct) {
        // A json aggregate's DISTINCT is of its arguments (AggSpec::raw).
        Value key[3] = {Value::of_int(TypeId::int8, group), v, Value{}};
        size_t n = 2;
        if (!raw.empty()) {
            for (size_t i = 0; i < raw.size(); i++) key[1 + i] = raw[i];
            n = 1 + raw.size();
        }
        LOGOS_TRY(bool fresh, seen->set.insert(std::span<const Value>(key, n)));
        if (!fresh) {
            return {};
        }
    }
    s.count++;
    switch (a.fn) {
        case AggFn::sum:
        case AggFn::avg:
            if (is_integer(v.type)) {
                s.isum += v.i;
            }
            else if (is_float(v.type)) {
                // PostgreSQL's float8pl: an overflow of finite values (Q-R6);
                // sum(float4) is float4pl's, in float4 (Q-R33: 3e38 + 3e38).
                double n = s.fsum + v.f;
                if (v.type == TypeId::float4 && a.fn == AggFn::sum) n = double(float(n));
                if (std::isinf(n) && std::isfinite(s.fsum) && std::isfinite(v.f)) {
                    return sql_error("22003", "value out of range: overflow");
                }
                // avg's transition is float8_accum: its Sxx's overflow too
                // (Q-R34: avg of 1e200 and 1 was 5e+199, PostgreSQL's 22003).
                if (a.fn == AggFn::avg && s.count > 1) {
                    const double t = v.f * double(s.count) - n;
                    const double sxx = s.fsum2 + t * t / (double(s.count) * double(s.count - 1));
                    if ((std::isinf(n) || std::isinf(sxx)) && !std::isinf(s.fsum) && !std::isinf(v.f)) {
                        return sql_error("22003", "value out of range: overflow");
                    }
                    s.fsum2 = sxx;
                }
                // sum's state starts at its first value, -0 kept (float8pl's
                // initial NULL); avg's at 0 (float8_accum's).
                s.fsum = s.count == 1 && a.fn == AggFn::sum ? v.f : n;
            }
            else {
                LOGOS_TRY(s.nsum, accum_add(s.nsum, v.n, pool));
            }
            break;
        // PostgreSQL's numeric_larger and the others: of equal values the
        // later (Q-R31: max of 3 and 3.000 is 3.000).
        case AggFn::min:
            if (s.best.null || compare(v, s.best) <= 0) s.best = own(v, pool);
            break;
        case AggFn::max:
            if (s.best.null || compare(v, s.best) >= 0) s.best = own(v, pool);
            break;
        case AggFn::string_agg:
            // PostgreSQL's StringInfo bound, MaxAllocSize (Q-R8).
            if (s.text.size() + v.s.size() + (v2 && !v2->null ? v2->s.size() : 0) > (size_t(1) << 30) - 1) {
                return sql_error("54000", "out of memory: string_agg's result is larger than 1 GB");
            }
            if (s.count > 1 && v2 && !v2->null) s.text.append(v2->s);
            s.text.append(v.s);
            break;
        case AggFn::array_agg:
            array_agg_push(s.text, a.type.elem, v, s.count);
            break;
        case AggFn::json_agg: {
            // a.arg is to_json(x): x's type its args[1]'s.
            const TypeId xt = a.arg->args.size() > 1 ? a.arg->args[1]->type.id : TypeId::unknown;
            json_agg_step(s.text, v, xt == TypeId::array || xt == TypeId::record, a.json_flags & JsonAggStrict);
            break;
        }
        case AggFn::json_object_agg: {
            LOGOS_TRY_VOID(json_object_agg_step(s.text, v, v2 ? *v2 : Value::null_of(TypeId::json), a.json_flags & JsonAggStrict,
                                                a.type.id == TypeId::jsonb,
                                                (a.json_flags & JsonAggUnique) ? &s.skipped : nullptr));
            break;
        }
        case AggFn::bool_and: s.flag = s.count == 1 ? v.b : s.flag && v.b; break;
        case AggFn::bool_or: s.flag = s.count == 1 ? v.b : s.flag || v.b; break;
        case AggFn::var_samp:
        case AggFn::var_pop:
        case AggFn::stddev_samp:
        case AggFn::stddev_pop:
            if (is_float(v.type)) {
                // PostgreSQL's float8_accum (Youngs-Cramer): an overflow of
                // finite values 22003, an infinite or NaN input Sxx NaN (Q-R33:
                // Infinity's variance was Infinity, one row's 0).
                const double sx = s.fsum + v.f;
                if (s.count > 1) {
                    const double t = v.f * double(s.count) - sx;
                    double sxx = s.fsum2 + t * t / (double(s.count) * double(s.count - 1));
                    if (std::isinf(sx) || std::isinf(sxx)) {
                        if (!std::isinf(s.fsum) && !std::isinf(v.f)) {
                            return sql_error("22003", "value out of range: overflow");
                        }
                        sxx = std::numeric_limits<double>::quiet_NaN();
                    }
                    s.fsum2 = sxx;
                }
                else if (!std::isfinite(v.f)) {
                    s.fsum2 = std::numeric_limits<double>::quiet_NaN();
                }
                s.fsum = sx;
            }
            else if (is_integer(v.type)) {
                s.isum += v.i;
                // A square fits 127 bits, their sum may not: the overflow
                // spills to numeric (Q-R33: three values near 2^63 wrapped).
                const __int128 sq = __int128(v.i) * v.i;
                if (__builtin_add_overflow(s.isum2, sq, &s.isum2)) {
                    LOGOS_TRY(s.nsum2, accum_add(s.nsum2, Numeric::of_i128(s.isum2 - sq, pool), pool));
                    s.isum2 = sq;
                    s.spilled = true;
                }
            }
            else {
                LOGOS_TRY(s.nsum, accum_add(s.nsum, v.n, pool));
                LOGOS_TRY(s.nsum2, accum_add_square(s.nsum2, v.n, pool));
            }
            break;
        default: break;
    }
    return {};
}

Expected<Value> variance_of(const AggSpec& a, const AggState& s, TextPool& pool)
{
    const bool samp = a.fn == AggFn::var_samp || a.fn == AggFn::stddev_samp;
    const bool root = a.fn == AggFn::stddev_samp || a.fn == AggFn::stddev_pop;
    if (s.count == 0 || (samp && s.count < 2)) return Value::null_of(a.type.id);
    if (a.type.id == TypeId::float8) {
        double var = s.fsum2 / double(samp ? s.count - 1 : s.count);
        return Value::of_float(TypeId::float8, root ? std::sqrt(var) : var);
    }
    Numeric sx = s.nsum, sx2 = s.nsum2;
    if (is_integer(a.arg->type.id)) {
        sx = Numeric::of_i128(s.isum, pool);
        sx2 = Numeric::of_i128(s.isum2, pool);
        if (s.spilled) {
            LOGOS_TRY(sx2, accum_add(s.nsum2, sx2, pool));
        }
    }
    LOGOS_TRY(auto r, variance(s.count, sx, sx2, samp, root, pool));
    return Value::of_numeric(r);
}

Expected<Value> result(const AggSpec& a, const AggState& s, TextPool& pool)
{
    switch (a.fn) {
        case AggFn::dl_count: return Value::of_int(TypeId::int8, s.count);
        case AggFn::dl_sum:
            if (is_float(a.type.id)) return Value::of_float(TypeId::float8, fsum_result(s.fparts, s.fspecial));
            return Value::of_int(a.type.id, int64_t(s.usum));
        case AggFn::dl_mean:
            if (!s.count) return Value::null_of(TypeId::float8);
            return Value::of_float(TypeId::float8, fmean_result(s.fparts, s.fspecial, s.count));
        case AggFn::dl_min:
        case AggFn::dl_max:
            return s.count ? s.best : Value::null_of(a.type.id);
        case AggFn::count_star:
        case AggFn::count:
            return Value::of_int(TypeId::int8, s.count);
        case AggFn::string_agg:
            if (!s.count) return Value::null_of(TypeId::text);
            return Value::of_text(TypeId::text, s.text);   // a view into the state: owned by the caller's copy
        case AggFn::json_agg:
        case AggFn::json_object_agg:
            if (!s.count) return Value::null_of(a.type.id);
            return json_agg_result(s.text, a.fn == AggFn::json_object_agg, a.json_flags & JsonAggUnique, a.type.id, pool, s.skipped);
        case AggFn::array_agg:
            if (!s.count) return Value::null_of(TypeId::array);
            return Value::of_text(TypeId::array, s.text);   // a view into the state, as string_agg's
        case AggFn::bool_and:
        case AggFn::bool_or:
            return s.count ? Value::of_bool(s.flag) : Value::null_of(TypeId::boolean);
        case AggFn::var_samp:
        case AggFn::var_pop:
        case AggFn::stddev_samp:
        case AggFn::stddev_pop:
            return variance_of(a, s, pool);
        case AggFn::min:
        case AggFn::max:
            return s.count ? s.best : Value::null_of(a.type.id);
        case AggFn::sum: {
            if (!s.count) return Value::null_of(a.type.id);
            const TypeId at = a.arg->type.id;
            if (is_integer(at)) {
                if (a.type.id == TypeId::int8) {
                    if (s.isum > INT64_MAX || s.isum < INT64_MIN) return sql_error("22003", "bigint out of range");
                    return Value::of_int(TypeId::int8, int64_t(s.isum));
                }
                return Value::of_numeric(Numeric::of_i128(s.isum, pool));
            }
            if (is_float(at)) return Value::of_float(a.type.id, a.type.id == TypeId::float4 ? double(float(s.fsum)) : s.fsum);
            LOGOS_TRY(auto sum, checked(s.nsum, pool));   // the running sum is unbounded
            return Value::of_numeric(sum);
        }
        case AggFn::avg: {
            if (!s.count) return Value::null_of(a.type.id);
            const TypeId at = a.arg->type.id;
            if (is_float(at)) return Value::of_float(TypeId::float8, s.fsum / double(s.count));
            Numeric sum = s.nsum;
            if (is_integer(at)) {
                sum = Numeric::of_i128(s.isum, pool);
            }
            LOGOS_TRY(auto r, div(sum, Numeric::of_int(s.count), pool));
            return Value::of_numeric(r);
        }
    }
    return Value{};
}

// The sink of a materialization.
Sink collect(Rows& rows)
{
    return [&rows](RowRef r) -> Expected<bool> {
        LOGOS_TRY(uint32_t n, rows.append(r));
        (void)n;
        return true;
    };
}

std::vector<SqlType> concat(const std::vector<SqlType>& a, std::span<const BExprP> b)
{
    std::vector<SqlType> r = a;
    for (const auto& e: b) r.push_back(e->type);
    return r;
}

std::vector<SqlType> types_of(std::span<const BExprP> b)
{
    return concat({}, b);
}

// ---- window functions (6.5)

bool is_nan_key(const Value& v)
{
    return !v.null && ((is_float(v.type) && std::isnan(v.f)) || (v.type == TypeId::numeric && v.n.is_nan()));
}

// A RANGE frame's bound: the order key moved by the offset; nullopt when
// beyond the type's range (every row is on its side).
Expected<std::optional<Value>> moved(const Value& v, const Value& n, int dir, bool& every, TextPool& pool)
{
    every = false;
    if (is_integer(v.type)) {
        const __int128 t = __int128(v.i) + __int128(dir) * n.i;
        if (t > INT64_MAX || t < INT64_MIN) return std::optional<Value>{};
        return std::optional<Value>{Value::of_int(TypeId::int8, int64_t(t))};
    }
    if (is_float(v.type)) {
        const double t = v.f + double(dir) * (is_float(n.type) ? n.f : double(n.i));
        // An infinite key moved by an infinite offset against it: every
        // row is in the frame on this side (PostgreSQL's
        // in_range_float8_float8; Q-R11: NaN, no rows).
        if (std::isnan(t) && !std::isnan(v.f)) {
            every = true;
            return std::optional<Value>{};
        }
        return std::optional<Value>{Value::of_float(TypeId::float8, t)};
    }
    // An infinite key moved by an infinite offset against it: every row, as
    // a float's (Q-R33: NaN, no rows).
    if (v.n.is_inf() && n.n.is_inf() && (v.n.sign() > 0) != (dir > 0)) {
        every = true;
        return std::optional<Value>{};
    }
    // Past numeric's range: every row, as an integer's (Q-R11: 22003).
    auto r = dir > 0 ? add(v.n, n.n, pool) : sub(v.n, n.n, pool);
    if (!r) return std::optional<Value>{};
    return std::optional<Value>{Value::of_numeric(*r)};
}

Expected<Value> frame_offset(const WinBound& b, Ctx& ctx, bool start)
{
    LOGOS_TRY(auto v, eval(*b.n, RowRef{}, ctx));
    const char* which = start ? "starting" : "ending";
    if (v.null) {
        return sql_error("22004", std::format("frame {} offset must not be null", which));
    }
    const bool neg = is_integer(v.type) ? v.i < 0 : is_float(v.type) ? v.f < 0 || std::isnan(v.f) : v.n.sign() < 0;
    if (neg) {
        return sql_error("22013", std::format("frame {} offset must not be negative", which));
    }
    return v;
}

// One window function over the rows' order `idx` (sorted by its partition and
// order): its value per row, in `out` by the row's number.
Expected<void> window_values(const WinSpec& ws, const Rows& kv, std::span<const uint32_t> idx, Ctx& ctx,
                             std::vector<Value>& out)
{
    using ast::BoundKind;
    const size_t np = ws.partition.size(), no = ws.order.size();
    const size_t a0 = np + no;   // the arguments' first column
    Value off_start, off_end;
    if (ws.start.n) {
        LOGOS_TRY(off_start, frame_offset(ws.start, ctx, true));
    }
    if (ws.end.n) {
        LOGOS_TRY(off_end, frame_offset(ws.end, ctx, false));
    }

    auto same_cols = [&](uint32_t a, uint32_t b, size_t from, size_t to) {
        for (size_t c = from; c < to; c++) {
            const auto o = kv.order(a, b, c);
            if (o.nulls == 3) continue;
            if (o.nulls || o.cmp) return false;
        }
        return true;
    };

    std::vector<uint32_t> gs, ge, gno;   // a row's peer group: start, end, number
    std::vector<uint32_t> gstarts;        // each group's start
    AggState st;
    for (size_t ps = 0; ps < idx.size();) {
        size_t pe = ps + 1;
        while (pe < idx.size() && same_cols(idx[ps], idx[pe], 0, np)) pe++;
        const size_t m = pe - ps;
        const std::span<const uint32_t> part = idx.subspan(ps, m);
        auto arg = [&](size_t pos, size_t k) { return kv.cell(part[pos], a0 + k); };
        gs.assign(m, 0);
        ge.assign(m, 0);
        gno.assign(m, 0);
        gstarts.clear();
        for (size_t i = 0; i < m;) {
            size_t j = i + 1;
            while (j < m && same_cols(part[i], part[j], np, np + no)) j++;
            for (size_t k = i; k < j; k++) {
                gs[k] = uint32_t(i);
                ge[k] = uint32_t(j);
                gno[k] = uint32_t(gstarts.size());
            }
            gstarts.push_back(uint32_t(i));
            i = j;
        }
        const size_t ngroups = gstarts.size();
        auto group_start = [&](int64_t g) -> size_t {
            if (g < 0) return 0;
            return size_t(g) >= ngroups ? m : gstarts[size_t(g)];
        };

        // RANGE with an offset: the bound's position by the order key.
        auto range_pos = [&](size_t pos, const Value& n, int sign, bool after) -> Expected<size_t> {
            const Value key = kv.cell(part[pos], np);
            if (key.null) return size_t(after ? ge[pos] : gs[pos]);
            const int dir = ws.desc[0] ? -1 : 1;
            bool every = false;
            LOGOS_TRY(auto t, moved(key, n, sign * dir, every, ctx.pool));
            // The non-null rows' span of the partition.
            size_t lo = 0, hi = m;
            while (lo < m && kv.cell(part[lo], np).null) lo++;
            while (hi > lo && kv.cell(part[hi - 1], np).null) hi--;
            if (every) {
                // Every row, but the NaN ones, which sort past +Infinity and
                // are not reached from a key that is not NaN (PostgreSQL's
                // in_range; Q-R33).
                if (after == (dir > 0)) {
                    size_t e = after ? hi : lo;
                    if (after) { while (e > lo && is_nan_key(kv.cell(part[e - 1], np))) e--; }
                    else { while (e < hi && is_nan_key(kv.cell(part[e], np))) e++; }
                    return e;
                }
                return after ? hi : lo;
            }
            // Past the type's range: following past the end, preceding before
            // the start, in sort order whatever the direction (Q-R33: DESC
            // took the key's direction).
            if (!t) return size_t(sign > 0 ? hi : lo);
            // The first row past the bound: dir*cmp(key, t) > 0 (after) or >= 0.
            size_t a = lo, b = hi;
            while (a < b) {
                const size_t mid = (a + b) / 2;
                const int c = dir * compare(kv.cell(part[mid], np), *t);
                if (after ? c <= 0 : c < 0) a = mid + 1;
                else b = mid;
            }
            return a;
        };
        auto frame = [&](size_t pos) -> Expected<std::pair<size_t, size_t>> {
            if (ws.mode == ast::FrameMode::none) {
                return std::pair<size_t, size_t>{0, no ? ge[pos] : m};
            }
            auto bound = [&](const WinBound& b, const Value& n, bool end) -> Expected<size_t> {
                switch (b.kind) {
                    case BoundKind::unbounded_preceding: return size_t(0);
                    case BoundKind::unbounded_following: return m;
                    case BoundKind::current:
                        if (ws.mode == ast::FrameMode::rows) return pos + (end ? 1 : 0);
                        return size_t(end ? ge[pos] : gs[pos]);
                    case BoundKind::preceding:
                    case BoundKind::following: {
                        const int sign = b.kind == BoundKind::preceding ? -1 : 1;
                        if (ws.mode == ast::FrameMode::rows) {
                            const __int128 t = __int128(pos) + sign * __int128(n.i) + (end ? 1 : 0);
                            return size_t(t < 0 ? 0 : t > __int128(m) ? m : size_t(t));
                        }
                        if (ws.mode == ast::FrameMode::groups) {
                            const __int128 g = __int128(gno[pos]) + sign * __int128(n.i) + (end ? 1 : 0);
                            return group_start(g < 0 ? -1 : g > __int128(ngroups) ? int64_t(ngroups) : int64_t(g));
                        }
                        return range_pos(pos, n, sign, end);
                    }
                }
                return size_t(0);
            };
            LOGOS_TRY(size_t fs, bound(ws.start, off_start, false));
            LOGOS_TRY(size_t fe, bound(ws.end, off_end, true));
            return std::pair<size_t, size_t>{fs, std::max(fs, fe)};
        };

        const bool running = ws.fn == WinFn::aggregate &&
                             (ws.mode == ast::FrameMode::none || ws.start.kind == BoundKind::unbounded_preceding);
        st = AggState{};
        size_t added = 0;
        size_t ntile_from = SIZE_MAX;   // ntile's first row with a count
        for (size_t pos = 0; pos < m; pos++) {
            Value& r = out[part[pos]];
            switch (ws.fn) {
                case WinFn::row_number: r = Value::of_int(TypeId::int8, int64_t(pos + 1)); break;
                case WinFn::rank: r = Value::of_int(TypeId::int8, int64_t(gs[pos] + 1)); break;
                case WinFn::dense_rank: r = Value::of_int(TypeId::int8, int64_t(gno[pos] + 1)); break;
                case WinFn::percent_rank:
                    r = Value::of_float(TypeId::float8, m > 1 ? double(gs[pos]) / double(m - 1) : 0.0);
                    break;
                case WinFn::cume_dist: r = Value::of_float(TypeId::float8, double(ge[pos]) / double(m)); break;
                case WinFn::ntile: {
                    // PostgreSQL's: the count is the first row's that gives
                    // one, NULL before it (Q-R11: it was read on every row;
                    // Q-R33: a NULL first count made every row NULL). Its
                    // buckets count from that row, of the partition's size.
                    if (ntile_from == SIZE_MAX) {
                        if (arg(pos, 0).null) {
                            r = Value::null_of(TypeId::int4);
                            break;
                        }
                        ntile_from = pos;
                    }
                    const Value k = arg(ntile_from, 0);
                    if (k.i <= 0) return sql_error("22014", "argument of ntile must be greater than zero");
                    const size_t q = m / size_t(k.i), rem = m % size_t(k.i);
                    const size_t i = pos - ntile_from;
                    size_t b;
                    if (q == 0) b = i;
                    else if (i < rem * (q + 1)) b = i / (q + 1);
                    else b = rem + (i - rem * (q + 1)) / q;
                    r = Value::of_int(TypeId::int4, int64_t(b + 1));
                    break;
                }
                case WinFn::lag:
                case WinFn::lead: {
                    int64_t off = 1;
                    if (ws.args.size() > 1) {
                        const Value o = arg(pos, 1);
                        if (o.null) {
                            r = Value::null_of(ws.type.id);
                            break;
                        }
                        off = o.i;
                    }
                    const __int128 t = __int128(pos) + (ws.fn == WinFn::lag ? -__int128(off) : __int128(off));
                    if (t >= 0 && t < __int128(m)) r = own(arg(size_t(t), 0), ctx.pool);
                    else r = ws.args.size() > 2 ? own(arg(pos, 2), ctx.pool) : Value::null_of(ws.type.id);
                    break;
                }
                case WinFn::first_value:
                case WinFn::last_value:
                case WinFn::nth_value: {
                    LOGOS_TRY(auto f, frame(pos));
                    size_t at = f.first;
                    if (ws.fn == WinFn::last_value) at = f.second - 1;
                    if (ws.fn == WinFn::nth_value) {
                        const Value k = arg(pos, 1);
                        if (k.null) {
                            r = Value::null_of(ws.type.id);
                            break;
                        }
                        if (k.i <= 0) return sql_error("22016", "argument of nth_value must be greater than zero");
                        at = f.first + size_t(k.i) - 1;
                    }
                    r = f.first < f.second && at < f.second ? own(arg(at, 0), ctx.pool) : Value::null_of(ws.type.id);
                    break;
                }
                case WinFn::aggregate: {
                    LOGOS_TRY(auto f, frame(pos));
                    if (!running) {
                        st = AggState{};
                        added = f.first;
                    }
                    for (; added < f.second; added++) {
                        const Value v = ws.agg.arg ? arg(added, 0) : Value{};
                        LOGOS_TRY_VOID(accumulate(ws.agg, st, v, nullptr, 0, ctx.pool));
                    }
                    // The result may view the state (array_agg's, string_agg's
                    // text), which grows and is reset: the row's own copy
                    // (Q-R11: dangling views, a crash).
                    LOGOS_TRY(auto v, result(ws.agg, st, ctx.pool));
                    r = own(v, ctx.pool);
                    break;
                }
            }
        }
        ps = pe;
    }
    return {};
}

// A table read by an index (C5): the rows index_row_ids finds, in row-id
// order as a scan would give them.
Expected<bool> run_index_scan(const Plan& p, RowRef outer, Ctx& ctx, const Sink& sink)
{
    std::vector<int64_t> ids;
    bool stopped = false;
    if (p.gin) {
        // GIN (docs/sql-gin-design.md, G3): the query's entries' rows; with no entry
        // that restricts, every row (the table's scan).
        LOGOS_TRY(auto q, eval(*p.gin->query, outer, ctx));
        LOGOS_TRY(auto gq, gin_query(GinOpclass(p.gin->opclass), GinStrategy(p.gin->strategy), q));
        if (gq.mode == GinQuery::Mode::none) return true;
        if (gq.mode == GinQuery::Mode::scan) {
            LOGOS_TRY_VOID(ctx.st->stream(*p.table, [&](int64_t, RowRef row) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                LOGOS_TRY(bool more, sink(row));
                stopped = !more;
                return more;
            }, p.cols_used.get()));
            return !stopped;
        }
        LOGOS_TRY(ids, ctx.st->gin_lookup(p.index, gq));
    }
    else {
        LOGOS_TRY(ids, index_row_ids(*ctx.st, p.index, p.exprs, p.lo, p.lo_strict, p.hi, p.hi_strict, p.in_items, outer, ctx));
    }
    LOGOS_TRY_VOID(ctx.st->fetch(*p.table, ids, [&](int64_t, RowRef row) -> Expected<bool> {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        LOGOS_TRY(bool more, sink(row));
        stopped = !more;
        return more;
    }, p.cols_used.get()));
    return !stopped;
}

}

Expected<std::vector<int64_t>> index_row_ids(Storage& st, uint64_t ctr, const std::vector<BExprP>& eq,
                                             const BExprP& lo, bool lo_strict, const BExprP& hi, bool hi_strict,
                                             const std::vector<BExprP>& in_items, RowRef outer, Ctx& ctx)
{
    std::vector<int64_t> ids;
    Row key(eq.size());
    for (size_t i = 0; i < eq.size(); i++) {
        LOGOS_TRY(key[i], eval(*eq[i], outer, ctx));
        if (key[i].null) return ids;   // = NULL holds for no row
    }
    if (!in_items.empty()) {
        key.emplace_back();
        for (const auto& item: in_items) {
            LOGOS_TRY(key.back(), eval(*item, outer, ctx));
            if (key.back().null) continue;
            LOGOS_TRY(auto some, st.lookup(ctr, key));
            ids.insert(ids.end(), some.begin(), some.end());
        }
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        return ids;
    }
    Value lv, hv;
    if (lo) {
        LOGOS_TRY(lv, eval(*lo, outer, ctx));
    }
    if (hi) {
        LOGOS_TRY(hv, eval(*hi, outer, ctx));
    }
    LOGOS_TRY(ids, st.lookup(ctr, key, lo ? &lv : nullptr, lo_strict, hi ? &hv : nullptr, hi_strict));
    std::sort(ids.begin(), ids.end());
    return ids;
}

namespace {

Expected<int64_t> count_of(const BExprP& e, Ctx& ctx, std::string_view what)
{
    if (!e) return int64_t(-1);
    LOGOS_TRY(auto v, eval(*e, RowRef{}, ctx));
    if (v.null) return int64_t(-1);
    if (v.i < 0) {
        return sql_error(what == "LIMIT" ? "2201W" : "2201X", std::format("{} must not be negative", what));
    }
    return v.i;
}

}

// docs/sql-interrupt.md: 57014 once the statement's interrupt was
// requested or its deadline passed.
namespace {
std::atomic<int64_t> statement_slice_us{0};
std::atomic<void (*)()> statement_yield{nullptr};
}

void set_statement_slice(std::chrono::microseconds slice, void (*yield)()) noexcept
{
    statement_yield.store(yield, std::memory_order_relaxed);
    statement_slice_us.store(slice.count() > 0 ? slice.count() : 0, std::memory_order_relaxed);
}

std::chrono::microseconds statement_slice() noexcept
{
    return std::chrono::microseconds(statement_slice_us.load(std::memory_order_relaxed));
}

Expected<void> Ctx::poll_interrupt()
{
    // P6 (docs/msqld-parallelism-design.md): a statement running longer than
    // the slice lets the thread's other fibers run, its statement state kept
    // aside (StackSuspend: the thread's statement lock released). Its
    // snapshot stays announced; another statement of the thread opening a
    // newer head keeps it (the context announces the oldest in use).
    if (const int64_t slice = statement_slice_us.load(std::memory_order_relaxed); slice > 0) [[unlikely]] {
        const auto now = std::chrono::steady_clock::now();
        if (next_yield == std::chrono::steady_clock::time_point{}) {
            next_yield = now + std::chrono::microseconds(slice);
        }
        else if (now >= next_yield) {
            {
                StackSuspend suspend;
                if (auto y = statement_yield.load(std::memory_order_relaxed)) y();
                else fibers::this_fiber::yield();
            }
            next_yield = std::chrono::steady_clock::now() + std::chrono::microseconds(slice);
        }
    }
    if (!interrupt) {
        return {};
    }
    if (interrupt->requested()) {
        interrupt->clear();   // consumed (docs/sql-interrupt.md, I3)
        return sql_error("57014", "canceling statement due to user request");
    }
    if (deadline != std::chrono::steady_clock::time_point::max() && std::chrono::steady_clock::now() >= deadline) {
        return sql_error("57014", "canceling statement due to statement timeout");
    }
    return {};
}

Expected<bool> run(const Plan& p, Ctx& ctx, const Sink& sink)
{
    if (p.jit) [[unlikely]] {
        return jit_run(p, ctx, sink);
    }
    switch (p.kind) {
        case PK::one: return sink(RowRef{});

        case PK::scan: {
            if (p.index) return run_index_scan(p, RowRef{}, ctx, sink);
            bool stopped = false;
            LOGOS_TRY_VOID(ctx.st->stream(*p.table, [&](int64_t, RowRef row) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                LOGOS_TRY(bool more, sink(row));
                stopped = !more;
                return more;
            }, p.cols_used.get()));
            return !stopped;
        }

        case PK::values: {
            Row row;
            for (const auto& r: p.rows) {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                row.clear();
                for (const auto& e: r) {
                    LOGOS_TRY(auto v, eval(*e, RowRef{}, ctx));
                    row.push_back(v);
                }
                LOGOS_TRY(bool more, sink(row));
                if (!more) return false;
            }
            return true;
        }

        case PK::filter:
            return run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                LOGOS_TRY(bool ok, eval_pred(*p.pred, r, ctx));
                if (!ok) return true;
                return sink(r);
            });

        case PK::project: {
            Row out(p.exprs.size());
            return run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                for (size_t i = 0; i < p.exprs.size(); i++) {
                    LOGOS_TRY(out[i], eval(*p.exprs[i], r, ctx));
                }
                return sink(out);
            });
        }

        case PK::join: {
            // The right side with its keys that are not its columns after them;
            // its keys indexed.
            const size_t lw = p.in->types.size(), rw = p.in2->types.size();
            const bool keyed = !p.exprs.empty();
            std::vector<size_t> at(p.exprs2.size());
            std::vector<BExprP> extra;
            for (size_t j = 0; j < p.exprs2.size(); j++) {
                if (p.exprs2[j]->kind == BK::column) {
                    at[j] = size_t(p.exprs2[j]->index);
                }
                else {
                    at[j] = rw + extra.size();
                    extra.push_back(p.exprs2[j]);
                }
            }
            Rows right(concat(p.in2->types, extra));
            RowIndex index;
            {
                Row k(p.exprs2.size()), ex(extra.size());
                LOGOS_TRY(bool r1, run(*p.in2, ctx, [&](RowRef r) -> Expected<bool> {
                    bool null = false;
                    for (size_t j = 0, x = 0; j < p.exprs2.size(); j++) {
                        if (at[j] < rw) {
                            k[j] = r[at[j]];
                        }
                        else {
                            LOGOS_TRY(k[j], eval(*p.exprs2[j], r, ctx));
                            ex[x++] = k[j];
                        }
                        null |= k[j].null;
                    }
                    LOGOS_TRY(uint32_t row, right.append(r, ex));
                    if (keyed && !null) index.insert(hash_values(k), row);
                    return true;
                }));
                (void)r1;
            }
            // A probe's key against a right row's key cells.
            auto key_equal = [&](uint32_t ri, RowRef key) {
                for (size_t j = 0; j < key.size(); j++) {
                    if (!same(right.cell(ri, at[j]), key[j])) return false;
                }
                return true;
            };
            const bool keep_left = p.join == ast::JoinKind::left || p.join == ast::JoinKind::full;
            const bool keep_right = p.join == ast::JoinKind::right || p.join == ast::JoinKind::full;
            std::vector<bool> matched(keep_right ? right.size() : 0);
            Row joined(lw + rw);
            Row key(p.exprs.size());
            const std::span<Value> joined_right(joined.data() + lw, rw);
            auto try_pair = [&](size_t ri, bool& any) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                right.decode(ri, joined_right);
                if (p.pred) {
                    LOGOS_TRY(bool ok, eval_pred(*p.pred, joined, ctx));
                    if (!ok) return true;
                }
                any = true;
                if (keep_right) matched[ri] = true;
                return sink(joined);
            };
            LOGOS_TRY(bool more, run(*p.in, ctx, [&](RowRef l) -> Expected<bool> {
                std::copy(l.begin(), l.end(), joined.begin());
                bool any = false;
                if (keyed) {
                    bool null = false;
                    for (size_t j = 0; j < p.exprs.size(); j++) {
                        LOGOS_TRY(key[j], eval(*p.exprs[j], l, ctx));
                        null |= key[j].null;
                    }
                    if (!null) {
                        Expected<bool> status = true;
                        index.each(hash_values(key), [&](uint32_t ri) {
                            if (!key_equal(ri, key)) return true;
                            status = try_pair(ri, any);
                            return status && *status;
                        });
                        LOGOS_TRY(bool m, std::move(status));
                        if (!m) return false;
                    }
                }
                else {
                    for (size_t ri = 0; ri < right.size(); ri++) {
                        LOGOS_TRY(bool m, try_pair(ri, any));
                        if (!m) return false;
                    }
                }
                if (!any && keep_left) {
                    for (size_t j = 0; j < rw; j++) joined[lw + j] = Value::null_of(p.in2->types[j].id);
                    return sink(joined);
                }
                return true;
            }));
            if (!more) return false;
            if (keep_right) {
                for (size_t j = 0; j < lw; j++) joined[j] = Value::null_of(p.in->types[j].id);
                for (size_t ri = 0; ri < right.size(); ri++) {
                    if (matched[ri]) continue;
                    right.decode(ri, joined_right);
                    LOGOS_TRY(bool m, sink(joined));
                    if (!m) return false;
                }
            }
            return true;
        }

        case PK::aggregate: {
            // The groups' keys in a RowSet; a group's number is its row's.
            RowSet groups(types_of(p.exprs));
            std::vector<AggState> states;
            std::vector<Seen> seen(p.aggs.size());
            for (size_t a = 0; a < p.aggs.size(); a++) {
                const AggSpec& sp = p.aggs[a];
                if (sp.distinct && sp.raw) {
                    std::vector<SqlType> t{SqlType{TypeId::int8}, sp.raw->type};
                    if (sp.raw2) t.push_back(sp.raw2->type);
                    seen[a].set = RowSet(t);
                }
                else if (sp.distinct) {
                    const SqlType t[2] = {SqlType{TypeId::int8}, sp.arg->type};
                    seen[a].set = RowSet(t);
                }
            }
            const size_t na = p.aggs.size();
            Row key(p.exprs.size());
            // Aggregates with ORDER BY: (group, keys, arguments) kept, accumulated
            // in their order after the input.
            std::vector<Rows> ordered(na);
            for (size_t a = 0; a < na; a++) {
                const AggSpec& sp = p.aggs[a];
                if (sp.order.empty()) continue;
                std::vector<SqlType> t{SqlType{TypeId::int8}};
                for (const auto& k: sp.order) t.push_back(k->type);
                t.push_back(sp.arg ? sp.arg->type : SqlType{TypeId::int8});
                t.push_back(sp.arg2 ? sp.arg2->type : SqlType{TypeId::int8});
                if (sp.raw) t.push_back(sp.raw->type);
                if (sp.raw2) t.push_back(sp.raw2->type);
                ordered[a] = Rows(t);
            }
            Row okeys;
            LOGOS_TRY(bool r1, run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                for (size_t i = 0; i < p.exprs.size(); i++) {
                    LOGOS_TRY(key[i], eval(*p.exprs[i], r, ctx));
                }
                LOGOS_TRY(auto g, groups.find_or_insert(key));
                if (g.second) {
                    states.resize(states.size() + na);
                }
                AggState* st = states.data() + size_t(g.first) * na;
                for (size_t a = 0; a < na; a++) {
                    const AggSpec& spec = p.aggs[a];
                    if (spec.filter) {
                        LOGOS_TRY(auto f, eval(*spec.filter, r, ctx));
                        if (f.null || !f.b) continue;
                    }
                    Value v, v2;
                    if (spec.arg) {
                        LOGOS_TRY(v, eval(*spec.arg, r, ctx));
                    }
                    if (spec.arg2) {
                        LOGOS_TRY(v2, eval(*spec.arg2, r, ctx));
                    }
                    if (!spec.order.empty()) {
                        okeys.assign(spec.order.size() + 3 + (spec.raw ? 1 : 0) + (spec.raw2 ? 1 : 0), Value{});
                        okeys[0] = Value::of_int(TypeId::int8, int64_t(g.first));
                        for (size_t k = 0; k < spec.order.size(); k++) {
                            LOGOS_TRY(okeys[k + 1], eval(*spec.order[k], r, ctx));
                        }
                        okeys[spec.order.size() + 1] = spec.arg ? v : Value::null_of(TypeId::int8);
                        okeys[spec.order.size() + 2] = spec.arg2 ? v2 : Value::null_of(TypeId::int8);
                        if (spec.raw) {
                            LOGOS_TRY(okeys[spec.order.size() + 3], eval(*spec.raw, r, ctx));
                        }
                        if (spec.raw2) {
                            LOGOS_TRY(okeys[spec.order.size() + 4], eval(*spec.raw2, r, ctx));
                        }
                        LOGOS_TRY(uint32_t x, ordered[a].append(okeys));
                        (void)x;
                        continue;
                    }
                    if (spec.fn >= AggFn::dl_count) {
                        LOGOS_TRY(bool best, accumulate_dl(spec, st[a], v, ctx.pool));
                        if (best && !spec.witnesses.empty()) {
                            st[a].witness.resize(spec.witnesses.size());
                            for (size_t w = 0; w < spec.witnesses.size(); w++) {
                                LOGOS_TRY(auto x, eval(*spec.witnesses[w], r, ctx));
                                st[a].witness[w] = own(x, ctx.pool);
                            }
                        }
                        continue;
                    }
                    LOGOS_TRY_VOID(accumulate(spec, st[a], v, &seen[a], int64_t(g.first), ctx.pool, &v2));
                }
                return true;
            }));
            (void)r1;
            for (size_t a = 0; a < na; a++) {
                const AggSpec& spec = p.aggs[a];
                if (spec.order.empty()) continue;
                Rows& rs = ordered[a];
                const size_t nk = spec.order.size();
                std::vector<uint32_t> idx(rs.size());
                for (uint32_t i = 0; i < idx.size(); i++) idx[i] = i;
                std::stable_sort(idx.begin(), idx.end(), [&](uint32_t x, uint32_t y) {
                    const auto g = rs.order(x, y, 0);
                    if (g.cmp) return g.cmp < 0;
                    for (size_t k = 0; k < nk; k++) {
                        const auto o = rs.order(x, y, k + 1);
                        if (o.nulls) {
                            if (o.nulls == 3) continue;
                            return (o.nulls == 1) == bool(spec.nulls_first[k]);
                        }
                        if (o.cmp) return spec.desc[k] ? o.cmp > 0 : o.cmp < 0;
                    }
                    return false;
                });
                const size_t nraw = (spec.raw ? 1 : 0) + (spec.raw2 ? 1 : 0);
                Row cells(nk + 3 + nraw);
                for (uint32_t i: idx) {
                    rs.decode(i, cells);
                    const int64_t g = cells[0].i;
                    LOGOS_TRY_VOID(accumulate(spec, states[size_t(g) * na + a], cells[nk + 1], &seen[a], g, ctx.pool,
                                              &cells[nk + 2], std::span<const Value>(cells.data() + nk + 3, nraw)));
                }
            }
            size_t ngroups = groups.size();
            if (ngroups == 0 && p.exprs.empty()) {
                states.resize(na);
                ngroups = 1;
            }
            // The keys, then each aggregate and its witnesses.
            size_t width = p.exprs.size();
            for (const auto& a: p.aggs) width += 1 + a.witnesses.size();
            Row out(width);
            const std::span<Value> out_keys(out.data(), p.exprs.size());
            for (size_t g = 0; g < ngroups; g++) {
                if (!p.exprs.empty()) groups.rows().decode(g, out_keys);
                size_t at = p.exprs.size();
                for (size_t a = 0; a < na; a++) {
                    const AggState& st = states[g * na + a];
                    LOGOS_TRY(out[at++], result(p.aggs[a], st, ctx.pool));
                    for (size_t w = 0; w < p.aggs[a].witnesses.size(); w++) {
                        out[at++] = w < st.witness.size() ? st.witness[w] : Value::null_of(p.aggs[a].witnesses[w]->type.id);
                    }
                }
                LOGOS_TRY(bool m, sink(out));
                if (!m) return false;
            }
            return true;
        }

        case PK::sort: {
            // The rows with the keys that are not their columns after them;
            // the order sorted by the keys' cells.
            const size_t w = p.in->types.size(), k = p.exprs.size();
            std::vector<size_t> at(k);
            std::vector<BExprP> extra;
            for (size_t j = 0; j < k; j++) {
                if (p.exprs[j]->kind == BK::column) {
                    at[j] = size_t(p.exprs[j]->index);
                }
                else {
                    at[j] = w + extra.size();
                    extra.push_back(p.exprs[j]);
                }
            }
            Rows rows(concat(p.in->types, extra));
            Row keys(extra.size());
            LOGOS_TRY(bool r1, run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                for (size_t j = 0; j < extra.size(); j++) {
                    LOGOS_TRY(keys[j], eval(*extra[j], r, ctx));
                }
                LOGOS_TRY(uint32_t n, rows.append(r, keys));
                (void)n;
                return true;
            }));
            (void)r1;
            std::vector<uint32_t> order(rows.size());
            for (uint32_t i = 0; i < order.size(); i++) order[i] = i;
            std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
                for (size_t j = 0; j < k; j++) {
                    const auto o = rows.order(a, b, at[j]);
                    if (o.nulls) {
                        if (o.nulls == 3) continue;
                        // A null is first when nulls_first.
                        return (o.nulls == 1) == bool(p.nulls_first[j]);
                    }
                    if (o.cmp != 0) return p.desc[j] ? o.cmp > 0 : o.cmp < 0;
                }
                return false;
            });
            Row out(w);
            for (uint32_t i: order) {
                rows.decode(i, out);
                LOGOS_TRY(bool m, sink(out));
                if (!m) return false;
            }
            return true;
        }

        case PK::limit: {
            LOGOS_TRY(int64_t limit, count_of(p.limit, ctx, "LIMIT"));
            LOGOS_TRY(int64_t offset, count_of(p.offset, ctx, "OFFSET"));
            if (limit == 0) return true;
            int64_t seen = 0, given = 0;
            bool stopped = false;
            LOGOS_TRY(bool r1, run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                if (seen++ < offset) return true;
                LOGOS_TRY(bool m, sink(r));
                if (!m) {
                    stopped = true;
                    return false;
                }
                given++;
                return limit < 0 || given < limit;
            }));
            (void)r1;
            return !stopped;
        }

        case PK::distinct: {
            RowSet seen(p.exprs.empty() ? p.in->types : types_of(p.exprs));
            Row key(p.exprs.size());
            return run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                RowRef k = r;
                if (!p.exprs.empty()) {
                    for (size_t i = 0; i < p.exprs.size(); i++) {
                        LOGOS_TRY(key[i], eval(*p.exprs[i], r, ctx));
                    }
                    k = key;
                }
                LOGOS_TRY(bool fresh, seen.insert(k));
                if (!fresh) return true;
                return sink(r);
            });
        }

        case PK::setop: {
            if (p.setop == ast::SetOp::union_) {
                if (p.all) {
                    LOGOS_TRY(bool m, run(*p.in, ctx, sink));
                    if (!m) return false;
                    return run(*p.in2, ctx, sink);
                }
                RowSet seen(p.types);
                auto dedup = [&](RowRef r) -> Expected<bool> {
                    LOGOS_TRY(bool fresh, seen.insert(r));
                    if (!fresh) return true;
                    return sink(r);
                };
                LOGOS_TRY(bool m, run(*p.in, ctx, dedup));
                if (!m) return false;
                return run(*p.in2, ctx, dedup);
            }
            // The right side's distinct rows and their counts.
            RowSet right(p.types);
            std::vector<int64_t> counts;
            LOGOS_TRY(bool r1, run(*p.in2, ctx, [&](RowRef r) -> Expected<bool> {
                LOGOS_TRY(auto f, right.find_or_insert(r));
                if (f.second) counts.push_back(0);
                counts[f.first]++;
                return true;
            }));
            (void)r1;
            RowSet emitted(p.types);
            const bool intersect = p.setop == ast::SetOp::intersect;
            return run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                const int64_t at = right.find(r);
                const bool in_right = at >= 0 && counts[size_t(at)] > 0;
                if (p.all) {
                    if (in_right) counts[size_t(at)]--;
                    if (intersect != in_right) return true;
                    return sink(r);
                }
                if (intersect != in_right) return true;
                LOGOS_TRY(bool fresh, emitted.insert(r));
                if (!fresh) return true;
                return sink(r);
            });
        }

        case PK::recursive: {
            // The rows in one log: an iteration reads the rows the previous one
            // added, [from, to), and appends after them; the batches read are
            // released. UNION's seen rows in a RowSet.
            RowSet seen(p.types);
            Rows log(p.types);
            bool stopped = false;
            auto add = [&](RowRef r) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                if (!p.all) {
                    LOGOS_TRY(bool fresh, seen.insert(r));
                    if (!fresh) return true;
                }
                LOGOS_TRY(uint32_t n, log.append(r));
                (void)n;
                LOGOS_TRY(bool m, sink(r));
                if (!m) {
                    stopped = true;
                    return false;
                }
                return true;
            };
            LOGOS_TRY(bool r1, run(*p.in, ctx, add));
            (void)r1;
            size_t from = 0;
            while (!stopped && from < log.size()) {
                // An iteration that adds nothing new still counts (I1).
                LOGOS_TRY_VOID(ctx.poll_interrupt());
                const size_t to = log.size();
                ctx.worktables[p.cte] = Ctx::WorkTable{&log, from, to};
                LOGOS_TRY(bool r2, run(*p.in2, ctx, add));
                (void)r2;
                from = to;
                log.drop_before(from);
            }
            ctx.worktables.erase(p.cte);
            return !stopped;
        }

        case PK::worktable: {
            auto it = ctx.worktables.find(p.cte);
            if (it == ctx.worktables.end()) return true;
            const auto w = it->second;
            Row out(w.rows->arity());
            for (size_t i = w.from; i < w.to; i++) {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                w.rows->decode(i, out);
                LOGOS_TRY(bool m, sink(out));
                if (!m) return false;
            }
            return true;
        }
        case PK::lookup: {
            // An index nested-loop join with a relation (5.5); its view (8.2).
            Relation& rel = *p.rel;
            const size_t lo = p.delta ? rel.mark : 0, hi = rel.hi;
            const size_t w = p.in->types.size();
            const Rows& rows = rel.rows();
            Row key(p.exprs.size());
            Row out(w + p.take.size());
            auto equal = [&](uint32_t row) {
                for (auto [a, b]: p.equal) {
                    if (!same(rows.cell(row, a), rows.cell(row, b))) return false;
                }
                return true;
            };
            auto keyed = [&](uint32_t row) {
                for (size_t i = 0; i < p.key_cols.size(); i++) {
                    if (!rows.cell_is(row, p.key_cols[i], key[i])) return false;
                }
                return equal(row);
            };
            if (p.view == LookupView::delta || p.view == LookupView::neg_delta) {
                // The step's changes, few: no index.
                std::vector<std::pair<uint32_t, int>> changes;
                if (p.view == LookupView::delta) {
                    rel.each_change([&](uint32_t r, int wt) { changes.emplace_back(r, wt); });
                }
                else {
                    // A negated literal: per value of its columns, the change of
                    // its absence: absent before and present now is -1.
                    std::vector<SqlType> kt;
                    for (uint32_t c: p.neg_cols) kt.push_back(rel.types()[c]);
                    RowSet seen(kt);
                    Row nk(p.neg_cols.size());
                    Expected<void> st{};
                    rel.each_change([&](uint32_t r, int) {
                        if (!st) return;
                        for (size_t i = 0; i < nk.size(); i++) nk[i] = rows.cell(r, p.neg_cols[i]);
                        auto ins = seen.insert(nk);
                        if (!ins) { st = Unexpected(std::move(ins).error()); return; }
                        if (!*ins) return;
                        bool before = false, after = false;
                        rel.lookup(p.neg_cols, nk, 0, rel.size(), Relation::OLD, [&](uint32_t) { before = true; return false; });
                        rel.lookup(p.neg_cols, nk, 0, rel.size(), Relation::NEW, [&](uint32_t) { after = true; return false; });
                        if (before != after) changes.emplace_back(r, before ? 1 : -1);
                    });
                    LOGOS_TRY_VOID(std::move(st));
                }
                return run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                    for (size_t i = 0; i < p.exprs.size(); i++) {
                        LOGOS_TRY(key[i], eval(*p.exprs[i], r, ctx));
                        if (key[i].null) return true;
                    }
                    std::copy(r.begin(), r.end(), out.begin());
                    for (auto [row, wt]: changes) {
                        if (!keyed(row)) continue;
                        for (size_t i = 0; i < p.take.size(); i++) out[w + i] = rows.cell(row, p.take[i]);
                        const int64_t saved = ctx.weight;
                        ctx.weight = saved * wt * p.sign;
                        auto m = sink(out);
                        ctx.weight = saved;
                        LOGOS_TRY(bool more, std::move(m));
                        if (!more) return false;
                    }
                    return true;
                });
            }
            const uint8_t mask = p.view == LookupView::old ? Relation::OLD : Relation::NEW;
            return run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                for (size_t i = 0; i < p.exprs.size(); i++) {
                    LOGOS_TRY(key[i], eval(*p.exprs[i], r, ctx));
                    if (key[i].null) return true;   // a failed key: no tuple
                }
                if (p.mode == LookupMode::count) {
                    int64_t m = 0;
                    rel.lookup(p.key_cols, key, lo, hi, mask, [&](uint32_t row) {
                        m += equal(row);
                        return true;
                    });
                    if (!m) return true;
                    const int64_t saved = ctx.weight;
                    ctx.weight = saved * m;
                    auto res = sink(r);
                    ctx.weight = saved;
                    return res;
                }
                if (p.mode != LookupMode::join) {
                    bool found = false;
                    rel.lookup(p.key_cols, key, lo, hi, mask, [&](uint32_t row) {
                        found = equal(row);
                        return !found;
                    });
                    if (found != (p.mode == LookupMode::semi)) return true;
                    return sink(r);
                }
                std::copy(r.begin(), r.end(), out.begin());
                Expected<bool> status = true;
                rel.lookup(p.key_cols, key, lo, hi, mask, [&](uint32_t row) {
                    if (!equal(row)) return true;
                    for (size_t i = 0; i < p.take.size(); i++) {
                        out[w + i] = rows.cell(row, p.take[i]);
                    }
                    status = sink(out);
                    return status && *status;
                });
                return status;
            });
        }

        case PK::extend: {
            const size_t w = p.in->types.size();
            Row out(w + p.exprs.size());
            return run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                std::copy(r.begin(), r.end(), out.begin());
                for (size_t i = 0; i < p.exprs.size(); i++) {
                    LOGOS_TRY(out[w + i], eval(*p.exprs[i], RowRef(out.data(), w + i), ctx));
                    if (out[w + i].null) return true;
                }
                return sink(out);
            });
        }

        case PK::range: {
            // Soufflé's range(from, to[, step]): from up to, not including, to.
            const size_t w = p.in->types.size();
            const TypeId t = p.types.back().id;
            Row out(w + 1);
            if (p.unnest) {
                return run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                    LOGOS_TRY(auto a, eval(*p.exprs[0], r, ctx));
                    if (a.null) return true;
                    std::copy(r.begin(), r.end(), out.begin());
                    for (Value v: *ArrayView::of(a.s)) {
                        out[w] = v;
                        LOGOS_TRY(bool m, sink(out));
                        if (!m) return false;
                    }
                    return true;
                });
            }
            return run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                Value from, to, step;
                LOGOS_TRY(from, eval(*p.exprs[0], r, ctx));
                LOGOS_TRY(to, eval(*p.exprs[1], r, ctx));
                const bool has_step = p.exprs.size() == 3;
                if (has_step) {
                    LOGOS_TRY(step, eval(*p.exprs[2], r, ctx));
                }
                if (from.null || to.null || (has_step && step.null)) return true;
                std::copy(r.begin(), r.end(), out.begin());
                auto emit = [&](Value v) -> Expected<bool> {
                    if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                    out[w] = v;
                    return sink(out);
                };
                if (p.series && (t == TypeId::timestamp || t == TypeId::timestamptz)) {
                    // PostgreSQL's: the step added to the value before, `to` included.
                    const int sg = interval_sign(step.iv);
                    if (sg == 0) return sql_error("22023", "step size cannot equal zero");
                    if (!ts_finite(from.i)) return sql_error("22023", "start value cannot be infinity");
                    if (!ts_finite(to.i)) return sql_error("22023", "stop value cannot be infinity");
                    for (int64_t x = from.i; sg > 0 ? x <= to.i : x >= to.i;) {
                        LOGOS_TRY(bool m, emit(Value::of_int(t, x)));
                        if (!m) return false;
                        LOGOS_TRY(x, timestamp_plus(x, step.iv));
                    }
                    return true;
                }
                if (p.series && t == TypeId::numeric) {
                    const Numeric d = has_step ? step.n : Numeric::of_int(1);
                    LOGOS_TRY_VOID(series_bounds(from.n, to.n, d));
                    if (d.sign() == 0) return sql_error("22023", "step size cannot equal zero");
                    for (Numeric x = from.n; d.sign() > 0 ? compare(x, to.n) <= 0 : compare(x, to.n) >= 0;) {
                        LOGOS_TRY(bool m, emit(Value::of_numeric(x)));
                        if (!m) return false;
                        auto nx = add(x, d, ctx.pool);
                        if (!nx) break;   // past numeric's range: past the stop too
                        x = *nx;
                    }
                    return true;
                }
                if (p.series) {
                    // generate_series: from to `to` included, by step (1).
                    const __int128 a = from.i, b = to.i, d = has_step ? step.i : 1;
                    if (d == 0) return sql_error("22023", "step size cannot equal zero");
                    for (__int128 x = a; d > 0 ? x <= b : x >= b; x += d) {
                        LOGOS_TRY(bool m, emit(Value::of_int(t, int64_t(x))));
                        if (!m) return false;
                    }
                    return true;
                }
                if (t == TypeId::float8) {
                    const double a = from.f, b = to.f, d = has_step ? step.f : (a <= b ? 1.0 : -1.0);
                    // A step below the spacing of doubles at x leaves x as it is
                    // (M-R13: an endless range): an error, as a step of zero.
                    auto stuck = [&](double x) { return x + d == x; };
                    if (d > 0) {
                        for (double x = a; x < b; x += d) {
                            if (stuck(x)) return sql_error("22023", "the range's step does not change its value");
                            LOGOS_TRY(bool m, emit(Value::of_float(t, x))); if (!m) return false;
                        }
                    }
                    else if (d < 0) {
                        for (double x = a; x > b; x += d) {
                            if (stuck(x)) return sql_error("22023", "the range's step does not change its value");
                            LOGOS_TRY(bool m, emit(Value::of_float(t, x))); if (!m) return false;
                        }
                    }
                    else if (a == b) {
                        return emit(Value::of_float(t, a));
                    }
                }
                else if (t == TypeId::ubigint) {
                    const uint64_t a = uint64_t(from.i), b = uint64_t(to.i), d = has_step ? uint64_t(step.i) : 1;
                    if (a <= b) {
                        if (d > 0) {
                            for (uint64_t x = a; x < b; x = (b - x > d) ? x + d : b) {
                                LOGOS_TRY(bool m, emit(Value::of_int(t, int64_t(x))));
                                if (!m) return false;
                            }
                        }
                    }
                    else if (!has_step) {
                        for (uint64_t x = a; x > b; x--) {
                            LOGOS_TRY(bool m, emit(Value::of_int(t, int64_t(x))));
                            if (!m) return false;
                        }
                    }
                }
                else {
                    // In 128 bits: `b - x` and `-d` overflowed for far bounds or
                    // a step of INT64_MIN (M-R13: values were dropped).
                    const __int128 a = from.i, b = to.i, d = has_step ? step.i : (a <= b ? 1 : -1);
                    if (d > 0) {
                        for (__int128 x = a; x < b; x += d) {
                            LOGOS_TRY(bool m, emit(Value::of_int(t, int64_t(x))));
                            if (!m) return false;
                        }
                    }
                    else if (d < 0) {
                        for (__int128 x = a; x > b; x += d) {
                            LOGOS_TRY(bool m, emit(Value::of_int(t, int64_t(x))));
                            if (!m) return false;
                        }
                    }
                    else if (a == b) {
                        return emit(Value::of_int(t, a));
                    }
                }
                return true;
            });
        }

        case PK::project_set: {
            // PostgreSQL's ProjectSet (docs/sql-pg-compat-design.md, P3): per input
            // row, the functions' rows side by side, as many as the longest's, the
            // others' NULL past their ends; none when every one is empty.
            const size_t w = p.in->types.size(), n = p.srfs.size();
            struct Gen {
                bool live{};
                __int128 x{}, to{}, d{};
                Numeric nx, nto, nd;
                Interval iv{};   // a series of timestamps: its step (d its sign)
                std::optional<ArrayView> av;
                std::optional<ArrayView::Iterator> it;
                int32_t pos{};
                std::string rec;   // _pg_expandarray's record, the current row's
                std::shared_ptr<const std::vector<std::vector<Value>>> rows;   // json's
            };
            std::vector<Gen> gens(n);   // not resized: `it` points into its `av`
            Row out(w + n);
            return run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                for (size_t k = 0; k < n; k++) {
                    const SrfCall& c = p.srfs[k];
                    Gen& g = gens[k];
                    g.live = false;
                    g.pos = 0;
                    if (c.jtable) {
                        // JSON_TABLE (J4.3): its rows once, a column each SrfCall.
                        if (k > 0 && c.col > 0) g.rows = gens[k - 1].rows;
                        else {
                            std::vector<Value> av;
                            for (const auto& x: c.args) {
                                LOGOS_TRY(auto v, eval(*x, r, ctx));
                                av.push_back(v);
                            }
                            LOGOS_TRY(auto rows, json_table_rows(*c.jtable, av, ctx));
                            g.rows = std::make_shared<const std::vector<std::vector<Value>>>(std::move(rows));
                        }
                        g.live = !g.rows->empty();
                        continue;
                    }
                    Value a[5];
                    bool null = false;
                    for (size_t j = 0; j < c.args.size(); j++) {
                        LOGOS_TRY(a[j], eval(*c.args[j], r, ctx));
                        null |= a[j].null;
                    }
                    if (null) continue;
                    if (c.kind == SrfCall::Kind::none) {
                        continue;
                    }
                    if (c.kind == SrfCall::Kind::regexp_matches) {
                        LOGOS_TRY(auto rows, pgre::matches_rows(std::span<const Value>(a, c.args.size()), ctx));
                        g.rows = std::make_shared<const std::vector<std::vector<Value>>>(std::move(rows));
                        g.live = !g.rows->empty();
                        continue;
                    }
                    if (c.kind == SrfCall::Kind::json) {
                        // A FROM's function of columns: one SrfCall a column, the
                        // rows made once.
                        const SrfCall* prev = k > 0 ? &p.srfs[k - 1] : nullptr;
                        if (prev && c.col > 0 && prev->kind == SrfCall::Kind::json && prev->args[0] == c.args[0]) {
                            g.rows = gens[k - 1].rows;
                        }
                        else {
                            LOGOS_TRY(auto rows, json_rows(c.jsrf, std::span<const Value>(a, c.args.size()), ctx.pool, JsonEnv{&ctx.zone(), ctx.notices}));
                            g.rows = std::make_shared<const std::vector<std::vector<Value>>>(std::move(rows));
                        }
                        g.live = !g.rows->empty();
                        continue;
                    }
                    if (c.kind != SrfCall::Kind::series) {
                        g.av = ArrayView::of(a[0].s);
                        if (!g.av) continue;
                        g.it = g.av->begin();
                        g.live = g.av->size() > 0;
                    }
                    else if (c.type.id == TypeId::numeric) {
                        g.nx = a[0].n;
                        g.nto = a[1].n;
                        g.nd = c.args.size() == 3 ? a[2].n : Numeric::of_int(1);
                        LOGOS_TRY_VOID(series_bounds(g.nx, g.nto, g.nd));
                        if (g.nd.sign() == 0) return sql_error("22023", "step size cannot equal zero");
                        g.live = g.nd.sign() > 0 ? compare(g.nx, g.nto) <= 0 : compare(g.nx, g.nto) >= 0;
                    }
                    else if (c.type.id == TypeId::timestamp || c.type.id == TypeId::timestamptz) {
                        g.x = a[0].i;
                        g.to = a[1].i;
                        g.iv = a[2].iv;
                        g.d = interval_sign(g.iv);
                        if (g.d == 0) return sql_error("22023", "step size cannot equal zero");
                        g.live = g.d > 0 ? g.x <= g.to : g.x >= g.to;
                    }
                    else {
                        g.x = a[0].i;
                        g.to = a[1].i;
                        g.d = c.args.size() == 3 ? a[2].i : 1;
                        if (g.d == 0) return sql_error("22023", "step size cannot equal zero");
                        g.live = g.d > 0 ? g.x <= g.to : g.x >= g.to;
                    }
                }
                std::copy(r.begin(), r.end(), out.begin());
                for (;;) {
                    if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                    bool any = false;
                    for (size_t k = 0; k < n; k++) {
                        const SrfCall& c = p.srfs[k];
                        Gen& g = gens[k];
                        Value& o = out[w + k];
                        if (!g.live) {
                            o = Value::null_of(c.type.id);
                            continue;
                        }
                        any = true;
                        switch (c.kind) {
                            case SrfCall::Kind::series:
                                if (c.type.id == TypeId::numeric) {
                                    o = Value::of_numeric(g.nx);
                                    // A step past numeric's range ends the series: the
                                    // stop is within it (PostgreSQL's NumericVar has no
                                    // bound there).
                                    auto nx = add(g.nx, g.nd, ctx.pool);
                                    g.live = nx && (g.nd.sign() > 0 ? compare(*nx, g.nto) <= 0 : compare(*nx, g.nto) >= 0);
                                    if (nx) g.nx = *nx;
                                }
                                else if (c.type.id == TypeId::timestamp || c.type.id == TypeId::timestamptz) {
                                    o = Value::of_int(c.type.id, int64_t(g.x));
                                    LOGOS_TRY(auto nx, timestamp_plus(int64_t(g.x), g.iv));
                                    g.x = nx;
                                    g.live = g.d > 0 ? g.x <= g.to : g.x >= g.to;
                                }
                                else {
                                    o = Value::of_int(c.type.id, int64_t(g.x));
                                    g.x += g.d;
                                    g.live = g.d > 0 ? g.x <= g.to : g.x >= g.to;
                                }
                                break;
                            case SrfCall::Kind::unnest:
                                o = **g.it;
                                ++*g.it;
                                g.live = *g.it != g.av->end();
                                break;
                            case SrfCall::Kind::none: break;
                            case SrfCall::Kind::regexp_matches:
                            case SrfCall::Kind::json: {
                                const auto& row = (*g.rows)[size_t(g.pos++)];
                                if (c.col >= 0) o = row[size_t(c.col)];
                                else if (row.size() == 1) o = row[0];
                                else {
                                    g.rec = make_record(row);
                                    o = Value::of_text(TypeId::record, g.rec);
                                }
                                g.live = size_t(g.pos) < g.rows->size();
                                break;
                            }
                            case SrfCall::Kind::expand_array: {
                                const Value fs[2] = {**g.it, Value::of_int(TypeId::int4, ++g.pos)};
                                g.rec = make_record(fs);
                                o = Value::of_text(TypeId::record, g.rec);
                                ++*g.it;
                                g.live = *g.it != g.av->end();
                                break;
                            }
                        }
                    }
                    if (!any) return true;
                    LOGOS_TRY(bool m, sink(out));
                    if (!m) return false;
                }
            });
        }
        case PK::window: {
            // The input materialized; per window function its partition's,
            // order's and arguments' values beside it, the rows' order sorted
            // by them, the values computed along it. The rows go out in the
            // last function's order.
            const size_t w = p.in->types.size();
            Rows rows(p.in->types);
            LOGOS_TRY(bool r1, run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                LOGOS_TRY(uint32_t n, rows.append(r));
                (void)n;
                return true;
            }));
            (void)r1;
            const size_t n = rows.size();
            std::vector<std::vector<Value>> res(p.wins.size(), std::vector<Value>(n));
            std::vector<uint32_t> idx(n);
            Row in(w);
            for (size_t k = 0; k < p.wins.size(); k++) {
                const WinSpec& ws = p.wins[k];
                std::vector<BExprP> cols = ws.partition;
                cols.insert(cols.end(), ws.order.begin(), ws.order.end());
                cols.insert(cols.end(), ws.args.begin(), ws.args.end());
                Rows kv(types_of(cols));
                Row vals(cols.size());
                for (size_t i = 0; i < n; i++) {
                    rows.decode(i, in);
                    for (size_t c = 0; c < cols.size(); c++) {
                        LOGOS_TRY(vals[c], eval(*cols[c], in, ctx));
                    }
                    LOGOS_TRY(uint32_t x, kv.append(vals));
                    (void)x;
                }
                for (uint32_t i = 0; i < n; i++) idx[i] = i;
                const size_t np = ws.partition.size();
                std::stable_sort(idx.begin(), idx.end(), [&](uint32_t a, uint32_t b) {
                    for (size_t j = 0; j < np + ws.order.size(); j++) {
                        const bool desc = j >= np && ws.desc[j - np];
                        const bool nf = j >= np && ws.nulls_first[j - np];
                        const auto o = kv.order(a, b, j);
                        if (o.nulls) {
                            if (o.nulls == 3) continue;
                            return (o.nulls == 1) == nf;
                        }
                        if (o.cmp != 0) return desc ? o.cmp > 0 : o.cmp < 0;
                    }
                    return false;
                });
                LOGOS_TRY_VOID(window_values(ws, kv, idx, ctx, res[k]));
            }
            if (p.wins.empty()) {
                for (uint32_t i = 0; i < n; i++) idx[i] = i;
            }
            Row out(p.types.size());
            for (uint32_t i: idx) {
                rows.decode(i, std::span<Value>(out.data(), w));
                for (size_t k = 0; k < p.wins.size(); k++) out[w + k] = res[k][i];
                LOGOS_TRY(bool m, sink(out));
                if (!m) return false;
            }
            return true;
        }

        case PK::external:
            return run_external(p, RowRef{}, ctx, sink);

        case PK::lateral: {
            // The subquery per input row, its correlation values from the row (R6).
            const size_t w = p.in->types.size();
            Row out(p.types.size());
            Row frame(p.exprs.size());
            return run(*p.in, ctx, [&](RowRef l) -> Expected<bool> {
                for (size_t i = 0; i < p.exprs.size(); i++) {
                    LOGOS_TRY(frame[i], eval(*p.exprs[i], l, ctx));
                }
                std::copy(l.begin(), l.end(), out.begin());
                bool any = false;
                ctx.corr.push_back(frame.data());
                auto st = run(*p.in2, ctx, [&](RowRef r) -> Expected<bool> {
                    std::copy(r.begin(), r.end(), out.begin() + ptrdiff_t(w));
                    if (p.pred) {
                        // The ON condition: the outer frame back on top.
                        ctx.corr.pop_back();
                        auto ok = eval_pred(*p.pred, out, ctx);
                        ctx.corr.push_back(frame.data());
                        LOGOS_TRY(bool b, std::move(ok));
                        if (!b) return true;
                    }
                    any = true;
                    // The consumers above read the enclosing frame, not the
                    // unit's (Q-R31: a correlated reference above a LATERAL
                    // read the unit's values).
                    ctx.corr.pop_back();
                    auto more = sink(out);
                    ctx.corr.push_back(frame.data());
                    return more;
                });
                ctx.corr.pop_back();
                LOGOS_TRY(bool more, std::move(st));
                if (!more) return false;
                if (!any && p.join == ast::JoinKind::left) {
                    for (size_t i = w; i < out.size(); i++) out[i] = Value::null_of(p.types[i].id);
                    return sink(out);
                }
                return true;
            });
        }

        case PK::bind_join: {
            // The external relation opened per input row with its values (R3),
            // or a table read by an index (C5); of a LEFT join, a row without
            // a match padded with NULLs.
            const size_t w = p.in->types.size();
            Row out(p.types.size());
            return run(*p.in, ctx, [&](RowRef l) -> Expected<bool> {
                std::copy(l.begin(), l.end(), out.begin());
                bool any = false;
                auto inner = [&](RowRef r) -> Expected<bool> {
                    std::copy(r.begin(), r.end(), out.begin() + ptrdiff_t(w));
                    if (p.pred) {
                        LOGOS_TRY(bool ok, eval_pred(*p.pred, out, ctx));
                        if (!ok) return true;
                    }
                    any = true;
                    return sink(out);
                };
                LOGOS_TRY(bool more, p.in2->kind == PK::scan ? run_index_scan(*p.in2, l, ctx, inner)
                                                              : run_external(*p.in2, l, ctx, inner));
                if (!more) return false;
                if (!any && p.join == ast::JoinKind::left) {
                    for (size_t i = w; i < out.size(); i++) out[i] = Value::null_of(p.types[i].id);
                    return sink(out);
                }
                return true;
            });
        }

        case PK::apply: {
            // The subquery per input row, the input row its correlation frame.
            const size_t w = p.in->types.size();
            Row out(p.types.size());
            return run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                ctx.corr.push_back(r.data());
                auto st = run(*p.in2, ctx, [&](RowRef x) -> Expected<bool> {
                    for (const auto& v: x) {
                        if (v.null) return true;
                    }
                    std::copy(r.begin(), r.end(), out.begin());
                    std::copy(x.begin(), x.end(), out.begin() + ptrdiff_t(w));
                    ctx.corr.pop_back();   // the consumers' frame (as PK::lateral's)
                    auto more = sink(out);
                    ctx.corr.push_back(r.data());
                    return more;
                });
                ctx.corr.pop_back();
                return st;
            });
        }
    }
    return true;
}

}
