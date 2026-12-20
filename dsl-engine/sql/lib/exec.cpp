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
#include "spill.hpp"
#include "external_sort.hpp"
#include "gin.hpp"
#include "pg_regex.hpp"
#include "pg_trgm.hpp"
#include "pg_tsearch.hpp"
#include "varbit_types.hpp"
#include <memoria/sql/range.hpp>
#include <memoria/sql/array.hpp>
#include <memoria/sql/record.hpp>
#include "relation.hpp"
#include <memoria/fibers/fibers.hpp>

#include <algorithm>
#include <array>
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

struct AggState;

// A value's bytes held by `buf`, a state's own (docs/sql-work-mem.md, W1, M1):
// a string's, a long numeric's; the pool's are released per row.
Numeric hold(std::unique_ptr<std::string>& buf, Numeric n)
{
    if (!n.is_long || n.kind != Numeric::Kind::finite) return n;
    if (!buf) buf = std::make_unique<std::string>();
    buf->assign(n.lng.bytes, n.lng.size);
    n.lng.bytes = buf->data();
    return n;
}

Value hold(std::unique_ptr<std::string>& buf, const Value& v)
{
    if (v.null) return v;
    if (v.type == TypeId::numeric) {
        Value r = v;
        r.n = hold(buf, v.n);
        return r;
    }
    if (!has_bytes(v.type)) return v;
    if (!buf) buf = std::make_unique<std::string>();
    buf->assign(v.s);
    Value r = v;
    r.s = *buf;
    return r;
}

struct AggState {
    int64_t count{};
    __int128 isum{};
    Numeric nsum{};
    double fsum{};
    uint64_t usum{};    // Datalog's sum of integers: wrapping
    // G9: sum and avg of intervals (PostgreSQL 17's interval_avg_accum): the
    // finite ones' sum, the infinite ones counted.
    Interval ivsum{};
    int64_t pinf{}, ninf{};
    Value best;         // its bytes in best_buf (W1, M1: not the statement's pool)
    Row witness;        // dl_min, dl_max: the extremum's row's witnesses, their bytes in witness_buf
    std::unique_ptr<std::string> best_buf;
    std::vector<std::unique_ptr<std::string>> witness_buf;
    std::unique_ptr<std::string> nsum_buf, nsum2_buf;   // a long numeric's digits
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
            if (better) s.best = hold(s.best_buf, v);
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

// A DISTINCT aggregate's (group, value) pairs seen (run_aggregate, T-R6):
// `kept` for one whose result does not depend on its values' order; `full`
// past its share of work_mem: no new pairs, those not in it to `rest`.
struct Seen {
    RowSet set;
    bool kept{};
    bool full{};
    std::optional<SpillFile> rest;
    std::vector<SqlType> types;   // (int8, the argument's)
    RowCodec codec;
};

// A row's value to its group's state. A DISTINCT aggregate's duplicates are
// not given (run_aggregate's sort skips them).
Expected<void> accumulate(const AggSpec& a, AggState& s, const Value& v, TextPool& pool,
                          const Value* v2 = nullptr)
{
    if (a.fn == AggFn::count_star) {
        s.count++;
        return {};
    }
    if (v.null) {
        if (a.fn != AggFn::array_agg && a.fn != AggFn::json_agg && a.fn != AggFn::json_object_agg) return {};
    }
    s.count++;
    switch (a.fn) {
        case AggFn::sum:
        case AggFn::avg:
            if (v.type == TypeId::interval) {
                if (iv_noend(v.iv)) s.pinf++;
                else if (iv_nobegin(v.iv)) s.ninf++;
                else {
                    LOGOS_TRY(s.ivsum, interval_plus(s.ivsum, v.iv));
                }
            }
            else if (is_integer(v.type)) {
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
                LOGOS_TRY(auto t, accum_add(s.nsum, v.n, pool));
                s.nsum = hold(s.nsum_buf, t);
            }
            break;
        // PostgreSQL's numeric_larger and the others: of equal values the
        // later (Q-R31: max of 3 and 3.000 is 3.000).
        // G15: a string's by the argument's collation.
        case AggFn::min:
            if (s.best.null || compare(v, s.best, a.arg->type.coll) <= 0) s.best = hold(s.best_buf, v);
            break;
        case AggFn::max:
            if (s.best.null || compare(v, s.best, a.arg->type.coll) >= 0) s.best = hold(s.best_buf, v);
            break;
        case AggFn::string_agg:
            // PostgreSQL's StringInfo bound, MaxAllocSize (Q-R8).
            if (s.text.size() + v.s.size() + (v2 && !v2->null ? v2->s.size() : 0) > (size_t(1) << 30) - 1) {
                return sql_error("54000", "out of memory: string_agg's result is larger than 1 GB");
            }
            if (s.count > 1 && v2 && !v2->null) s.text.append(v2->s);
            s.text.append(v.s);
            break;
        case AggFn::range_agg: {
            // G14: the ranges, each a 4-byte length and its bytes; made a multirange at the end.
            auto put = [&](std::string_view r) {
                const auto n = uint32_t(r.size());
                s.text.append(reinterpret_cast<const char*>(&n), 4);
                s.text.append(r);
            };
            if (v.type == TypeId::range) put(v.s);
            else {
                for (auto r: multirange_ranges(v.s)) put(r);
            }
            if (s.text.size() > (size_t(1) << 30) - 1) {
                return sql_error("54000", "out of memory: range_agg's result is larger than 1 GB");
            }
            break;
        }
        case AggFn::range_intersect_agg: {
            if (s.count == 1) s.text.assign(v.s);
            else if (v.type == TypeId::range) {
                LOGOS_TRY(s.text, range_intersect(s.text, v.s));
            }
            else s.text = multirange_setop('*', s.text, v.s);
            break;
        }
        case AggFn::array_agg:
            if (a.arg && a.arg->type.id == TypeId::array) [[unlikely]] {   // G12: array_agg(anyarray)
                LOGOS_TRY_VOID(array_agg_array_push(s.text, v));
            }
            else {
                array_agg_push(s.text, a.type.elem, v, s.count);
            }
            // SS4f: a value's bound, PostgreSQL's MaxAllocSize, as string_agg's.
            if (s.text.size() > (size_t(1) << 30) - 1) {
                return sql_error("54000", "out of memory: array_agg's result is larger than 1 GB");
            }
            break;
        case AggFn::json_agg: {
            // a.arg is to_json(x): x's type its args[1]'s.
            const TypeId xt = a.arg->args.size() > 1 ? a.arg->args[1]->type.id : TypeId::unknown;
            json_agg_step(s.text, v, xt == TypeId::array || xt == TypeId::record, a.json_flags & JsonAggStrict);
            if (s.text.size() > (size_t(1) << 30) - 1) {
                return sql_error("54000", "out of memory: json_agg's result is larger than 1 GB");
            }
            break;
        }
        case AggFn::json_object_agg: {
            LOGOS_TRY_VOID(json_object_agg_step(s.text, v, v2 ? *v2 : Value::null_of(TypeId::json), a.json_flags & JsonAggStrict,
                                                a.type.id == TypeId::jsonb,
                                                (a.json_flags & JsonAggUnique) ? &s.skipped : nullptr));
            if (s.text.size() > (size_t(1) << 30) - 1) {
                return sql_error("54000", "out of memory: json_object_agg's result is larger than 1 GB");
            }
            break;
        }
        case AggFn::bool_and: s.flag = s.count == 1 ? v.b : s.flag && v.b; break;
        case AggFn::bit_and:
        case AggFn::bit_or:
        case AggFn::bit_xor: {
            // PB3: int2and, int4or, ..., bit_and, bitxor's.
            const char op = a.fn == AggFn::bit_and ? '&' : a.fn == AggFn::bit_or ? '|' : '#';
            if (v.type == TypeId::bit) {
                if (s.count == 1) s.text.assign(v.s);
                else {
                    LOGOS_TRY(s.text, varbit::bitwise(op, s.text, v.s));
                }
            }
            else if (s.count == 1) s.isum = v.i;
            else s.isum = op == '&' ? (s.isum & v.i) : op == '|' ? (s.isum | v.i) : (s.isum ^ v.i);
            break;
        }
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
                    LOGOS_TRY(auto t, accum_add(s.nsum2, Numeric::of_i128(s.isum2 - sq, pool), pool));
                    s.nsum2 = hold(s.nsum2_buf, t);
                    s.isum2 = sq;
                    s.spilled = true;
                }
            }
            else {
                LOGOS_TRY(auto t, accum_add(s.nsum, v.n, pool));
                s.nsum = hold(s.nsum_buf, t);
                LOGOS_TRY(auto t2, accum_add_square(s.nsum2, v.n, pool));
                s.nsum2 = hold(s.nsum2_buf, t2);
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
        case AggFn::range_agg: {
            if (!s.count) return Value::null_of(a.type.id);
            std::vector<std::string> rs;
            for (size_t at = 0; at + 4 <= s.text.size();) {
                uint32_t n;
                std::memcpy(&n, s.text.data() + at, 4);
                rs.emplace_back(s.text.substr(at + 4, n));
                at += 4 + n;
            }
            const auto& d = range_desc(a.type.mod);
            return Value::of_text(TypeId::multirange, pool.keep(make_multirange(d.subtype.id, d.discrete, rs)));
        }
        case AggFn::range_intersect_agg:
            if (!s.count) return Value::null_of(a.type.id);
            return Value::of_text(a.type.id, s.text);   // a view into the state, as string_agg's
        case AggFn::array_agg:
            if (!s.count) return Value::null_of(TypeId::array);
            return Value::of_text(TypeId::array, s.text);   // a view into the state, as string_agg's
        case AggFn::bool_and:
        case AggFn::bool_or:
            return s.count ? Value::of_bool(s.flag) : Value::null_of(TypeId::boolean);
        case AggFn::bit_and:
        case AggFn::bit_or:
        case AggFn::bit_xor:
            if (!s.count) return Value::null_of(a.type.id);
            if (a.type.id == TypeId::bit) return Value::of_text(TypeId::bit, s.text);   // a view into the state, as string_agg's
            return Value::of_int(a.type.id, int64_t(s.isum));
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
            if (at == TypeId::interval) {
                if (s.pinf && s.ninf) return sql_error("22008", "interval out of range");
                return Value::of_interval(s.pinf ? IV_NOEND : s.ninf ? IV_NOBEGIN : s.ivsum);
            }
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
            if (at == TypeId::interval) {
                if (s.pinf && s.ninf) return sql_error("22008", "interval out of range");
                if (s.pinf || s.ninf) return Value::of_interval(s.pinf ? IV_NOEND : IV_NOBEGIN);
                LOGOS_TRY(auto r, interval_div(s.ivsum, double(s.count)));
                return Value::of_interval(r);
            }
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
    // H-R6: date, timestamp, timestamptz, interval and time keys (PostgreSQL's
    // in_range_date_interval, in_range_timestamp_interval, ..._interval_interval,
    // ..._time_interval): an infinite offset against an infinite key, every
    // row; a date moved as its midnight's timestamp; a time's offset its time
    // part only, unwrapped.
    if (v.type == TypeId::date || v.type == TypeId::timestamp || v.type == TypeId::timestamptz) {
        const int64_t base = v.type != TypeId::date ? v.i
                             : v.i == DATE_NOBEGIN  ? TS_NOBEGIN
                             : v.i == DATE_NOEND    ? TS_NOEND
                                                    : v.i * USECS_PER_DAY;
        if (iv_noend(n.iv) && (dir < 0 ? base == TS_NOEND : base == TS_NOBEGIN)) {
            every = true;
            return std::optional<Value>{};
        }
        Interval off = n.iv;
        if (dir < 0) {
            LOGOS_TRY(off, interval_neg(off));
        }
        LOGOS_TRY(auto r, timestamp_plus(base, off));
        return std::optional<Value>{Value::of_int(v.type == TypeId::date ? TypeId::timestamp : v.type, r)};
    }
    if (v.type == TypeId::interval) {
        if (iv_noend(n.iv) && (dir < 0 ? iv_noend(v.iv) : iv_nobegin(v.iv))) {
            every = true;
            return std::optional<Value>{};
        }
        Interval off = n.iv;
        if (dir < 0) {
            LOGOS_TRY(off, interval_neg(off));
        }
        LOGOS_TRY(auto r, interval_plus(v.iv, off));
        return std::optional<Value>{Value::of_interval(r)};
    }
    if (v.type == TypeId::time) {
        const __int128 t = __int128(v.i) + __int128(dir) * n.iv.us;
        if (t > INT64_MAX) return std::optional<Value>{};
        return std::optional<Value>{Value::of_int(TypeId::time, int64_t(t))};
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

Expected<Value> frame_offset(const WinBound& b, Ctx& ctx, bool start, bool range, TypeId key)
{
    LOGOS_TRY(auto v, eval(*b.n, RowRef{}, ctx));
    const char* which = start ? "starting" : "ending";
    if (v.null) {
        return sql_error("22004", std::format("frame {} offset must not be null", which));
    }
    const bool neg = v.type == TypeId::interval ? (key == TypeId::time ? v.iv.us < 0 : interval_span(v.iv) < 0)
                     : is_integer(v.type)       ? v.i < 0
                     : is_float(v.type)         ? v.f < 0 || std::isnan(v.f)
                                                : v.n.sign() < 0 || v.n.is_nan();
    if (neg) {
        // H-R6: RANGE's is its in_range function's (PostgreSQL's in_range_*).
        if (range) return sql_error("22013", "invalid preceding or following size in window function");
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
    const bool range = ws.mode == ast::FrameMode::range;
    const TypeId key = range && !ws.order.empty() ? ws.order[0]->type.id : TypeId::unknown;
    if (ws.start.n) {
        LOGOS_TRY(off_start, frame_offset(ws.start, ctx, true, range, key));
    }
    if (ws.end.n) {
        LOGOS_TRY(off_end, frame_offset(ws.end, ctx, false, range, key));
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
            if (key.type == TypeId::date) [[unlikely]] {
                // H-R6: a date against its moved midnight (a timestamp).
                while (a < b) {
                    const size_t mid = (a + b) / 2;
                    const int64_t d = kv.cell(part[mid], np).i;
                    const int64_t u = d == DATE_NOBEGIN ? TS_NOBEGIN : d == DATE_NOEND ? TS_NOEND : d * USECS_PER_DAY;
                    const int c = dir * (u < t->i ? -1 : u > t->i);
                    if (after ? c <= 0 : c < 0) a = mid + 1;
                    else b = mid;
                }
                return a;
            }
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

        const bool running = ws.fn == WinFn::aggregate && !ws.exclude &&
                             (ws.mode == ast::FrameMode::none || ws.start.kind == BoundKind::unbounded_preceding);
        // G8: the frame's rows but the excluded ones (EXCLUDE CURRENT ROW: the
        // row; GROUP: its peers; TIES: its peers but itself), in order: up to
        // two spans and the row between them.
        struct Pieces {
            std::array<std::pair<size_t, size_t>, 3> p{};
            size_t n{};
            size_t size() const
            {
                size_t r = 0;
                for (size_t i = 0; i < n; i++) r += p[i].second - p[i].first;
                return r;
            }
            // The k-th row of them; k < size().
            size_t at(size_t k) const
            {
                for (size_t i = 0; i < n; i++) {
                    const size_t len = p[i].second - p[i].first;
                    if (k < len) return p[i].first + k;
                    k -= len;
                }
                return SIZE_MAX;
            }
        };
        auto pieces = [&](size_t pos, std::pair<size_t, size_t> f) {
            Pieces r;
            if (!ws.exclude) {
                r.p[r.n++] = f;
                return r;
            }
            const size_t xs = ws.exclude == 'c' ? pos : gs[pos], xe = ws.exclude == 'c' ? pos + 1 : ge[pos];
            auto add = [&](size_t a, size_t b) {
                if (a < b) r.p[r.n++] = {a, b};
            };
            add(f.first, std::min(f.second, xs));
            if (ws.exclude == 't' && pos >= f.first && pos < f.second) add(pos, pos + 1);
            add(std::max(f.first, xe), f.second);
            return r;
        };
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
                    LOGOS_TRY(auto fr, frame(pos));
                    const Pieces f = pieces(pos, fr);
                    const size_t len = f.size();
                    size_t k = 0;
                    if (ws.fn == WinFn::last_value) k = len - 1;
                    if (ws.fn == WinFn::nth_value) {
                        const Value kv = arg(pos, 1);
                        if (kv.null) {
                            r = Value::null_of(ws.type.id);
                            break;
                        }
                        if (kv.i <= 0) return sql_error("22016", "argument of nth_value must be greater than zero");
                        k = size_t(kv.i) - 1;
                    }
                    r = len && k < len ? own(arg(f.at(k), 0), ctx.pool) : Value::null_of(ws.type.id);
                    break;
                }
                case WinFn::aggregate: {
                    LOGOS_TRY(auto f, frame(pos));
                    if (ws.exclude) {
                        st = AggState{};
                        const Pieces ps = pieces(pos, f);
                        for (size_t i = 0; i < ps.n; i++) {
                            for (size_t at = ps.p[i].first; at < ps.p[i].second; at++) {
                                const Value v = ws.agg.arg ? arg(at, 0) : Value{};
                                if (ws.agg.arg2) {   // H-R6: string_agg's, json_object_agg's
                                    const Value v2 = arg(at, 1);
                                    LOGOS_TRY_VOID(accumulate(ws.agg, st, v, ctx.pool, &v2));
                                }
                                else {
                                    LOGOS_TRY_VOID(accumulate(ws.agg, st, v, ctx.pool));
                                }
                            }
                        }
                    }
                    else {
                        if (!running) {
                            st = AggState{};
                            added = f.first;
                        }
                        for (; added < f.second; added++) {
                            const Value v = ws.agg.arg ? arg(added, 0) : Value{};
                            if (ws.agg.arg2) {   // H-R6: string_agg's, json_object_agg's
                                const Value v2 = arg(added, 1);
                                LOGOS_TRY_VOID(accumulate(ws.agg, st, v, ctx.pool, &v2));
                            }
                            else {
                                LOGOS_TRY_VOID(accumulate(ws.agg, st, v, ctx.pool));
                            }
                        }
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
// P1e E2: a partitioned table's leaves the conjuncts admit, each by its
// index or its scan, in partition-bound order.
Expected<bool> run_part_scan(const Plan& p, RowRef outer, Ctx& ctx, const Sink& sink)
{
    const PartRead& r = *p.part;
    std::vector<uint32_t> at;
    LOGOS_TRY_VOID(part_read_leaves(r, outer, ctx, at));
    bool stopped = false;
    auto give_row = [&](int64_t, RowRef row) -> Expected<bool> {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        LOGOS_TRY(bool more, give(sink, row, ctx));
        stopped = !more;
        return more;
    };
    // E4: a leaf of another column order than the scanned relation's: its
    // rows as the relation's, the columns read its own.
    Row conv;
    std::vector<uint8_t> lu;
    for (uint32_t i: at) {
        const PartLeafRead& lf = r.leaves[i];
        const auto m = r.tree->orders.empty() ? ColMap{} : col_map(*r.tree, lf.table->oid, r.node->oid);
        const std::vector<uint8_t>* used = p.cols_used.get();
        std::function<Expected<bool> (int64_t, RowRef)> conv_row;
        if (!m.same()) [[unlikely]] {
            if (used) {
                lu = m.used_from(*used, lf.table->cols.size());
                used = &lu;
            }
            conv_row = [&](int64_t id, RowRef row) -> Expected<bool> {
                m.apply(row, conv);
                return give_row(id, conv);
            };
        }
        const auto& each = m.same() ? std::function<Expected<bool> (int64_t, RowRef)>(give_row) : conv_row;
        if (lf.ix.ctr) {
            LOGOS_TRY(auto ids, index_row_ids(*ctx.st, lf.ix.ctr, lf.ix.vals, lf.ix.lo, lf.ix.lo_strict, lf.ix.hi, lf.ix.hi_strict,
                                              lf.ix.in_items, outer, ctx));
            LOGOS_TRY_VOID(ctx.st->fetch(*lf.table, ids, each, used));
        }
        else {
            LOGOS_TRY_VOID(ctx.st->stream(*lf.table, each, used));
        }
        if (stopped) return false;
    }
    return true;
}

Expected<bool> run_index_scan(const Plan& p, RowRef outer, Ctx& ctx, const Sink& sink)
{
    if (p.part) return run_part_scan(p, outer, ctx, sink);
    std::vector<int64_t> ids;
    bool stopped = false;
    if (p.gin) {
        // GIN (docs/sql-gin-design.md, G3): the query's entries' rows; with no entry
        // that restricts, every row (the table's scan).
        LOGOS_TRY(auto q, eval(*p.gin->query, outer, ctx));
        // R2: pg_trgm's by the session's thresholds and the database's ctype.
        LOGOS_TRY(auto gq, GinOpclass(p.gin->opclass) == GinOpclass::trgm_ops
                               ? trgm::gin_query(GinStrategy(p.gin->strategy), q, ctx)
                               : gin_query(GinOpclass(p.gin->opclass), GinStrategy(p.gin->strategy), q));
        if (gq.mode == GinQuery::Mode::none) return true;
        if (gq.mode == GinQuery::Mode::scan) {
            LOGOS_TRY_VOID(ctx.st->stream(*p.table, [&](int64_t, RowRef row) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                LOGOS_TRY(bool more, give(sink, row, ctx));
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
        LOGOS_TRY(bool more, give(sink, row, ctx));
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

// A hash join (PK::join) of the rows `right_in` and `left_in` give; `depth`:
// the batches it is of. Past work_mem while its inner (right) side is built,
// a keyed join becomes a grace hash join (docs/sql-work-mem.md, W5): both
// sides go to 32 partitions by their keys' hash, each pair joined after.
// SS4d (docs/session-store-design.md 5.3): a join without hash keys whose
// inner side passed work_mem, the inner rows in `inner`: the outer rows in
// blocks of up to work_mem, each block one pass over the inner rows (a block
// nested loop). LEFT, FULL: a block's unmatched rows after its pass; RIGHT,
// FULL: the inner rows' matches a bit each, the unmatched after the last block.
// T-R6 (docs/session-store-review.md): a keyed join's partition that its
// last level could not split (one key on more rows than work_mem) is joined
// so too, its keys compared on each pair (it was built in memory, unbounded).
static Expected<bool> run_block_nested_loop(const Plan& p, Ctx& ctx, const Sink& sink, SpillFile& inner, uint64_t inner_rows,
                                            const std::function<Expected<bool> (const Sink&)>& left_in)
{
    const size_t lw = p.in->types.size(), rw = p.in2->types.size();
    const bool keep_left = p.join == ast::JoinKind::left || p.join == ast::JoinKind::full;
    const bool keep_right = p.join == ast::JoinKind::right || p.join == ast::JoinKind::full;
    LOGOS_TRY_VOID(inner.flush());
    const RowCodec rcodec(p.in2->types);
    std::vector<bool> matched(keep_right ? inner_rows : 0);
    Rows block(p.in->types);
    std::vector<Row> lrows;
    std::vector<bool> any;
    Row joined(lw + rw);
    const std::span<Value> joined_right(joined.data() + lw, rw);
    // A keyed join's keys of a pair: equal, none NULL (a hash join's match).
    const bool keyed = !p.exprs.empty();
    auto keys_match = [&](RowRef l, RowRef r) -> Expected<bool> {
        for (size_t j = 0; j < p.exprs.size(); j++) {
            Value lk, rk;
            if (p.exprs[j]->kind == BK::column) lk = l[size_t(p.exprs[j]->index)];
            else { LOGOS_TRY(lk, eval(*p.exprs[j], l, ctx)); }
            if (lk.null) return false;
            if (p.exprs2[j]->kind == BK::column) rk = r[size_t(p.exprs2[j]->index)];
            else { LOGOS_TRY(rk, eval(*p.exprs2[j], r, ctx)); }
            if (rk.null || !same(lk, rk)) return false;
        }
        return true;
    };
    auto pass = [&]() -> Expected<bool> {
        if (block.size() == 0) return true;
        lrows.assign(block.size(), Row(lw));
        for (size_t i = 0; i < block.size(); i++) block.decode(i, lrows[i]);
        any.assign(block.size(), false);
        SpillReader rd(inner, 0, inner.size());
        std::string_view b;
        for (uint64_t ri = 0;; ri++) {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            LOGOS_TRY(bool more, rd.next(b));
            if (!more) break;
            rcodec.decode(b, joined_right);
            for (size_t li = 0; li < lrows.size(); li++) {
                if (keyed) {
                    LOGOS_TRY(bool eq, keys_match(lrows[li], RowRef(joined_right.data(), rw)));
                    if (!eq) continue;
                }
                std::copy(lrows[li].begin(), lrows[li].end(), joined.begin());
                if (p.pred) {
                    LOGOS_TRY(bool ok, eval_pred(*p.pred, joined, ctx));
                    if (!ok) continue;
                }
                any[li] = true;
                if (keep_right) matched[ri] = true;
                LOGOS_TRY(bool m, give(sink, joined, ctx));
                if (!m) return false;
            }
        }
        if (keep_left) {
            for (size_t j = 0; j < rw; j++) joined[lw + j] = Value::null_of(p.in2->types[j].id);
            for (size_t li = 0; li < lrows.size(); li++) {
                if (any[li]) continue;
                std::copy(lrows[li].begin(), lrows[li].end(), joined.begin());
                LOGOS_TRY(bool m, give(sink, joined, ctx));
                if (!m) return false;
            }
        }
        block = Rows(p.in->types);
        return true;
    };
    LOGOS_TRY(bool more, left_in([&](RowRef l) -> Expected<bool> {
        LOGOS_TRY(uint32_t n, block.append(l));
        (void)n;
        if (int64_t(block.bytes() + block.size() * (16 + lw * sizeof(Value))) > ctx.work_mem) return pass();
        return true;
    }));
    if (!more) return false;
    LOGOS_TRY(bool m, pass());
    if (!m) return false;
    if (keep_right) {
        for (size_t j = 0; j < lw; j++) joined[j] = Value::null_of(p.in->types[j].id);
        SpillReader rd(inner, 0, inner.size());
        std::string_view b;
        for (uint64_t ri = 0;; ri++) {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            LOGOS_TRY(bool more2, rd.next(b));
            if (!more2) break;
            if (matched[ri]) continue;
            rcodec.decode(b, joined_right);
            LOGOS_TRY(bool m2, give(sink, joined, ctx));
            if (!m2) return false;
        }
    }
    return true;
}

static Expected<bool> run_hash_join(const Plan& p, Ctx& ctx, const Sink& sink,
                                    const std::function<Expected<bool> (const Sink&)>& right_in,
                                    const std::function<Expected<bool> (const Sink&)>& left_in, int depth)
{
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
    const bool keep_left = p.join == ast::JoinKind::left || p.join == ast::JoinKind::full;
    const bool keep_right = p.join == ast::JoinKind::right || p.join == ast::JoinKind::full;

    constexpr size_t PARTS = 32;
    constexpr int MAX_DEPTH = 4;
    const bool can_spill = keyed && ctx.work_mem > 0 && depth < MAX_DEPTH;
    // SS4d: without keys, past work_mem the inner rows in one spill; T-R6:
    // with keys too at the last level (a partition its levels did not split).
    const bool can_nl = ctx.work_mem > 0 && (!keyed || depth >= MAX_DEPTH);
    std::optional<SpillFile> inner;
    uint64_t inner_rows = 0;
    bool spilling = false;
    std::vector<std::optional<SpillFile>> rparts, lparts;
    const RowCodec rcodec(p.in2->types), lcodec(p.in->types);
    std::string bytes;
    auto part_of = [&](RowRef key) { return size_t(hash_values(key) >> (59 - 5 * depth)) & (PARTS - 1); };
    auto put = [&](std::vector<std::optional<SpillFile>>& parts, const RowCodec& codec, size_t i, RowRef row) -> Expected<void> {
        if (parts.empty()) parts.resize(PARTS);
        if (!parts[i]) {
            LOGOS_TRY(parts[i], SpillFile::create(ctx.st));
        }
        bytes.clear();
        codec.encode(row, bytes);
        LOGOS_TRY(uint64_t off, parts[i]->append(bytes));
        (void)off;
        return {};
    };

    Rows right(concat(p.in2->types, extra));
    RowIndex index;
    {
        Row k(p.exprs2.size()), ex(extra.size());
        uint32_t since_check = 0;
        LOGOS_TRY(bool r1, right_in([&](RowRef r) -> Expected<bool> {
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
            if (inner) {
                bytes.clear();
                rcodec.encode(r.first(rw), bytes);
                LOGOS_TRY(uint64_t off, inner->append(bytes));
                (void)off;
                inner_rows++;
                return true;
            }
            if (spilling) {
                // A NULL key matches nothing: kept (partition 0) only to come out unmatched.
                if (null && !keep_right) return true;
                LOGOS_TRY_VOID(put(rparts, rcodec, null ? 0 : part_of(k), r.first(rw)));
                return true;
            }
            LOGOS_TRY(uint32_t row, right.append(r, ex));
            if (keyed && !null) index.insert(hash_values(k), row);
            if (can_nl && ++since_check == 1024) {
                since_check = 0;
                if (int64_t(right.bytes() + right.size() * 16) > ctx.work_mem) {
                    LOGOS_TRY(inner, SpillFile::create(ctx.st));
                    Row cells(right.arity());
                    for (size_t i = 0; i < right.size(); i++) {
                        right.decode(i, cells);
                        bytes.clear();
                        rcodec.encode(std::span<const Value>(cells.data(), rw), bytes);
                        LOGOS_TRY(uint64_t off, inner->append(bytes));
                        (void)off;
                    }
                    inner_rows = right.size();
                    right = Rows(concat(p.in2->types, extra));
                    index = RowIndex();
                }
            }
            if (can_spill && ++since_check == 1024) {
                since_check = 0;
                if (int64_t(right.bytes() + right.size() * 16) > ctx.work_mem) {
                    // The rows built so far to the partitions, the index dropped.
                    spilling = true;
                    Row cells(right.arity()), key(p.exprs2.size());
                    for (size_t i = 0; i < right.size(); i++) {
                        right.decode(i, cells);
                        bool knull = false;
                        for (size_t j = 0; j < key.size(); j++) {
                            key[j] = cells[at[j]];
                            knull |= key[j].null;
                        }
                        if (knull && !keep_right) continue;
                        LOGOS_TRY_VOID(put(rparts, rcodec, knull ? 0 : part_of(key), std::span<const Value>(cells.data(), rw)));
                    }
                    right = Rows(concat(p.in2->types, extra));
                    index = RowIndex();
                }
            }
            return true;
        }));
        (void)r1;
    }
    if (inner) return run_block_nested_loop(p, ctx, sink, *inner, inner_rows, left_in);
    // A probe's key against a right row's key cells.
    auto key_equal = [&](uint32_t ri, RowRef key) {
        for (size_t j = 0; j < key.size(); j++) {
            if (!same(right.cell(ri, at[j]), key[j])) return false;
        }
        return true;
    };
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
        return give(sink, joined, ctx);
    };
    LOGOS_TRY(bool more, left_in([&](RowRef l) -> Expected<bool> {
        std::copy(l.begin(), l.end(), joined.begin());
        bool any = false;
        if (keyed) {
            bool null = false;
            for (size_t j = 0; j < p.exprs.size(); j++) {
                LOGOS_TRY(key[j], eval(*p.exprs[j], l, ctx));
                null |= key[j].null;
            }
            if (spilling && !null) {
                LOGOS_TRY_VOID(put(lparts, lcodec, part_of(key), l));
                return true;
            }
            if (!null && !spilling) {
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
            LOGOS_TRY(bool m, give(sink, joined, ctx));
            if (!m) return false;
        }
    }
    if (!spilling) return true;
    // The batches: each pair of partitions joined, the hash's next bits.
    right = Rows();
    index = RowIndex();
    auto reader = [&](std::optional<SpillFile>* f, const RowCodec& codec) {
        return [&ctx, f, &codec](const Sink& to) -> Expected<bool> {
            if (!f || !*f) return true;
            LOGOS_TRY_VOID((*f)->flush());
            SpillReader rd(**f, 0, (*f)->size());
            Row row(codec.layout().arity());
            std::string_view b;
            while (true) {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                LOGOS_TRY(bool m, rd.next(b));
                if (!m) return true;
                codec.decode(b, row);
                LOGOS_TRY(bool m2, give(to, row, ctx));
                if (!m2) return false;
            }
        };
    };
    // T-R6: the inner rows all in one partition (one key, or keys of one hash
    // prefix): the next bits would not split them either, each level a copy
    // of them all alive; that partition goes to the last level (its block
    // nested loop) at once.
    const size_t inner_parts = size_t(std::ranges::count_if(rparts, [](const auto& f) { return f.has_value(); }));
    const int next_depth = inner_parts == 1 ? MAX_DEPTH : depth + 1;
    for (size_t i = 0; i < PARTS; i++) {
        std::optional<SpillFile>* rf = rparts.empty() || !rparts[i] ? nullptr : &rparts[i];
        std::optional<SpillFile>* lf = lparts.empty() || !lparts[i] ? nullptr : &lparts[i];
        if (!rf && !lf) continue;
        if (!rf && !keep_left) continue;   // no inner rows: no match, none kept
        if (!lf && !keep_right) continue;
        LOGOS_TRY(bool m, run_hash_join(p, ctx, sink, reader(rf, rcodec), reader(lf, lcodec), next_depth));
        if (!m) return false;
        if (rf) rf->reset();
        if (lf) lf->reset();
    }
    return true;
}

// The distinct rows `input` gives (PK::distinct, UNION; docs/session-store-design.md,
// SS4): by the row, or by the keys `exprs` gives (DISTINCT ON). Past work_mem
// no new key is kept: a row of a key not seen goes to one of 32 partitions by
// the key's hash, each made distinct after the rows in memory (W4's way).
// `depth`: the partitions it is of.
static Expected<bool> run_distinct(Ctx& ctx, const Sink& sink, std::span<const SqlType> row_types,
                                   const std::vector<BExprP>& exprs,
                                   const std::function<Expected<bool> (const Sink&)>& input, int depth)
{
    std::vector<SqlType> key_types;
    for (const auto& e: exprs) key_types.push_back(e->type);
    RowSet seen(exprs.empty() ? row_types : std::span<const SqlType>(key_types));
    Row key(exprs.size());
    constexpr size_t PARTS = 32;
    constexpr int MAX_DEPTH = 6;
    const bool can_spill = ctx.work_mem > 0 && depth < MAX_DEPTH;
    bool spilling = false;
    uint32_t since_check = 0;
    std::vector<std::optional<SpillFile>> parts;
    const RowCodec codec(row_types);
    std::string bytes;
    LOGOS_TRY(bool m, input([&](RowRef r) -> Expected<bool> {
        RowRef k = r;
        if (!exprs.empty()) {
            for (size_t i = 0; i < exprs.size(); i++) {
                LOGOS_TRY(key[i], eval(*exprs[i], r, ctx));
            }
            k = key;
        }
        if (spilling) {
            if (seen.find(k) >= 0) return true;
            const size_t part = size_t(seen.hash(k) >> (59 - 5 * depth)) & (PARTS - 1);
            if (parts.empty()) parts.resize(PARTS);
            if (!parts[part]) {
                LOGOS_TRY(parts[part], SpillFile::create(ctx.st));
            }
            bytes.clear();
            codec.encode(r, bytes);
            LOGOS_TRY(uint64_t off, parts[part]->append(bytes));
            (void)off;
            return true;
        }
        LOGOS_TRY(bool fresh, seen.insert(k));
        if (!fresh) return true;
        if (can_spill && ++since_check == 1024) {
            since_check = 0;
            spilling = int64_t(seen.rows().bytes() + seen.size() * 16) > ctx.work_mem;
        }
        return sink(r);
    }));
    if (!m) return false;
    if (!parts.empty()) seen = RowSet();
    Row in(row_types.size());
    for (size_t i = 0; i < parts.size(); i++) {
        if (!parts[i]) continue;
        LOGOS_TRY_VOID(parts[i]->flush());
        SpillFile& f = *parts[i];
        const uint64_t end = f.size();
        LOGOS_TRY(bool m2, run_distinct(ctx, sink, row_types, exprs, [&](const Sink& to) -> Expected<bool> {
            SpillReader rd(f, 0, end);
            std::string_view b;
            while (true) {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                LOGOS_TRY(bool more, rd.next(b));
                if (!more) return true;
                codec.decode(b, in);
                LOGOS_TRY(bool m3, give(to, in, ctx));
                if (!m3) return false;
            }
        }, depth + 1));
        if (!m2) return false;
        parts[i].reset();
    }
    return true;
}

// INTERSECT and EXCEPT [ALL] (SS4b, docs/session-store-design.md): the
// right side's distinct rows and their counts in a RowSet until work_mem;
// then a right row of a new key goes to one of 32 partitions by its hash. A
// left row of a key in memory is decided there; one of another key goes to
// the left partition of its hash when that has right rows (none: its key is
// not on the right). EXCEPT's emitted rows (its distinct ones not on the
// right) are bounded the same way: past work_mem a new one goes to its left
// partition. Each pair of partitions after, as a set operation of its own.
static Expected<bool> run_setop(const Plan& p, Ctx& ctx, const Sink& sink,
                                const std::function<Expected<bool> (const Sink&)>& right_input,
                                const std::function<Expected<bool> (const Sink&)>& left_input, int depth)
{
    constexpr size_t PARTS = 32;
    constexpr int MAX_DEPTH = 6;
    const bool can_spill = ctx.work_mem > 0 && depth < MAX_DEPTH;
    const bool intersect = p.setop == ast::SetOp::intersect;
    const RowCodec codec(p.types);
    std::string bytes;
    std::vector<std::optional<SpillFile>> rparts, lparts;
    const std::vector<uint16_t> colls = nondet_colls(p.types);   // G15b
    auto spill = [&](std::vector<std::optional<SpillFile>>& parts, RowRef r) -> Expected<void> {
        const size_t part = size_t(hash_values(r, colls) >> (59 - 5 * depth)) & (PARTS - 1);
        if (parts.empty()) parts.resize(PARTS);
        if (!parts[part]) {
            LOGOS_TRY(parts[part], SpillFile::create(ctx.st));
        }
        bytes.clear();
        codec.encode(r, bytes);
        LOGOS_TRY(uint64_t off, parts[part]->append(bytes));
        (void)off;
        return {};
    };
    auto part_of = [&](RowRef r) { return size_t(hash_values(r, colls) >> (59 - 5 * depth)) & (PARTS - 1); };

    // The right side's distinct rows and their counts.
    RowSet right(p.types);
    std::vector<int64_t> counts;
    bool rspill = false;
    uint32_t since_check = 0;
    LOGOS_TRY(bool r1, right_input([&](RowRef r) -> Expected<bool> {
        if (rspill) {
            if (const int64_t at = right.find(r); at >= 0) {
                counts[size_t(at)]++;
                return true;
            }
            LOGOS_TRY_VOID(spill(rparts, r));
            return true;
        }
        LOGOS_TRY(auto f, right.find_or_insert(r));
        if (f.second) counts.push_back(0);
        counts[f.first]++;
        if (can_spill && ++since_check == 1024) {
            since_check = 0;
            rspill = int64_t(right.rows().bytes() + right.size() * 24) > ctx.work_mem;
        }
        return true;
    }));
    (void)r1;
    RowSet emitted(p.types);
    bool espill = false;
    since_check = 0;
    LOGOS_TRY(bool m, left_input([&](RowRef r) -> Expected<bool> {
        const int64_t at = right.find(r);
        if (at < 0 && !rparts.empty() && rparts[part_of(r)]) {
            // Its key may be in the right side's partition.
            LOGOS_TRY_VOID(spill(lparts, r));
            return true;
        }
        const bool in_right = at >= 0 && counts[size_t(at)] > 0;
        if (p.all) {
            if (in_right) counts[size_t(at)]--;
            if (intersect != in_right) return true;
            return sink(r);
        }
        if (intersect != in_right) return true;
        if (espill) {
            if (emitted.find(r) >= 0) return true;
            LOGOS_TRY_VOID(spill(lparts, r));
            return true;
        }
        LOGOS_TRY(bool fresh, emitted.insert(r));
        if (!fresh) return true;
        if (can_spill && ++since_check == 1024) {
            since_check = 0;
            espill = int64_t(emitted.rows().bytes() + emitted.size() * 16) > ctx.work_mem;
        }
        return sink(r);
    }));
    if (!m) return false;
    if (lparts.empty()) return true;
    right = RowSet();
    std::vector<int64_t>().swap(counts);
    emitted = RowSet();
    Row in(p.types.size());
    auto reader = [&](std::optional<SpillFile>* f) {
        return [&ctx, &codec, &in, f](const Sink& to) -> Expected<bool> {
            if (!f || !*f) return true;
            LOGOS_TRY_VOID((*f)->flush());
            SpillReader rd(**f, 0, (*f)->size());
            std::string_view b;
            while (true) {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                LOGOS_TRY(bool more, rd.next(b));
                if (!more) return true;
                codec.decode(b, in);
                LOGOS_TRY(bool m3, give(to, in, ctx));
                if (!m3) return false;
            }
        };
    };
    for (size_t i = 0; i < PARTS; i++) {
        if (!lparts[i]) continue;
        std::optional<SpillFile>* rf = rparts.empty() || !rparts[i] ? nullptr : &rparts[i];
        LOGOS_TRY(bool m2, run_setop(p, ctx, sink, reader(rf), reader(&lparts[i]), depth + 1));
        if (!m2) return false;
        lparts[i].reset();
        if (rf) rf->reset();
    }
    return true;
}

// A hash aggregate (PK::aggregate) over the rows `input` gives; `depth`: the
// partitions it is of (W4).
static Expected<bool> run_aggregate(const Plan& p, Ctx& ctx, const Sink& sink,
                                    const std::function<Expected<bool> (const Sink&)>& input, int depth)
{
    // The groups' keys in a RowSet; a group's number is its row's.
    RowSet groups(types_of(p.exprs));
    std::vector<AggState> states;
    const size_t na = p.aggs.size();
    Row key(p.exprs.size());
    // Aggregates with ORDER BY: (group, keys, arguments) sorted by group and
    // keys, accumulated in that order after the input. SS4f
    // (docs/session-store-design.md 5.3): an external sort each, a share of
    // work_mem. T-R6 (docs/session-store-review.md): DISTINCT aggregates
    // are bounded so too (a set of the values seen was not, in a group).
    // - One whose result does not depend on its values' order (count, sum,
    //   min, ...: `hashed`) keeps a set of the (group, value) pairs seen, a
    //   new one accumulated at once. Past its share of work_mem the set is
    //   kept as it is; a pair not in it goes to a spill, made distinct after
    //   the input by run_distinct (its partitions) and accumulated.
    // - The others (array_agg, string_agg, the json ones) are sorted by
    //   group, keys and their distinct values (an ORDER BY is of them: the
    //   binder's 42P10), a row equal to the one before skipped.
    // (A sort of every value cost 3 times a set's instructions.)
    auto hashed = [](const AggSpec& sp) {
        return sp.distinct && sp.order.empty() && !sp.raw && sp.fn != AggFn::array_agg && sp.fn != AggFn::string_agg &&
               sp.fn != AggFn::json_agg && sp.fn != AggFn::json_object_agg;
    };
    auto sorted_agg = [](const AggSpec& sp) { return !sp.order.empty() || (sp.distinct && sp.fn < AggFn::dl_count); };
    std::vector<Seen> seen(na);
    for (size_t a = 0; a < na; a++) {
        if (!hashed(p.aggs[a])) continue;
        seen[a].types = {SqlType{TypeId::int8}, p.aggs[a].arg->type};
        seen[a].set = RowSet(seen[a].types);
        seen[a].codec = RowCodec(seen[a].types);
        seen[a].kept = true;
    }
    std::vector<std::optional<ExternalSort>> ordered(na);
    size_t nordered = 0;
    for (const auto& sp: p.aggs) nordered += sorted_agg(sp) ? 1 : 0;
    const int64_t sort_budget = ctx.work_mem > 0 ? std::max<int64_t>(ctx.work_mem / int64_t(nordered + 1), 64 << 10) : 0;
    // A DISTINCT aggregate's distinct cells in its sorted rows: its raw
    // arguments (json's), or its argument.
    auto distinct_cells = [](const AggSpec& sp, std::vector<size_t>& at) {
        const size_t nk = sp.order.size();
        at.clear();
        if (sp.raw) {
            at.push_back(nk + 3);
            if (sp.raw2) at.push_back(nk + 4);
        }
        else {
            at.push_back(nk + 1);
        }
    };
    std::vector<size_t> dcells;
    auto make_sort = [&](size_t a) {
        const AggSpec& sp = p.aggs[a];
        std::vector<SqlType> t{SqlType{TypeId::int8}};
        for (const auto& k: sp.order) t.push_back(k->type);
        t.push_back(sp.arg ? sp.arg->type : SqlType{TypeId::int8});
        t.push_back(sp.arg2 ? sp.arg2->type : SqlType{TypeId::int8});
        if (sp.raw) t.push_back(sp.raw->type);
        if (sp.raw2) t.push_back(sp.raw2->type);
        std::vector<ExternalSort::Key> keys{{0, false, false}};
        for (size_t k = 0; k < sp.order.size(); k++) keys.push_back({k + 1, bool(sp.desc[k]), bool(sp.nulls_first[k])});
        if (sp.distinct) {
            // An ORDER BY is of the first distinct cell already.
            distinct_cells(sp, dcells);
            for (size_t i = sp.order.empty() ? 0 : 1; i < dcells.size(); i++) keys.push_back({dcells[i], false, false});
        }
        ordered[a].emplace(std::move(t), std::move(keys), ctx, sort_budget);
    };
    for (size_t a = 0; a < na; a++) {
        if (sorted_agg(p.aggs[a]) && !hashed(p.aggs[a])) make_sort(a);
    }
    Row okeys;
    // W4 (docs/sql-work-mem.md): past work_mem no new groups; a row of a new
    // group goes, as its input row, to one of 32 partitions by its key's
    // hash, each aggregated after the groups in memory.
    constexpr size_t PARTS = 32;
    constexpr int MAX_DEPTH = 6;
    const bool can_spill = ctx.work_mem > 0 && !p.exprs.empty() && depth < MAX_DEPTH;
    bool spilling = false;
    uint32_t since_check = 0;
    std::vector<std::optional<SpillFile>> parts;
    const RowCodec codec(p.in->types);
    std::string bytes;
    auto agg_bytes = [&]() {
        size_t b = groups.rows().bytes() + groups.size() * 16 + states.capacity() * sizeof(AggState);
        for (const auto& o: ordered) b += o ? o->rows().bytes() : 0;
        for (const auto& x: seen) b += x.set.rows().bytes();
        return int64_t(b);
    };
    LOGOS_TRY(bool r1, input([&](RowRef r) -> Expected<bool> {
        for (size_t i = 0; i < p.exprs.size(); i++) {
            LOGOS_TRY(key[i], eval(*p.exprs[i], r, ctx));
        }
        std::pair<uint32_t, bool> g;
        if (spilling) {
            const int64_t f = groups.find(key);
            if (f < 0) {
                const size_t part = size_t(groups.hash(key) >> (59 - 5 * depth)) & (PARTS - 1);
                if (parts.empty()) parts.resize(PARTS);
                if (!parts[part]) {
                    LOGOS_TRY(parts[part], SpillFile::create(ctx.st));
                }
                bytes.clear();
                codec.encode(r, bytes);
                LOGOS_TRY(uint64_t off, parts[part]->append(bytes));
                (void)off;
                return true;
            }
            g = {uint32_t(f), false};
        }
        else {
            LOGOS_TRY(g, groups.find_or_insert(key));
        }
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
            if (seen[a].kept) {
                // A NULL is not accumulated (count's, sum's, ...).
                if (v.null) continue;
                const Value pair[2] = {Value::of_int(TypeId::int8, int64_t(g.first)), v};
                if (!seen[a].full) {
                    LOGOS_TRY(bool fresh, seen[a].set.insert(std::span<const Value>(pair, 2)));
                    if (!fresh) continue;
                    if (ctx.work_mem > 0 && int64_t(seen[a].set.rows().bytes() + seen[a].set.size() * 16) > sort_budget) {
                        seen[a].full = true;
                    }
                    LOGOS_TRY_VOID(accumulate(spec, st[a], v, ctx.pool, &v2));
                    continue;
                }
                if (seen[a].set.find(std::span<const Value>(pair, 2)) >= 0) continue;
                if (!seen[a].rest) {
                    LOGOS_TRY(seen[a].rest, SpillFile::create(ctx.st));
                }
                bytes.clear();
                seen[a].codec.encode(std::span<const Value>(pair, 2), bytes);
                LOGOS_TRY(uint64_t off, seen[a].rest->append(bytes));
                (void)off;
                continue;
            }
            if (ordered[a]) {
                // A NULL is not accumulated (array_agg's and the json ones' are).
                if (spec.distinct && v.null && spec.fn != AggFn::array_agg && spec.fn != AggFn::json_agg &&
                    spec.fn != AggFn::json_object_agg) continue;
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
                LOGOS_TRY_VOID(ordered[a]->append(okeys));
                continue;
            }
            if (spec.fn >= AggFn::dl_count) {
                LOGOS_TRY(bool best, accumulate_dl(spec, st[a], v, ctx.pool));
                if (best && !spec.witnesses.empty()) {
                    st[a].witness.resize(spec.witnesses.size());
                    st[a].witness_buf.resize(spec.witnesses.size());
                    for (size_t w = 0; w < spec.witnesses.size(); w++) {
                        LOGOS_TRY(auto x, eval(*spec.witnesses[w], r, ctx));
                        st[a].witness[w] = hold(st[a].witness_buf[w], x);
                    }
                }
                continue;
            }
            LOGOS_TRY_VOID(accumulate(spec, st[a], v, ctx.pool, &v2));
        }
        if (can_spill && !spilling && ++since_check == 1024) {
            since_check = 0;
            spilling = agg_bytes() > ctx.work_mem;
        }
        return true;
    }));
    (void)r1;
    for (size_t a = 0; a < na; a++) {
        const AggSpec& spec = p.aggs[a];
        if (!ordered[a]) continue;
        const size_t nk = spec.order.size();
        const size_t nraw = (spec.raw ? 1 : 0) + (spec.raw2 ? 1 : 0);
        // DISTINCT: the group and distinct cells of the row before, held.
        if (spec.distinct) distinct_cells(spec, dcells);
        int64_t prev_group = -1;
        std::vector<Value> prev(dcells.size());
        std::vector<std::unique_ptr<std::string>> prev_buf(dcells.size());
        // H-R10: a nondeterministic collation's argument: equal by it (the sort
        // puts its equal values together), not by the bytes.
        uint16_t nd_coll = 0;
        if (spec.distinct && !spec.raw && spec.arg && collatable(spec.arg->type) && collate_nondeterministic(spec.arg->type.coll)) {
            nd_coll = spec.arg->type.coll;
        }
        LOGOS_TRY(bool m, ordered[a]->finish(nk + 3 + nraw, [&](RowRef cells) -> Expected<bool> {
            const int64_t g = cells[0].i;
            if (spec.distinct) {
                bool dup = g == prev_group;
                for (size_t i = 0; dup && i < dcells.size(); i++) {
                    const Value& x = prev[i];
                    const Value& y = cells[dcells[i]];
                    dup = nd_coll && !x.null && !y.null ? compare(x, y, nd_coll) == 0 : same(x, y);
                }
                if (dup) return true;
                prev_group = g;
                for (size_t i = 0; i < dcells.size(); i++) prev[i] = hold(prev_buf[i], cells[dcells[i]]);
            }
            LOGOS_TRY_VOID(accumulate(spec, states[size_t(g) * na + a], cells[nk + 1], ctx.pool,
                                      &cells[nk + 2]));
            return true;
        }));
        (void)m;
        ordered[a].reset();
    }
    for (size_t a = 0; a < na; a++) {
        if (!seen[a].rest) continue;
        Seen& x = seen[a];
        LOGOS_TRY_VOID(x.rest->flush());
        static const std::vector<BExprP> none;
        const AggSpec& spec = p.aggs[a];
        LOGOS_TRY(bool m, run_distinct(ctx, [&](RowRef pair) -> Expected<bool> {
            LOGOS_TRY_VOID(accumulate(spec, states[size_t(pair[0].i) * na + a], pair[1], ctx.pool));
            return true;
        }, x.types, none, [&](const Sink& to) -> Expected<bool> {
            SpillReader rd(*x.rest, 0, x.rest->size());
            Row pair(2);
            std::string_view b;
            while (true) {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                LOGOS_TRY(bool more, rd.next(b));
                if (!more) return true;
                x.codec.decode(b, pair);
                LOGOS_TRY(bool m2, give(to, pair, ctx));
                if (!m2) return false;
            }
        }, 0));
        (void)m;
        x.rest.reset();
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
        // A group's results' strings released after its row (W1).
        const size_t mark = ctx.pool.mark();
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
        if (ctx.release_rows) ctx.pool.release(mark);
        if (!m) return false;
    }
    // The partitions, each an input of its own, the hash's next bits; the
    // groups given are freed first.
    if (!parts.empty()) {
        groups = RowSet();
        std::vector<AggState>().swap(states);
        std::vector<std::optional<ExternalSort>>().swap(ordered);
        std::vector<Seen>().swap(seen);
    }
    Row in(p.in->types.size());
    for (size_t i = 0; i < parts.size(); i++) {
        if (!parts[i]) continue;
        LOGOS_TRY_VOID(parts[i]->flush());
        SpillFile& f = *parts[i];
        const uint64_t end = f.size();
        LOGOS_TRY(bool m, run_aggregate(p, ctx, sink, [&](const Sink& to) -> Expected<bool> {
            SpillReader rd(f, 0, end);
            std::string_view b;
            while (true) {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                LOGOS_TRY(bool more, rd.next(b));
                if (!more) return true;
                codec.decode(b, in);
                LOGOS_TRY(bool m2, give(to, in, ctx));
                if (!m2) return false;
            }
        }, depth + 1));
        if (!m) return false;
        parts[i].reset();
    }
    return true;
}

// A sort's rows (PK::sort): all of them, or with `bound` >= 0 the first
// `bound` of the order only (docs/sql-top-n.md: kept rows trimmed at about
// twice the bound, a row not before the last kept one not kept). Past
// work_mem the rows sorted so far go to a run of a temporary file, the runs
// merged at the end (docs/sql-work-mem.md, W3).
static Expected<bool> run_sort(const Plan& p, Ctx& ctx, const Sink& sink, int64_t bound)
{
    // The rows with the keys that are not their columns after them; the
    // order sorted by the keys' cells.
    const size_t w = p.in->types.size(), k = p.exprs.size();
    std::vector<size_t> at(k);
    std::vector<BExprP> extra;
    std::vector<ExternalSort::Key> skeys(k);
    for (size_t j = 0; j < k; j++) {
        // A column's cells, unless the key orders by another collation (G15: `b COLLATE "x"`).
        if (p.exprs[j]->kind == BK::column && p.exprs[j]->type.coll == p.in->types[size_t(p.exprs[j]->index)].coll) {
            at[j] = size_t(p.exprs[j]->index);
        }
        else {
            at[j] = w + extra.size();
            extra.push_back(p.exprs[j]);
        }
        skeys[j] = {at[j], bool(p.desc[j]), bool(p.nulls_first[j])};
    }
    const auto types = concat(p.in->types, extra);
    ExternalSort es(types, std::move(skeys), ctx, ctx.work_mem);
    Row keys(extra.size());

    bool top = bound >= 0;
    const size_t keep = top ? size_t(bound) : 0;
    const size_t trim_at = top ? std::max<size_t>(2 * keep, keep + 1024) : 0;
    Row boundary(types.size());   // the last kept row (views into the sort's rows)
    bool bounded = false;
    auto trim = [&]() -> Expected<void> {
        const auto order = es.sorted();
        Rows kept(types);
        Row row(types.size());
        for (size_t i = 0; i < keep && i < order.size(); i++) {
            es.rows().decode(order[i], row);
            LOGOS_TRY(uint32_t n, kept.append(row));
            (void)n;
        }
        es.rows() = std::move(kept);
        bounded = es.rows().size() == keep && keep > 0;
        if (bounded) es.rows().decode(keep - 1, boundary);
        return {};
    };

    LOGOS_TRY(bool r1, run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
        for (size_t j = 0; j < extra.size(); j++) {
            LOGOS_TRY(keys[j], eval(*extra[j], r, ctx));
        }
        if (bounded) {
            // Before the boundary only (T1): the row's keys against its.
            bool before = false;
            for (size_t j = 0; j < k; j++) {
                const Value& a = at[j] < w ? r[at[j]] : keys[at[j] - w];
                const Value& b = boundary[at[j]];
                if (a.null || b.null) {
                    if (a.null && b.null) continue;
                    before = a.null == bool(p.nulls_first[j]);
                    break;
                }
                if (const int c = compare(a, b, types[at[j]].coll); c != 0) {
                    before = p.desc[j] ? c > 0 : c < 0;
                    break;
                }
            }
            if (!before) return true;
        }
        LOGOS_TRY(uint32_t n, es.rows().append(r, keys));
        if (top && es.rows().size() >= trim_at) {
            LOGOS_TRY_VOID(trim());
        }
        if ((n & 1023) == 1023 && es.over()) {
            if (top) {
                LOGOS_TRY_VOID(trim());
            }
            if (es.over()) {
                LOGOS_TRY_VOID(es.spill());
                // A bound whose rows do not fit: the sort is whole, its output cut by the LIMIT.
                top = false;
                bounded = false;
            }
        }
        return true;
    }));
    (void)r1;

    if (!es.spilled() && top) {
        const auto order = es.sorted();
        const size_t given = std::min(keep, order.size());
        Row out(w);
        for (size_t i = 0; i < given; i++) {
            es.rows().decode(order[i], out);
            LOGOS_TRY(bool m, give(sink, out, ctx));
            if (!m) return false;
        }
        return true;
    }
    return es.finish(w, [&](RowRef x) -> Expected<bool> {
        return give(sink, x.first(w), ctx);
    });
}

// The common keys of a window node's functions' PARTITION BYs (equal
// canonical keys), the first function's expressions.
static std::vector<BExprP> common_partition(const Plan& p)
{
    std::vector<BExprP> r;
    if (p.wins.empty()) return r;
    for (const auto& e: p.wins[0].partition) {
        if (e->key.empty()) continue;
        bool all = true;
        for (size_t k = 1; k < p.wins.size() && all; k++) {
            all = std::ranges::any_of(p.wins[k].partition, [&](const BExprP& x) { return x->key == e->key; });
        }
        if (all) r.push_back(e);
    }
    return r;
}

// SS4g (docs/session-store-design.md 5.3): a window node without PARTITION
// BY keys common to its functions, past its budget, as PostgreSQL's chain:
// for each function in turn the rows (the input's columns, the values of the
// functions before it, its partition's and order's keys after) through an
// ExternalSort by its keys, its values computed along the sorted rows and
// appended, the rows on to the next function's sort; the last one's to the
// output, in its order.

// Whether a function's values come from the rows before a row and its peers
// only (computed as the rows stream, nothing of the partition kept).
static bool window_streams(const WinSpec& ws, Ctx& ctx, int64_t& lag_by)
{
    using ast::BoundKind;
    switch (ws.fn) {
        case WinFn::row_number:
        case WinFn::rank:
        case WinFn::dense_rank:
            return true;
        case WinFn::lag: {
            lag_by = 1;
            if (ws.args.size() < 2) return true;
            const BExpr& o = *ws.args[1];
            if (o.kind != BK::constant && o.kind != BK::param) return false;
            auto v = eval(o, RowRef{}, ctx);
            if (!v || v->null || !is_integer(v->type) || v->i < 0 || v->i > (int64_t(1) << 20)) return false;
            lag_by = v->i;
            return true;
        }
        case WinFn::aggregate:
            if (ws.exclude || ws.start.kind != BoundKind::unbounded_preceding) return false;
            if (ws.mode == ast::FrameMode::none) return !ws.order.empty();
            return ws.end.kind == BoundKind::current;
        default:
            return false;
    }
}

// Two rows' cells [from, to) equal (NULLs equal), as a sort puts them together.
static bool same_cells(RowRef a, RowRef b, size_t from, size_t to)
{
    for (size_t c = from; c < to; c++) {
        if (a[c].null || b[c].null) {
            if (a[c].null && b[c].null) continue;
            return false;
        }
        if (compare(a[c], b[c]) != 0) return false;
    }
    return true;
}

// Function k over the rows `in` gives in its partitions' order: each row (the
// input's columns and k values) with its value to `emit`.
static Expected<bool> window_stage(const Plan& p, Ctx& ctx, size_t k, ExternalSort& in,
                                   const std::function<Expected<bool> (RowRef)>& emit)
{
    const WinSpec& ws = p.wins[k];
    const size_t w = p.in->types.size(), bw = w + k, np = ws.partition.size(), no = ws.order.size();
    const std::vector<SqlType>& types = in.types();
    const std::vector<SqlType> base_types(types.begin(), types.begin() + ptrdiff_t(bw));
    const std::vector<SqlType> key_types(types.begin() + ptrdiff_t(bw), types.end());
    int64_t lag_by = 1;
    const bool streams = window_streams(ws, ctx, lag_by);
    const bool peers = ws.fn == WinFn::aggregate && ws.mode != ast::FrameMode::rows;

    // The last row's keys, owned (the sort's rows live during their call only).
    const RowCodec kcodec(key_types);
    std::string kbuf;
    Row prevk(key_types.size());
    bool have_prev = false;
    auto keep_keys = [&](RowRef keys) {
        kbuf.clear();
        kcodec.encode(keys, kbuf);
        kcodec.decode(std::string_view(kbuf).substr(4), prevk);
        have_prev = true;
    };

    Row out(bw + 1);
    // Streaming: the partition's position, its peer group's start and number.
    uint64_t pos = 0, gstart = 0, gno = 0;
    AggState st;
    const SqlType lag_t = ws.args.empty() ? ws.type : ws.args[0]->type;
    Rows lagq(std::span<const SqlType>(&lag_t, 1));
    Rows group(base_types);     // an aggregate's peers waiting for their value
    // Not streaming: the partition's rows.
    Rows part(base_types);

    auto flush_group = [&]() -> Expected<bool> {
        if (group.size() == 0) return true;
        LOGOS_TRY(Value v, result(ws.agg, st, ctx.pool));
        for (size_t i = 0; i < group.size(); i++) {
            group.decode(i, std::span<Value>(out.data(), bw));
            out[bw] = v;
            LOGOS_TRY(bool m, emit(out));
            if (!m) return false;
        }
        group = Rows(base_types);
        return true;
    };
    auto flush_part = [&]() -> Expected<bool> {
        const size_t m = part.size();
        if (m == 0) return true;
        std::vector<BExprP> cols = ws.partition;
        cols.insert(cols.end(), ws.order.begin(), ws.order.end());
        cols.insert(cols.end(), ws.args.begin(), ws.args.end());
        Rows kv(types_of(cols));
        Row base(bw), vals(cols.size());
        for (size_t i = 0; i < m; i++) {
            part.decode(i, base);
            for (size_t c = 0; c < cols.size(); c++) {
                LOGOS_TRY(vals[c], eval(*cols[c], RowRef(base).first(w), ctx));
            }
            LOGOS_TRY(uint32_t x, kv.append(vals));
            (void)x;
        }
        std::vector<uint32_t> idx(m);
        for (uint32_t i = 0; i < m; i++) idx[i] = i;
        std::vector<Value> res(m);
        LOGOS_TRY_VOID(window_values(ws, kv, idx, ctx, res));
        for (size_t i = 0; i < m; i++) {
            part.decode(i, std::span<Value>(out.data(), bw));
            out[bw] = res[i];
            LOGOS_TRY(bool more, emit(out));
            if (!more) return false;
        }
        part = Rows(base_types);
        return true;
    };

    LOGOS_TRY(bool all, in.finish(types.size(), [&](RowRef x) -> Expected<bool> {
        const RowRef base = x.first(bw), keys = x.subspan(bw);
        const bool new_part = !have_prev || !same_cells(keys, prevk, 0, np);
        const bool new_group = new_part || !same_cells(keys, prevk, np, np + no);
        if (new_part || new_group) {
            if (peers && streams) {
                LOGOS_TRY(bool m, flush_group());
                if (!m) return false;
            }
            if (new_part && !streams) {
                const size_t mark = ctx.pool.mark();
                LOGOS_TRY(bool m, flush_part());
                if (ctx.release_rows) ctx.pool.release(mark);
                if (!m) return false;
            }
            keep_keys(keys);
        }
        if (!streams) {
            LOGOS_TRY(uint32_t n, part.append(base));
            (void)n;
            return true;
        }
        if (new_part) {
            pos = 0;
            gno = 0;
            st = AggState{};
            lagq = Rows(std::span<const SqlType>(&lag_t, 1));
        }
        else if (new_group) {
            gno++;
        }
        if (new_group) gstart = pos;
        const size_t mark = ctx.pool.mark();
        std::copy(base.begin(), base.end(), out.begin());
        Value& r = out[bw];
        switch (ws.fn) {
            case WinFn::row_number: r = Value::of_int(TypeId::int8, int64_t(pos + 1)); break;
            case WinFn::rank: r = Value::of_int(TypeId::int8, int64_t(gstart + 1)); break;
            case WinFn::dense_rank: r = Value::of_int(TypeId::int8, int64_t(gno + 1)); break;
            case WinFn::lag: {
                LOGOS_TRY(Value a, eval(*ws.args[0], base.first(w), ctx));
                LOGOS_TRY(uint32_t n, lagq.append(RowRef(&a, 1)));
                (void)n;
                if (pos >= uint64_t(lag_by)) {
                    lagq.decode(lagq.size() - 1 - size_t(lag_by), std::span<Value>(&r, 1));
                }
                else if (ws.args.size() > 2) {
                    LOGOS_TRY(r, eval(*ws.args[2], base.first(w), ctx));
                }
                else {
                    r = Value::null_of(ws.type.id);
                }
                // Only the last lag_by values are needed.
                if (lagq.size() > size_t(2 * lag_by + 1024)) {
                    Rows kept(std::span<const SqlType>(&lag_t, 1));
                    Value y;
                    for (size_t i = lagq.size() - size_t(lag_by) - 1; i < lagq.size(); i++) {
                        lagq.decode(i, std::span<Value>(&y, 1));
                        LOGOS_TRY(uint32_t n2, kept.append(RowRef(&y, 1)));
                        (void)n2;
                    }
                    // The value given views lagq's: decoded again from the kept rows.
                    if (pos >= uint64_t(lag_by)) kept.decode(kept.size() - 1 - size_t(lag_by), std::span<Value>(&r, 1));
                    lagq = std::move(kept);
                }
                break;
            }
            default: {   // a running aggregate
                Value v;
                if (ws.agg.arg) {
                    LOGOS_TRY(v, eval(*ws.args[0], base.first(w), ctx));
                }
                if (ws.agg.arg2) {   // H-R6: string_agg's, json_object_agg's
                    LOGOS_TRY(Value v2, eval(*ws.args[1], base.first(w), ctx));
                    LOGOS_TRY_VOID(accumulate(ws.agg, st, v, ctx.pool, &v2));
                }
                else {
                    LOGOS_TRY_VOID(accumulate(ws.agg, st, v, ctx.pool));
                }
                if (peers) {
                    LOGOS_TRY(uint32_t n, group.append(base));
                    (void)n;
                    pos++;
                    if (ctx.release_rows) ctx.pool.release(mark);
                    return true;
                }
                LOGOS_TRY(r, result(ws.agg, st, ctx.pool));
                break;
            }
        }
        pos++;
        LOGOS_TRY(bool m, emit(out));
        if (ctx.release_rows) ctx.pool.release(mark);
        return m;
    }));
    if (!all) return false;
    if (streams && peers) return flush_group();
    if (!streams) return flush_part();
    return true;
}

// The sort of function k's rows: the input's columns, k values, its keys.
static std::unique_ptr<ExternalSort> window_sort(const Plan& p, Ctx& ctx, size_t k)
{
    const WinSpec& ws = p.wins[k];
    std::vector<SqlType> t = p.in->types;
    for (size_t j = 0; j < k; j++) t.push_back(p.wins[j].type);
    const size_t bw = t.size();
    std::vector<ExternalSort::Key> keys;
    for (size_t i = 0; i < ws.partition.size(); i++) {
        t.push_back(ws.partition[i]->type);
        keys.push_back({bw + i, false, false});
    }
    for (size_t j = 0; j < ws.order.size(); j++) {
        t.push_back(ws.order[j]->type);
        keys.push_back({bw + ws.partition.size() + j, bool(ws.desc[j]), bool(ws.nulls_first[j])});
    }
    return std::make_unique<ExternalSort>(std::move(t), std::move(keys), ctx,
                                          std::max<int64_t>(ctx.work_mem / 3, int64_t(64) << 10));
}

// A row (the input's columns and k values) to function k's sort, its keys evaluated.
static Expected<void> window_sort_append(const Plan& p, Ctx& ctx, size_t k, ExternalSort& es, RowRef base, Row& keys)
{
    const WinSpec& ws = p.wins[k];
    const size_t w = p.in->types.size();
    keys.resize(ws.partition.size() + ws.order.size());
    for (size_t i = 0; i < ws.partition.size(); i++) {
        LOGOS_TRY(keys[i], eval(*ws.partition[i], base.first(w), ctx));
    }
    for (size_t j = 0; j < ws.order.size(); j++) {
        LOGOS_TRY(keys[ws.partition.size() + j], eval(*ws.order[j], base.first(w), ctx));
    }
    return es.append(base, keys);
}

static Expected<bool> run_window_chain(const Plan& p, Ctx& ctx, const Sink& sink, std::unique_ptr<ExternalSort> cur)
{
    Row keys;
    for (size_t k = 0; k < p.wins.size(); k++) {
        const bool last = k + 1 == p.wins.size();
        std::unique_ptr<ExternalSort> next = last ? nullptr : window_sort(p, ctx, k + 1);
        LOGOS_TRY(bool m, window_stage(p, ctx, k, *cur, [&](RowRef row) -> Expected<bool> {
            if (last) return give(sink, row, ctx);
            LOGOS_TRY_VOID(window_sort_append(p, ctx, k + 1, *next, row, keys));
            return true;
        }));
        if (!m) return false;
        cur = std::move(next);
    }
    return true;
}

// A window node (PK::window) over the rows `input` gives: the input
// materialized; per window function its partition's, order's and arguments'
// values beside it, the rows' order sorted by them, the values computed along
// it. The rows go out in the last function's order. SS4c
// (docs/session-store-design.md): past work_mem, when the functions share
// PARTITION BY keys, the rows go to 32 files by those keys' hash (a
// partition's rows in one file), each file a window node's input of its own.
static Expected<bool> run_window(const Plan& p, Ctx& ctx, const Sink& sink,
                                 const std::function<Expected<bool> (const Sink&)>& input, int depth)
{
    constexpr size_t PARTS = 32;
    constexpr int MAX_DEPTH = 6;
    const size_t w = p.in->types.size();
    const std::vector<BExprP> common = ctx.work_mem > 0 && depth < MAX_DEPTH ? common_partition(p) : std::vector<BExprP>{};
    Rows rows(p.in->types);
    std::vector<std::optional<SpillFile>> parts;
    const RowCodec codec(p.in->types);
    std::string bytes;
    Row key(common.size());
    uint32_t since_check = 0;
    const std::vector<uint16_t> colls = nondet_colls(types_of(common));   // G15b
    auto spill = [&](RowRef r) -> Expected<void> {
        for (size_t i = 0; i < common.size(); i++) {
            LOGOS_TRY(key[i], eval(*common[i], r, ctx));
        }
        const size_t part = size_t(hash_values(key, colls) >> (59 - 5 * depth)) & (PARTS - 1);
        if (!parts[part]) {
            LOGOS_TRY(parts[part], SpillFile::create(ctx.st));
        }
        bytes.clear();
        codec.encode(r, bytes);
        LOGOS_TRY(uint64_t off, parts[part]->append(bytes));
        (void)off;
        return {};
    };
    // SS4g: without common keys, past the budget, the chain of sorts.
    const bool can_chain = common.empty() && ctx.work_mem > 0 && !p.wins.empty();
    std::unique_ptr<ExternalSort> chain;
    Row chain_keys;
    LOGOS_TRY(bool r1, input([&](RowRef r) -> Expected<bool> {
        if (chain) {
            LOGOS_TRY_VOID(window_sort_append(p, ctx, 0, *chain, r, chain_keys));
            return true;
        }
        if (!parts.empty()) {
            LOGOS_TRY_VOID(spill(r));
            return true;
        }
        LOGOS_TRY(uint32_t n, rows.append(r));
        (void)n;
        if (can_chain && ++since_check == 1024) {
            since_check = 0;
            if (int64_t(rows.bytes()) * 3 > ctx.work_mem) {
                chain = window_sort(p, ctx, 0);
                Row in(w);
                for (size_t i = 0; i < rows.size(); i++) {
                    rows.decode(i, in);
                    LOGOS_TRY_VOID(window_sort_append(p, ctx, 0, *chain, in, chain_keys));
                }
                rows = Rows(p.in->types);
            }
        }
        else if (!common.empty() && ++since_check == 1024) {
            since_check = 0;
            // The rows, their functions' values and keys: about thrice the rows'.
            if (int64_t(rows.bytes()) * 3 > ctx.work_mem) {
                parts.resize(PARTS);
                Row in(w);
                for (size_t i = 0; i < rows.size(); i++) {
                    rows.decode(i, in);
                    LOGOS_TRY_VOID(spill(in));
                }
                rows = Rows(p.in->types);
            }
        }
        return true;
    }));
    (void)r1;
    if (chain) return run_window_chain(p, ctx, sink, std::move(chain));
    if (!parts.empty()) {
        // T-R6 (docs/session-store-review.md): the rows all in one file (one
        // key, or keys of one hash prefix): the next bits would not split them
        // either, each level a copy of them all; that file goes to the last
        // level (SS4g's chain of sorts) at once.
        const size_t used = size_t(std::ranges::count_if(parts, [](const auto& f) { return f.has_value(); }));
        const int next_depth = used == 1 ? MAX_DEPTH : depth + 1;
        Row in(w);
        for (size_t i = 0; i < PARTS; i++) {
            if (!parts[i]) continue;
            LOGOS_TRY_VOID(parts[i]->flush());
            SpillFile& f = *parts[i];
            const uint64_t end = f.size();
            LOGOS_TRY(bool m, run_window(p, ctx, sink, [&](const Sink& to) -> Expected<bool> {
                SpillReader rd(f, 0, end);
                std::string_view b;
                while (true) {
                    if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                    LOGOS_TRY(bool more, rd.next(b));
                    if (!more) return true;
                    codec.decode(b, in);
                    LOGOS_TRY(bool m2, give(to, in, ctx));
                    if (!m2) return false;
                }
            }, next_depth));
            if (!m) return false;
            parts[i].reset();
        }
        return true;
    }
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
        LOGOS_TRY(bool m, give(sink, out, ctx));
        if (!m) return false;
    }
    return true;
}

// PB1: json[b]_populate_record[set]'s and json[b]_to_record[set]'s rows of an
// input row (out of run's loop: its code there cost the other SRFs).
[[gnu::noinline]] static Expected<std::shared_ptr<const std::vector<std::vector<Value>>>> json_record_rows(const SrfCall& c, RowRef r, Ctx& ctx)
{
    std::vector<Value> ja(c.args.size());
    for (size_t j = 0; j < c.args.size(); j++) {
        LOGOS_TRY(ja[j], eval(*c.args[j], r, ctx));
    }
    std::vector<Value> base;
    const bool has_base = (c.jrec & 4) && !ja[0].null && ja[0].type == TypeId::record;
    if (has_base) base = record_fields(ja[0].s);
    std::span<const RecordField> fields = record_shape_fields(c.shape);
    std::vector<RecordField> own;
    if ((c.jrec & 8) && has_base) {
        // A record of no type: its own fields' names and types, the column
        // definition list's to match (tupledesc_match).
        own = record_value_fields(base, c.bshape);
        LOGOS_TRY_VOID(row_shape_matched(own, fields));
        fields = own;
    }
    else if (has_base && !record_shape_name(c.shape) && base.size() != fields.size()) {
        own = record_value_fields(base, c.shape);   // a ROW(...) of another shape than the column's first
        fields = own;
    }
    LOGOS_TRY(auto rows, json_populate(ja.back(), fields, has_base ? &base : nullptr, c.jrec & 2, json_record_fn_name(c.jrec & 7), ctx.pool));
    if (c.col < 0) {
        // The select list's: a row a record (of one field too).
        for (auto& row: rows) row = {Value::of_text(TypeId::record, ctx.pool.keep(make_record(row)))};
    }
    return std::make_shared<const std::vector<std::vector<Value>>>(std::move(rows));
}

Expected<bool> run(const Plan& p, Ctx& ctx, const Sink& sink)
{
    if (p.jit) [[unlikely]] {
        return jit_run(p, ctx, sink);
    }
    switch (p.kind) {
        case PK::one: return sink(RowRef{});

        case PK::scan: {
            if (p.index || p.part) return run_index_scan(p, RowRef{}, ctx, sink);
            bool stopped = false;
            LOGOS_TRY_VOID(ctx.st->stream(*p.table, [&](int64_t, RowRef row) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                LOGOS_TRY(bool more, give(sink, row, ctx));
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
                LOGOS_TRY(bool more, give(sink, row, ctx));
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

        case PK::join:
            return run_hash_join(p, ctx, sink, [&](const Sink& to) { return run(*p.in2, ctx, to); },
                                 [&](const Sink& to) { return run(*p.in, ctx, to); }, 0);

        case PK::aggregate:
            if (p.count_rows) {
                LOGOS_TRY(int64_t n, ctx.st->row_count(*p.in->table));
                Row out(p.aggs.size(), Value::of_int(TypeId::int8, n));
                return sink(out);
            }
            return run_aggregate(p, ctx, sink, [&](const Sink& to) { return run(*p.in, ctx, to); }, 0);

        case PK::sort: return run_sort(p, ctx, sink, -1);

        case PK::limit: {
            LOGOS_TRY(int64_t limit, count_of(p.limit, ctx, "LIMIT"));
            LOGOS_TRY(int64_t offset, count_of(p.offset, ctx, "OFFSET"));
            if (p.with_ties && limit < 0 && p.limit) {
                return sql_error("2201W", "row count cannot be null in FETCH FIRST ... WITH TIES clause");
            }
            if (limit == 0) return true;
            int64_t seen = 0, given = 0;
            bool stopped = false;
            // WITH TIES (X-R4): the last given row's keys, held; then the rows
            // equal to it on them (NULLs equal, as the sort orders them).
            Row last(p.with_ties ? p.exprs.size() : 0);
            std::vector<std::unique_ptr<std::string>> last_bufs(last.size());
            auto keys_of = [&](RowRef r, size_t j) { return eval(*p.exprs[j], r, ctx); };
            auto take = [&](RowRef r) -> Expected<bool> {
                if (seen++ < offset) return true;
                if (p.with_ties && limit >= 0 && given >= limit) {
                    for (size_t j = 0; j < last.size(); j++) {
                        LOGOS_TRY(Value v, keys_of(r, j));
                        if (v.null != last[j].null || (!v.null && compare(v, last[j]) != 0)) return false;
                    }
                }
                LOGOS_TRY(bool m, sink(r));
                if (!m) {
                    stopped = true;
                    return false;
                }
                given++;
                if (p.with_ties && given == limit) {
                    for (size_t j = 0; j < last.size(); j++) {
                        LOGOS_TRY(Value v, keys_of(r, j));
                        last[j] = hold(last_bufs[j], v);
                    }
                }
                return limit < 0 || given < limit || p.with_ties;
            };
            // docs/sql-top-n.md: a sort under a LIMIT keeps LIMIT + OFFSET rows
            // (not WITH TIES: the rows tied with the last are past the bound).
            const int64_t bound = !p.with_ties && limit > 0 && limit <= INT64_MAX / 4 && std::max<int64_t>(offset, 0) <= INT64_MAX / 4
                ? limit + std::max<int64_t>(offset, 0) : -1;
            LOGOS_TRY(bool r1, p.in->kind == PK::sort && !p.in->jit && bound > 0
                ? run_sort(*p.in, ctx, take, bound) : run(*p.in, ctx, take));
            (void)r1;
            return !stopped;
        }

        case PK::distinct: {
            if (!p.exprs.empty() && p.in->kind == PK::sort) {
                // DISTINCT ON over its ORDER BY (its keys lead it, 42P10
                // otherwise): a key's rows are together, the first given;
                // only the last key kept (SS4).
                Row key(p.exprs.size()), last(p.exprs.size());
                std::vector<std::unique_ptr<std::string>> bufs(p.exprs.size());
                bool have = false;
                return run(*p.in, ctx, [&](RowRef r) -> Expected<bool> {
                    bool equal = have;
                    for (size_t i = 0; i < p.exprs.size(); i++) {
                        LOGOS_TRY(key[i], eval(*p.exprs[i], r, ctx));
                        const uint16_t coll = p.exprs[i]->type.coll;
                        equal = equal && (collate_nondeterministic(coll) && !key[i].null && !last[i].null
                                              ? compare(key[i], last[i], coll) == 0 : same(key[i], last[i]));
                    }
                    if (equal) return true;
                    for (size_t i = 0; i < key.size(); i++) last[i] = hold(bufs[i], key[i]);
                    have = true;
                    return sink(r);
                });
            }
            return run_distinct(ctx, sink, p.in->types, p.exprs,
                                [&](const Sink& to) { return run(*p.in, ctx, to); }, 0);
        }

        case PK::setop: {
            if (p.setop == ast::SetOp::union_) {
                if (p.all) {
                    LOGOS_TRY(bool m, run(*p.in, ctx, sink));
                    if (!m) return false;
                    return run(*p.in2, ctx, sink);
                }
                // Both sides' rows made distinct together, past work_mem in
                // partitions (SS4).
                static const std::vector<BExprP> none;
                return run_distinct(ctx, sink, p.types, none, [&](const Sink& to) -> Expected<bool> {
                    LOGOS_TRY(bool m, run(*p.in, ctx, to));
                    if (!m) return false;
                    return run(*p.in2, ctx, to);
                }, 0);
            }
            // INTERSECT, EXCEPT: past work_mem in partitions (SS4b).
            return run_setop(p, ctx, sink, [&](const Sink& to) { return run(*p.in2, ctx, to); },
                             [&](const Sink& to) { return run(*p.in, ctx, to); }, 0);
        }

        case PK::recursive: {
            // An iteration reads the rows the previous one added and keeps its
            // own for the next; past work_mem they go to a spill (SS6d:
            // PostgreSQL's worktable is a tuplestore). UNION's seen rows in a
            // RowSet, in memory (PostgreSQL's hash table is not spilled either).
            RowSet seen(p.types);
            const RowCodec codec(p.types);
            struct Step {
                Rows rows;
                std::optional<SpillFile> spill;
            };
            Step cur{Rows(p.types), {}}, next{Rows(p.types), {}};
            std::string bytes;
            uint32_t since_check = 0;
            bool stopped = false;
            auto keep = [&](RowRef r) -> Expected<void> {
                if (next.spill) {
                    bytes.clear();
                    codec.encode(r, bytes);
                    LOGOS_TRY(uint64_t off, next.spill->append(bytes));
                    (void)off;
                    return {};
                }
                LOGOS_TRY(uint32_t n, next.rows.append(r));
                (void)n;
                if (ctx.work_mem > 0 && ctx.st && ++since_check == 256) {
                    since_check = 0;
                    if (int64_t(next.rows.bytes()) > ctx.work_mem) {
                        LOGOS_TRY(next.spill, SpillFile::create(ctx.st));
                        Row v(p.types.size());
                        for (size_t i = 0; i < next.rows.size(); i++) {
                            next.rows.decode(i, v);
                            bytes.clear();
                            codec.encode(RowRef(v), bytes);
                            LOGOS_TRY(uint64_t off, next.spill->append(bytes));
                            (void)off;
                        }
                        next.rows = Rows(p.types);
                    }
                }
                return {};
            };
            auto add = [&](RowRef r) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                if (!p.all) {
                    LOGOS_TRY(bool fresh, seen.insert(r));
                    if (!fresh) return true;
                }
                LOGOS_TRY_VOID(keep(r));
                LOGOS_TRY(bool m, sink(r));
                if (!m) {
                    stopped = true;
                    return false;
                }
                return true;
            };
            LOGOS_TRY(bool r1, run(*p.in, ctx, add));
            (void)r1;
            struct Erase {
                Ctx& ctx;
                int cte;
                ~Erase() { ctx.worktables.erase(cte); }
            } erase{ctx, p.cte};
            while (!stopped && (next.rows.size() > 0 || next.spill)) {
                // An iteration that adds nothing new still counts (I1).
                LOGOS_TRY_VOID(ctx.poll_interrupt());
                std::swap(cur, next);
                next.rows = Rows(p.types);
                next.spill.reset();
                since_check = 0;
                ctx.worktables[p.cte] = cur.spill ? Ctx::WorkTable{nullptr, 0, 0, &*cur.spill, &codec}
                                                  : Ctx::WorkTable{&cur.rows, 0, cur.rows.size(), nullptr, nullptr};
                LOGOS_TRY(bool r2, run(*p.in2, ctx, add));
                (void)r2;
            }
            return !stopped;
        }

        case PK::worktable: {
            auto it = ctx.worktables.find(p.cte);
            if (it == ctx.worktables.end()) return true;
            const auto w = it->second;
            if (w.spill) {
                // SS6d: the previous iteration's rows in a spill.
                SpillReader rd(*w.spill, 0, w.spill->size());
                Row out(w.codec->layout().arity());
                std::string_view b;
                while (true) {
                    if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                    LOGOS_TRY(bool m, rd.next(b));
                    if (!m) return true;
                    w.codec->decode(b, out);
                    LOGOS_TRY(bool m2, give(sink, out, ctx));
                    if (!m2) return false;
                }
            }
            Row out(w.rows->arity());
            for (size_t i = w.from; i < w.to; i++) {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                w.rows->decode(i, out);
                LOGOS_TRY(bool m, give(sink, out, ctx));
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
                        LOGOS_TRY(bool m, give(sink, out, ctx));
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
                    return give(sink, out, ctx);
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
                    if (c.kind == SrfCall::Kind::json_record) [[unlikely]] {
                        // PB1: their rows made once for a FROM's columns (a NULL
                        // base or json is the function's to take).
                        const SrfCall* prev = k > 0 ? &p.srfs[k - 1] : nullptr;
                        if (prev && c.col > 0 && prev->kind == SrfCall::Kind::json_record && prev->args == c.args) {
                            g.rows = gens[k - 1].rows;
                        }
                        else {
                            LOGOS_TRY(g.rows, json_record_rows(c, r, ctx));
                        }
                        g.live = !g.rows->empty();
                        continue;
                    }
                    if (c.kind == SrfCall::Kind::user) {
                        // docs/sql-functions-design.md: its rows from the session; a
                        // FROM's columns share one call.
                        const SrfCall* prev = k > 0 ? &p.srfs[k - 1] : nullptr;
                        if (prev && c.col > 0 && prev->kind == SrfCall::Kind::user && prev->ufn == c.ufn && prev->args == c.args) {
                            g.rows = gens[k - 1].rows;
                        }
                        else {
                            std::vector<Value> ua(c.args.size());
                            bool unull = false;
                            for (size_t j = 0; j < c.args.size(); j++) {
                                LOGOS_TRY(ua[j], eval(*c.args[j], r, ctx));
                                unull |= ua[j].null;
                            }
                            if (unull && c.ufn->strict) continue;
                            if (!ctx.session) return sql_error("0A000", std::format("function {} is called where no session runs it", c.ufn->name));
                            LOGOS_TRY(auto rows, ctx.session->call_function_rows(*c.ufn, ua, ctx));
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
                    if (c.kind == SrfCall::Kind::partition) {
                        // P1b: their rows made once for a FROM's columns.
                        const SrfCall* prev = k > 0 ? &p.srfs[k - 1] : nullptr;
                        if (prev && c.col > 0 && prev->kind == SrfCall::Kind::partition && prev->args == c.args) {
                            g.rows = gens[k - 1].rows;
                        }
                        else {
                            LOGOS_TRY(auto rows, partition_srf_rows(c.tsrf, uint32_t(a[0].i), ctx));
                            g.rows = std::make_shared<const std::vector<std::vector<Value>>>(std::move(rows));
                        }
                        g.live = !g.rows->empty();
                        continue;
                    }
                    if (c.kind == SrfCall::Kind::regexp_matches) {
                        pgre::CollationScope coll_scope(c.args.empty() ? uint16_t(0) : c.args[0]->type.coll);   // G15: the text's
                        LOGOS_TRY(auto rows, pgre::matches_rows(std::span<const Value>(a, c.args.size()), ctx));
                        g.rows = std::make_shared<const std::vector<std::vector<Value>>>(std::move(rows));
                        g.live = !g.rows->empty();
                        continue;
                    }
                    if (c.kind == SrfCall::Kind::aclexplode) {
                        const SrfCall* prev = k > 0 ? &p.srfs[k - 1] : nullptr;
                        if (prev && c.col > 0 && prev->kind == SrfCall::Kind::aclexplode && prev->tsrf == c.tsrf && prev->args[0] == c.args[0]) {
                            g.rows = gens[k - 1].rows;
                        }
                        else if (c.tsrf == 1) {   // PB5: pg_options_to_table
                            g.rows = std::make_shared<const std::vector<std::vector<Value>>>(options_table_rows(a[0], ctx.pool));
                        }
                        else {
                            LOGOS_TRY(auto rows, aclexplode_rows(a[0], ctx));
                            g.rows = std::make_shared<const std::vector<std::vector<Value>>>(std::move(rows));
                        }
                        g.live = !g.rows->empty();
                        continue;
                    }
                    if (c.kind == SrfCall::Kind::tsearch) {
                        // FTS1, FTS2: unnest(tsvector), ts_parse, ts_token_type,
                        // ts_debug, ts_stat; their rows made once for a FROM's columns.
                        const SrfCall* prev = k > 0 ? &p.srfs[k - 1] : nullptr;
                        if (prev && c.col > 0 && prev->kind == SrfCall::Kind::tsearch && prev->tsrf == c.tsrf && prev->args == c.args) {
                            g.rows = gens[k - 1].rows;
                        }
                        else {
                            LOGOS_TRY(auto rows, tsearch::srf_rows(tsearch::Srf(c.tsrf), std::span<const Value>(a, c.args.size()), ctx));
                            g.rows = std::make_shared<const std::vector<std::vector<Value>>>(std::move(rows));
                        }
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
                            case SrfCall::Kind::aclexplode:
                            case SrfCall::Kind::tsearch:
                            case SrfCall::Kind::partition:
                            case SrfCall::Kind::user:
                            case SrfCall::Kind::json_record:
                            case SrfCall::Kind::json: {
                                const auto& row = (*g.rows)[size_t(g.pos++)];
                                if (c.col >= 0) o = row[size_t(c.col)];
                                else if (row.size() == 1) o = row[0];   // (json_record's: its record, json_record_rows')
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
                    LOGOS_TRY(bool m, give(sink, out, ctx));
                    if (!m) return false;
                }
            });
        }
        case PK::window:
            return run_window(p, ctx, sink, [&](const Sink& to) { return run(*p.in, ctx, to); }, 0);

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
