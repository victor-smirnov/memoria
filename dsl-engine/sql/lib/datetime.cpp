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

// Dates, times, intervals and bytes (memoria/sql/datetime.hpp; docs/sql-engine-design.md,
// 6.5, R5). The algorithms are PostgreSQL's (src/backend/utils/adt/{date,timestamp,
// datetime,encode}.c) where their results are observable; the civil calendar is
// Howard Hinnant's.

#include <memoria/sql/datetime.hpp>
#include <memoria/sql/timezone.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>

namespace memoria::sql {

namespace {
// The UTF-8 character at `i` (an error message's: Q-R36, one byte of it was
// printed, which is no text).
std::string_view utf8_char_at(std::string_view s, size_t i) noexcept
{
    const auto b = uint8_t(s[i]);
    const size_t n = b < 0x80 ? 1 : (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 1;
    return s.substr(i, std::min(n, s.size() - i));
}
}


namespace {

Unexpected err(std::string_view state, std::string message)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{} (SQLSTATE {})", message, state);
}

int64_t fdiv(int64_t a, int64_t b) noexcept
{
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
    return q;
}

int64_t fmod(int64_t a, int64_t b) noexcept
{
    return a - fdiv(a, b) * b;
}

std::string lower_trim(std::string_view s)
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    std::string r(s);
    for (auto& c: r) c = char(std::tolower(static_cast<unsigned char>(c)));
    return r;
}

// A date's, time's or interval's text as ParseDateTime reads it: punctuation
// that is no part of a field (a quote, a comma, a parenthesis, '@', '_', ...)
// only separates ("'2022-07-04'" is 2022-07-04; Q-R30: '@' and '_' too, and an
// interval's); '.', '-', '+', ':' and '/' are kept.
std::string datetime_text(std::string_view s)
{
    std::string r(s);
    for (auto& c: r) {
        if (std::string_view("'\",;!?()[]{}<>|`~=#$%&*^\\@_").find(c) != std::string_view::npos) c = ' ';
    }
    return lower_trim(r);
}

bool is_digit(char c) noexcept
{
    return c >= '0' && c <= '9';
}

// A cursor over an input's text.
struct Cur {
    std::string_view s;
    size_t p{};

    bool end() const noexcept { return p >= s.size(); }
    char peek(size_t k = 0) const noexcept { return p + k < s.size() ? s[p + k] : '\0'; }
    void spaces() noexcept
    {
        while (!end() && std::isspace(static_cast<unsigned char>(s[p]))) p++;
    }
    bool eat(char c) noexcept
    {
        if (peek() == c) {
            p++;
            return true;
        }
        return false;
    }
    bool word(std::string_view w) noexcept
    {
        if (s.substr(p, w.size()) == w && !std::isalpha(static_cast<unsigned char>(peek(w.size())))) {
            p += w.size();
            return true;
        }
        return false;
    }
    // Digits as a number; false when none or too many.
    bool number(int64_t& v, size_t* ndigits = nullptr) noexcept
    {
        size_t q = p;
        v = 0;
        while (q < s.size() && is_digit(s[q])) {
            if (q - p >= 18) return false;
            v = v * 10 + (s[q] - '0');
            q++;
        }
        if (q == p) return false;
        if (ndigits) *ndigits = q - p;
        p = q;
        return true;
    }
    // A fraction's digits after the point, as microseconds rounded half to even.
    int64_t micros() noexcept
    {
        int64_t v = 0;
        int n = 0;
        int next = -1;
        bool rest = false;
        while (!end() && is_digit(peek())) {
            const int d = s[p] - '0';
            if (n < 6) {
                v = v * 10 + d;
                n++;
            }
            else if (next < 0) {
                next = d;
            }
            else if (d) {
                rest = true;
            }
            p++;
        }
        while (n < 6) {
            v *= 10;
            n++;
        }
        if (next > 5 || (next == 5 && (rest || (v & 1)))) v++;
        return v;
    }
};

// A time of day: H:M[:S[.f]]; false when the text is not one.
bool time_of(Cur& c, int64_t& us, bool& range)
{
    int64_t h, m = 0, s = 0, f = 0;
    size_t nd = 0;
    const size_t start = c.p;
    if (!c.number(h, &nd) || nd > 2 || !c.eat(':')) {
        c.p = start;
        return false;
    }
    // A minute and a second of one digit too, PostgreSQL's ('1:2:3', Q-R19).
    if (!c.number(m, &nd) || nd > 2) return false;
    if (c.eat(':')) {
        if (!c.number(s, &nd) || nd > 2) return false;
        if (c.eat('.')) f = c.micros();
    }
    else if (c.eat('.')) {
        // M:S.f is not PostgreSQL's time; H:M only.
        return false;
    }
    // A leap second, :60, PostgreSQL's: the next minute (Q-R35: 22008).
    if (m > 59 || s > 60 || (s == 60 && f) || h > 24 || (h == 24 && (m || s || f))) range = true;
    us = h * USECS_PER_HOUR + m * USECS_PER_MINUTE + s * USECS_PER_SEC + f;
    return true;
}

// A zone: z, utc, gmt, [+-]HH[:MM[:SS]] or [+-]HHMM; its offset east of UTC.
bool zone_of(Cur& c, int64_t& off, bool* out_of_range = nullptr)
{
    if (c.word("z") || c.word("utc") || c.word("gmt") || c.word("zulu")) {
        off = 0;
        return true;
    }
    const char sign = c.peek();
    if (sign != '+' && sign != '-') return false;
    const size_t start = c.p;
    c.p++;
    int64_t h, m = 0;
    size_t nd = 0;
    if (!c.number(h, &nd)) {
        c.p = start;
        return false;
    }
    if (nd == 4) {
        m = h % 100;
        h /= 100;
    }
    else if (nd > 2) {
        c.p = start;
        return false;
    }
    int64_t sec = 0;
    if (nd <= 2 && c.eat(':')) {
        if (!c.number(m, &nd) || nd != 2) {
            c.p = start;
            return false;
        }
        // [+-]HH:MM:SS, as PostgreSQL's (pgjdbc sends a BC date's zone so).
        if (c.eat(':') && (!c.number(sec, &nd) || nd != 2)) {
            c.p = start;
            return false;
        }
    }
    // PostgreSQL's displacement: 15 hours at most (Q-R13: +99 was taken).
    if (out_of_range && (h > 15 || m > 59 || sec > 59)) *out_of_range = true;
    off = ((h * 60 + m) * 60 + sec) * USECS_PER_SEC * (sign == '-' ? -1 : 1);
    return true;
}

struct Fields {
    int64_t y{};
    int m{}, d{};
    int64_t time{};
    bool has_zone{};
    int64_t zone{};
    bool has_time{};   // a time after the date
    bool iso_t{};      // separated by 'T'
    // H-R6: a zone's name or abbreviation ("EST", "Asia/Kathmandu",
    // "PST8PDT"), as written; resolved at the local time (TimeZone::named).
    std::string zone_name;
};

// date [T| ] [time] [zone] [bc|ad]
Expected<Fields> datetime_of(std::string_view text, std::string_view type)
{
    const std::string s = datetime_text(text);
    auto bad = [&] { return err("22007", std::format("invalid input syntax for type {}: \"{}\"", type, text)); };
    auto range = [&] { return err("22008", std::format("date/time field value out of range: \"{}\"", text)); };
    Cur c{s};
    Fields f;
    int64_t y, m, d;
    size_t nd = 0;
    if (!c.number(y, &nd)) return bad();
    // A date's fields are separated by '-', '/', '.' or punctuation (ParseDateTime,
    // DecodeDate; Q-R30: '2022/07/04', '2022.07.04', '2022_07_04' were refused).
    auto sep = [&] {
        if (c.eat('-') || c.eat('/') || c.eat('.')) return true;
        const size_t at = c.p;
        c.spaces();
        if (c.p > at && is_digit(c.peek())) return true;
        c.p = at;
        return false;
    };
    const char after = c.peek();
    if ((nd == 8 || nd == 6) && (after == '\0' || after == 't' || std::isspace(static_cast<unsigned char>(after)))) {
        // YYYYMMDD and YYMMDD (DecodeNumberField; a two-digit year is 1970..2069).
        d = y % 100;
        m = y / 100 % 100;
        y /= 10000;
        if (nd == 6) y += y < 70 ? 2000 : 1900;
    }
    else {
        // An hour's field ('2022:07:04'): PostgreSQL's time, out of range.
        if (after == ':') return range();
        if (!sep()) return bad();
        // A year of one or two digits is PostgreSQL's month or day (DateStyle
        // MDY: '01-02-03' is 2003-01-02): refused, not year 1 (Q-R13).
        // With another separator ('1.5') it is not a date.
        if (nd < 3) return after == '-' ? range() : bad();
        if (!c.number(m, &nd) || nd > 2 || !sep()) return bad();
        if (!c.number(d, &nd) || nd > 2) return bad();
    }
    bool out = false;
    const bool iso_t = c.eat('t');
    if (iso_t || std::isspace(static_cast<unsigned char>(c.peek()))) {
        c.spaces();
        if (is_digit(c.peek())) {
            if (!time_of(c, f.time, out)) return bad();
            f.has_time = true;
            f.iso_t = iso_t;
        }
    }
    // A zone and an era, in either order (pgjdbc sends "0001-12-31 BC -05").
    bool bc = false, era = false, zone_range = false;
    for (int k = 0; k < 2; k++) {
        c.spaces();
        if (!f.has_zone && zone_of(c, f.zone, &zone_range)) f.has_zone = true;
        c.spaces();
        if (!era && c.word("bc")) era = bc = true;
        else if (!era && c.word("ad")) era = true;
        else if (!f.has_zone && std::isalpha(static_cast<unsigned char>(c.peek()))) {
            // The token as written (datetime_text made '_' a space, the
            // letters lower case): its place in `text` past the leading spaces.
            size_t lead = 0;
            while (lead < text.size() && (std::isspace(static_cast<unsigned char>(text[lead]))
                                          || std::string_view("'\",;!?()[]{}<>|`~=#$%&*^\\@").find(text[lead]) != std::string_view::npos)) {
                lead++;
            }
            size_t e = c.p + lead;
            while (e < text.size() && !std::isspace(static_cast<unsigned char>(text[e]))) e++;
            f.zone_name = std::string(text.substr(c.p + lead, e - c.p - lead));
            c.p = e - lead;
            f.has_zone = true;
        }
    }
    c.spaces();
    if (!c.end()) return bad();
    if (zone_range) return err("22009", std::format("time zone displacement out of range: \"{}\"", text));
    if (y == 0 || m < 1 || m > 12) return range();
    if (bc) y = 1 - y;
    if (d < 1 || d > days_in_month(y, int(m)) || out) return range();
    f.y = y;
    f.m = int(m);
    f.d = int(d);
    return f;
}

constexpr int64_t MIN_TS_DAYS = -2451545 + 1;   // 4714-11-24 BC is PostgreSQL's julian day 0
constexpr int64_t MAX_DATE_DAYS = 2147483494LL - 2451545;

bool ts_ok(int64_t ts) noexcept
{
    // PostgreSQL's range: 4714-11-24 BC .. 294276-12-31.
    static const int64_t lo = days_of(-4713, 11, 24) * USECS_PER_DAY;
    static const int64_t hi = days_of(294277, 1, 1) * USECS_PER_DAY;
    return ts >= lo && ts < hi;
}

}

bool date_valid(int64_t days) noexcept
{
    return !date_finite(days) || (days >= MIN_TS_DAYS - 1 && days < MAX_DATE_DAYS);
}

bool ts_valid(int64_t us) noexcept
{
    return !ts_finite(us) || ts_ok(us);
}

namespace {

Unexpected ts_range()
{
    return err("22008", "timestamp out of range");
}

Unexpected iv_range()
{
    return err("22008", "interval out of range");
}

std::string two(int64_t v)
{
    return std::format("{:02}", v);
}

// Seconds with their fraction, trailing zeros dropped.
std::string seconds_text(int64_t s, int64_t f)
{
    std::string r = two(s);
    if (f) {
        std::string fr = std::format("{:06}", f);
        while (!fr.empty() && fr.back() == '0') fr.pop_back();
        r += "." + fr;
    }
    return r;
}

std::string time_text(int64_t t)
{
    return std::format("{:02}:{:02}:", t / USECS_PER_HOUR, t / USECS_PER_MINUTE % 60)
           + seconds_text(t / USECS_PER_SEC % 60, t % USECS_PER_SEC);
}

std::string date_text(int64_t days, bool& bc)
{
    int64_t y;
    int m, d;
    civil_of(days, y, m, d);
    bc = y <= 0;
    if (bc) y = 1 - y;
    return std::format("{:04}-{:02}-{:02}", y, m, d);
}

// The canonical name of a unit of extract and date_trunc; empty when unknown.
std::string unit_of(std::string_view field)
{
    const std::string f = lower_trim(field);
    static const std::pair<std::string_view, std::string_view> units[] = {
        {"microsecond", "microseconds"}, {"microseconds", "microseconds"}, {"us", "microseconds"},
        {"usec", "microseconds"}, {"usecs", "microseconds"}, {"useconds", "microseconds"},
        {"millisecond", "milliseconds"}, {"milliseconds", "milliseconds"}, {"ms", "milliseconds"},
        {"msec", "milliseconds"}, {"msecs", "milliseconds"}, {"mseconds", "milliseconds"},
        {"second", "second"}, {"seconds", "second"}, {"s", "second"}, {"sec", "second"}, {"secs", "second"},
        {"minute", "minute"}, {"minutes", "minute"}, {"m", "minute"}, {"min", "minute"}, {"mins", "minute"},
        {"hour", "hour"}, {"hours", "hour"}, {"h", "hour"}, {"hr", "hour"}, {"hrs", "hour"},
        {"day", "day"}, {"days", "day"}, {"d", "day"},
        {"week", "week"}, {"weeks", "week"}, {"w", "week"},
        {"month", "month"}, {"months", "month"}, {"mon", "month"}, {"mons", "month"},
        {"quarter", "quarter"}, {"qtr", "quarter"},
        {"year", "year"}, {"years", "year"}, {"y", "year"}, {"yr", "year"}, {"yrs", "year"},
        {"decade", "decade"}, {"decades", "decade"}, {"dec", "decade"}, {"decs", "decade"},
        {"century", "century"}, {"centuries", "century"}, {"c", "century"}, {"cent", "century"},
        {"millennium", "millennium"}, {"millennia", "millennium"}, {"millenniums", "millennium"},
        {"mil", "millennium"}, {"mils", "millennium"},
        {"dow", "dow"}, {"isodow", "isodow"}, {"doy", "doy"}, {"isoyear", "isoyear"},
        {"epoch", "epoch"}, {"julian", "julian"}, {"timezone", "timezone"},
        {"timezone_hour", "timezone_hour"}, {"timezone_minute", "timezone_minute"}};
    for (auto [a, b]: units) {
        if (a == f) return std::string(b);
    }
    return {};
}

std::string_view kind_type(char kind)
{
    switch (kind) {
        case 'd': return "date";
        case 't': return "time without time zone";
        case 's': return "timestamp without time zone";
        case 'z': return "timestamp with time zone";
        default: return "interval";
    }
}

Unexpected not_recognized(std::string_view field, char kind)
{
    return err("22023", std::format("unit \"{}\" not recognized for type {}", lower_trim(field), kind_type(kind)));
}

Unexpected not_supported(std::string_view field, char kind)
{
    return err("0A000", std::format("unit \"{}\" not supported for type {}", lower_trim(field), kind_type(kind)));
}

int iso_dow(int64_t days) noexcept
{
    const int dow = int(fmod(days + 6, 7));   // 2000-01-01 was a Saturday
    return dow == 0 ? 7 : dow;
}

// The ISO year and week of a day.
void iso_week(int64_t days, int64_t& year, int64_t& week)
{
    const int64_t thursday = days - (iso_dow(days) - 1) + 3;
    int64_t y;
    int m, d;
    civil_of(thursday, y, m, d);
    year = y;
    week = (thursday - days_of(y, 1, 1)) / 7 + 1;
}

Numeric num(int64_t coef, int32_t scale = 0)
{
    Numeric n;
    n.coef = coef;
    n.scale = scale;
    return n;
}

int64_t year_field(int64_t y) noexcept
{
    return y > 0 ? y : y - 1;   // 1 BC is year -1
}

int64_t decade_of(int64_t y) noexcept
{
    return y >= 0 ? y / 10 : -((8 - (y - 1)) / 10);
}

int64_t century_of(int64_t y) noexcept
{
    return y > 0 ? (y + 99) / 100 : -((99 - (y - 1)) / 100);
}

int64_t millennium_of(int64_t y) noexcept
{
    return y > 0 ? (y + 999) / 1000 : -((999 - (y - 1)) / 1000);
}

double tsround(double x)
{
    return std::rint(x * 1000000.0) / 1000000.0;
}

bool fits32(double x) noexcept
{
    return !std::isnan(x) && x >= -2147483648.0 && x < 2147483648.0;
}

constexpr char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

Expected<std::string> escape_decode(std::string_view text, bool bytea_input)
{
    std::string r;
    for (size_t i = 0; i < text.size(); i++) {
        const char c = text[i];
        if (c != '\\') {
            r.push_back(c);
            continue;
        }
        if (i + 1 < text.size() && text[i + 1] == '\\') {
            r.push_back('\\');
            i++;
            continue;
        }
        if (i + 3 < text.size() + 0 && text[i + 1] >= '0' && text[i + 1] <= '3' && text[i + 2] >= '0' && text[i + 2] <= '7'
            && text[i + 3] >= '0' && text[i + 3] <= '7') {
            r.push_back(char((text[i + 1] - '0') * 64 + (text[i + 2] - '0') * 8 + (text[i + 3] - '0')));
            i += 3;
            continue;
        }
        if (bytea_input) return err("22P02", "invalid input syntax for type bytea");
        return err("22P02", "invalid input syntax for type bytea");
    }
    return r;
}

Expected<std::string> hex_decode(std::string_view h)
{
    std::string r;
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    size_t i = 0;
    while (i < h.size()) {
        const char c = h[i];
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
            i++;
            continue;
        }
        const int a = val(c);
        if (a < 0) return err("22023", std::format("invalid hexadecimal digit: \"{}\"", utf8_char_at(h, i)));
        if (i + 1 >= h.size()) return err("22023", "invalid hexadecimal data: odd number of digits");
        const int b = val(h[i + 1]);
        if (b < 0) return err("22023", std::format("invalid hexadecimal digit: \"{}\"", utf8_char_at(h, i + 1)));
        r.push_back(char(a * 16 + b));
        i += 2;
    }
    return r;
}

}

// ---- the calendar

int64_t days_of(int64_t y, int m, int d) noexcept
{
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468 - 10957;
}

void civil_of(int64_t days, int64_t& y, int& m, int& d) noexcept
{
    const int64_t z = days + 10957 + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    d = int(doy - (153 * mp + 2) / 5 + 1);
    m = int(mp < 10 ? mp + 3 : mp - 9);
    y = yoe + era * 400 + (m <= 2);
}

int days_in_month(int64_t y, int m) noexcept
{
    static const int dim[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m == 2) {
        const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
        return leap ? 29 : 28;
    }
    return dim[m - 1];
}

// ---- input

Expected<int64_t> parse_date(std::string_view text)
{
    const std::string s = datetime_text(text);
    if (s == "epoch") return UNIX_EPOCH_DAYS;
    if (s == "infinity" || s == "+infinity") return DATE_NOEND;
    if (s == "-infinity") return DATE_NOBEGIN;
    LOGOS_TRY(auto f, datetime_of(text, "date"));
    const int64_t days = days_of(f.y, f.m, f.d);
    if (days < MIN_TS_DAYS - 1 || days >= MAX_DATE_DAYS) return err("22008", std::format("date out of range: \"{}\"", text));
    return days;
}

Expected<int64_t> parse_time(std::string_view text)
{
    const std::string s = datetime_text(text);
    if (s == "allballs") return int64_t(0);
    Cur c{s};
    // A date before it is taken and ignored, as PostgreSQL's.
    {
        Cur d = c;
        int64_t x;
        if (d.number(x) && d.eat('-')) {
            LOGOS_TRY(auto f, datetime_of(text, "time without time zone"));
            // A date alone, or with 'T', is not a time (Q-R24).
            if (!f.has_time || f.iso_t) return err("22007", std::format("invalid input syntax for type time: \"{}\"", text));
            return f.time;
        }
    }
    int64_t us = 0;
    bool out = false;
    if (!time_of(c, us, out)) {
        return err("22007", std::format("invalid input syntax for type time: \"{}\"", text));
    }
    c.spaces();
    int64_t off;
    zone_of(c, off);
    c.spaces();
    if (!c.end()) return err("22007", std::format("invalid input syntax for type time: \"{}\"", text));
    if (out) return err("22008", std::format("date/time field value out of range: \"{}\"", text));
    return us;
}

Expected<int64_t> parse_timestamp(std::string_view text, bool tz)
{
    const std::string s = datetime_text(text);
    if (s == "epoch") return UNIX_EPOCH_DAYS * USECS_PER_DAY;
    if (s == "infinity" || s == "+infinity") return TS_NOEND;
    if (s == "-infinity") return TS_NOBEGIN;
    LOGOS_TRY(auto f, datetime_of(text, tz ? "timestamp with time zone" : "timestamp"));
    if (!f.zone_name.empty()) {
        // H-R6: PostgreSQL's DecodeTimezoneName: the zone's offset at the
        // local time (a timestamp's is checked, then ignored); a name with a
        // '/' not known: 22023, another word: the input's syntax.
        const int64_t local = days_of(f.y, f.m, f.d) * USECS_PER_DAY + f.time;
        auto z = TimeZone::named(f.zone_name, local);
        if (!z) {
            if (f.zone_name.find('/') != std::string::npos) {
                return err("22023", std::format("time zone \"{}\" not recognized", lower_trim(f.zone_name)));
            }
            return err("22007", std::format("invalid input syntax for type {}: \"{}\"", tz ? "timestamp with time zone" : "timestamp", text));
        }
        f.zone = int64_t(z->offset_for_local(local)) * USECS_PER_SEC;
    }
    const __int128 ts = __int128(days_of(f.y, f.m, f.d)) * USECS_PER_DAY + f.time - (tz && f.has_zone ? f.zone : 0);
    if (ts < INT64_MIN || ts > INT64_MAX || !ts_ok(int64_t(ts))) {
        return err("22008", std::format("timestamp out of range: \"{}\"", text));
    }
    return int64_t(ts);
}

Expected<Interval> parse_interval(std::string_view text)
{
    const std::string s = datetime_text(text);
    {
        // G9: infinity, +infinity, -infinity (PostgreSQL 17's).
        std::string_view w = s;
        while (!w.empty() && w.front() == ' ') w.remove_prefix(1);
        while (!w.empty() && w.back() == ' ') w.remove_suffix(1);
        if (w == "infinity" || w == "+infinity") return IV_NOEND;
        if (w == "-infinity") return IV_NOBEGIN;
    }
    auto bad = [&] { return err("22007", std::format("invalid input syntax for type interval: \"{}\"", text)); };
    __int128 months = 0, days = 0, us = 0;
    // A number's whole part and fraction applied with a unit.
    auto apply = [&](int64_t whole, double frac, std::string_view unit) -> bool {
        static const std::pair<std::string_view, int64_t> time_units[] = {
            {"microsecond", 1}, {"microseconds", 1}, {"us", 1}, {"usec", 1}, {"usecs", 1}, {"useconds", 1},
            {"millisecond", 1000}, {"milliseconds", 1000}, {"ms", 1000}, {"msec", 1000}, {"msecs", 1000},
            {"mseconds", 1000},
            {"second", USECS_PER_SEC}, {"seconds", USECS_PER_SEC}, {"s", USECS_PER_SEC}, {"sec", USECS_PER_SEC},
            {"secs", USECS_PER_SEC},
            {"minute", USECS_PER_MINUTE}, {"minutes", USECS_PER_MINUTE}, {"m", USECS_PER_MINUTE},
            {"min", USECS_PER_MINUTE}, {"mins", USECS_PER_MINUTE},
            {"hour", USECS_PER_HOUR}, {"hours", USECS_PER_HOUR}, {"h", USECS_PER_HOUR}, {"hr", USECS_PER_HOUR},
            {"hrs", USECS_PER_HOUR}};
        for (auto [n, k]: time_units) {
            if (n == unit) {
                us += __int128(whole) * k + int64_t(std::rint(frac * double(k)));
                return true;
            }
        }
        static const std::pair<std::string_view, int64_t> day_units[] = {
            {"day", 1}, {"days", 1}, {"d", 1}, {"week", 7}, {"weeks", 7}, {"w", 7}};
        for (auto [n, k]: day_units) {
            if (n == unit) {
                days += __int128(whole) * k;
                const double fd = frac * double(k);
                days += int64_t(fd);
                us += int64_t(std::rint((fd - double(int64_t(fd))) * double(USECS_PER_DAY)));
                return true;
            }
        }
        if (unit == "month" || unit == "months" || unit == "mon" || unit == "mons") {
            months += whole;
            const double fd = frac * 30;
            days += int64_t(fd);
            us += int64_t(std::rint((fd - double(int64_t(fd))) * double(USECS_PER_DAY)));
            return true;
        }
        static const std::pair<std::string_view, int64_t> year_units[] = {
            {"year", 12}, {"years", 12}, {"y", 12}, {"yr", 12}, {"yrs", 12}, {"decade", 120}, {"decades", 120},
            {"dec", 120}, {"decs", 120}, {"century", 1200}, {"centuries", 1200}, {"c", 1200}, {"cent", 1200},
            {"millennium", 12000}, {"millennia", 12000}, {"millenniums", 12000}, {"mil", 12000}, {"mils", 12000}};
        for (auto [n, k]: year_units) {
            if (n == unit) {
                months += __int128(whole) * k + int64_t(std::rint(frac * double(k)));
                return true;
            }
        }
        return false;
    };
    Cur c{s};
    bool ago = false, any = false;
    c.spaces();
    if (c.eat('@')) c.spaces();
    if (c.peek() == 'p') {
        // ISO 8601: P[nY][nM][nW][nD][T[nH][nM][nS]]
        c.p++;
        bool in_time = false;
        while (!c.end()) {
            if (c.eat('t')) {
                in_time = true;
                continue;
            }
            const bool neg = c.eat('-');
            if (!neg) c.eat('+');
            int64_t whole = 0;
            double frac = 0;
            const size_t at = c.p;
            c.number(whole);
            if (c.peek() == '.' || c.peek() == ',') {
                c.p++;
                const size_t fs = c.p;
                while (is_digit(c.peek())) c.p++;
                frac = std::strtod(("0." + std::string(s.substr(fs, c.p - fs))).c_str(), nullptr);
            }
            if (c.p == at) return bad();
            if (neg) {
                whole = -whole;
                frac = -frac;
            }
            const char u = c.peek();
            c.p++;
            std::string_view unit;
            switch (u) {
                case 'y': unit = "year"; break;
                case 'm': unit = in_time ? "minute" : "month"; break;
                case 'w': unit = "week"; break;
                case 'd': unit = "day"; break;
                case 'h': unit = "hour"; break;
                case 's': unit = "second"; break;
                default: return bad();
            }
            if ((in_time && (u == 'y' || u == 'w' || u == 'd')) || (!in_time && (u == 'h' || u == 's'))) return bad();
            apply(whole, frac, unit);
            any = true;
        }
        if (!any) return bad();
    }
    else {
        bool bare_seconds = false;
        while (true) {
            c.spaces();
            if (c.end()) break;
            if (c.word("ago")) {
                ago = true;
                continue;
            }
            const char sign = c.peek();
            const size_t tok = c.p;
            if (sign == '+' || sign == '-') c.p++;
            if (!is_digit(c.peek()) && c.peek() != '.') return bad();
            // SQL's year-month: [+-]Y-M (Q-R13: read as two numbers of
            // seconds).
            {
                size_t q = c.p;
                while (q < s.size() && is_digit(s[q])) q++;
                if (q > c.p && q + 1 < s.size() && s[q] == '-' && is_digit(s[q + 1])) {
                    int64_t y = 0, mo = 0;
                    c.number(y);
                    c.eat('-');
                    size_t nd = 0;
                    if (!c.number(mo, &nd)) return bad();
                    if (mo > 11) return err("22015", std::format("interval field value out of range: \"{}\"", text));
                    const __int128 t = __int128(y) * 12 + mo;
                    months += sign == '-' ? -t : t;
                    any = true;
                    continue;
                }
            }
            // A time: [+-]H:M[:S[.f]] (H past 24 allowed).
            {
                size_t q = c.p;
                while (q < s.size() && is_digit(s[q])) q++;
                if (q < s.size() && s[q] == ':') {
                    int64_t h, m = 0, sec = 0, f = 0;
                    c.number(h);
                    c.eat(':');
                    size_t nd = 0;
                    if (!c.number(m, &nd) || nd > 2) return bad();
                    if (c.eat(':')) {
                        if (!c.number(sec, &nd) || nd > 2) return bad();
                    }
                    if (c.eat('.')) f = c.micros();
                    if (m > 59 || sec > 60) return err("22015", std::format("interval field value out of range: \"{}\"", text));
                    const __int128 t = __int128(h) * USECS_PER_HOUR + m * USECS_PER_MINUTE + sec * USECS_PER_SEC + f;
                    us += sign == '-' ? -t : t;
                    any = true;
                    continue;
                }
            }
            int64_t whole = 0;
            double frac = 0;
            c.number(whole);
            if (c.eat('.')) {
                const size_t fs = c.p;
                while (is_digit(c.peek())) c.p++;
                frac = std::strtod(("0." + std::string(s.substr(fs, c.p - fs))).c_str(), nullptr);
            }
            if (c.p == tok + (sign == '+' || sign == '-')) return bad();
            if (sign == '-') {
                whole = -whole;
                frac = -frac;
            }
            c.spaces();
            const size_t us0 = c.p;
            while (std::isalpha(static_cast<unsigned char>(c.peek()))) c.p++;
            const std::string_view unit = std::string_view(s).substr(us0, c.p - us0);
            if (unit.empty() || unit == "ago") {
                // A bare number: days before a time (SQL's `D H:M:S`),
                // else seconds, once (PostgreSQL's; Q-R13: `1 2:03` was
                // 02:03:01, `1 2` three seconds).
                if (unit == "ago") ago = true;
                size_t q = c.p;
                while (q < s.size() && s[q] == ' ') q++;
                if (q < s.size() && (s[q] == '+' || s[q] == '-')) q++;
                const size_t d0 = q;
                while (q < s.size() && is_digit(s[q])) q++;
                const bool before_time = unit.empty() && q > d0 && q < s.size() && s[q] == ':';
                if (before_time) {
                    if (frac != 0) return bad();
                    apply(whole, 0, "day");
                }
                else {
                    if (bare_seconds) return bad();
                    bare_seconds = true;
                    apply(whole, frac, "second");
                }
            }
            else if (!apply(whole, frac, unit)) {
                return bad();
            }
            any = true;
        }
        if (!any) return bad();
    }
    if (ago) {
        months = -months;
        days = -days;
        us = -us;
    }
    if (months < INT32_MIN || months > INT32_MAX || days < INT32_MIN || days > INT32_MAX || us < INT64_MIN || us > INT64_MAX) {
        return err("22015", std::format("interval field value out of range: \"{}\"", text));
    }
    const Interval r{int64_t(us), int32_t(days), int32_t(months)};
    if (!iv_finite(r)) return err("22008", "interval out of range");
    return r;
}

Expected<std::string> parse_bytea(std::string_view text)
{
    if (text.size() >= 2 && text[0] == '\\' && (text[1] == 'x' || text[1] == 'X')) {
        return hex_decode(text.substr(2));
    }
    return escape_decode(text, true);
}

// ---- output

std::string format_date(int64_t days)
{
    if (!date_finite(days)) return days == DATE_NOEND ? "infinity" : "-infinity";
    bool bc = false;
    std::string r = date_text(days, bc);
    return bc ? r + " BC" : r;
}

std::string format_time(int64_t us)
{
    return time_text(us);
}

std::string format_timestamp(int64_t us, bool tz)
{
    if (!ts_finite(us)) return us == TS_NOEND ? "infinity" : "-infinity";
    const int64_t days = fdiv(us, USECS_PER_DAY);
    bool bc = false;
    std::string r = date_text(days, bc) + " " + time_text(us - days * USECS_PER_DAY);
    if (tz) r += "+00";
    return bc ? r + " BC" : r;
}

std::string format_interval(Interval v)
{
    if (iv_noend(v)) return "infinity";
    if (iv_nobegin(v)) return "-infinity";
    std::string r;
    bool is_zero = true, is_before = false;
    auto part = [&](int64_t x, std::string_view unit) {
        if (!x) return;
        r += is_zero ? "" : " ";
        if (is_before && x > 0) r += "+";
        r += std::format("{} {}{}", x, unit, x != 1 ? "s" : "");
        is_before = x < 0;
        is_zero = false;
    };
    part(v.months / 12, "year");
    part(v.months % 12, "mon");
    part(v.days, "day");
    if (is_zero || v.us != 0) {
        const bool minus = v.us < 0;
        const uint64_t a = minus ? uint64_t(0) - uint64_t(v.us) : uint64_t(v.us);
        r += is_zero ? "" : " ";
        r += minus ? "-" : (is_before ? "+" : "");
        r += std::format("{:02}:{:02}:", a / uint64_t(USECS_PER_HOUR), a / uint64_t(USECS_PER_MINUTE) % 60);
        r += seconds_text(int64_t(a / uint64_t(USECS_PER_SEC) % 60), int64_t(a % uint64_t(USECS_PER_SEC)));
    }
    return r;
}

std::string format_uuid(std::string_view bytes)
{
    static const char hex[] = "0123456789abcdef";
    std::string r;
    r.reserve(36);
    for (size_t i = 0; i < bytes.size(); i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) r.push_back('-');
        r.push_back(hex[uint8_t(bytes[i]) >> 4]);
        r.push_back(hex[uint8_t(bytes[i]) & 15]);
    }
    return r;
}

std::optional<std::string> parse_uuid(std::string_view s)
{
    auto digit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    size_t p = 0;
    const bool braces = !s.empty() && s[0] == '{';
    if (braces) p++;
    std::string r(16, '\0');
    for (size_t i = 0; i < 16; i++) {
        if (p + 1 >= s.size()) return std::nullopt;
        const int hi = digit(s[p]), lo = digit(s[p + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        r[i] = char(hi << 4 | lo);
        p += 2;
        if (p < s.size() && s[p] == '-' && i % 2 == 1 && i < 15) p++;
    }
    if (braces) {
        if (p >= s.size() || s[p] != '}') return std::nullopt;
        p++;
    }
    if (p != s.size()) return std::nullopt;
    return r;
}

std::string format_bytea(std::string_view bytes)
{
    static const char hex[] = "0123456789abcdef";
    std::string r = "\\x";
    r.reserve(2 + bytes.size() * 2);
    for (unsigned char c: bytes) {
        r.push_back(hex[c >> 4]);
        r.push_back(hex[c & 15]);
    }
    return r;
}

// ---- comparison

__int128 interval_span(Interval v) noexcept
{
    return (__int128(v.months) * 30 + v.days) * USECS_PER_DAY + v.us;
}

int compare_intervals(Interval a, Interval b) noexcept
{
    const __int128 x = interval_span(a), y = interval_span(b);
    return x < y ? -1 : x > y;
}

uint64_t hash_interval(Interval v) noexcept
{
    const __int128 s = interval_span(v);
    uint64_t x = uint64_t(s) ^ (uint64_t(static_cast<unsigned __int128>(s) >> 64) * 0x9E3779B97F4A7C15ull);
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    return x;
}

// ---- arithmetic

Expected<int64_t> timestamp_plus(int64_t ts, Interval v)
{
    // G9: PostgreSQL 17's timestamp_pl_interval: an infinite interval makes
    // the timestamp infinite; the opposite infinity: out of range.
    if (!iv_finite(v)) {
        if (!ts_finite(ts)) {
            if ((iv_nobegin(v) && ts == TS_NOEND) || (iv_noend(v) && ts == TS_NOBEGIN)) return ts_range();
            return ts;
        }
        return iv_nobegin(v) ? TS_NOBEGIN : TS_NOEND;
    }
    if (!ts_finite(ts)) return ts;
    if (v.months) {
        const int64_t days = fdiv(ts, USECS_PER_DAY);
        const int64_t t = ts - days * USECS_PER_DAY;
        int64_t y;
        int m, d;
        civil_of(days, y, m, d);
        const int64_t mm = int64_t(m - 1) + v.months;
        y += fdiv(mm, 12);
        m = int(fmod(mm, 12)) + 1;
        d = std::min(d, days_in_month(y, m));
        if (y < -4713 || y > 294277) return ts_range();
        ts = days_of(y, m, d) * USECS_PER_DAY + t;
    }
    const __int128 r = __int128(ts) + __int128(v.days) * USECS_PER_DAY + v.us;
    if (r < INT64_MIN || r > INT64_MAX || !ts_ok(int64_t(r))) return ts_range();
    return int64_t(r);
}

// G9: the infinite timestamps' difference (PostgreSQL 17's timestamp_mi,
// timestamp_age): infinite, or out of range for two of one sign.
static Expected<Interval> infinite_difference(int64_t a, int64_t b)
{
    if (a == TS_NOBEGIN) {
        if (b == TS_NOBEGIN) return iv_range();
        return IV_NOBEGIN;
    }
    if (a == TS_NOEND) {
        if (b == TS_NOEND) return iv_range();
        return IV_NOEND;
    }
    return b == TS_NOBEGIN ? IV_NOEND : IV_NOBEGIN;
}

// A finite result that is one of the infinite ones: out of range.
static Expected<Interval> finite_result(Interval r)
{
    if (!iv_finite(r)) return iv_range();
    return r;
}

Expected<Interval> timestamp_minus(int64_t a, int64_t b)
{
    if (!ts_finite(a) || !ts_finite(b)) return infinite_difference(a, b);
    const __int128 d = __int128(a) - b;
    const __int128 days = d / USECS_PER_DAY;
    if (days < INT32_MIN || days > INT32_MAX) return iv_range();
    return Interval{int64_t(d % USECS_PER_DAY), int32_t(days), 0};
}

Expected<Interval> interval_plus(Interval a, Interval b)
{
    // G9: PostgreSQL 17's interval_pl: infinity of either; of both signs, none.
    if (iv_nobegin(a)) {
        if (iv_noend(b)) return iv_range();
        return IV_NOBEGIN;
    }
    if (iv_noend(a)) {
        if (iv_nobegin(b)) return iv_range();
        return IV_NOEND;
    }
    if (!iv_finite(b)) return b;
    const int64_t m = int64_t(a.months) + b.months, d = int64_t(a.days) + b.days;
    const __int128 t = __int128(a.us) + b.us;
    if (m < INT32_MIN || m > INT32_MAX || d < INT32_MIN || d > INT32_MAX || t < INT64_MIN || t > INT64_MAX) return iv_range();
    return finite_result(Interval{int64_t(t), int32_t(d), int32_t(m)});
}

Expected<Interval> interval_neg(Interval a)
{
    if (iv_nobegin(a)) return IV_NOEND;
    if (iv_noend(a)) return IV_NOBEGIN;
    if (a.months == INT32_MIN || a.days == INT32_MIN || a.us == INT64_MIN) return iv_range();
    return Interval{-a.us, -a.days, -a.months};
}

Expected<Interval> interval_mul(Interval a, double f)
{
    if (std::isnan(f)) return iv_range();
    // G9: PostgreSQL 17's interval_mul: an infinite interval by a sign, a
    // finite one by an infinite factor infinite (by its sign); zero: none.
    if (!iv_finite(a)) {
        if (f == 0) return iv_range();
        return f < 0 ? interval_neg(a) : Expected<Interval>(a);
    }
    if (std::isinf(f)) {
        const int sign = compare_intervals(a, Interval{}) ;
        if (sign == 0) return iv_range();
        return (f > 0) == (sign > 0) ? IV_NOEND : IV_NOBEGIN;
    }
    const double rm = double(a.months) * f, rd = double(a.days) * f;
    if (!fits32(rm) || !fits32(rd)) return iv_range();
    Interval r;
    r.months = int32_t(rm);
    r.days = int32_t(rd);
    double month_remainder_days = tsround((double(a.months) * f - r.months) * 30);
    double sec_remainder = tsround((double(a.days) * f - r.days + month_remainder_days - double(int(month_remainder_days))) * 86400);
    if (std::fabs(sec_remainder) >= 86400) {
        r.days += int32_t(sec_remainder / 86400);
        sec_remainder -= double(int(sec_remainder / 86400)) * 86400;
    }
    r.days += int32_t(month_remainder_days);
    const double t = std::rint(double(a.us) * f + sec_remainder * double(USECS_PER_SEC));
    if (std::isnan(t) || t < -9.2233720368547758e18 || t >= 9.2233720368547758e18) return iv_range();
    r.us = int64_t(t);
    return r;
}

Expected<Interval> interval_div(Interval a, double f)
{
    if (f == 0) return err("22012", "division by zero");
    if (std::isnan(f)) return iv_range();
    // G9: PostgreSQL 17's interval_div.
    if (!iv_finite(a)) {
        if (std::isinf(f)) return iv_range();
        return f < 0 ? interval_neg(a) : Expected<Interval>(a);
    }
    if (std::isinf(f)) return Interval{};
    Interval r;
    const double rm = double(a.months) / f, rd = double(a.days) / f;
    if (!fits32(rm) || !fits32(rd)) return iv_range();
    r.months = int32_t(rm);
    r.days = int32_t(rd);
    double month_remainder_days = tsround((double(a.months) / f - r.months) * 30);
    double sec_remainder = tsround((double(a.days) / f - r.days + month_remainder_days - double(int(month_remainder_days))) * 86400);
    if (std::fabs(sec_remainder) >= 86400) {
        r.days += int32_t(sec_remainder / 86400);
        sec_remainder -= double(int(sec_remainder / 86400)) * 86400;
    }
    r.days += int32_t(month_remainder_days);
    const double t = std::rint(double(a.us) / f + sec_remainder * double(USECS_PER_SEC));
    if (std::isnan(t) || t < -9.2233720368547758e18 || t >= 9.2233720368547758e18) return iv_range();
    r.us = int64_t(t);
    return r;
}

int64_t time_plus(int64_t t, Interval v) noexcept
{
    int64_t r = (t + v.us % USECS_PER_DAY) % USECS_PER_DAY;
    if (r < 0) r += USECS_PER_DAY;
    return r;
}

Expected<Interval> age(int64_t a, int64_t b)
{
    if (!ts_finite(a) || !ts_finite(b)) return infinite_difference(a, b);
    struct Tm {
        int64_t y;
        int m, d;
        int64_t h, mi, s, f;
    };
    auto tm_of = [](int64_t ts) {
        Tm t{};
        const int64_t days = fdiv(ts, USECS_PER_DAY);
        int64_t us = ts - days * USECS_PER_DAY;
        civil_of(days, t.y, t.m, t.d);
        t.h = us / USECS_PER_HOUR;
        us -= t.h * USECS_PER_HOUR;
        t.mi = us / USECS_PER_MINUTE;
        us -= t.mi * USECS_PER_MINUTE;
        t.s = us / USECS_PER_SEC;
        t.f = us - t.s * USECS_PER_SEC;
        return t;
    };
    const Tm t1 = tm_of(a), t2 = tm_of(b);
    int64_t f = t1.f - t2.f, s = t1.s - t2.s, mi = t1.mi - t2.mi, h = t1.h - t2.h;
    int64_t d = int64_t(t1.d) - t2.d, m = int64_t(t1.m) - t2.m, y = t1.y - t2.y;
    const bool neg = a < b;
    if (neg) {
        f = -f; s = -s; mi = -mi; h = -h; d = -d; m = -m; y = -y;
    }
    while (f < 0) { f += USECS_PER_SEC; s--; }
    while (s < 0) { s += 60; mi--; }
    while (mi < 0) { mi += 60; h--; }
    while (h < 0) { h += 24; d--; }
    while (d < 0) {
        d += neg ? days_in_month(t1.y, t1.m) : days_in_month(t2.y, t2.m);
        m--;
    }
    while (m < 0) { m += 12; y--; }
    if (neg) {
        f = -f; s = -s; mi = -mi; h = -h; d = -d; m = -m; y = -y;
    }
    const int64_t months = y * 12 + m;
    if (months < INT32_MIN || months > INT32_MAX) return iv_range();
    return Interval{((h * 60 + mi) * 60 + s) * USECS_PER_SEC + f, int32_t(d), int32_t(months)};
}

// PostgreSQL's interval_justify_*: each step's int32 overflow is 22008
// (Q-R35: they wrapped silently).
namespace {

bool add32(int32_t& x, int64_t d) noexcept
{
    const int64_t r = int64_t(x) + d;
    if (r < INT32_MIN || r > INT32_MAX) return false;
    x = int32_t(r);
    return true;
}

}

Expected<Interval> justify_days(Interval v)
{
    if (!iv_finite(v)) return v;
    const int32_t wholemonth = v.days / 30;
    v.days -= wholemonth * 30;
    if (!add32(v.months, wholemonth)) return iv_range();
    if (v.months > 0 && v.days < 0) {
        v.days += 30;
        v.months--;
    }
    else if (v.months < 0 && v.days > 0) {
        v.days -= 30;
        v.months++;
    }
    return v;
}

Expected<Interval> justify_hours(Interval v)
{
    if (!iv_finite(v)) return v;
    const int64_t wholeday = v.us / USECS_PER_DAY;
    v.us -= wholeday * USECS_PER_DAY;
    if (!add32(v.days, wholeday)) return iv_range();
    if (v.days > 0 && v.us < 0) {
        v.us += USECS_PER_DAY;
        v.days--;
    }
    else if (v.days < 0 && v.us > 0) {
        v.us -= USECS_PER_DAY;
        v.days++;
    }
    return v;
}

Expected<Interval> justify_interval(Interval v)
{
    if (!iv_finite(v)) return v;
    // Pre-justify days when they and the time have the same sign: the days
    // part can then only grow by the time's whole days.
    if ((v.days > 0 && v.us > 0) || (v.days < 0 && v.us < 0)) {
        const int32_t wholemonth = v.days / 30;
        v.days -= wholemonth * 30;
        if (!add32(v.months, wholemonth)) return iv_range();
    }
    const int64_t wholeday = v.us / USECS_PER_DAY;
    v.us -= wholeday * USECS_PER_DAY;
    if (!add32(v.days, wholeday)) return iv_range();
    const int32_t wholemonth = v.days / 30;
    v.days -= wholemonth * 30;
    if (!add32(v.months, wholemonth)) return iv_range();
    if (v.months > 0 && (v.days < 0 || (v.days == 0 && v.us < 0))) {
        v.days += 30;
        v.months--;
    }
    else if (v.months < 0 && (v.days > 0 || (v.days == 0 && v.us > 0))) {
        v.days -= 30;
        v.months++;
    }
    if (v.days > 0 && v.us < 0) {
        v.us += USECS_PER_DAY;
        v.days--;
    }
    else if (v.days < 0 && v.us > 0) {
        v.us -= USECS_PER_DAY;
        v.days++;
    }
    return v;
}

// ---- extract and date_trunc

Expected<Numeric> extract_field(std::string_view field, char kind, int64_t x, Interval iv)
{
    const std::string u = unit_of(field);
    if (u.empty()) return not_recognized(field, kind);
    if (kind == 'i') {
        const int64_t h = iv.us / USECS_PER_HOUR;
        const int64_t rest = iv.us - h * USECS_PER_HOUR;
        const int64_t mi = rest / USECS_PER_MINUTE;
        const int64_t secus = rest - mi * USECS_PER_MINUTE;   // seconds and their fraction, in us
        const int64_t year = iv.months / 12;
        if (u == "microseconds") return num(secus);
        if (u == "milliseconds") return num(secus, 3);
        if (u == "second") return num(secus, 6);
        if (u == "minute") return num(mi);
        if (u == "hour") return num(h);
        if (u == "day") return num(iv.days);
        if (u == "month") return num(iv.months % 12);
        // A negative interval's quarter is negative (PostgreSQL's; Q-R13).
        if (u == "quarter") return num(iv.months >= 0 ? (iv.months % 12) / 3 + 1 : -((-(iv.months % 12)) / 3 + 1));
        if (u == "year") return num(year);
        if (u == "decade") return num(year / 10);
        if (u == "century") return num(year / 100);
        if (u == "millennium") return num(year / 1000);
        if (u == "epoch") {
            const __int128 secs = __int128(31557600) * (iv.months / 12) + __int128(30 * 86400) * (iv.months % 12)
                                  + __int128(86400) * iv.days;
            Numeric n;
            n.coef = secs * USECS_PER_SEC + iv.us;
            n.scale = 6;
            return n;
        }
        return not_supported(field, kind);
    }
    if (kind == 't') {
        const int64_t secus = x % USECS_PER_MINUTE;
        if (u == "microseconds") return num(secus);
        if (u == "milliseconds") return num(secus, 3);
        if (u == "second") return num(secus, 6);
        if (u == "minute") return num(x / USECS_PER_MINUTE % 60);
        if (u == "hour") return num(x / USECS_PER_HOUR);
        if (u == "epoch") return num(x, 6);
        return not_supported(field, kind);
    }
    const int64_t days = kind == 'd' ? x : fdiv(x, USECS_PER_DAY);
    const int64_t t = kind == 'd' ? 0 : x - days * USECS_PER_DAY;
    int64_t y;
    int m, d;
    civil_of(days, y, m, d);
    if (kind == 'd') {
        if (u == "microseconds" || u == "milliseconds" || u == "second" || u == "minute" || u == "hour"
            || u == "timezone" || u == "timezone_hour" || u == "timezone_minute") {
            return not_supported(field, kind);
        }
    }
    if (u == "microseconds") return num(t % USECS_PER_MINUTE);
    if (u == "milliseconds") return num(t % USECS_PER_MINUTE, 3);
    if (u == "second") return num(t % USECS_PER_MINUTE, 6);
    if (u == "minute") return num(t / USECS_PER_MINUTE % 60);
    if (u == "hour") return num(t / USECS_PER_HOUR);
    if (u == "day") return num(d);
    if (u == "month") return num(m);
    if (u == "quarter") return num((m - 1) / 3 + 1);
    if (u == "year") return num(year_field(y));
    if (u == "decade") return num(decade_of(y));
    if (u == "century") return num(century_of(y));
    if (u == "millennium") return num(millennium_of(y));
    if (u == "dow") return num(iso_dow(days) % 7);
    if (u == "isodow") return num(iso_dow(days));
    if (u == "doy") return num(days - days_of(y, 1, 1) + 1);
    if (u == "week" || u == "isoyear") {
        int64_t iy, w;
        iso_week(days, iy, w);
        return num(u == "week" ? w : year_field(iy));
    }
    if (u == "epoch") {
        if (kind == 'd') return num((days - UNIX_EPOCH_DAYS) * 86400);
        return num(x - UNIX_EPOCH_DAYS * USECS_PER_DAY, 6);
    }
    if (u == "julian") {
        if (kind == 'd') return num(days + 2451545);
        return not_supported(field, kind);
    }
    if (u == "timezone" || u == "timezone_hour" || u == "timezone_minute") {
        if (kind == 'z') return num(0);
        return not_supported(field, kind);
    }
    return not_supported(field, kind);
}

Expected<int> infinite_part(std::string_view field, char kind, bool negative)
{
    // The unit's checks of a finite value's (an unknown unit, one not of the type).
    LOGOS_TRY(auto checked, extract_field(field, kind, 0, Interval{}));
    (void)checked;
    const std::string u = unit_of(field);
    if (kind == 'i') {
        // G9: PostgreSQL 17's NonFiniteIntervalPart: the units that grow with
        // the interval infinite, the oscillating ones NULL.
        for (std::string_view w: {"epoch", "hour", "day", "year", "decade", "century", "millennium"}) {
            if (u == w) return negative ? -1 : 1;
        }
        return 0;
    }
    for (std::string_view w: {"epoch", "julian", "year", "decade", "century", "millennium", "isoyear"}) {
        if (u == w) return negative ? -1 : 1;
    }
    return 0;
}

Expected<int64_t> trunc_timestamp(std::string_view field, char kind, int64_t ts)
{
    if (!ts_finite(ts)) return ts;   // before the unit's check, as PostgreSQL's
    const std::string u = unit_of(field);
    if (u.empty()) return not_recognized(field, kind);
    int64_t days = fdiv(ts, USECS_PER_DAY);
    int64_t t = ts - days * USECS_PER_DAY;
    int64_t y;
    int m, d;
    civil_of(days, y, m, d);
    auto at = [&](int64_t yy, int mm, int dd) { return days_of(yy, mm, dd) * USECS_PER_DAY; };
    if (u == "millennium") return at(y > 0 ? ((y + 999) / 1000) * 1000 - 999 : -((999 - (y - 1)) / 1000) * 1000 + 1, 1, 1);
    if (u == "century") return at(y > 0 ? ((y + 99) / 100) * 100 - 99 : -((99 - (y - 1)) / 100) * 100 + 1, 1, 1);
    if (u == "decade") return at(y > 0 ? (y / 10) * 10 : -((8 - (y - 1)) / 10) * 10, 1, 1);
    if (u == "year") return at(y, 1, 1);
    if (u == "quarter") return at(y, 3 * ((m - 1) / 3) + 1, 1);
    if (u == "month") return at(y, m, 1);
    if (u == "week") return (days - (iso_dow(days) - 1)) * USECS_PER_DAY;
    if (u == "day") return days * USECS_PER_DAY;
    if (u == "hour") return days * USECS_PER_DAY + t / USECS_PER_HOUR * USECS_PER_HOUR;
    if (u == "minute") return days * USECS_PER_DAY + t / USECS_PER_MINUTE * USECS_PER_MINUTE;
    if (u == "second") return days * USECS_PER_DAY + t / USECS_PER_SEC * USECS_PER_SEC;
    if (u == "milliseconds") return days * USECS_PER_DAY + t / 1000 * 1000;
    if (u == "microseconds") return ts;
    return not_supported(field, kind);
}

Expected<Interval> trunc_interval(std::string_view field, Interval v)
{
    const std::string u = unit_of(field);
    if (u.empty()) return not_recognized(field, 'i');
    if (!iv_finite(v)) return v;   // G9
    Interval r{};
    if (u == "millennium") r.months = v.months / 12000 * 12000;
    else if (u == "century") r.months = v.months / 1200 * 1200;
    else if (u == "decade") r.months = v.months / 120 * 120;
    else if (u == "year") r.months = v.months / 12 * 12;
    else if (u == "quarter") r.months = v.months / 12 * 12 + (v.months % 12) / 3 * 3;
    else if (u == "month") r.months = v.months;
    else if (u == "day") r = Interval{0, v.days, v.months};
    else if (u == "hour") r = Interval{v.us / USECS_PER_HOUR * USECS_PER_HOUR, v.days, v.months};
    else if (u == "minute") r = Interval{v.us / USECS_PER_MINUTE * USECS_PER_MINUTE, v.days, v.months};
    else if (u == "second") r = Interval{v.us / USECS_PER_SEC * USECS_PER_SEC, v.days, v.months};
    else if (u == "milliseconds") r = Interval{v.us / 1000 * 1000, v.days, v.months};
    else if (u == "microseconds") r = v;
    else return not_supported(field, 'i');
    return r;
}

// ---- encode and decode

Expected<std::string> encode_bytes(std::string_view bytes, std::string_view format)
{
    const std::string f = lower_trim(format);
    if (f == "hex") return format_bytea(bytes).substr(2);
    if (f == "base64") {
        std::string r;
        size_t line = 0;
        for (size_t i = 0; i < bytes.size(); i += 3) {
            const uint32_t a = uint8_t(bytes[i]);
            const uint32_t b = i + 1 < bytes.size() ? uint8_t(bytes[i + 1]) : 0;
            const uint32_t c = i + 2 < bytes.size() ? uint8_t(bytes[i + 2]) : 0;
            const uint32_t w = a << 16 | b << 8 | c;
            if (line >= 76) {
                r.push_back('\n');
                line = 0;
            }
            r.push_back(B64[w >> 18 & 63]);
            r.push_back(B64[w >> 12 & 63]);
            r.push_back(i + 1 < bytes.size() ? B64[w >> 6 & 63] : '=');
            r.push_back(i + 2 < bytes.size() ? B64[w & 63] : '=');
            line += 4;
        }
        return r;
    }
    if (f == "escape") {
        std::string r;
        for (unsigned char c: bytes) {
            if (c == 0 || c >= 0x80) r += std::format("\\{:03o}", c);
            else if (c == '\\') r += "\\\\";
            else r.push_back(char(c));
        }
        return r;
    }
    return err("22023", std::format("unrecognized encoding: \"{}\"", format));
}

Expected<std::string> decode_bytes(std::string_view text, std::string_view format)
{
    const std::string f = lower_trim(format);
    if (f == "hex") return hex_decode(text);
    if (f == "base64") {
        std::string r;
        uint32_t acc = 0;
        int bits = 0, pad = 0;
        for (size_t at = 0; at < text.size(); at++) {
            const char ch = text[at];
            if (ch == ' ' || ch == '\n' || ch == '\t' || ch == '\r') continue;
            if (ch == '=') {
                pad++;
                continue;
            }
            const char* p = std::strchr(B64, ch);
            if (!p || !ch || pad) {
                return err("22023", std::format("invalid symbol \"{}\" found while decoding base64 sequence", utf8_char_at(text, at)));
            }
            acc = acc << 6 | uint32_t(p - B64);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                r.push_back(char(acc >> bits & 0xFF));
            }
        }
        if ((bits == 6) || (pad && bits == 0 && pad > 2)) {
            return err("22023", "invalid base64 end sequence");
        }
        return r;
    }
    if (f == "escape") return escape_decode(text, false);
    return err("22023", std::format("unrecognized encoding: \"{}\"", format));
}

}
