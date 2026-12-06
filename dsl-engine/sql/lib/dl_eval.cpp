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

// Datalog's functors on the core (docs/sql-engine-design.md, 5.5), as Soufflé
// evaluates them and Q2 did: integers wrap, division is C's, a symbol is its
// text. A failure (division by zero, a malformed pattern, an unparsable
// number) is NULL: the tuple is dropped.

#include "dl_state.hpp"
#include "engine.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>

namespace memoria::sql {

namespace {

bool is_unsigned(TypeId t) noexcept { return t == TypeId::ubigint; }

template <typename T>
bool arith(DlFn op, T a, T b, T& out)
{
    using U = std::make_unsigned_t<T>;
    switch (op) {
        case DlFn::add: out = T(U(a) + U(b)); return true;
        case DlFn::sub: out = T(U(a) - U(b)); return true;
        case DlFn::mul: out = T(U(a) * U(b)); return true;
        case DlFn::div:
        case DlFn::mod:
            if (b == 0) return false;
            if constexpr (std::is_signed_v<T>) {
                if (a == std::numeric_limits<T>::min() && b == -1) return false;
            }
            out = op == DlFn::div ? a / b : a % b;
            return true;
        case DlFn::pow: out = T(std::pow(double(a), double(b))); return true;
        case DlFn::band: out = a & b; return true;
        case DlFn::bor: out = a | b; return true;
        case DlFn::bxor: out = a ^ b; return true;
        case DlFn::bshl: out = T(U(a) << (U(b) & 63)); return true;
        case DlFn::bshr: out = T(a >> (U(b) & 63)); return true;
        case DlFn::bshru: out = T(U(a) >> (U(b) & 63)); return true;
        case DlFn::land: out = (a != 0 && b != 0) ? 1 : 0; return true;
        case DlFn::lor: out = (a != 0 || b != 0) ? 1 : 0; return true;
        case DlFn::lxor: out = ((a != 0) != (b != 0)) ? 1 : 0; return true;
        case DlFn::min: out = std::min(a, b); return true;
        case DlFn::max: out = std::max(a, b); return true;
        default: return false;
    }
}

bool farith(DlFn op, double a, double b, double& out)
{
    switch (op) {
        case DlFn::add: out = a + b; return true;
        case DlFn::sub: out = a - b; return true;
        case DlFn::mul: out = a * b; return true;
        case DlFn::div: out = a / b; return true;
        case DlFn::mod: out = std::fmod(a, b); return true;
        case DlFn::pow: out = std::pow(a, b); return true;
        case DlFn::min: out = std::min(a, b); return true;
        case DlFn::max: out = std::max(a, b); return true;
        default: return false;
    }
}

Value text_value(std::string s, TextPool& pool)
{
    return Value::of_text(TypeId::text, pool.keep(std::move(s)));
}

}

// ---- the values' text, as Soufflé writes and reads them

std::string dl_format(const Value& v)
{
    switch (v.type) {
        case TypeId::int8: return std::to_string(v.i);
        case TypeId::ubigint: return std::to_string(uint64_t(v.i));
        case TypeId::float8: {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.17g", v.f);
            return buf;
        }
        case TypeId::boolean: return v.b ? "true" : "false";
        default: return std::string(v.s);
    }
}

namespace {

template <typename T>
std::optional<T> parse_int(std::string_view t)
{
    int base = 10;
    bool neg = false;
    if (!t.empty() && (t[0] == '-' || t[0] == '+')) {
        neg = t[0] == '-';
        t.remove_prefix(1);
    }
    if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
        base = 16;
        t.remove_prefix(2);
    }
    else if (t.size() > 2 && t[0] == '0' && (t[1] == 'b' || t[1] == 'B')) {
        base = 2;
        t.remove_prefix(2);
    }
    uint64_t v = 0;
    auto [p, ec] = std::from_chars(t.data(), t.data() + t.size(), v, base);
    if (ec != std::errc{} || p != t.data() + t.size() || t.empty()) {
        return std::nullopt;
    }
    return neg ? T(0 - v) : T(v);
}

}

std::optional<Value> dl_parse(TypeId t, std::string_view text)
{
    switch (t) {
        case TypeId::int8:
            if (auto v = parse_int<int64_t>(text)) return Value::of_int(t, *v);
            return std::nullopt;
        case TypeId::ubigint:
            if (auto v = parse_int<uint64_t>(text)) return Value::of_int(t, int64_t(*v));
            return std::nullopt;
        case TypeId::float8: {
            double v{};
            auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
            if (ec != std::errc{} || p != text.data() + text.size()) return std::nullopt;
            return Value::of_float(t, v == 0 ? 0.0 : v);
        }
        case TypeId::text: return Value::of_text(t, text);
        default: return std::nullopt;
    }
}

// ---- the functors

Expected<Value> eval_dl(const BExpr& e, RowRef row, Ctx& ctx)
{
    const auto fail = [&] { return Value::null_of(e.type.id); };
    switch (e.dl) {
        case DlFn::true_: return Value::of_bool(true);
        case DlFn::false_: return Value::of_bool(false);
        case DlFn::autoinc: return Value::of_int(TypeId::int8, ctx.dl->autoinc++);
        default: break;
    }

    // Every other functor fails when an argument does.
    Value a[3];
    std::vector<Value> more;
    const size_t n = e.args.size();
    auto arg = [&](size_t i) -> Value& { return i < 3 ? a[i] : more[i - 3]; };
    if (n > 3) more.resize(n - 3);
    for (size_t i = 0; i < n; i++) {
        LOGOS_TRY(arg(i), eval(*e.args[i], row, ctx));
        if (arg(i).null) return fail();
    }
    const TypeId k = n ? a[0].type : TypeId::int8;

    switch (e.dl) {
        case DlFn::eq:
        case DlFn::ne: {
            const bool eq = is_float(k) ? a[0].f == a[1].f : compare(a[0], a[1]) == 0;
            return Value::of_bool(eq == (e.dl == DlFn::eq));
        }
        case DlFn::lt: return Value::of_bool(compare(a[0], a[1]) < 0);
        case DlFn::le: return Value::of_bool(compare(a[0], a[1]) <= 0);
        case DlFn::gt: return Value::of_bool(compare(a[0], a[1]) > 0);
        case DlFn::ge: return Value::of_bool(compare(a[0], a[1]) >= 0);

        case DlFn::match:
        case DlFn::contains: {
            if (e.dl == DlFn::contains) {
                return Value::of_bool(a[1].s.find(a[0].s) != std::string_view::npos);
            }
            const std::regex* re = ctx.dl->regex(a[0].s);
            // A malformed pattern fails the tuple, negated or not (Soufflé's).
            if (!re) return fail();
            return Value::of_bool(std::regex_match(a[1].s.begin(), a[1].s.end(), *re));
        }
        case DlFn::not_: return Value::of_bool(!a[0].b);

        case DlFn::cat: {
            std::string r;
            for (size_t i = 0; i < n; i++) r += arg(i).s;
            return text_value(std::move(r), ctx.pool);
        }
        case DlFn::strlen: return Value::of_int(TypeId::int8, int64_t(a[0].s.size()));
        case DlFn::ord: return Value::of_int(TypeId::int8, ctx.dl->ordinal(a[0].s));
        case DlFn::substr: {
            const std::string_view t = a[0].s;
            const int64_t from = a[1].i, len = a[2].i;
            if (from < 0 || size_t(from) > t.size() || len < 0) {
                return Value::of_text(TypeId::text, std::string_view{});
            }
            return Value::of_text(TypeId::text, t.substr(size_t(from), size_t(len)));
        }

        case DlFn::to_string:
            if (k == TypeId::text) return a[0];
            if (k == TypeId::float8) {
                // Soufflé's to_string is C++17's std::to_string: floats as %f
                // (C++26's prints the shortest form, P2587).
                char buf[512];
                std::snprintf(buf, sizeof(buf), "%f", a[0].f);
                return text_value(buf, ctx.pool);
            }
            return text_value(dl_format(a[0]), ctx.pool);
        case DlFn::to_number:
        case DlFn::to_unsigned:
        case DlFn::to_float: {
            const TypeId to = e.dl == DlFn::to_number ? TypeId::int8 : e.dl == DlFn::to_unsigned ? TypeId::ubigint : TypeId::float8;
            if (k == to) return a[0];
            if (k == TypeId::text) {
                auto v = dl_parse(to, a[0].s);
                return v ? *v : fail();
            }
            const double d = k == TypeId::float8 ? a[0].f : is_unsigned(k) ? double(uint64_t(a[0].i)) : double(a[0].i);
            if (to == TypeId::float8) return Value::of_float(to, d);
            if (to == TypeId::int8) return Value::of_int(to, k == TypeId::float8 ? int64_t(d) : a[0].i);
            return Value::of_int(to, k == TypeId::float8 ? int64_t(uint64_t(d)) : a[0].i);
        }

        case DlFn::neg:
            if (is_float(k)) return Value::of_float(k, -a[0].f);
            return Value::of_int(k, int64_t(0 - uint64_t(a[0].i)));
        case DlFn::bnot: return Value::of_int(k, ~a[0].i);
        case DlFn::lnot: return Value::of_int(k, a[0].i == 0 ? 1 : 0);

        case DlFn::add:
            if (k == TypeId::text) {
                // `+` of symbols is cat.
                return text_value(std::string(a[0].s) + std::string(a[1].s), ctx.pool);
            }
            [[fallthrough]];
        default: {
            // Arithmetic, bits, logic, min, max: left to right, the operands' kind.
            Value acc = a[0];
            for (size_t i = 1; i < n; i++) {
                const Value& w = arg(i);
                if (k == TypeId::text) {
                    if (e.dl != DlFn::min && e.dl != DlFn::max) return fail();
                    const int c = compare(w, acc);
                    if (e.dl == DlFn::min ? c < 0 : c > 0) acc = w;
                }
                else if (is_float(k)) {
                    double r;
                    if (!farith(e.dl, acc.f, w.f, r)) return fail();
                    acc = Value::of_float(k, r);
                }
                else if (is_unsigned(k)) {
                    uint64_t r;
                    if (!arith<uint64_t>(e.dl, uint64_t(acc.i), uint64_t(w.i), r)) return fail();
                    acc = Value::of_int(k, int64_t(r));
                }
                else {
                    int64_t r;
                    if (!arith<int64_t>(e.dl, acc.i, w.i, r)) return fail();
                    acc = Value::of_int(k, r);
                }
            }
            return acc;
        }
    }
}

}
