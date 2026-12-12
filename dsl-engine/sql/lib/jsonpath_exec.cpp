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

// jsonpath's execution (docs/sql-json-design.md, J3.2): PostgreSQL's
// jsonpath_exec.c, function by function, over a jsonb's Writ value read in place.
// An item is a Writ value: of the target's document, of the vars' or of the run's
// own (the values the path makes: numbers, strings, keyvalue's objects). An error
// PostgreSQL's RETURN_ERROR gives is the run's error when it throws, else the
// result `error` (silent). A datetime item (J3.3) is a string of the run's
// document, its value kept aside.

#include "jsonpath.hpp"

#include "engine.hpp"
#include "formatting.hpp"
#include "pg_regex.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/datetime.hpp>
#include <memoria/sql/numeric.hpp>
#include <memoria/sql/timezone.hpp>
#include <memoria/sql/value.hpp>

#include <cmath>
#include <cstring>
#include <format>

#include <string>
#include <unordered_map>
#include <vector>

#include "jsonb_writ.hpp"

#if defined(LOGOS_WRIT_ORDERED_MAP) && defined(LOGOS_WRIT_VARIABLE_USER_DATATYPES)

// LOGOS_TRY in one statement (switch cases).
#define TRYV(expr)                                                         \
    do {                                                                   \
        auto _r = (expr);                                                  \
        if (!_r) [[unlikely]] return std::unexpected(std::move(_r.error())); \
    } while (0)
#define TRYA(var, expr)                                                    \
    do {                                                                   \
        auto _r = (expr);                                                  \
        if (!_r) [[unlikely]] return std::unexpected(std::move(_r.error())); \
        var = std::move(*_r);                                              \
    } while (0)

namespace memoria::sql::jsonpath {

namespace {

namespace lw = logos::writ;
using jsonb_writ::Kind;
using jsonb_writ::Writer;
using jsonb_writ::arr_of;
using jsonb_writ::kind_of;
using jsonb_writ::map_of;
using jsonb_writ::num_of;
using jsonb_writ::str_of;

using Item = lw::AnyVal;
using List = std::vector<Item>;

enum class Res: uint8_t { ok, not_found, error };
enum class JBool: uint8_t { false_, true_, unknown };

// A place in the path: a node, and the seq it is an item of (PostgreSQL's `next`).
struct Jsp {
    lw::AnyVal node;
    const lw::ObjectArray* seq = nullptr;
    uint64_t at = 0;

    const lw::ObjectArray* a() const noexcept { return arr_of(node); }
    Jpi type() const noexcept { return Jpi(a()->get(0).as_value<int32_t>()); }
    lw::AnyVal operand(uint64_t i) const noexcept { return a()->get(i + 1); }
    bool has_next() const noexcept { return seq && at + 1 < seq->size(); }
    Jsp next() const noexcept { return Jsp{seq->get(at + 1), seq, at + 1}; }
};

Jsp jsp_of(lw::AnyVal v) noexcept
{
    const auto* a = arr_of(v);
    if (Jpi(a->get(0).as_value<int32_t>()) == Jpi::seq) return Jsp{a->get(1), a, 1};
    return Jsp{v};
}

std::string_view op_name(Jpi t) noexcept
{
    switch (t) {
        case Jpi::and_: return "&&";
        case Jpi::or_: return "||";
        case Jpi::equal: return "==";
        case Jpi::not_equal: return "!=";
        case Jpi::less: return "<";
        case Jpi::greater: return ">";
        case Jpi::less_or_equal: return "<=";
        case Jpi::greater_or_equal: return ">=";
        case Jpi::add: case Jpi::plus: return "+";
        case Jpi::sub: case Jpi::minus: return "-";
        case Jpi::mul: return "*";
        case Jpi::div: return "/";
        case Jpi::mod: return "%";
        case Jpi::type: return "type";
        case Jpi::size: return "size";
        case Jpi::abs: return "abs";
        case Jpi::floor: return "floor";
        case Jpi::ceiling: return "ceiling";
        case Jpi::double_: return "double";
        case Jpi::datetime: return "datetime";
        case Jpi::keyvalue: return "keyvalue";
        case Jpi::starts_with: return "starts with";
        case Jpi::like_regex: return "like_regex";
        case Jpi::bigint: return "bigint";
        case Jpi::boolean_m: return "boolean";
        case Jpi::date: return "date";
        case Jpi::decimal: return "decimal";
        case Jpi::integer: return "integer";
        case Jpi::number: return "number";
        case Jpi::string_func: return "string";
        case Jpi::time: return "time";
        case Jpi::time_tz: return "time_tz";
        case Jpi::timestamp: return "timestamp";
        case Jpi::timestamp_tz: return "timestamp_tz";
        case Jpi::str_replace: return "replace";
        case Jpi::str_lower: return "lower";
        case Jpi::str_upper: return "upper";
        case Jpi::str_ltrim: return "ltrim";
        case Jpi::str_rtrim: return "rtrim";
        case Jpi::str_btrim: return "btrim";
        case Jpi::str_initcap: return "initcap";
        case Jpi::str_split_part: return "split_part";
        default: return "?";
    }
}

std::string_view type_name(Item v) noexcept
{
    switch (kind_of(v)) {
        case Kind::null: return "null";
        case Kind::string: return "string";
        case Kind::number: return "number";
        case Kind::boolean: return "boolean";
        case Kind::array: return "array";
        case Kind::object: return "object";
    }
    return "?";
}

// ---- PostgreSQL's binary jsonb, as far as keyvalue()'s ids go: a container's
// byte offset from its base object's root (convertJsonbValue's layout: a header,
// a JEntry an element or two a pair, the keys' bytes, the values' data; numbers
// and containers 4-aligned).

size_t pad4(size_t p) noexcept { return (p + 3) & ~size_t(3); }

// A numeric's varlena size (numeric.c's make_result: the short header when the
// scale and the weight fit).
size_t pg_numeric_size(const Numeric& n)
{
    if (n.is_special()) return 6;
    std::string t = n.text();
    if (!t.empty() && t[0] == '-') t.erase(0, 1);
    const size_t dot = t.find('.');
    std::string ip = t.substr(0, dot), fp = dot == std::string::npos ? std::string() : t.substr(dot + 1);
    const int dscale = int(fp.size());
    while (!ip.empty() && ip[0] == '0') ip.erase(0, 1);
    // Base-10000 groups: the integer part's from the right, the fraction's from the left.
    while (ip.size() % 4) ip.insert(0, "0");
    while (fp.size() % 4) fp += '0';
    std::vector<int> groups;
    for (size_t i = 0; i < ip.size(); i += 4) groups.push_back(std::stoi(ip.substr(i, 4)));
    for (size_t i = 0; i < fp.size(); i += 4) groups.push_back(std::stoi(fp.substr(i, 4)));
    int weight = int(ip.size() / 4) - 1;
    size_t first = 0;
    while (first < groups.size() && groups[first] == 0) {
        first++;
        weight--;
    }
    size_t last = groups.size();
    while (last > first && groups[last - 1] == 0) last--;
    const size_t ndigits = last - first;
    if (ndigits == 0) weight = 0;
    const bool short_form = dscale <= 63 && weight >= -64 && weight <= 63;
    return (short_form ? 6 : 8) + 2 * ndigits;
}

bool pg_place(Item v, size_t& pos, const void* target, size_t& at);

bool pg_container(Item v, size_t& pos, const void* target, size_t& at)
{
    pos = pad4(pos);
    if (v.resolve() == target) {
        at = pos;
        return true;
    }
    if (kind_of(v) == Kind::array) {
        const auto* a = arr_of(v);
        pos += 4 + 4 * a->size();
        for (uint64_t i = 0; i < a->size(); i++) {
            if (pg_place(a->get(i), pos, target, at)) return true;
        }
        return false;
    }
    const auto* m = map_of(v);
    pos += 4 + 8 * m->size();
    for (uint64_t i = 0; i < m->size(); i++) pos += m->key_at(i).size();
    for (uint64_t i = 0; i < m->size(); i++) {
        if (pg_place(m->val_at(i), pos, target, at)) return true;
    }
    return false;
}

bool pg_place(Item v, size_t& pos, const void* target, size_t& at)
{
    switch (kind_of(v)) {
        case Kind::string: pos += str_of(v).size(); return false;
        case Kind::number: pos = pad4(pos) + pg_numeric_size(num_of(v)); return false;
        case Kind::array: case Kind::object: return pg_container(v, pos, target, at);
        default: return false;
    }
}

int64_t pg_offset(Item base, Item target)
{
    if (base.is_null() || !target.is_ref()) return 0;
    size_t pos = 0, at = 0;
    return pg_container(base, pos, target.resolve(), at) ? int64_t(at) : 0;
}

// PostgreSQL's parse_bool (no white space taken).
std::optional<bool> parse_bool(std::string_view s)
{
    std::string l(s);
    for (auto& c: l) c = char(std::tolower(static_cast<unsigned char>(c)));
    auto prefix = [&](std::string_view word, size_t min) { return l.size() >= min && word.starts_with(l); };
    if (l.empty()) return std::nullopt;
    switch (l[0]) {
        case 't': if (prefix("true", 1)) return true; break;
        case 'f': if (prefix("false", 1)) return false; break;
        case 'y': if (prefix("yes", 1)) return true; break;
        case 'n': if (prefix("no", 1)) return false; break;
        case 'o':
            if (prefix("on", 2)) return true;
            if (prefix("off", 2)) return false;
            break;
        case '1': if (l.size() == 1) return true; break;
        case '0': if (l.size() == 1) return false; break;
        default: break;
    }
    return std::nullopt;
}

struct Base {
    Item root;   // the container keyvalue()'s ids count from; null for a scalar
    int64_t id = 0;
};

class Exec {
public:
    Exec(Writer& w, TextPool& pool, Item vars, bool has_vars, const Env& env):
        w_(w), pool_(pool), vars_(vars), has_vars_(has_vars), env_(env) {}

    bool lax = true;
    bool ignore_structural = true;
    bool throw_errors = true;
    Item root;
    Item current;
    Base base;
    int64_t last_id = 1;
    int innermost = -1;

    Expected<Res> item(const Jsp& jsp, Item jb, List* found) { return target(jsp, jb, found, lax); }

    // executeJsonPath's tail: strict mode without the items still collects them.
    Expected<Res> top(const Jsp& jsp, List* result)
    {
        if (!lax && !result) {
            List vals;
            LOGOS_TRY(auto r, item(jsp, root, &vals));
            if (r == Res::error) return r;
            return vals.empty() ? Res::not_found : Res::ok;
        }
        return item(jsp, root, result);
    }

private:
    Writer& w_;
    TextPool& pool_;
    Item vars_;
    bool has_vars_;
    const Env& env_;

    Expected<Res> fail(std::string_view state, std::string message, std::string_view detail = {}, std::string_view hint = {})
    {
        if (!throw_errors) return Res::error;
        if (!detail.empty() || !hint.empty()) return sql_error_detail_hint(state, std::move(message), detail, hint);
        return sql_error(state, std::move(message));
    }

public:
    // ---- datetime items (J3.3): a string of the run's document, its JSON text
    // (JsonEncodeDateTime's), with the value it is kept by its address.
    using DT = dch::Datetime::Type;
    struct Dt {
        DT type;
        int64_t value;   // days; a time's microseconds; a timetz's local time; a timestamp's; a timestamptz's UTC
        int32_t east;    // timetz's, timestamptz's
    };
    std::unordered_map<const void*, Dt> dts_;

    const Dt* dt_of(Item v) const
    {
        if (dts_.empty() || v.is_null() || kind_of(v) != Kind::string) return nullptr;
        auto it = dts_.find(v.resolve());
        return it == dts_.end() ? nullptr : &it->second;
    }

private:

    static std::string_view dt_type_name(DT t) noexcept
    {
        switch (t) {
            case DT::date: return "date";
            case DT::time: return "time without time zone";
            case DT::timetz: return "time with time zone";
            case DT::timestamp: return "timestamp without time zone";
            case DT::timestamptz: return "timestamp with time zone";
        }
        return "?";
    }

    // EncodeTimezone's XSD style: +HH:MM, :SS when there are seconds.
    static std::string zone_text(int32_t east)
    {
        const int32_t a = east < 0 ? -east : east;
        std::string r = std::format("{}{:02}:{:02}", east >= 0 ? '+' : '-', a / 3600, a / 60 % 60);
        if (a % 60) r += std::format(":{:02}", a % 60);
        return r;
    }

    static std::string ts_text(int64_t local, const int32_t* east)
    {
        std::string s = format_timestamp(local, false);
        const bool bc = s.ends_with(" BC");
        if (bc) s.resize(s.size() - 3);
        if (const size_t sp = s.find(' '); sp != std::string::npos) s[sp] = 'T';
        if (east) s += zone_text(*east);
        if (bc) s += " BC";
        return s;
    }

    static std::string dt_text(const Dt& d)
    {
        switch (d.type) {
            case DT::date: return format_date(d.value);
            case DT::time: return format_time(d.value);
            case DT::timetz: return format_time(d.value) + zone_text(d.east);
            case DT::timestamp: return ts_text(d.value, nullptr);
            case DT::timestamptz:
                // ±infinity has no zone (Q-R24: "infinity+00:00").
                if (d.value == std::numeric_limits<int64_t>::max() || d.value == std::numeric_limits<int64_t>::min()) {
                    return ts_text(d.value, nullptr);
                }
                return ts_text(d.value + int64_t(d.east) * USECS_PER_SEC, &d.east);
        }
        return {};
    }

    Expected<Item> dt_item(const Dt& d)
    {
        LOGOS_TRY(auto v, string(dt_text(d)));
        dts_.emplace(v.resolve(), d);
        return v;
    }

    const TimeZone& zone() const { return env_.zone ? *env_.zone : TimeZone::utc(); }

    // checkTimezoneIsUsedForCast
    Expected<void> tz_used(std::string_view from, std::string_view to) const
    {
        if (env_.use_tz) return {};
        return sql_error_detail_hint("0A000", std::format("cannot convert value from {} to {} without time zone usage", from, to), {},
                                     "Use *_tz() function for time zone support.");
    }

    void warn(std::string message)
    {
        if (env_.notices) env_.notices->push_back(Notice{"WARNING", "22023", std::move(message), {}});
    }

    // anytime_typmod_check, anytimestamp_typmod_check
    Expected<int32_t> typmod_check(bool timestamp, bool tz, int32_t typmod)
    {
        const std::string_view name = timestamp ? "TIMESTAMP" : "TIME";
        const std::string_view with = tz ? " WITH TIME ZONE" : "";
        if (typmod < 0) return sql_error("22023", std::format("{}({}){} precision must not be negative", name, typmod, with));
        if (typmod > 6) {
            warn(std::format("{}({}){} precision reduced to maximum allowed, {}", name, typmod, with, 6));
            typmod = 6;
        }
        return typmod;
    }

    static void round_time(int64_t& t, int32_t typmod) noexcept
    {
        static constexpr int64_t scales[] = {1000000, 100000, 10000, 1000, 100, 10, 1};
        static constexpr int64_t offsets[] = {500000, 50000, 5000, 500, 50, 5, 0};
        t = (t + offsets[typmod]) / scales[typmod] * scales[typmod];
    }

    static bool round_timestamp(int64_t& t, int32_t typmod) noexcept
    {
        static constexpr int64_t scales[] = {1000000, 100000, 10000, 1000, 100, 10, 1};
        static constexpr int64_t offsets[] = {500000, 50000, 5000, 500, 50, 5, 0};
        if (t >= 0) t = (t + offsets[typmod]) / scales[typmod] * scales[typmod];
        else t = -(((-t) + offsets[typmod]) / scales[typmod] * scales[typmod]);
        return ts_valid(t);
    }

    // date2timestamp_opt_overflow: a date past the timestamps' range an infinity.
    static int64_t date_us(int64_t days) noexcept
    {
        if (days >= 109203528 - 2451545) return TS_NOEND;
        if (days < -2451545) return TS_NOBEGIN;
        return days * USECS_PER_DAY;
    }

    static int64_t floor_days(int64_t us) noexcept
    {
        return us >= 0 ? us / USECS_PER_DAY : -((-us + USECS_PER_DAY - 1) / USECS_PER_DAY);
    }

    // executeDateTimeMethod
    Expected<Res> datetime_method(const Jsp& jsp, Item jb, List* found)
    {
        const Jpi t = jsp.type();
        const auto name = op_name(t);
        if (kind_of(jb) != Kind::string || dt_of(jb)) {
            return fail("22031", std::format("jsonpath item method .{}() can only be applied to a string", name));
        }
        const std::string text(str_of(jb));
        dch::Datetime d;
        int32_t precision = -1;
        if (t == Jpi::datetime && !jsp.operand(0).is_null()) {
            LOGOS_TRY(auto f, dch::Format::parse(str_of(arr_of(jsp.operand(0))->get(1)), true));
            auto r = dch::parse_datetime(text, f);
            if (!r) {
                if (throw_errors) return std::unexpected(std::move(r.error()));
                return Res::error;
            }
            d = *r;
        }
        else {
            if (t != Jpi::datetime && t != Jpi::date && !jsp.operand(0).is_null()) {
                auto p = num_of(arr_of(jsp.operand(0))->get(1)).to_int64("integer");
                if (!p || *p < INT32_MIN || *p > INT32_MAX) {
                    return fail("22031", std::format("time precision of jsonpath item method .{}() is out of range for type integer", name));
                }
                precision = int32_t(*p);
            }
            // The SQL standard's ISO formats: date, timetz, time, timestamptz,
            // timestamp (and the ISO 8601 "T" of to_json's).
            static const std::vector<dch::Format> formats = [] {
                std::vector<dch::Format> fs;
                for (const char* f: {"yyyy-mm-dd", "HH24:MI:SS.USTZ", "HH24:MI:SSTZ", "HH24:MI:SS.US", "HH24:MI:SS",
                                     "yyyy-mm-dd HH24:MI:SS.USTZ", "yyyy-mm-dd HH24:MI:SSTZ", "yyyy-mm-dd\"T\"HH24:MI:SS.USTZ",
                                     "yyyy-mm-dd\"T\"HH24:MI:SSTZ", "yyyy-mm-dd HH24:MI:SS.US", "yyyy-mm-dd HH24:MI:SS",
                                     "yyyy-mm-dd\"T\"HH24:MI:SS.US", "yyyy-mm-dd\"T\"HH24:MI:SS"}) {
                    fs.push_back(*dch::Format::parse(f, true));
                }
                return fs;
            }();
            bool matched = false;
            for (const auto& f: formats) {
                if (auto r = dch::parse_datetime(text, f)) {
                    d = *r;
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                if (t == Jpi::datetime) {
                    return fail("22031", std::format("datetime format is not recognized: \"{}\"", text), {},
                                "Use a datetime template argument to specify the input data format.");
                }
                return fail("22031", std::format("{} format is not recognized: \"{}\"", name, text));
            }
        }
        auto not_recognized = [&] { return fail("22031", std::format("{} format is not recognized: \"{}\"", name, text)); };
        Dt v{d.type, d.value, d.east};
        const TimeZone& z = zone();
        auto local_of = [&](int64_t utc) { return utc + int64_t(z.offset_at(utc)) * USECS_PER_SEC; };
        switch (t) {
            case Jpi::datetime: break;
            case Jpi::date:
                switch (d.type) {
                    case DT::date: break;
                    case DT::time: case DT::timetz: return not_recognized();
                    case DT::timestamp: v.value = floor_days(d.value); break;
                    case DT::timestamptz:
                        TRYV(tz_used("timestamptz", "date"));
                        v.value = floor_days(local_of(d.value));
                        break;
                }
                v.type = DT::date;
                break;
            case Jpi::time:
                switch (d.type) {
                    case DT::date: return not_recognized();
                    case DT::time: break;
                    case DT::timetz: TRYV(tz_used("timetz", "time")); break;
                    case DT::timestamp: v.value = d.value - floor_days(d.value) * USECS_PER_DAY; break;
                    case DT::timestamptz: {
                        TRYV(tz_used("timestamptz", "time"));
                        const int64_t l = local_of(d.value);
                        v.value = l - floor_days(l) * USECS_PER_DAY;
                        break;
                    }
                }
                if (precision != -1) {
                    TRYA(precision, typmod_check(false, false, precision));
                    round_time(v.value, precision);
                }
                v.type = DT::time;
                break;
            case Jpi::time_tz:
                switch (d.type) {
                    case DT::date: case DT::timestamp: return not_recognized();
                    case DT::time: {
                        TRYV(tz_used("time", "timetz"));
                        // time_timetz: the zone's offset today.
                        const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count() + UNIX_EPOCH_DAYS * USECS_PER_DAY;
                        const int64_t today = floor_days(local_of(now));
                        v.east = z.offset_for_local(today * USECS_PER_DAY + d.value);
                        break;
                    }
                    case DT::timetz: break;
                    case DT::timestamptz: {
                        v.east = z.offset_at(d.value);
                        const int64_t l = d.value + int64_t(v.east) * USECS_PER_SEC;
                        v.value = l - floor_days(l) * USECS_PER_DAY;
                        break;
                    }
                }
                if (precision != -1) {
                    TRYA(precision, typmod_check(false, true, precision));
                    round_time(v.value, precision);
                }
                v.type = DT::timetz;
                break;
            case Jpi::timestamp:
                switch (d.type) {
                    case DT::date:
                        v.value = date_us(d.value);
                        if (!ts_finite(v.value)) return sql_error("22008", "date out of range for timestamp");
                        break;
                    case DT::time: case DT::timetz: return not_recognized();
                    case DT::timestamp: break;
                    case DT::timestamptz:
                        TRYV(tz_used("timestamptz", "timestamp"));
                        v.value = local_of(d.value);
                        break;
                }
                if (precision != -1) {
                    TRYA(precision, typmod_check(true, false, precision));
                    if (!round_timestamp(v.value, precision)) {
                        return fail("22031", std::format("time precision of jsonpath item method .{}() is invalid", name));
                    }
                }
                v.type = DT::timestamp;
                break;
            default:   // timestamp_tz
                switch (d.type) {
                    case DT::date: {
                        TRYV(tz_used("date", "timestamptz"));
                        const int64_t l = date_us(d.value);
                        if (!ts_finite(l)) return sql_error("22008", "date out of range for timestamp");
                        v.east = z.offset_for_local(l);
                        v.value = l - int64_t(v.east) * USECS_PER_SEC;
                        break;
                    }
                    case DT::time: case DT::timetz: return not_recognized();
                    case DT::timestamp:
                        TRYV(tz_used("timestamp", "timestamptz"));
                        v.east = z.offset_for_local(d.value);
                        v.value = d.value - int64_t(v.east) * USECS_PER_SEC;
                        break;
                    case DT::timestamptz: break;
                }
                if (precision != -1) {
                    TRYA(precision, typmod_check(true, true, precision));
                    if (!round_timestamp(v.value, precision)) {
                        return fail("22031", std::format("time precision of jsonpath item method .{}() is invalid", name));
                    }
                }
                v.type = DT::timestamptz;
                break;
        }
        if (!jsp.has_next() && !found) return Res::ok;
        LOGOS_TRY(auto item, dt_item(v));
        return next(jsp, item, found);
    }

    // compareDatetime: false in `comparable` for types of no comparison.
    Expected<int> compare_dt(const Dt& a, const Dt& b, bool& comparable)
    {
        comparable = true;
        const TimeZone& z = zone();
        auto cmp = [](int64_t x, int64_t y) { return x < y ? -1 : x > y ? 1 : 0; };
        auto utc_of_local = [&](int64_t l) { return ts_finite(l) ? l - int64_t(z.offset_for_local(l)) * USECS_PER_SEC : l; };
        // timetz_cmp: the UTC time, then the zone (west first).
        auto timetz_cmp = [&](int64_t t1, int32_t e1, int64_t t2, int32_t e2) {
            const int64_t u1 = t1 - int64_t(e1) * USECS_PER_SEC, u2 = t2 - int64_t(e2) * USECS_PER_SEC;
            if (u1 != u2) return cmp(u1, u2);
            return cmp(-int64_t(e1), -int64_t(e2));
        };
        auto time_east = [&](int64_t time) {
            const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count() + UNIX_EPOCH_DAYS * USECS_PER_DAY;
            const int64_t local_now = now + int64_t(z.offset_at(now)) * USECS_PER_SEC;
            return z.offset_for_local(floor_days(local_now) * USECS_PER_DAY + time);
        };
        auto none = [&] {
            comparable = false;
            return 0;
        };
        switch (a.type) {
            case DT::date:
                switch (b.type) {
                    case DT::date: return cmp(a.value, b.value);
                    case DT::timestamp: return cmp(date_us(a.value), b.value);
                    case DT::timestamptz:
                        TRYV(tz_used("date", "timestamptz"));
                        return cmp(utc_of_local(date_us(a.value)), b.value);
                    default: return none();
                }
            case DT::time:
                switch (b.type) {
                    case DT::time: return cmp(a.value, b.value);
                    case DT::timetz:
                        TRYV(tz_used("time", "timetz"));
                        return timetz_cmp(a.value, time_east(a.value), b.value, b.east);
                    default: return none();
                }
            case DT::timetz:
                switch (b.type) {
                    case DT::time:
                        TRYV(tz_used("time", "timetz"));
                        return timetz_cmp(a.value, a.east, b.value, time_east(b.value));
                    case DT::timetz: return timetz_cmp(a.value, a.east, b.value, b.east);
                    default: return none();
                }
            case DT::timestamp:
                switch (b.type) {
                    case DT::date: return cmp(a.value, date_us(b.value));
                    case DT::timestamp: return cmp(a.value, b.value);
                    case DT::timestamptz:
                        TRYV(tz_used("timestamp", "timestamptz"));
                        return cmp(utc_of_local(a.value), b.value);
                    default: return none();
                }
            case DT::timestamptz:
                switch (b.type) {
                    case DT::date:
                        TRYV(tz_used("date", "timestamptz"));
                        return cmp(a.value, utc_of_local(date_us(b.value)));
                    case DT::timestamp:
                        TRYV(tz_used("timestamp", "timestamptz"));
                        return cmp(a.value, utc_of_local(b.value));
                    case DT::timestamptz: return cmp(a.value, b.value);
                    default: return none();
                }
        }
        return none();
    }

    static int array_size(Item v) noexcept
    {
        return kind_of(v) == Kind::array ? int(arr_of(v)->size()) : -1;
    }

    Expected<Item> number(const Numeric& n) { return w_.number(n); }
    Expected<Item> string(std::string_view s) { return w_.string(s); }

    // executeNextItem.
    Expected<Res> next(const Jsp& cur, Item v, List* found)
    {
        if (cur.has_next()) return item(cur.next(), v, found);
        if (found) found->push_back(v);
        return Res::ok;
    }

    // executeItemUnwrapTargetArray: `jsp` null to append.
    Expected<Res> unwrap_array(const Jsp* jsp, Item jb, List* found, bool unwrap_elements)
    {
        return any(jsp, jb, found, 1, 1, 1, false, unwrap_elements);
    }

    // executeAnyItem over a container's values.
    Expected<Res> any(const Jsp* jsp, Item jb, List* found, uint32_t level, uint32_t first, uint32_t last, bool ignore,
                      bool unwrap_next)
    {
        Res res = Res::not_found;
        if (level > last) return res;
        List vs;
        if (kind_of(jb) == Kind::array) {
            const auto* a = arr_of(jb);
            for (uint64_t i = 0; i < a->size(); i++) vs.push_back(a->get(i));
        }
        else if (kind_of(jb) == Kind::object) {
            const auto* m = map_of(jb);
            for (uint64_t i = 0; i < m->size(); i++) vs.push_back(m->val_at(i));
        }
        for (Item v: vs) {
            const bool container = kind_of(v) == Kind::array || kind_of(v) == Kind::object;
            if (level >= first || (first == uint32_t(AnyLast) && last == uint32_t(AnyLast) && !container)) {
                if (jsp) {
                    const bool saved = ignore_structural;
                    if (ignore) ignore_structural = true;
                    auto r = target(*jsp, v, found, unwrap_next);
                    ignore_structural = saved;
                    LOGOS_TRY(res, std::move(r));
                    if (res == Res::error) break;
                    if (res == Res::ok && !found) break;
                }
                else if (found) {
                    found->push_back(v);
                }
                else {
                    return Res::ok;
                }
            }
            if (level < last && container) {
                LOGOS_TRY(res, any(jsp, v, found, level + 1, first, last, ignore, unwrap_next));
                if (res == Res::error) break;
                if (res == Res::ok && !found) break;
            }
        }
        return res;
    }

    // executeItemOptUnwrapResult.
    Expected<Res> unwrap_result(const Jsp& jsp, Item jb, bool unwrap, List* found)
    {
        if (unwrap && lax) {
            List seq;
            LOGOS_TRY(auto r, item(jsp, jb, &seq));
            if (r == Res::error) return r;
            for (Item v: seq) {
                if (kind_of(v) == Kind::array) {
                    LOGOS_TRY_VOID(unwrap_array(nullptr, v, found, false));
                }
                else {
                    found->push_back(v);
                }
            }
            return Res::ok;
        }
        return item(jsp, jb, found);
    }

    Expected<Res> unwrap_result_no_throw(const Jsp& jsp, Item jb, bool unwrap, List* found)
    {
        const bool saved = throw_errors;
        throw_errors = false;
        auto r = unwrap_result(jsp, jb, unwrap, found);
        throw_errors = saved;
        return r;
    }

    Expected<Res> bool_result(const Jsp& jsp, List* found, JBool b)
    {
        if (!jsp.has_next() && !found) return Res::ok;
        const Item v = b == JBool::unknown ? Item{} : Writer::boolean(b == JBool::true_);
        return next(jsp, v, found);
    }

    // getJsonPathItem's variable.
    Expected<Item> variable(const Jsp& jsp)
    {
        const auto name = str_of(jsp.operand(0));
        if (has_vars_) {
            const auto* m = map_of(vars_);
            const uint64_t i = m->find(name);
            if (i < m->size()) {
                base = Base{vars_, 1};
                return m->val_at(i);
            }
        }
        if (env_.datetime_vars) {
            for (const auto& d: *env_.datetime_vars) {
                if (d.name == name) return dt_item(Dt{DT(d.value.type), d.value.value, d.value.east});
            }
        }
        return sql_error("42704", std::format("could not find jsonpath variable \"{}\"", name));
    }

    Expected<Item> literal(const Jsp& jsp)
    {
        switch (jsp.type()) {
            case Jpi::null_: return Item{};
            case Jpi::boolean: return Writer::boolean(jsp.operand(0).as_bool());
            case Jpi::numeric: case Jpi::string: return jsp.operand(0);
            default: return variable(jsp);
        }
    }

    // executeItemOptUnwrapTarget.
    Expected<Res> target(const Jsp& jsp, Item jb, List* found, bool unwrap)
    {
        Res res = Res::not_found;
        const Jpi t = jsp.type();
        switch (t) {
            case Jpi::null_: case Jpi::boolean: case Jpi::numeric: case Jpi::string: case Jpi::variable: {
                if (!jsp.has_next() && !found && t != Jpi::variable) return Res::ok;
                const Base saved = base;
                LOGOS_TRY(auto v, literal(jsp));
                auto r = next(jsp, v, found);
                base = saved;
                return r;
            }
            case Jpi::and_: case Jpi::or_: case Jpi::not_: case Jpi::is_unknown: case Jpi::equal: case Jpi::not_equal:
            case Jpi::less: case Jpi::greater: case Jpi::less_or_equal: case Jpi::greater_or_equal: case Jpi::exists:
            case Jpi::starts_with: case Jpi::like_regex: {
                LOGOS_TRY(auto st, boolean(jsp, jb));
                return bool_result(jsp, found, st);
            }
            case Jpi::add: case Jpi::sub: case Jpi::mul: case Jpi::div: case Jpi::mod: return binary(jsp, jb, found);
            case Jpi::plus: case Jpi::minus: return unary(jsp, jb, found);
            case Jpi::any_array:
                if (kind_of(jb) == Kind::array) {
                    const Jsp n = jsp.has_next() ? jsp.next() : Jsp{};
                    return unwrap_array(jsp.has_next() ? &n : nullptr, jb, found, lax);
                }
                if (lax) return next(jsp, jb, found);
                if (!ignore_structural) return fail("22039", "jsonpath wildcard array accessor can only be applied to an array");
                return res;
            case Jpi::any_key:
                if (kind_of(jb) == Kind::object) {
                    const Jsp n = jsp.has_next() ? jsp.next() : Jsp{};
                    return any(jsp.has_next() ? &n : nullptr, jb, found, 1, 1, 1, false, lax);
                }
                if (unwrap && kind_of(jb) == Kind::array) return unwrap_array(&jsp, jb, found, false);
                if (!ignore_structural) return fail("2203C", "jsonpath wildcard member accessor can only be applied to an object");
                return res;
            case Jpi::index_array: return index_array(jsp, jb, found);
            case Jpi::any: {
                const uint32_t first = uint32_t(jsp.operand(0).as_i56()), last = uint32_t(jsp.operand(1).as_i56());
                if (first == 0) {
                    const bool saved = ignore_structural;
                    ignore_structural = true;
                    auto r = next(jsp, jb, found);
                    ignore_structural = saved;
                    LOGOS_TRY(res, std::move(r));
                    if (res == Res::ok && !found) return res;
                }
                if (kind_of(jb) == Kind::array || kind_of(jb) == Kind::object) {
                    const Jsp n = jsp.has_next() ? jsp.next() : Jsp{};
                    return any(jsp.has_next() ? &n : nullptr, jb, found, 1, first, last, true, lax);
                }
                return res;
            }
            case Jpi::key: {
                if (kind_of(jb) == Kind::object) {
                    const auto key = str_of(jsp.operand(0));
                    const auto* m = map_of(jb);
                    const uint64_t i = m->find(key);
                    if (i < m->size()) return next(jsp, m->val_at(i), found);
                    if (!ignore_structural) return fail("2203A", std::format("JSON object does not contain key \"{}\"", key));
                    return res;
                }
                if (unwrap && kind_of(jb) == Kind::array) return unwrap_array(&jsp, jb, found, false);
                if (!ignore_structural) return fail("2203A", "jsonpath member accessor can only be applied to an object");
                return res;
            }
            case Jpi::current: return next(jsp, current, found);
            case Jpi::root: {
                const Base saved = base;
                base = Base{kind_of(root) == Kind::array || kind_of(root) == Kind::object ? root : Item{}, 0};
                auto r = next(jsp, root, found);
                base = saved;
                return r;
            }
            case Jpi::filter: {
                if (unwrap && kind_of(jb) == Kind::array) return unwrap_array(&jsp, jb, found, false);
                const Item prev = current;
                current = jb;
                auto st = boolean(jsp_of(jsp.operand(0)), jb);
                current = prev;
                LOGOS_TRY(auto b, std::move(st));
                if (b != JBool::true_) return Res::not_found;
                return next(jsp, jb, found);
            }
            case Jpi::type: {
                const Dt* d = dt_of(jb);
                LOGOS_TRY(auto v, string(d ? dt_type_name(d->type) : type_name(jb)));
                return next(jsp, v, found);
            }
            case Jpi::size: {
                int size = array_size(jb);
                if (size < 0) {
                    if (!lax) {
                        if (!ignore_structural) {
                            return fail("22039", std::format("jsonpath item method .{}() can only be applied to an array", op_name(t)));
                        }
                        return res;
                    }
                    size = 1;
                }
                LOGOS_TRY(auto v, number(Numeric::of_int(size)));
                return next(jsp, v, found);
            }
            case Jpi::abs: case Jpi::floor: case Jpi::ceiling: return numeric_method(jsp, jb, unwrap, found);
            case Jpi::double_: case Jpi::bigint: case Jpi::integer: case Jpi::boolean_m: case Jpi::decimal: case Jpi::number:
            case Jpi::string_func:
                if (unwrap && kind_of(jb) == Kind::array) return unwrap_array(&jsp, jb, found, false);
                return conversion(jsp, jb, found);
            case Jpi::datetime: case Jpi::date: case Jpi::time: case Jpi::time_tz: case Jpi::timestamp: case Jpi::timestamp_tz:
                if (unwrap && kind_of(jb) == Kind::array) return unwrap_array(&jsp, jb, found, false);
                return datetime_method(jsp, jb, found);
            case Jpi::keyvalue:
                if (unwrap && kind_of(jb) == Kind::array) return unwrap_array(&jsp, jb, found, false);
                return keyvalue(jsp, jb, found);
            case Jpi::last: {
                if (innermost < 0) return sql_error("XX000", "evaluating jsonpath LAST outside of array subscript");
                if (!jsp.has_next() && !found) return Res::ok;
                LOGOS_TRY(auto v, number(Numeric::of_int(innermost - 1)));
                return next(jsp, v, found);
            }
            case Jpi::str_replace: case Jpi::str_lower: case Jpi::str_upper: case Jpi::str_ltrim: case Jpi::str_rtrim:
            case Jpi::str_btrim: case Jpi::str_initcap: case Jpi::str_split_part:
                if (unwrap && kind_of(jb) == Kind::array) return unwrap_array(&jsp, jb, found, false);
                return string_method(jsp, jb, found);
            default: break;
        }
        return sql_error("XX000", std::format("unrecognized jsonpath item type: {}", int(t)));
    }

    Expected<Res> index_array(const Jsp& jsp, Item jb, List* found)
    {
        Res res = Res::not_found;
        if (kind_of(jb) != Kind::array && !lax) {
            if (!ignore_structural) return fail("22039", "jsonpath array accessor can only be applied to an array");
            return res;
        }
        const int saved_innermost = innermost;
        int size = array_size(jb);
        const bool singleton = size < 0;
        if (singleton) size = 1;
        innermost = size;
        const auto* a = jsp.a();
        auto run = [&]() -> Expected<Res> {
            for (uint64_t i = 1; i + 1 < a->size(); i += 2) {
                LOGOS_TRY(auto from, index(jsp_of(a->get(i)), jb));
                if (!from) return Res::error;
                int32_t to = *from;
                if (!a->get(i + 1).is_null()) {
                    LOGOS_TRY(auto t, index(jsp_of(a->get(i + 1)), jb));
                    if (!t) return Res::error;
                    to = *t;
                }
                int32_t f = *from;
                if (!ignore_structural && (f < 0 || f > to || to >= size)) {
                    return fail("22033", "jsonpath array subscript is out of bounds");
                }
                if (f < 0) f = 0;
                if (to >= size) to = size - 1;
                res = Res::not_found;
                for (int32_t k = f; k <= to; k++) {
                    const Item v = singleton ? jb : arr_of(jb)->get(uint64_t(k));
                    if (!jsp.has_next() && !found) return Res::ok;
                    LOGOS_TRY(res, next(jsp, v, found));
                    if (res == Res::error) break;
                    if (res == Res::ok && !found) break;
                }
                if (res == Res::error) break;
                if (res == Res::ok && !found) break;
            }
            return res;
        };
        auto r = run();
        innermost = saved_innermost;
        return r;
    }

    // getArrayIndex: nullopt for a silent error.
    Expected<std::optional<int32_t>> index(const Jsp& jsp, Item jb)
    {
        List vals;
        LOGOS_TRY(auto r, item(jsp, jb, &vals));
        if (r == Res::error) return std::optional<int32_t>{};
        if (vals.size() != 1 || kind_of(vals[0]) != Kind::number) {
            LOGOS_TRY_VOID(fail("22033", "jsonpath array subscript is not a single numeric value"));
            return std::optional<int32_t>{};
        }
        LOGOS_TRY(auto tr, trunc(num_of(vals[0]), 0, pool_));
        auto i = tr.to_int64("integer");
        if (!i || *i < INT32_MIN || *i > INT32_MAX) {
            LOGOS_TRY_VOID(fail("22033", "jsonpath array subscript is out of integer range"));
            return std::optional<int32_t>{};
        }
        return std::optional<int32_t>{int32_t(*i)};
    }

    // executeBinaryArithmExpr.
    Expected<Res> binary(const Jsp& jsp, Item jb, List* found)
    {
        List l, r;
        LOGOS_TRY(auto lr, unwrap_result(jsp_of(jsp.operand(0)), jb, true, &l));
        if (lr == Res::error) return lr;
        LOGOS_TRY(auto rr, unwrap_result(jsp_of(jsp.operand(1)), jb, true, &r));
        if (rr == Res::error) return rr;
        const Jpi t = jsp.type();
        if (l.size() != 1 || kind_of(l[0]) != Kind::number) {
            return fail("22038", std::format("left operand of jsonpath operator {} is not a single numeric value", op_name(t)));
        }
        if (r.size() != 1 || kind_of(r[0]) != Kind::number) {
            return fail("22038", std::format("right operand of jsonpath operator {} is not a single numeric value", op_name(t)));
        }
        const Numeric a = num_of(l[0]), b = num_of(r[0]);
        auto v = t == Jpi::add ? add(a, b, pool_) : t == Jpi::sub ? sub(a, b, pool_) : t == Jpi::mul ? mul(a, b, pool_)
               : t == Jpi::div ? div(a, b, pool_) : mod(a, b, pool_);
        if (!v) {
            if (!throw_errors) return Res::error;
            return Unexpected(std::move(v.error()));
        }
        if (!jsp.has_next() && !found) return Res::ok;
        LOGOS_TRY(auto item, number(*v));
        return next(jsp, item, found);
    }

    // executeUnaryArithmExpr.
    Expected<Res> unary(const Jsp& jsp, Item jb, List* found)
    {
        List seq;
        LOGOS_TRY(auto r, unwrap_result(jsp_of(jsp.operand(0)), jb, true, &seq));
        if (r == Res::error) return r;
        Res res = Res::not_found;
        const bool has_next = jsp.has_next();
        for (Item v: seq) {
            if (kind_of(v) == Kind::number) {
                if (!found && !has_next) return Res::ok;
            }
            else {
                if (!found && !has_next) continue;
                return fail("2203B", std::format("operand of unary jsonpath operator {} is not a numeric value", op_name(jsp.type())));
            }
            if (jsp.type() == Jpi::minus) {
                LOGOS_TRY(v, number(neg(num_of(v))));
            }
            LOGOS_TRY(auto r2, next(jsp, v, found));
            if (r2 == Res::error) return r2;
            if (r2 == Res::ok) {
                res = Res::ok;
                if (!found) return res;
            }
        }
        return res;
    }

    Expected<Res> numeric_method(const Jsp& jsp, Item jb, bool unwrap, List* found)
    {
        if (unwrap && kind_of(jb) == Kind::array) return unwrap_array(&jsp, jb, found, false);
        if (kind_of(jb) != Kind::number) {
            return fail("22036", std::format("jsonpath item method .{}() can only be applied to a numeric value", op_name(jsp.type())));
        }
        const Numeric n = num_of(jb);
        Numeric r;
        switch (jsp.type()) {
            case Jpi::abs: r = n.sign() < 0 ? neg(n) : n; break;
            case Jpi::floor: {
                LOGOS_TRY(r, floor(n, pool_));
                break;
            }
            default: {
                LOGOS_TRY(r, ceil(n, pool_));
                break;
            }
        }
        if (!jsp.has_next() && !found) return Res::ok;
        LOGOS_TRY(auto v, number(r));
        return next(jsp, v, found);
    }

    Expected<Res> invalid_argument(const Jsp& jsp, std::string_view arg, std::string_view type)
    {
        return fail("22036", std::format("argument \"{}\" of jsonpath item method .{}() is invalid for type {}", arg,
                                         op_name(jsp.type()), type));
    }

    // .double() .bigint() .integer() .boolean() .decimal() .number() .string().
    Expected<Res> conversion(const Jsp& jsp, Item jb, List* found)
    {
        const Jpi t = jsp.type();
        // A datetime: a string to .string() only (its text, JsonEncodeDateTime's).
        const Kind k = t != Jpi::string_func && dt_of(jb) ? Kind::object : kind_of(jb);
        const auto name = op_name(t);
        auto only = [&](std::string_view what) {
            return fail("22036", std::format("jsonpath item method .{}() can only be applied to {}", name, what));
        };
        auto nan_inf = [&] { return fail("22036", std::format("NaN or Infinity is not allowed for jsonpath item method .{}()", name)); };
        Item v = jb;
        switch (t) {
            case Jpi::double_: {
                if (k != Kind::number && k != Kind::string) return only("a string or numeric value");
                const std::string text = k == Kind::number ? num_of(jb).text() : std::string(str_of(jb));
                auto d = parse_value(text, SqlType{TypeId::float8}, pool_);
                if (!d) return invalid_argument(jsp, text, "double precision");
                if (std::isinf(d->f) || std::isnan(d->f)) return nan_inf();
                if (k == Kind::string) {
                    LOGOS_TRY(auto n, Numeric::of_double(d->f, pool_));
                    LOGOS_TRY(v, number(n));
                }
                break;
            }
            case Jpi::bigint: case Jpi::integer: {
                const bool big = t == Jpi::bigint;
                const std::string_view type = big ? "bigint" : "integer";
                if (k != Kind::number && k != Kind::string) return only("a string or numeric value");
                int64_t i;
                if (k == Kind::number) {
                    auto x = num_of(jb).to_int64(type);
                    if (!x || (!big && (*x < INT32_MIN || *x > INT32_MAX))) return invalid_argument(jsp, num_of(jb).text(), type);
                    i = *x;
                }
                else {
                    auto x = parse_value(str_of(jb), SqlType{big ? TypeId::int8 : TypeId::int4}, pool_);
                    if (!x) return invalid_argument(jsp, str_of(jb), type);
                    i = x->i;
                }
                LOGOS_TRY(v, number(Numeric::of_int(i)));
                break;
            }
            case Jpi::boolean_m: {
                bool b;
                if (k == Kind::boolean) {
                    b = jb.as_bool();
                }
                else if (k == Kind::number) {
                    const std::string text = num_of(jb).text();
                    auto x = parse_value(text, SqlType{TypeId::int4}, pool_);
                    if (!x) return invalid_argument(jsp, text, "boolean");
                    b = x->i != 0;
                }
                else if (k == Kind::string) {
                    const auto x = parse_bool(str_of(jb));
                    if (!x) return invalid_argument(jsp, str_of(jb), "boolean");
                    b = *x;
                }
                else {
                    return only("a boolean, string, or numeric value");
                }
                v = Writer::boolean(b);
                break;
            }
            case Jpi::decimal: case Jpi::number: {
                Numeric n;
                std::string text;
                if (k == Kind::number) {
                    n = num_of(jb);
                    if (n.is_special()) return nan_inf();
                    text = n.text();
                }
                else if (k == Kind::string) {
                    text = std::string(str_of(jb));
                    auto x = Numeric::parse(text, pool_);
                    if (!x) return invalid_argument(jsp, text, "numeric");
                    n = *x;
                    if (n.is_special()) return nan_inf();
                }
                else {
                    return only("a string or numeric value");
                }
                if (t == Jpi::decimal && !jsp.operand(0).is_null()) {
                    auto p = num_of(arr_of(jsp.operand(0))->get(1)).to_int64("integer");
                    if (!p || *p < INT32_MIN || *p > INT32_MAX) {
                        return fail("22036", std::format("precision of jsonpath item method .{}() is out of range for type integer", name));
                    }
                    int64_t scale = 0;
                    if (!jsp.operand(1).is_null()) {
                        auto s = num_of(arr_of(jsp.operand(1))->get(1)).to_int64("integer");
                        if (!s || *s < INT32_MIN || *s > INT32_MAX) {
                            return fail("22036", std::format("scale of jsonpath item method .{}() is out of range for type integer", name));
                        }
                        scale = *s;
                    }
                    // make_numeric_typmod_safe's checks.
                    if (*p < 1 || *p > Numeric::MAX_PRECISION) {
                        return fail("22023", std::format("NUMERIC precision {} must be between 1 and {}", *p, Numeric::MAX_PRECISION));
                    }
                    if (scale < Numeric::MIN_SCALE || scale > Numeric::MAX_SCALE) {
                        return fail("22023", std::format("NUMERIC scale {} must be between {} and {}", scale, Numeric::MIN_SCALE,
                                                         Numeric::MAX_SCALE));
                    }
                    LOGOS_TRY(auto parsed, Numeric::parse(text, pool_));
                    auto x = apply_typmod(parsed, int32_t(*p), int32_t(scale), pool_);
                    if (!x) return invalid_argument(jsp, text, "numeric");
                    n = *x;
                }
                LOGOS_TRY(v, number(n));
                break;
            }
            default: {   // .string()
                std::string text;
                if (k == Kind::string) {
                    text = std::string(str_of(jb));
                }
                else if (k == Kind::number) {
                    text = num_of(jb).text();
                }
                else if (k == Kind::boolean) {
                    text = jb.as_bool() ? "true" : "false";
                }
                else {
                    return only("a boolean, string, numeric, or datetime value");
                }
                LOGOS_TRY(v, string(text));
                break;
            }
        }
        return next(jsp, v, found);
    }

    // executeStringInternalMethod (the engine's text functions').
    Expected<Res> string_method(const Jsp& jsp, Item jb, List* found)
    {
        const Jpi t = jsp.type();
        if (kind_of(jb) != Kind::string || dt_of(jb)) {
            return fail("22023", std::format("jsonpath item method .{}() can only be applied to a string", op_name(t)));
        }
        const std::string_view s = str_of(jb);
        std::string r;
        auto arg_str = [&](uint64_t i) { return str_of(arr_of(jsp.operand(i))->get(1)); };
        switch (t) {
            case Jpi::str_replace: {
                const auto from = arg_str(0), to = arg_str(1);
                if (from.empty()) {
                    r = s;
                    break;
                }
                size_t p = 0;
                for (size_t q; (q = s.find(from, p)) != std::string_view::npos; p = q + from.size()) {
                    r.append(s.substr(p, q - p));
                    r.append(to);
                }
                r.append(s.substr(p));
                break;
            }
            case Jpi::str_lower: case Jpi::str_upper:
                r = s;
                for (auto& c: r) {
                    if (t == Jpi::str_lower && c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
                    if (t == Jpi::str_upper && c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
                }
                break;
            case Jpi::str_ltrim: case Jpi::str_rtrim: case Jpi::str_btrim: {
                const std::string_view chars = jsp.operand(0).is_null() ? std::string_view(" ") : arg_str(0);
                std::string_view x = s;
                if (t != Jpi::str_rtrim) {
                    while (!x.empty() && chars.find(x.front()) != std::string_view::npos) x.remove_prefix(1);
                }
                if (t != Jpi::str_ltrim) {
                    while (!x.empty() && chars.find(x.back()) != std::string_view::npos) x.remove_suffix(1);
                }
                r = x;
                break;
            }
            case Jpi::str_initcap: {
                r = s;
                bool word = false;
                for (char& c: r) {
                    const bool alnum = std::isalnum(static_cast<unsigned char>(c));
                    if (alnum) c = char(word ? std::tolower(static_cast<unsigned char>(c)) : std::toupper(static_cast<unsigned char>(c)));
                    word = alnum;
                }
                break;
            }
            default: {   // split_part
                const auto sep = arg_str(0);
                auto k = num_of(arr_of(jsp.operand(1))->get(1)).to_int64("integer");
                if (!k || *k < INT32_MIN || *k > INT32_MAX) {
                    return fail("22023", std::format("field position of jsonpath item method .{}() is out of range for type integer",
                                                     op_name(t)));
                }
                if (*k == 0) return fail("22023", std::format("field position of jsonpath item method .{}() must not be zero", op_name(t)));
                std::vector<std::string_view> parts;
                if (sep.empty()) {
                    parts.push_back(s);
                }
                else {
                    size_t p = 0;
                    for (size_t q; (q = s.find(sep, p)) != std::string_view::npos; p = q + sep.size()) parts.push_back(s.substr(p, q - p));
                    parts.push_back(s.substr(p));
                }
                const int64_t m = int64_t(parts.size());
                const int64_t i = *k > 0 ? *k - 1 : m + *k;
                if (i >= 0 && i < m) r = parts[size_t(i)];
                break;
            }
        }
        if (!jsp.has_next() && !found) return Res::ok;
        LOGOS_TRY(auto v, string(r));
        return next(jsp, v, found);
    }

    // executeKeyValueMethod.
    Expected<Res> keyvalue(const Jsp& jsp, Item jb, List* found)
    {
        if (kind_of(jb) != Kind::object) {
            return fail("2203C", std::format("jsonpath item method .{}() can only be applied to an object", op_name(jsp.type())));
        }
        const auto* m = map_of(jb);
        if (m->size() == 0) return Res::not_found;
        Res res = Res::not_found;
        const int64_t id = pg_offset(base.root, jb) + base.id * 10000000000ll;
        LOGOS_TRY(auto idv, number(Numeric::of_int(id)));
        for (uint64_t i = 0; i < m->size(); i++) {
            res = Res::ok;
            if (!jsp.has_next() && !found) break;
            LOGOS_TRY(auto key, string(m->key_at(i)));
            LOGOS_TRY(auto val, w_.copy(m->val_at(i)));
            const std::pair<std::string_view, lw::AnyVal> pairs[] = {{"key", key}, {"value", val}, {"id", idv}};
            LOGOS_TRY(auto obj, w_.object(pairs));
            const Base saved = base;
            base = Base{obj, last_id++};
            auto r = next(jsp, obj, found);
            base = saved;
            LOGOS_TRY(res, std::move(r));
            if (res == Res::error) return res;
            if (res == Res::ok && !found) break;
        }
        return res;
    }

    // ---- predicates

    Expected<JBool> boolean(const Jsp& jsp, Item jb)
    {
        switch (jsp.type()) {
            case Jpi::and_: {
                LOGOS_TRY(auto a, boolean(jsp_of(jsp.operand(0)), jb));
                if (a == JBool::false_) return a;
                LOGOS_TRY(auto b, boolean(jsp_of(jsp.operand(1)), jb));
                return b == JBool::true_ ? a : b;
            }
            case Jpi::or_: {
                LOGOS_TRY(auto a, boolean(jsp_of(jsp.operand(0)), jb));
                if (a == JBool::true_) return a;
                LOGOS_TRY(auto b, boolean(jsp_of(jsp.operand(1)), jb));
                return b == JBool::false_ ? a : b;
            }
            case Jpi::not_: {
                LOGOS_TRY(auto a, boolean(jsp_of(jsp.operand(0)), jb));
                if (a == JBool::unknown) return a;
                return a == JBool::true_ ? JBool::false_ : JBool::true_;
            }
            case Jpi::is_unknown: {
                LOGOS_TRY(auto a, boolean(jsp_of(jsp.operand(0)), jb));
                return a == JBool::unknown ? JBool::true_ : JBool::false_;
            }
            case Jpi::equal: case Jpi::not_equal: case Jpi::less: case Jpi::greater: case Jpi::less_or_equal:
            case Jpi::greater_or_equal: case Jpi::starts_with: case Jpi::like_regex: return predicate(jsp, jb);
            case Jpi::exists: {
                const Jsp arg = jsp_of(jsp.operand(0));
                if (!lax) {
                    List vals;
                    LOGOS_TRY(auto r, unwrap_result_no_throw(arg, jb, false, &vals));
                    if (r == Res::error) return JBool::unknown;
                    return vals.empty() ? JBool::false_ : JBool::true_;
                }
                LOGOS_TRY(auto r, unwrap_result_no_throw(arg, jb, false, nullptr));
                if (r == Res::error) return JBool::unknown;
                return r == Res::ok ? JBool::true_ : JBool::false_;
            }
            default: break;
        }
        return sql_error("XX000", "invalid boolean jsonpath item type");
    }

    Expected<JBool> compare_items(Jpi op, Item a, Item b)
    {
        const Dt* da = dt_of(a);
        const Dt* db = dt_of(b);
        // A datetime is a type of its own (jbvDatetime).
        const Kind ka = da ? Kind::object : kind_of(a), kb = db ? Kind::object : kind_of(b);
        if (ka != kb || (da == nullptr) != (db == nullptr)) {
            if (ka == Kind::null || kb == Kind::null) return op == Jpi::not_equal ? JBool::true_ : JBool::false_;
            return JBool::unknown;
        }
        int c;
        if (da) {
            bool comparable;
            LOGOS_TRY(c, compare_dt(*da, *db, comparable));
            if (!comparable) return JBool::unknown;
        }
        else switch (ka) {
            case Kind::null: c = 0; break;
            case Kind::boolean: c = a.as_bool() == b.as_bool() ? 0 : a.as_bool() ? 1 : -1; break;
            case Kind::number: c = compare(num_of(a), num_of(b)); break;
            case Kind::string: {
                const auto sa = str_of(a), sb = str_of(b);
                if (op == Jpi::equal) return sa == sb ? JBool::true_ : JBool::false_;
                c = sa.compare(sb);
                break;
            }
            default: return JBool::unknown;
        }
        bool r;
        switch (op) {
            case Jpi::equal: r = c == 0; break;
            case Jpi::not_equal: r = c != 0; break;
            case Jpi::less: r = c < 0; break;
            case Jpi::greater: r = c > 0; break;
            case Jpi::less_or_equal: r = c <= 0; break;
            default: r = c >= 0; break;
        }
        return r ? JBool::true_ : JBool::false_;
    }

    JBool starts_with(Item whole, Item initial) const
    {
        if (kind_of(whole) != Kind::string || kind_of(initial) != Kind::string || dt_of(whole) || dt_of(initial)) {
            return JBool::unknown;
        }
        return str_of(whole).starts_with(str_of(initial)) ? JBool::true_ : JBool::false_;
    }

    // like_regex: ECMAScript's, as the engine's `~` (an approximation of PostgreSQL's ARE).
    Expected<JBool> like_regex(const Jsp& jsp, Item s) const
    {
        if (kind_of(s) != Kind::string || dt_of(s)) return JBool::unknown;
        const auto pattern = str_of(jsp.operand(1));
        const int64_t flags = jsp.operand(2).as_i56();
        // executeLikeRegex: RE_compile_and_execute under jspConvertRegexFlags' flags.
        LOGOS_TRY(bool m, pgre::matches(str_of(s), pattern, like_regex_cflags(flags)));
        return m ? JBool::true_ : JBool::false_;
    }

    // executePredicate.
    Expected<JBool> predicate(const Jsp& jsp, Item jb)
    {
        const Jpi t = jsp.type();
        const bool has_right = t != Jpi::like_regex;
        List l, r;
        bool error = false, found = false;
        LOGOS_TRY(auto lr, unwrap_result_no_throw(jsp_of(jsp.operand(0)), jb, true, &l));
        if (lr == Res::error) return JBool::unknown;
        if (has_right) {
            LOGOS_TRY(auto rr, unwrap_result_no_throw(jsp_of(jsp.operand(1)), jb, t != Jpi::starts_with, &r));
            if (rr == Res::error) return JBool::unknown;
        }
        for (Item lv: l) {
            const size_t n = has_right ? r.size() : 1;
            for (size_t i = 0; i < n; i++) {
                JBool b;
                if (t == Jpi::starts_with) {
                    b = starts_with(lv, r[i]);
                }
                else if (t == Jpi::like_regex) {
                    LOGOS_TRY(b, like_regex(jsp, lv));
                }
                else {
                    LOGOS_TRY(b, compare_items(t, lv, r[i]));
                }
                if (b == JBool::unknown) {
                    error = true;
                    if (!lax) return JBool::unknown;
                }
                else if (b == JBool::true_) {
                    found = true;
                    if (lax) return JBool::true_;
                }
            }
        }
        if (found) return JBool::true_;
        if (error) return JBool::unknown;
        return JBool::false_;
    }
};

}

Expected<Run> run(std::string_view target, std::string_view path, std::string_view vars, bool throw_errors, Want want,
                  const Env& env)
{
    std::vector<uint64_t> tb, pb, vb;
    LOGOS_TRY(auto troot, jsonb_writ::root_of(target, tb));
    LOGOS_TRY(auto proot, jsonb_writ::root_of(path, pb));
    Item vroot;
    const bool has_vars = !vars.empty();
    if (has_vars) {
        LOGOS_TRY(vroot, jsonb_writ::root_of(vars, vb));
        // countVariablesFromJsonb's check.
        if (kind_of(vroot) != Kind::object) {
            return sql_error_detail_hint("22023", "\"vars\" argument is not an object",
                                         "Jsonpath parameters should be encoded as key-value pairs of \"vars\" object.", {});
        }
    }
    LOGOS_TRY(auto w, Writer::make(1024));
    TextPool pool;
    Exec ex(w, pool, vroot, has_vars, env);
    const auto* top = arr_of(proot);
    ex.lax = !top->get(0).as_bool();
    ex.ignore_structural = ex.lax;
    ex.throw_errors = throw_errors;
    ex.root = troot;
    ex.current = troot;
    ex.base = Base{};
    ex.last_id = 1 + (has_vars ? 1 : 0);
    List found;
    LOGOS_TRY(auto r, ex.top(jsp_of(top->get(1)), want != Want::status ? &found : nullptr));
    Run out;
    out.status = r == Res::ok ? Run::Status::ok : r == Res::not_found ? Run::Status::not_found : Run::Status::error;
    if (found.size() == 1) {
        const Kind k = kind_of(found[0]);
        if (k == Kind::boolean) out.single_bool = found[0].as_bool() ? 1 : 0;
        if (k == Kind::null) out.single_bool = -1;
    }
    if (want == Want::array) {
        // A document of its own: every item another document's.
        LOGOS_TRY(auto wa, Writer::make(1024));
        List xs;
        for (Item v: found) {
            LOGOS_TRY(auto c, wa.copy(v));
            xs.push_back(c);
        }
        LOGOS_TRY(auto arr, wa.array(xs));
        LOGOS_TRY(auto image, wa.image(arr));
        out.items.push_back(std::move(image));
        return out;
    }
    for (Item v: found) {
        LOGOS_TRY(auto image, jsonb_writ::image_of(v));
        out.items.push_back(std::move(image));
        if (const auto* d = ex.dt_of(v)) out.datetimes.push_back(Run::Datetime{uint8_t(d->type), d->value, d->east});
        else out.datetimes.push_back(std::nullopt);
    }
    return out;
}

}

#else

namespace memoria::sql::jsonpath {

Expected<Run> run(std::string_view, std::string_view, std::string_view, bool, Want, const Env&)
{
    return sql_error("0A000", "jsonpath needs a newer Logos (the ordered Writ map and variable-size user datatypes)");
}

}

#endif
