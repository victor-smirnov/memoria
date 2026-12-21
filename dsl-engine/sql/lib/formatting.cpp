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

// PostgreSQL's datetime templates (formatting.hpp): formatting.c's parse_format,
// DCH_to_char, DCH_from_char, do_to_timestamp and parse_datetime, function by
// function, their errors PostgreSQL's. The locale is C's.

#include "formatting.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/timezone.hpp>

#include "engine.hpp"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <format>

// LOGOS_TRY in one statement (switch cases, unbraced ifs).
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

namespace memoria::sql {

namespace dch {

enum class Mode: uint8_t { none, gregorian, isoweek };

// PostgreSQL's DCH_poz: the actions (lower-case keywords share most of them).
enum class Id: uint8_t {
    A_D, A_M, AD, AM, B_C, BC, CC, DAY, DDD, DD, DY, Day, Dy, D,
    FF1, FF2, FF3, FF4, FF5, FF6,
    FX, HH24, HH12, HH, IDDD, ID, IW, IYYY, IYY, IY, I, J, MI, MM, MONTH, MON, MS, Month, Mon,
    OF, P_M, PM, Q, RM, SSSS, SS, TZH, TZM, TZ, US, WW, W, Y_YYY, YYYY, YYY, YY, Y,
    a_d, a_m, ad, am, b_c, bc, day, dy, month, mon, p_m, pm, rm, tz,
};

struct KeyWord {
    std::string_view name;
    Id id;
    bool is_digit;
    Mode mode;
};

}

namespace {

using dch::Id;
using dch::KeyWord;
using dch::Mode;
using dch::Node;
using NT = dch::Node::Type;

constexpr uint8_t SUFFIX_FM = 0x01, SUFFIX_TH = 0x02, SUFFIX_th = 0x04, SUFFIX_SP = 0x08, SUFFIX_TM = 0x10;

bool is_th(uint8_t s) noexcept { return s & (SUFFIX_TH | SUFFIX_th); }
bool is_fm(uint8_t s) noexcept { return s & SUFFIX_FM; }
bool is_tm(uint8_t s) noexcept { return s & SUFFIX_TM; }

struct Suffix {
    std::string_view name;
    uint8_t id;
    bool prefix;
};

constexpr Suffix Suffixes[] = {
    {"FM", SUFFIX_FM, true}, {"fm", SUFFIX_FM, true}, {"TM", SUFFIX_TM, true}, {"tm", SUFFIX_TM, true},
    {"TH", SUFFIX_TH, false}, {"th", SUFFIX_th, false}, {"SP", SUFFIX_SP, false},
};

constexpr Mode N = Mode::none, G = Mode::gregorian, W = Mode::isoweek;

// PostgreSQL's DCH_keywords, in its order (a longer keyword before its prefix).
constexpr KeyWord Keywords[] = {
    {"A.D.", Id::A_D, false, N}, {"A.M.", Id::A_M, false, N}, {"AD", Id::AD, false, N}, {"AM", Id::AM, false, N},
    {"B.C.", Id::B_C, false, N}, {"BC", Id::BC, false, N},
    {"CC", Id::CC, true, N},
    {"DAY", Id::DAY, false, N}, {"DDD", Id::DDD, true, G}, {"DD", Id::DD, true, G}, {"DY", Id::DY, false, N},
    {"Day", Id::Day, false, N}, {"Dy", Id::Dy, false, N}, {"D", Id::D, true, G},
    {"FF1", Id::FF1, true, N}, {"FF2", Id::FF2, true, N}, {"FF3", Id::FF3, true, N}, {"FF4", Id::FF4, true, N},
    {"FF5", Id::FF5, true, N}, {"FF6", Id::FF6, true, N}, {"FX", Id::FX, false, N},
    {"HH24", Id::HH24, true, N}, {"HH12", Id::HH12, true, N}, {"HH", Id::HH, true, N},
    {"IDDD", Id::IDDD, true, W}, {"ID", Id::ID, true, W}, {"IW", Id::IW, true, W}, {"IYYY", Id::IYYY, true, W},
    {"IYY", Id::IYY, true, W}, {"IY", Id::IY, true, W}, {"I", Id::I, true, W},
    {"J", Id::J, true, N},
    {"MI", Id::MI, true, N}, {"MM", Id::MM, true, G}, {"MONTH", Id::MONTH, false, G}, {"MON", Id::MON, false, G},
    {"MS", Id::MS, true, N}, {"Month", Id::Month, false, G}, {"Mon", Id::Mon, false, G},
    {"OF", Id::OF, false, N},
    {"P.M.", Id::P_M, false, N}, {"PM", Id::PM, false, N},
    {"Q", Id::Q, true, N},
    {"RM", Id::RM, false, G},
    {"SSSSS", Id::SSSS, true, N}, {"SSSS", Id::SSSS, true, N}, {"SS", Id::SS, true, N},
    {"TZH", Id::TZH, false, N}, {"TZM", Id::TZM, true, N}, {"TZ", Id::TZ, false, N},
    {"US", Id::US, true, N},
    {"WW", Id::WW, true, G}, {"W", Id::W, true, G},
    {"Y,YYY", Id::Y_YYY, true, G}, {"YYYY", Id::YYYY, true, G}, {"YYY", Id::YYY, true, G}, {"YY", Id::YY, true, G},
    {"Y", Id::Y, true, G},
    {"a.d.", Id::a_d, false, N}, {"a.m.", Id::a_m, false, N}, {"ad", Id::ad, false, N}, {"am", Id::am, false, N},
    {"b.c.", Id::b_c, false, N}, {"bc", Id::bc, false, N},
    {"cc", Id::CC, true, N},
    {"day", Id::day, false, N}, {"ddd", Id::DDD, true, G}, {"dd", Id::DD, true, G}, {"dy", Id::dy, false, N},
    {"d", Id::D, true, G},
    {"ff1", Id::FF1, true, N}, {"ff2", Id::FF2, true, N}, {"ff3", Id::FF3, true, N}, {"ff4", Id::FF4, true, N},
    {"ff5", Id::FF5, true, N}, {"ff6", Id::FF6, true, N}, {"fx", Id::FX, false, N},
    {"hh24", Id::HH24, true, N}, {"hh12", Id::HH12, true, N}, {"hh", Id::HH, true, N},
    {"iddd", Id::IDDD, true, W}, {"id", Id::ID, true, W}, {"iw", Id::IW, true, W}, {"iyyy", Id::IYYY, true, W},
    {"iyy", Id::IYY, true, W}, {"iy", Id::IY, true, W}, {"i", Id::I, true, W},
    {"j", Id::J, true, N},
    {"mi", Id::MI, true, N}, {"mm", Id::MM, true, G}, {"month", Id::month, false, G}, {"mon", Id::mon, false, G},
    {"ms", Id::MS, true, N},
    {"of", Id::OF, false, N},
    {"p.m.", Id::p_m, false, N}, {"pm", Id::pm, false, N},
    {"q", Id::Q, true, N},
    {"rm", Id::rm, false, G},
    {"sssss", Id::SSSS, true, N}, {"ssss", Id::SSSS, true, N}, {"ss", Id::SS, true, N},
    {"tzh", Id::TZH, false, N}, {"tzm", Id::TZM, true, N}, {"tz", Id::tz, false, N},
    {"us", Id::US, true, N},
    {"ww", Id::WW, true, G}, {"w", Id::W, true, G},
    {"y,yyy", Id::Y_YYY, true, G}, {"yyyy", Id::YYYY, true, G}, {"yyy", Id::YYY, true, G}, {"yy", Id::YY, true, G},
    {"y", Id::Y, true, G},
};

constexpr const char* months_full[] = {"January", "February", "March", "April", "May", "June", "July",
                                       "August", "September", "October", "November", "December", nullptr};
constexpr const char* months_short[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec", nullptr};
constexpr const char* days_full[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", nullptr};
constexpr const char* days_short[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", nullptr};
constexpr const char* adbc_strings[] = {"ad", "bc", "AD", "BC", nullptr};
constexpr const char* adbc_strings_long[] = {"a.d.", "b.c.", "A.D.", "B.C.", nullptr};
constexpr const char* ampm_strings[] = {"am", "pm", "AM", "PM", nullptr};
constexpr const char* ampm_strings_long[] = {"a.m.", "p.m.", "A.M.", "P.M.", nullptr};
constexpr const char* rm_months_upper[] = {"XII", "XI", "X", "IX", "VIII", "VII", "VI", "V", "IV", "III", "II", "I", nullptr};
constexpr const char* rm_months_lower[] = {"xii", "xi", "x", "ix", "viii", "vii", "vi", "v", "iv", "iii", "ii", "i", nullptr};

constexpr int64_t POSTGRES_EPOCH_JDATE = 2451545;
constexpr int MAX_TZDISP_HOUR = 15;

Unexpected bad(std::string message)
{
    return sql_error("22007", std::move(message));
}

Unexpected bad(std::string message, std::string_view detail, std::string_view hint = {})
{
    return sql_error_detail_hint("22007", std::move(message), detail, hint);
}

Unexpected field_overflow(std::string_view text)
{
    return sql_error("22008", std::format("date/time field value out of range: \"{}\"", text));
}

size_t mblen(const char* s) noexcept
{
    const auto c = static_cast<unsigned char>(*s);
    size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
    for (size_t i = 1; i < n; i++) {
        if (!s[i]) return i;
    }
    return n;
}

bool is_space(char c) noexcept
{
    return std::isspace(static_cast<unsigned char>(c));
}

// ASCII printable, not a letter or a digit.
bool is_separator_char(const char* s) noexcept
{
    const char c = *s;
    return c > 0x20 && c < 0x7F && !(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9');
}

const KeyWord* keyword_at(const char* s) noexcept
{
    const char c = *s;
    if (c <= ' ' || c >= '~') return nullptr;
    for (const auto& k: Keywords) {
        if (k.name[0] != c) continue;
        if (std::strncmp(s, k.name.data(), k.name.size()) == 0) return &k;
    }
    return nullptr;
}

const Suffix* suffix_at(const char* s, bool prefix) noexcept
{
    for (const auto& x: Suffixes) {
        if (x.prefix != prefix) continue;
        if (std::strncmp(s, x.name.data(), x.name.size()) == 0) return &x;
    }
    return nullptr;
}

std::string key_name(const Node& n)
{
    return std::string(n.key->name);
}

// ---- the calendar, PostgreSQL's names (julian days)

int64_t date2j(int64_t y, int m, int d) noexcept
{
    return days_of(y, m, d) + POSTGRES_EPOCH_JDATE;
}

void j2date(int64_t j, int& y, int& m, int& d) noexcept
{
    int64_t yy;
    civil_of(j - POSTGRES_EPOCH_JDATE, yy, m, d);
    y = int(yy);
}

int j2day(int64_t j) noexcept
{
    j += 1;
    j %= 7;
    if (j < 0) j += 7;
    return int(j);
}

bool isleap(int64_t y) noexcept
{
    return (y % 4 == 0) && ((y % 100 != 0) || (y % 400 == 0));
}

int64_t isoweek2j(int year, int week) noexcept
{
    const int64_t day4 = date2j(year, 1, 4);
    const int day0 = j2day(day4 - 1);
    return (int64_t(week) - 1) * 7 + (day4 - day0);
}

void isoweek2date(int woy, int& year, int& mon, int& mday) noexcept
{
    j2date(isoweek2j(year, woy), year, mon, mday);
}

void isoweekdate2date(int isoweek, int wday, int& year, int& mon, int& mday) noexcept
{
    int64_t jday = isoweek2j(year, isoweek);
    if (wday > 1) jday += wday - 2;
    else jday += 6;
    j2date(jday, year, mon, mday);
}

int date2isoweek(int year, int mon, int mday) noexcept
{
    const int64_t dayn = date2j(year, mon, mday);
    int64_t day4 = date2j(year, 1, 4);
    int day0 = j2day(day4 - 1);
    if (dayn < day4 - day0) {
        day4 = date2j(year - 1, 1, 4);
        day0 = j2day(day4 - 1);
    }
    int week = int((dayn - (day4 - day0)) / 7 + 1);
    if (week >= 52) {
        day4 = date2j(year + 1, 1, 4);
        day0 = j2day(day4 - 1);
        if (dayn >= day4 - day0) week = int((dayn - (day4 - day0)) / 7 + 1);
    }
    return week;
}

int date2isoyear(int year, int mon, int mday) noexcept
{
    const int64_t dayn = date2j(year, mon, mday);
    int64_t day4 = date2j(year, 1, 4);
    int day0 = j2day(day4 - 1);
    if (dayn < day4 - day0) {
        day4 = date2j(year - 1, 1, 4);
        day0 = j2day(day4 - 1);
        year--;
    }
    const int64_t week = (dayn - (day4 - day0)) / 7 + 1;
    if (week >= 52) {
        day4 = date2j(year + 1, 1, 4);
        day0 = j2day(day4 - 1);
        if (dayn >= day4 - day0) year++;
    }
    return year;
}

int date2isoyearday(int year, int mon, int mday) noexcept
{
    return int(date2j(year, mon, mday) - isoweek2j(date2isoyear(year, mon, mday), 1) + 1);
}

// IS_VALID_JULIAN
bool valid_julian(int64_t y, int m) noexcept
{
    return (y > -4713 || (y == -4713 && m >= 11)) && (y < 5874898 || (y == 5874898 && m < 6));
}

// ---- to_char

struct TmToChar {
    int sec{}, min{};
    int64_t hour{};
    int mday{1}, mon{1};
    int year{};
    int wday{}, yday{};
    int64_t gmtoff{};   // east
    int64_t fsec{};
    std::optional<std::string> tzn;
};

// sprintf's "%0*d": zero padding after the sign.
std::string pad(int64_t v, int width)
{
    const unsigned __int128 a = v < 0 ? -(__int128)v : (__int128)v;
    std::string digits = std::to_string(uint64_t(a));
    const std::string sign = v < 0 ? "-" : "";
    const int body = width - int(sign.size());
    if (body > int(digits.size())) digits.insert(0, size_t(body - int(digits.size())), '0');
    return sign + digits;
}

// sprintf's "%*s" of -9 (left, nine wide) or of 0.
std::string left(std::string_view s, int width)
{
    std::string r(s);
    if (int(r.size()) < width) r.append(size_t(width - int(r.size())), ' ');
    return r;
}

std::string upper(std::string_view s)
{
    std::string r(s);
    for (auto& c: r) c = char(std::toupper(static_cast<unsigned char>(c)));
    return r;
}

std::string lower(std::string_view s)
{
    std::string r(s);
    for (auto& c: r) c = char(std::tolower(static_cast<unsigned char>(c)));
    return r;
}

Expected<std::string> numth(std::string num, uint8_t suffix)
{
    if (num.empty() || !std::isdigit(static_cast<unsigned char>(num.back()))) {
        return sql_error("22P02", std::format("\"{}\" is not a number", num));
    }
    char last = num.back();
    if (num.size() > 1 && num[num.size() - 2] == '1') last = 0;
    const bool up = suffix & SUFFIX_TH;
    switch (last) {
        case '1': return num + (up ? "ST" : "st");
        case '2': return num + (up ? "ND" : "nd");
        case '3': return num + (up ? "RD" : "rd");
        default: return num + (up ? "TH" : "th");
    }
}

int adjust_year(int year, bool is_interval) noexcept
{
    return is_interval ? year : (year <= 0 ? -(year - 1) : year);
}

Expected<std::string> to_char(const std::vector<Node>& nodes, bool is_interval, const TmToChar& in)
{
    std::string out;
    auto invalid_for_interval = [&]() -> Expected<void> {
        if (is_interval) {
            return bad("invalid format specification for an interval value", {}, "Intervals are not tied to specific calendar dates.");
        }
        return {};
    };
    for (const auto& n: nodes) {
        if (n.type == NT::end) break;
        if (n.type != NT::action) {
            out += n.character;
            continue;
        }
        const uint8_t sfx = n.suffix;
        const bool fm = is_fm(sfx);
        auto num = [&](std::string s) -> Expected<void> {
            if (is_th(sfx)) {
                LOGOS_TRY(s, numth(std::move(s), sfx));
            }
            out += s;
            return {};
        };
        const bool pm = in.hour % 24 >= 12;
        switch (n.key->id) {
            case Id::A_M: case Id::P_M: out += pm ? "P.M." : "A.M."; break;
            case Id::AM: case Id::PM: out += pm ? "PM" : "AM"; break;
            case Id::a_m: case Id::p_m: out += pm ? "p.m." : "a.m."; break;
            case Id::am: case Id::pm: out += pm ? "pm" : "am"; break;
            case Id::HH: case Id::HH12:
                TRYV(num(pad(in.hour % 12 == 0 ? 12 : in.hour % 12, fm ? 0 : in.hour >= 0 ? 2 : 3)));
                break;
            case Id::HH24: TRYV(num(pad(in.hour, fm ? 0 : in.hour >= 0 ? 2 : 3))); break;
            case Id::MI: TRYV(num(pad(in.min, fm ? 0 : in.min >= 0 ? 2 : 3))); break;
            case Id::SS: TRYV(num(pad(in.sec, fm ? 0 : in.sec >= 0 ? 2 : 3))); break;
            case Id::FF1: TRYV(num(pad(in.fsec / 100000, 1))); break;
            case Id::FF2: TRYV(num(pad(in.fsec / 10000, 2))); break;
            case Id::FF3: case Id::MS: TRYV(num(pad(in.fsec / 1000, 3))); break;
            case Id::FF4: TRYV(num(pad(in.fsec / 100, 4))); break;
            case Id::FF5: TRYV(num(pad(in.fsec / 10, 5))); break;
            case Id::FF6: case Id::US: TRYV(num(pad(in.fsec, 6))); break;
            case Id::SSSS: TRYV(num(std::to_string(in.hour * 3600 + in.min * 60 + in.sec))); break;
            case Id::tz:
                TRYV(invalid_for_interval());
                if (in.tzn) out += lower(*in.tzn);
                break;
            case Id::TZ:
                TRYV(invalid_for_interval());
                if (in.tzn) out += *in.tzn;
                break;
            case Id::TZH:
                TRYV(invalid_for_interval());
                out += std::format("{}{:02}", in.gmtoff >= 0 ? '+' : '-', std::abs(in.gmtoff) / 3600);
                break;
            case Id::TZM:
                TRYV(invalid_for_interval());
                out += std::format("{:02}", (std::abs(in.gmtoff) % 3600) / 60);
                break;
            case Id::OF: {
                TRYV(invalid_for_interval());
                out += in.gmtoff >= 0 ? '+' : '-';
                out += pad(std::abs(in.gmtoff) / 3600, fm ? 0 : 2);
                if (std::abs(in.gmtoff) % 3600 != 0) out += std::format(":{:02}", (std::abs(in.gmtoff) % 3600) / 60);
                break;
            }
            case Id::A_D: case Id::B_C:
                TRYV(invalid_for_interval());
                out += in.year <= 0 ? "B.C." : "A.D.";
                break;
            case Id::AD: case Id::BC:
                TRYV(invalid_for_interval());
                out += in.year <= 0 ? "BC" : "AD";
                break;
            case Id::a_d: case Id::b_c:
                TRYV(invalid_for_interval());
                out += in.year <= 0 ? "b.c." : "a.d.";
                break;
            case Id::ad: case Id::bc:
                TRYV(invalid_for_interval());
                out += in.year <= 0 ? "bc" : "ad";
                break;
            case Id::MONTH: case Id::Month: case Id::month: {
                TRYV(invalid_for_interval());
                if (!in.mon) break;
                const char* name = months_full[in.mon - 1];
                const std::string s = n.key->id == Id::MONTH ? upper(name) : n.key->id == Id::month ? lower(name) : std::string(name);
                out += is_tm(sfx) ? s : left(s, fm ? 0 : 9);
                break;
            }
            case Id::MON: case Id::Mon: case Id::mon: {
                TRYV(invalid_for_interval());
                if (!in.mon) break;
                const char* name = months_short[in.mon - 1];
                out += n.key->id == Id::MON ? upper(name) : n.key->id == Id::mon ? lower(name) : std::string(name);
                break;
            }
            case Id::MM: TRYV(num(pad(in.mon, fm ? 0 : in.mon >= 0 ? 2 : 3))); break;
            case Id::DAY: case Id::Day: case Id::day: {
                TRYV(invalid_for_interval());
                const char* name = days_full[in.wday];
                const std::string s = n.key->id == Id::DAY ? upper(name) : n.key->id == Id::day ? lower(name) : std::string(name);
                out += is_tm(sfx) ? s : left(s, fm ? 0 : 9);
                break;
            }
            case Id::DY: case Id::Dy: case Id::dy: {
                TRYV(invalid_for_interval());
                const char* name = days_short[in.wday];
                out += n.key->id == Id::DY ? upper(name) : n.key->id == Id::dy ? lower(name) : std::string(name);
                break;
            }
            case Id::DDD: case Id::IDDD:
                TRYV(num(pad(n.key->id == Id::DDD ? in.yday : date2isoyearday(in.year, in.mon, in.mday), fm ? 0 : 3)));
                break;
            case Id::DD: TRYV(num(pad(in.mday, fm ? 0 : 2))); break;
            case Id::D:
                TRYV(invalid_for_interval());
                TRYV(num(std::to_string(in.wday + 1)));
                break;
            case Id::ID:
                TRYV(invalid_for_interval());
                TRYV(num(std::to_string(in.wday == 0 ? 7 : in.wday)));
                break;
            case Id::WW: TRYV(num(pad((in.yday - 1) / 7 + 1, fm ? 0 : 2))); break;
            case Id::IW: TRYV(num(pad(date2isoweek(in.year, in.mon, in.mday), fm ? 0 : 2))); break;
            case Id::Q:
                if (!in.mon) break;
                TRYV(num(std::to_string((in.mon - 1) / 3 + 1)));
                break;
            case Id::CC: {
                int i;
                if (is_interval) i = in.year / 100;
                else if (in.year > 0) i = (in.year - 1) / 100 + 1;
                else i = in.year / 100 - 1;
                if (i <= 99 && i >= -99) TRYV(num(pad(i, fm ? 0 : i >= 0 ? 2 : 3)));
                else TRYV(num(std::to_string(i)));
                break;
            }
            case Id::Y_YYY: {
                const int y = adjust_year(in.year, is_interval);
                const int i = y / 1000;
                TRYV(num(std::format("{},{}", i, pad(y - i * 1000, 3))));
                break;
            }
            case Id::YYYY: case Id::IYYY: {
                const int y = adjust_year(n.key->id == Id::YYYY ? in.year : date2isoyear(in.year, in.mon, in.mday), is_interval);
                TRYV(num(pad(y, fm ? 0 : adjust_year(in.year, is_interval) >= 0 ? 4 : 5)));
                break;
            }
            case Id::YYY: case Id::IYY: {
                const int y = adjust_year(n.key->id == Id::YYY ? in.year : date2isoyear(in.year, in.mon, in.mday), is_interval);
                TRYV(num(pad(y % 1000, fm ? 0 : adjust_year(in.year, is_interval) >= 0 ? 3 : 4)));
                break;
            }
            case Id::YY: case Id::IY: {
                const int y = adjust_year(n.key->id == Id::YY ? in.year : date2isoyear(in.year, in.mon, in.mday), is_interval);
                TRYV(num(pad(y % 100, fm ? 0 : adjust_year(in.year, is_interval) >= 0 ? 2 : 3)));
                break;
            }
            case Id::Y: case Id::I: {
                const int y = adjust_year(n.key->id == Id::Y ? in.year : date2isoyear(in.year, in.mon, in.mday), is_interval);
                TRYV(num(pad(y % 10, 1)));
                break;
            }
            case Id::RM: case Id::rm: {
                if (!in.mon && !in.year) break;
                const char* const* months = n.key->id == Id::RM ? rm_months_upper : rm_months_lower;
                int mon;
                if (in.mon == 0) mon = in.year >= 0 ? 0 : 11;
                else if (in.mon < 0) mon = -1 * (in.mon + 1);
                else mon = 12 - in.mon;
                out += left(months[mon], fm ? 0 : 4);
                break;
            }
            case Id::W: TRYV(num(std::to_string((in.mday - 1) / 7 + 1))); break;
            case Id::J: TRYV(num(std::to_string(date2j(in.year, in.mon, in.mday)))); break;
            case Id::FX: break;
        }
    }
    return out;
}

// ---- from_char

struct TmFromChar {
    Mode mode{Mode::none};
    int hh{}, pm{}, mi{}, ss{}, ssss{}, d{}, dd{}, ddd{}, mm{}, ms{}, year{}, bc{}, ww{}, w{}, cc{}, j{}, us{}, yysz{};
    bool clock_12_hour{};
    int tzsign{}, tzh{}, tzm{}, ff{};
    bool has_tz{};
    std::string abbrev;   // the TZ field's
};

// The next item is not a digit's (is_next_separator).
bool next_is_separator(const Node* n) noexcept
{
    if (n->type == NT::end) return false;
    if (n->type == NT::action && is_th(n->suffix)) return true;
    n++;
    if (n->type == NT::end) return true;
    if (n->type == NT::action) return !n->key->is_digit;
    if (n->character.size() == 1 && std::isdigit(static_cast<unsigned char>(n->character[0]))) return false;
    return true;
}

int adjust_partial_year_to_2020(int year) noexcept
{
    if (year < 70) return year + 2000;
    if (year < 100) return year + 1900;
    if (year < 520) return year + 2000;
    if (year < 1000) return year + 1000;
    return year;
}

Expected<void> set_mode(TmFromChar& t, Mode mode)
{
    if (mode != Mode::none) {
        if (t.mode == Mode::none) t.mode = mode;
        else if (t.mode != mode) {
            return bad("invalid combination of date conventions", {},
                       "Do not mix Gregorian and ISO week date conventions in a formatting template.");
        }
    }
    return {};
}

Expected<void> set_int(int* dest, int value, const Node& n)
{
    if (*dest != 0 && *dest != value) {
        return bad(std::format("conflicting values for \"{}\" field in formatting string", key_name(n)),
                   "This value contradicts a previous setting for the same field type.");
    }
    *dest = value;
    return {};
}

// from_char_parse_int_len: the characters used.
Expected<int> parse_int_len(int* dest, const char** src, size_t len, const Node* n)
{
    const char* init = *src;
    while (**src && is_space(**src)) (*src)++;
    std::string copy;
    for (size_t i = 0; i < len && (*src)[i]; i++) copy += (*src)[i];
    size_t used = copy.size();
    long result;
    errno = 0;
    if (is_fm(n->suffix) || next_is_separator(n)) {
        char* end;
        result = std::strtol(init, &end, 10);
        *src = end;
    }
    else {
        if (used < len) {
            return bad(std::format("source string too short for \"{}\" formatting field", key_name(*n)),
                       std::format("Field requires {} characters, but only {} remain.", len, used),
                       "If your source string is not fixed-width, try using the \"FM\" modifier.");
        }
        char* last;
        result = std::strtol(copy.c_str(), &last, 10);
        used = size_t(last - copy.c_str());
        if (used > 0 && used < len) {
            return bad(std::format("invalid value \"{}\" for \"{}\"", copy, key_name(*n)),
                       std::format("Field requires {} characters, but only {} could be parsed.", len, used),
                       "If your source string is not fixed-width, try using the \"FM\" modifier.");
        }
        *src += used;
    }
    if (*src == init) {
        return bad(std::format("invalid value \"{}\" for \"{}\"", copy, key_name(*n)), "Value must be an integer.");
    }
    if (errno == ERANGE || result < INT_MIN || result > INT_MAX) {
        return sql_error_detail("22008", std::format("value for \"{}\" in source string is out of range", key_name(*n)),
                                std::format("Value must be in the range {} to {}.", INT_MIN, INT_MAX));
    }
    if (dest) TRYV(set_int(dest, int(result), *n));
    return int(*src - init);
}

Expected<int> parse_int(int* dest, const char** src, const Node* n)
{
    return parse_int_len(dest, src, n->key->name.size(), n);
}

// seq_search_ascii: the index of the entry `name` starts with (ASCII case
// ignored), its length in `len`.
int seq_search(const char* name, const char* const* array, size_t& len) noexcept
{
    len = 0;
    if (!*name) return -1;
    const auto fold = [](char c) { return char(std::tolower(static_cast<unsigned char>(c))); };
    const char first = fold(*name);
    for (const char* const* a = array; *a; a++) {
        if (fold(**a) != first) continue;
        for (const char *p = *a + 1, *q = name + 1;; p++, q++) {
            if (*p == '\0') {
                len = size_t(q - name);
                return int(a - array);
            }
            if (*q == '\0') break;
            if (fold(*p) != fold(*q)) break;
        }
    }
    return -1;
}

Expected<int> seq_value(const char** src, const char* const* array, const Node& n)
{
    size_t len;
    const int v = seq_search(*src, array, len);
    if (len == 0) {
        std::string copy(*src);
        for (size_t i = 0; i < copy.size(); i++) {
            const char c = copy[i];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
                copy.resize(i);
                break;
            }
        }
        return bad(std::format("invalid value \"{}\" for \"{}\"", copy, key_name(n)),
                   "The given value did not match any of the allowed values for this field.");
    }
    *src += len;
    return v;
}

void skip_th(const char*& s, uint8_t suffix) noexcept
{
    if (is_th(suffix)) {
        if (*s) s += mblen(s);
        if (*s) s += mblen(s);
    }
}

Expected<void> from_char(const std::vector<Node>& nodes, const char* in, TmFromChar& out, bool std_mode)
{
    const Node* n = nodes.data();
    const char* s = in;
    bool fx_mode = std_mode;
    int extra_skip = 0;
    int value;
    for (; n->type != NT::end && *s != '\0'; n++) {
        if (!fx_mode && (n->type != NT::action || n->key->id != Id::FX) && (n->type == NT::action || n == nodes.data())) {
            while (*s != '\0' && is_space(*s)) {
                s++;
                extra_skip++;
            }
        }
        if (n->type == NT::space || n->type == NT::separator) {
            if (std_mode) {
                if (*s == n->character[0]) s++;
                else return bad(std::format("unmatched format separator \"{}\"", n->character[0]));
            }
            else if (!fx_mode) {
                extra_skip--;
                if (is_space(*s) || is_separator_char(s)) {
                    s++;
                    extra_skip++;
                }
            }
            else {
                s += mblen(s);
            }
            continue;
        }
        if (n->type != NT::action) {
            if (!fx_mode) {
                if (extra_skip > 0) extra_skip--;
                else s += mblen(s);
            }
            else {
                const size_t chlen = mblen(s);
                if (std_mode && n->type == NT::character && std::strncmp(s, n->character.c_str(), chlen) != 0) {
                    return bad(std::format("unmatched format character \"{}\"", n->character));
                }
                s += chlen;
            }
            continue;
        }
        TRYV(set_mode(out, n->key->mode));
        switch (n->key->id) {
            case Id::FX:
                fx_mode = true;
                break;
            case Id::A_M: case Id::P_M: case Id::a_m: case Id::p_m:
                TRYA(value, seq_value(&s, ampm_strings_long, *n));
                TRYV(set_int(&out.pm, value % 2, *n));
                out.clock_12_hour = true;
                break;
            case Id::AM: case Id::PM: case Id::am: case Id::pm:
                TRYA(value, seq_value(&s, ampm_strings, *n));
                TRYV(set_int(&out.pm, value % 2, *n));
                out.clock_12_hour = true;
                break;
            case Id::HH: case Id::HH12:
                TRYV(parse_int_len(&out.hh, &s, 2, n));
                out.clock_12_hour = true;
                skip_th(s, n->suffix);
                break;
            case Id::HH24:
                TRYV(parse_int_len(&out.hh, &s, 2, n));
                skip_th(s, n->suffix);
                break;
            case Id::MI:
                TRYV(parse_int(&out.mi, &s, n));
                skip_th(s, n->suffix);
                break;
            case Id::SS:
                TRYV(parse_int(&out.ss, &s, n));
                skip_th(s, n->suffix);
                break;
            case Id::MS: {
                LOGOS_TRY(int len, parse_int_len(&out.ms, &s, 3, n));
                out.ms *= len == 1 ? 100 : len == 2 ? 10 : 1;
                skip_th(s, n->suffix);
                break;
            }
            case Id::FF1: case Id::FF2: case Id::FF3: case Id::FF4: case Id::FF5: case Id::FF6:
            case Id::US: {
                if (n->key->id != Id::US) out.ff = int(n->key->id) - int(Id::FF1) + 1;
                LOGOS_TRY(int len, parse_int_len(&out.us, &s, n->key->id == Id::US ? 6 : size_t(out.ff), n));
                out.us *= len == 1 ? 100000 : len == 2 ? 10000 : len == 3 ? 1000 : len == 4 ? 100 : len == 5 ? 10 : 1;
                skip_th(s, n->suffix);
                break;
            }
            case Id::SSSS:
                TRYV(parse_int(&out.ssss, &s, n));
                skip_th(s, n->suffix);
                break;
            case Id::tz: case Id::TZ: case Id::OF: case Id::TZH: {
                if (n->key->id == Id::tz || n->key->id == Id::TZ) {
                    int32_t east;
                    const size_t tzlen = zone_abbrev_prefix(s, 0, east);
                    if (tzlen > 0) {
                        out.has_tz = true;
                        out.abbrev = std::string(s, tzlen);
                        out.tzsign = 0;
                        s += tzlen;
                        break;
                    }
                    if (std::isalpha(static_cast<unsigned char>(*s))) {
                        return bad(std::format("invalid value \"{}\" for \"{}\"", s, key_name(*n)),
                                   "Time zone abbreviation is not recognized.");
                    }
                }
                // TZH (and OF, TZ's offset): a minus sign may have been taken for a separator.
                if (*s == '+' || *s == '-' || *s == ' ') {
                    out.tzsign = *s == '-' ? -1 : +1;
                    s++;
                }
                else {
                    out.tzsign = extra_skip > 0 && *(s - 1) == '-' ? -1 : +1;
                }
                TRYV(parse_int_len(&out.tzh, &s, 2, n));
                if (n->key->id != Id::TZH && *s == ':') {
                    s++;
                    TRYV(parse_int_len(&out.tzm, &s, 2, n));
                }
                break;
            }
            case Id::TZM:
                if (!out.tzsign) out.tzsign = +1;
                TRYV(parse_int_len(&out.tzm, &s, 2, n));
                break;
            case Id::A_D: case Id::B_C: case Id::a_d: case Id::b_c:
                TRYA(value, seq_value(&s, adbc_strings_long, *n));
                TRYV(set_int(&out.bc, value % 2, *n));
                break;
            case Id::AD: case Id::BC: case Id::ad: case Id::bc:
                TRYA(value, seq_value(&s, adbc_strings, *n));
                TRYV(set_int(&out.bc, value % 2, *n));
                break;
            case Id::MONTH: case Id::Month: case Id::month:
                TRYA(value, seq_value(&s, months_full, *n));
                TRYV(set_int(&out.mm, value + 1, *n));
                break;
            case Id::MON: case Id::Mon: case Id::mon:
                TRYA(value, seq_value(&s, months_short, *n));
                TRYV(set_int(&out.mm, value + 1, *n));
                break;
            case Id::MM:
                TRYV(parse_int(&out.mm, &s, n));
                skip_th(s, n->suffix);
                break;
            case Id::DAY: case Id::Day: case Id::day:
                TRYA(value, seq_value(&s, days_full, *n));
                TRYV(set_int(&out.d, value, *n));
                out.d++;
                break;
            case Id::DY: case Id::Dy: case Id::dy:
                TRYA(value, seq_value(&s, days_short, *n));
                TRYV(set_int(&out.d, value, *n));
                out.d++;
                break;
            case Id::DDD:
                TRYV(parse_int(&out.ddd, &s, n));
                skip_th(s, n->suffix);
                break;
            case Id::IDDD:
                TRYV(parse_int_len(&out.ddd, &s, 3, n));
                skip_th(s, n->suffix);
                break;
            case Id::DD:
                TRYV(parse_int(&out.dd, &s, n));
                skip_th(s, n->suffix);
                break;
            case Id::D:
                TRYV(parse_int(&out.d, &s, n));
                skip_th(s, n->suffix);
                break;
            case Id::ID:
                TRYV(parse_int_len(&out.d, &s, 1, n));
                if (++out.d > 7) out.d = 1;
                skip_th(s, n->suffix);
                break;
            case Id::WW: case Id::IW:
                TRYV(parse_int(&out.ww, &s, n));
                skip_th(s, n->suffix);
                break;
            case Id::Q:
                TRYV(parse_int(nullptr, &s, n));
                skip_th(s, n->suffix);
                break;
            case Id::CC:
                TRYV(parse_int(&out.cc, &s, n));
                skip_th(s, n->suffix);
                break;
            case Id::Y_YYY: {
                // sscanf(s, "%d,%03d%n"): an integer, a comma, at most three
                // characters of another (spaces before either skipped).
                auto scan_int = [](const char*& p, int width, long& v) {
                    while (is_space(*p)) p++;
                    const char* q = p;
                    int k = 0;
                    bool neg = false;
                    if ((*q == '+' || *q == '-') && k < width) {
                        neg = *q == '-';
                        q++;
                        k++;
                    }
                    const char* digits = q;
                    v = 0;
                    while (std::isdigit(static_cast<unsigned char>(*q)) && k < width) {
                        if (v < 100000000000L) v = v * 10 + (*q - '0');
                        q++;
                        k++;
                    }
                    if (q == digits) return false;
                    if (neg) v = -v;
                    p = q;
                    return true;
                };
                const char* p = s;
                long millennia = 0, years = 0;
                const bool ok = scan_int(p, INT_MAX, millennia) && *p == ',' && (++p, scan_int(p, 3, years));
                if (!ok) return bad(std::format("invalid value \"{}\" for \"{}\"", s, "Y,YYY"));
                int y;
                int mil;
                if (millennia < INT_MIN || millennia > INT_MAX || __builtin_mul_overflow(int(millennia), 1000, &mil) ||
                    __builtin_add_overflow(int(years), mil, &y)) {
                    return sql_error("22008", "value for \"Y,YYY\" in source string is out of range");
                }
                TRYV(set_int(&out.year, y, *n));
                out.yysz = 4;
                s = p;
                skip_th(s, n->suffix);
                break;
            }
            case Id::YYYY: case Id::IYYY:
                TRYV(parse_int(&out.year, &s, n));
                out.yysz = 4;
                skip_th(s, n->suffix);
                break;
            case Id::YYY: case Id::IYY: case Id::YY: case Id::IY: case Id::Y: case Id::I: {
                LOGOS_TRY(int len, parse_int(&out.year, &s, n));
                if (len < 4) out.year = adjust_partial_year_to_2020(out.year);
                const Id id = n->key->id;
                out.yysz = id == Id::YYY || id == Id::IYY ? 3 : id == Id::YY || id == Id::IY ? 2 : 1;
                skip_th(s, n->suffix);
                break;
            }
            case Id::RM: case Id::rm:
                TRYA(value, seq_value(&s, rm_months_lower, *n));
                TRYV(set_int(&out.mm, 12 - value, *n));
                break;
            case Id::W:
                TRYV(parse_int(&out.w, &s, n));
                skip_th(s, n->suffix);
                break;
            case Id::J:
                TRYV(parse_int(&out.j, &s, n));
                skip_th(s, n->suffix);
                break;
        }
        if (!fx_mode) {
            extra_skip = 0;
            while (*s != '\0' && is_space(*s)) {
                s++;
                extra_skip++;
            }
        }
    }
    if (std_mode) {
        if (n->type != NT::end) return bad("input string is too short for datetime format");
        while (*s != '\0' && is_space(*s)) s++;
        if (*s != '\0') return bad("trailing characters remain in input string after datetime format");
    }
    return {};
}

constexpr uint32_t DCH_DATED = 1, DCH_TIMED = 2, DCH_ZONED = 4;

uint32_t datetime_type(const std::vector<Node>& nodes) noexcept
{
    uint32_t flags = 0;
    for (const auto& n: nodes) {
        if (n.type != NT::action) continue;
        switch (n.key->id) {
            case Id::FX: break;
            case Id::A_M: case Id::P_M: case Id::a_m: case Id::p_m: case Id::AM: case Id::PM: case Id::am: case Id::pm:
            case Id::HH: case Id::HH12: case Id::HH24: case Id::MI: case Id::SS: case Id::MS: case Id::US:
            case Id::FF1: case Id::FF2: case Id::FF3: case Id::FF4: case Id::FF5: case Id::FF6: case Id::SSSS:
                flags |= DCH_TIMED;
                break;
            case Id::tz: case Id::TZ: case Id::OF: case Id::TZH: case Id::TZM:
                flags |= DCH_ZONED;
                break;
            default:
                flags |= DCH_DATED;
                break;
        }
    }
    return flags;
}

// struct pg_tm's fields do_to_timestamp gives.
struct Tm {
    int sec{}, min{}, hour{}, mday{1}, mon{1}, year{};
};

struct Parsed {
    Tm tm;
    int64_t fsec{};
    bool has_tz{};
    int32_t east{};
    int fprec{};
    uint32_t flags{};
};

int64_t local_us_of(const Tm& tm, int64_t fsec) noexcept
{
    return (days_of(tm.year, tm.mon, tm.mday) * 86400 + int64_t(tm.hour) * 3600 + tm.min * 60 + tm.sec) * USECS_PER_SEC + fsec;
}

// do_to_timestamp
Expected<Parsed> to_timestamp_tm(std::string_view text, const std::vector<Node>* nodes, bool std_mode)
{
    const std::string date_str(text);
    TmFromChar tmfc;
    Parsed r;
    Tm& tm = r.tm;
    int fmask_year = 0, fmask_month = 0, fmask_day = 0;
    // An empty format parses nothing (do_to_timestamp's fmt_len; Q-R24: its
    // "trailing characters" before "not dated and not timed").
    if (nodes && !(nodes->empty() || (*nodes)[0].type == Node::Type::end)) {
        TRYV(from_char(*nodes, date_str.c_str(), tmfc, std_mode));
        r.flags = datetime_type(*nodes);
    }
    if (tmfc.ssss) {
        int x = tmfc.ssss;
        tm.hour = x / 3600;
        x %= 3600;
        tm.min = x / 60;
        x %= 60;
        tm.sec = x;
    }
    if (tmfc.ss) tm.sec = tmfc.ss;
    if (tmfc.mi) tm.min = tmfc.mi;
    if (tmfc.hh) tm.hour = tmfc.hh;
    if (tmfc.clock_12_hour) {
        if (tm.hour < 1 || tm.hour > 12) {
            return bad(std::format("hour \"{}\" is invalid for the 12-hour clock", tm.hour), {},
                       "Use the 24-hour clock, or give an hour between 1 and 12.");
        }
        if (tmfc.pm && tm.hour < 12) tm.hour += 12;
        else if (!tmfc.pm && tm.hour == 12) tm.hour = 0;
    }
    if (tmfc.year) {
        if (tmfc.cc && tmfc.yysz <= 2) {
            if (tmfc.bc) tmfc.cc = -tmfc.cc;
            tm.year = tmfc.year % 100;
            if (tm.year) {
                int tmp;
                if (tmfc.cc >= 0) {
                    if (__builtin_mul_overflow(tmfc.cc - 1, 100, &tmp) || __builtin_add_overflow(tm.year, tmp, &tm.year)) {
                        return field_overflow(date_str);
                    }
                }
                else {
                    if (__builtin_mul_overflow(tmfc.cc + 1, 100, &tmp) || __builtin_sub_overflow(tmp, tm.year, &tmp) ||
                        __builtin_add_overflow(tmp, 1, &tm.year)) {
                        return field_overflow(date_str);
                    }
                }
            }
            else {
                tm.year = tmfc.cc * 100 + (tmfc.cc >= 0 ? 0 : 1);
            }
        }
        else {
            tm.year = tmfc.year;
            if (tmfc.bc) tm.year = -tm.year;
            if (tm.year < 0) tm.year++;
        }
        fmask_year = 1;
    }
    else if (tmfc.cc) {
        if (tmfc.bc) tmfc.cc = -tmfc.cc;
        if (tmfc.cc >= 0) {
            if (__builtin_mul_overflow(tmfc.cc - 1, 100, &tm.year) || __builtin_add_overflow(tm.year, 1, &tm.year)) {
                return field_overflow(date_str);
            }
        }
        else {
            if (__builtin_mul_overflow(tmfc.cc, 100, &tm.year) || __builtin_add_overflow(tm.year, 1, &tm.year)) {
                return field_overflow(date_str);
            }
        }
        fmask_year = 1;
    }
    if (tmfc.j) {
        j2date(tmfc.j, tm.year, tm.mon, tm.mday);
        fmask_year = fmask_month = fmask_day = 1;
    }
    if (tmfc.ww) {
        if (tmfc.mode == Mode::isoweek) {
            if (tmfc.d) isoweekdate2date(tmfc.ww, tmfc.d, tm.year, tm.mon, tm.mday);
            else isoweek2date(tmfc.ww, tm.year, tm.mon, tm.mday);
            fmask_year = fmask_month = fmask_day = 1;
        }
        else {
            if (__builtin_sub_overflow(tmfc.ww, 1, &tmfc.ddd) || __builtin_mul_overflow(tmfc.ddd, 7, &tmfc.ddd) ||
                __builtin_add_overflow(tmfc.ddd, 1, &tmfc.ddd)) {
                return field_overflow(date_str);
            }
        }
    }
    if (tmfc.w) {
        if (__builtin_sub_overflow(tmfc.w, 1, &tmfc.dd) || __builtin_mul_overflow(tmfc.dd, 7, &tmfc.dd) ||
            __builtin_add_overflow(tmfc.dd, 1, &tmfc.dd)) {
            return field_overflow(date_str);
        }
    }
    if (tmfc.dd) {
        tm.mday = tmfc.dd;
        fmask_day = 1;
    }
    if (tmfc.mm) {
        tm.mon = tmfc.mm;
        fmask_month = 1;
    }
    if (tmfc.ddd && (tm.mon <= 1 || tm.mday <= 1)) {
        if (!tm.year && !tmfc.bc) return bad("cannot calculate day of year without year information");
        if (tmfc.mode == Mode::isoweek) {
            const int64_t j0 = isoweek2j(tm.year, 1) - 1;
            j2date(j0 + tmfc.ddd, tm.year, tm.mon, tm.mday);
            fmask_year = fmask_month = fmask_day = 1;
        }
        else {
            static const int ysum[2][13] = {{0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365},
                                            {0, 31, 60, 91, 121, 152, 182, 213, 244, 274, 305, 335, 366}};
            const int* y = ysum[isleap(tm.year)];
            int i;
            for (i = 1; i <= 12; i++) {
                if (tmfc.ddd <= y[i]) break;
            }
            if (tm.mon <= 1) tm.mon = i;
            if (tm.mday <= 1) tm.mday = tmfc.ddd - y[i - 1];
            fmask_month = fmask_day = 1;
        }
    }
    if (tmfc.ms) {
        int tmp;
        if (__builtin_mul_overflow(tmfc.ms, 1000, &tmp)) return field_overflow(date_str);
        r.fsec += tmp;
    }
    if (tmfc.us) r.fsec += tmfc.us;
    r.fprec = tmfc.ff;
    // ValidateDate(fmask, isjulian = true, ...)
    if (fmask_month && (tm.mon < 1 || tm.mon > 12)) return field_overflow(date_str);
    if (fmask_day && (tm.mday < 1 || tm.mday > 31)) return field_overflow(date_str);
    if (fmask_year && fmask_month && fmask_day && tm.mday > days_in_month(tm.year, tm.mon)) return field_overflow(date_str);
    if (tm.hour < 0 || tm.hour >= 24 || tm.min < 0 || tm.min >= 60 || tm.sec < 0 || tm.sec >= 60 || r.fsec < 0 ||
        r.fsec >= USECS_PER_SEC) {
        return field_overflow(date_str);
    }
    if (tmfc.tzsign) {
        if (tmfc.tzh < 0 || tmfc.tzh > MAX_TZDISP_HOUR || tmfc.tzm < 0 || tmfc.tzm >= 60) {
            return sql_error("22009", std::format("time zone displacement out of range: \"{}\"", date_str));
        }
        r.has_tz = true;
        r.east = (tmfc.tzh * 60 + tmfc.tzm) * 60 * (tmfc.tzsign > 0 ? 1 : -1);
    }
    else if (tmfc.has_tz) {
        r.has_tz = true;
        int32_t east = 0;
        // Valid month and day only when there are both (a dynamic abbreviation's time).
        const int64_t local = valid_julian(tm.year, tm.mon) && tm.mon >= 1 && tm.mon <= 12 && tm.mday >= 1 &&
                                      tm.mday <= days_in_month(tm.year, tm.mon)
                                  ? local_us_of(tm, r.fsec)
                                  : 0;
        zone_abbrev_prefix(tmfc.abbrev, local, east);
        r.east = east;
    }
    return r;
}

// tm2timestamp: a local time less its offset; false when out of range.
bool tm2timestamp(const Tm& tm, int64_t fsec, const int32_t* east, int64_t& out) noexcept
{
    if (!valid_julian(tm.year, tm.mon)) return false;
    int64_t r = local_us_of(tm, fsec);
    if (east) r -= int64_t(*east) * USECS_PER_SEC;
    if (!ts_valid(r) || !ts_finite(r)) return false;
    out = r;
    return true;
}

constexpr int64_t Scales[] = {1000000, 100000, 10000, 1000, 100, 10, 1};
constexpr int64_t Offsets[] = {500000, 50000, 5000, 500, 50, 5, 0};

void adjust_time(int64_t& t, int typmod) noexcept
{
    if (typmod >= 0 && typmod <= 6) t = (t + Offsets[typmod]) / Scales[typmod] * Scales[typmod];
}

bool adjust_timestamp(int64_t& t, int typmod) noexcept
{
    if (!ts_finite(t)) return true;
    if (typmod >= 0 && typmod <= 6) {
        if (t >= 0) t = ((t + Offsets[typmod]) / Scales[typmod]) * Scales[typmod];
        else t = -((((-t) + Offsets[typmod]) / Scales[typmod]) * Scales[typmod]);
        if (!ts_valid(t)) return false;
    }
    return true;
}

Expected<std::vector<Node>> nodes_of(std::string_view fmt, bool std_mode)
{
    LOGOS_TRY(auto f, dch::Format::parse(fmt, std_mode));
    return std::move(f.nodes);
}

// timestamp2tm's fields of a local time, wday and yday as to_char computes them.
TmToChar tm_of_local(int64_t local_us)
{
    TmToChar t;
    const int64_t days = local_us >= 0 ? local_us / USECS_PER_DAY : -((-local_us + USECS_PER_DAY - 1) / USECS_PER_DAY);
    int64_t time = local_us - days * USECS_PER_DAY;
    int64_t y;
    civil_of(days, y, t.mon, t.mday);
    t.year = int(y);
    t.hour = time / USECS_PER_HOUR;
    time -= t.hour * USECS_PER_HOUR;
    t.min = int(time / USECS_PER_MINUTE);
    time -= int64_t(t.min) * USECS_PER_MINUTE;
    t.sec = int(time / USECS_PER_SEC);
    t.fsec = time - int64_t(t.sec) * USECS_PER_SEC;
    const int64_t j = days + POSTGRES_EPOCH_JDATE;
    t.wday = int((j + 1) % 7);
    if (t.wday < 0) t.wday += 7;
    t.yday = int(j - date2j(y, 1, 1) + 1);
    return t;
}

}

namespace dch {

Expected<Format> Format::parse(std::string_view fmt, bool strict)
{
    Format f;
    f.strict = strict;
    const std::string text(fmt);
    const char* str = text.c_str();
    while (*str) {
        Node n;
        uint8_t suffix = 0;
        if (const auto* s = suffix_at(str, true)) {
            suffix |= s->id;
            str += s->name.size();
        }
        if (*str && (n.key = keyword_at(str)) != nullptr) {
            n.type = NT::action;
            n.suffix = suffix;
            str += n.key->name.size();
            if (*str) {
                if (const auto* s = suffix_at(str, false)) {
                    n.suffix |= s->id;
                    str += s->name.size();
                }
            }
            f.nodes.push_back(std::move(n));
        }
        else if (*str) {
            if (strict && *str != '"') {
                if (!std::strchr("-./,':; ", *str)) {
                    return bad(std::format("invalid datetime format separator: \"{}\"", std::string(str, mblen(str))));
                }
                n.type = *str == ' ' ? NT::space : NT::separator;
                n.character = std::string(1, *str);
                f.nodes.push_back(std::move(n));
                str++;
            }
            else if (*str == '"') {
                str++;
                while (*str) {
                    if (*str == '"') {
                        str++;
                        break;
                    }
                    if (*str == '\\' && *(str + 1)) str++;
                    const size_t chlen = mblen(str);
                    Node c;
                    c.type = NT::character;
                    c.character = std::string(str, chlen);
                    f.nodes.push_back(std::move(c));
                    str += chlen;
                }
            }
            else {
                if (*str == '\\' && *(str + 1) == '"') str++;
                const size_t chlen = mblen(str);
                if (is_separator_char(str)) n.type = NT::separator;
                else if (is_space(*str)) n.type = NT::space;
                else n.type = NT::character;
                n.character = std::string(str, chlen);
                f.nodes.push_back(std::move(n));
                str += chlen;
            }
        }
    }
    f.nodes.push_back(Node{});
    return f;
}

Expected<Datetime> parse_datetime(std::string_view text, const Format& fmt)
{
    LOGOS_TRY(auto p, to_timestamp_tm(text, &fmt.nodes, fmt.strict));
    Datetime r;
    r.typmod = p.fprec ? p.fprec : -1;
    const Tm& tm = p.tm;
    if (p.flags & DCH_DATED) {
        if (p.flags & DCH_TIMED) {
            if (p.flags & DCH_ZONED) {
                if (!p.has_tz) return bad("missing time zone in input string for type timestamptz");
                int64_t v;
                if (!tm2timestamp(tm, p.fsec, &p.east, v) || !adjust_timestamp(v, r.typmod)) {
                    return sql_error("22008", "timestamptz out of range");
                }
                r.type = Datetime::Type::timestamptz;
                r.value = v;
                r.east = p.east;
                return r;
            }
            int64_t v;
            if (!tm2timestamp(tm, p.fsec, nullptr, v) || !adjust_timestamp(v, r.typmod)) {
                return sql_error("22008", "timestamp out of range");
            }
            r.type = Datetime::Type::timestamp;
            r.value = v;
            return r;
        }
        if (p.flags & DCH_ZONED) return bad("datetime format is zoned but not timed");
        if (!valid_julian(tm.year, tm.mon)) return sql_error("22008", std::format("date out of range: \"{}\"", text));
        const int64_t d = days_of(tm.year, tm.mon, tm.mday);
        if (!date_valid(d) || !date_finite(d)) return sql_error("22008", std::format("date out of range: \"{}\"", text));
        r.type = Datetime::Type::date;
        r.value = d;
        return r;
    }
    if (p.flags & DCH_TIMED) {
        int64_t t = ((int64_t(tm.hour) * 60 + tm.min) * 60 + tm.sec) * USECS_PER_SEC + p.fsec;
        adjust_time(t, r.typmod);
        if (p.flags & DCH_ZONED) {
            if (!p.has_tz) return bad("missing time zone in input string for type timetz");
            r.type = Datetime::Type::timetz;
            r.value = t;
            r.east = p.east;
            return r;
        }
        r.type = Datetime::Type::time;
        r.value = t;
        return r;
    }
    return bad("datetime format is not dated and not timed");
}

}

Expected<int64_t> to_timestamp_fmt(std::string_view text, std::string_view fmt, const TimeZone& session)
{
    std::vector<Node> nodes;
    if (!fmt.empty()) {
        LOGOS_TRY(nodes, nodes_of(fmt, false));
    }
    LOGOS_TRY(auto p, to_timestamp_tm(text, fmt.empty() ? nullptr : &nodes, false));
    const int32_t east = p.has_tz ? p.east : session.offset_for_local(local_us_of(p.tm, 0));
    int64_t v;
    if (!tm2timestamp(p.tm, p.fsec, &east, v)) return sql_error("22008", "timestamp out of range");
    if (p.fprec && !adjust_timestamp(v, p.fprec)) return sql_error("22008", "timestamp out of range");
    return v;
}

Expected<int64_t> to_date_fmt(std::string_view text, std::string_view fmt)
{
    std::vector<Node> nodes;
    if (!fmt.empty()) {
        LOGOS_TRY(nodes, nodes_of(fmt, false));
    }
    LOGOS_TRY(auto p, to_timestamp_tm(text, fmt.empty() ? nullptr : &nodes, false));
    if (!valid_julian(p.tm.year, p.tm.mon)) return sql_error("22008", std::format("date out of range: \"{}\"", text));
    const int64_t d = days_of(p.tm.year, p.tm.mon, p.tm.mday);
    if (!date_valid(d) || !date_finite(d)) return sql_error("22008", std::format("date out of range: \"{}\"", text));
    return d;
}

Expected<std::optional<std::string>> to_char_timestamp(int64_t us, std::string_view fmt)
{
    if (fmt.empty() || !ts_finite(us)) return std::optional<std::string>{};
    LOGOS_TRY(auto nodes, nodes_of(fmt, false));
    LOGOS_TRY(auto s, to_char(nodes, false, tm_of_local(us)));
    return std::optional<std::string>(std::move(s));
}

Expected<std::optional<std::string>> to_char_timestamptz(int64_t utc_us, std::string_view fmt, const TimeZone& session)
{
    if (fmt.empty() || !ts_finite(utc_us)) return std::optional<std::string>{};
    LOGOS_TRY(auto nodes, nodes_of(fmt, false));
    const int32_t east = session.offset_at(utc_us);
    TmToChar t = tm_of_local(utc_us + int64_t(east) * USECS_PER_SEC);
    t.gmtoff = east;
    t.tzn = session.abbrev_at(utc_us);
    LOGOS_TRY(auto s, to_char(nodes, false, t));
    return std::optional<std::string>(std::move(s));
}

Expected<std::optional<std::string>> to_char_interval(Interval v, std::string_view fmt)
{
    if (fmt.empty()) return std::optional<std::string>{};
    LOGOS_TRY(auto nodes, nodes_of(fmt, false));
    // interval2itm: C's truncating division.
    TmToChar t;
    t.year = int(v.months / 12);
    t.mon = int(v.months % 12);
    t.mday = v.days;
    int64_t time = v.us;
    t.hour = time / USECS_PER_HOUR;
    time -= t.hour * USECS_PER_HOUR;
    t.min = int(time / USECS_PER_MINUTE);
    time -= int64_t(t.min) * USECS_PER_MINUTE;
    t.sec = int(time / USECS_PER_SEC);
    t.fsec = time - int64_t(t.sec) * USECS_PER_SEC;
    t.yday = (t.year * 12 + t.mon) * 30 + t.mday;
    LOGOS_TRY(auto s, to_char(nodes, true, t));
    return std::optional<std::string>(std::move(s));
}

}
