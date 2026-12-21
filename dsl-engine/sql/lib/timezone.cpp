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

// Time zones (memoria/sql/timezone.hpp): PostgreSQL's check_timezone,
// pg_tzset_offset, DetermineTimeZoneOffset and DecodeTimezoneAbbrevPrefix over
// std::chrono's tz database.

#include <memoria/sql/timezone.hpp>

#include <memoria/sql/datetime.hpp>

#include <memoria/sql/database.hpp>

#include "engine.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>
#include <unordered_map>

namespace memoria::sql {

namespace {

namespace ch = std::chrono;

constexpr int64_t EPOCH_2000 = 946684800;   // 2000-01-01 in Unix seconds

int64_t fdiv(int64_t a, int64_t b) noexcept
{
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
    return q;
}

ch::sys_seconds sys_of(int64_t us) noexcept
{
    return ch::sys_seconds{ch::seconds{fdiv(us, USECS_PER_SEC) + EPOCH_2000}};
}

ch::local_seconds local_of(int64_t us) noexcept
{
    return ch::local_seconds{ch::seconds{fdiv(us, USECS_PER_SEC) + EPOCH_2000}};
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

// The database's zones and links by their names in lower case.
const std::unordered_map<std::string, std::string>& zone_names()
{
    static const auto names = [] {
        std::unordered_map<std::string, std::string> m;
        try {
            const auto& db = ch::get_tzdb();
            for (const auto& z: db.zones) m.emplace(lower(z.name()), std::string(z.name()));
            for (const auto& l: db.links) m.emplace(lower(l.name()), std::string(l.name()));
        }
        catch (...) {
            // No database: offsets and POSIX zones only.
        }
        return m;
    }();
    return names;
}

const ch::time_zone* find_zone(std::string_view name)
{
    const auto& names = zone_names();
    auto it = names.find(lower(name));
    if (it == names.end()) return nullptr;
    try {
        return ch::locate_zone(it->second);
    }
    catch (...) {
        return nullptr;
    }
}

// pg_tzset_offset's name of an offset, and its abbreviation (the part in <>).
std::pair<std::string, std::string> offset_name(int64_t east)
{
    const int64_t west = -east;
    int64_t abs = west < 0 ? -west : west;
    std::string off = std::format("{:02}", abs / 3600);
    abs %= 3600;
    if (abs) {
        off += std::format(":{:02}", abs / 60);
        abs %= 60;
        if (abs) off += std::format(":{:02}", abs);
    }
    if (west > 0) return {std::format("<-{}>+{}", off, off), "-" + off};
    return {std::format("<+{}>-{}", off, off), "+" + off};
}

// A POSIX zone's standard part (tzparse's getzname, getoffset): a name of any
// characters but digits, ',', '-', '+' (empty too, PostgreSQL's), or one in
// <>, then its offset west; nothing after it (daylight rules: a database's zone).
bool posix_zone(std::string_view s, std::string& abbrev, int64_t& east)
{
    size_t p = 0;
    if (p < s.size() && s[p] == '<') {
        const size_t close = s.find('>', 1);
        if (close == std::string_view::npos) return false;
        abbrev = std::string(s.substr(1, close - 1));
        p = close + 1;
    }
    else {
        while (p < s.size() && !std::isdigit(static_cast<unsigned char>(s[p])) && s[p] != ',' && s[p] != '-' && s[p] != '+') p++;
        abbrev = std::string(s.substr(0, p));
    }
    if (p == s.size()) return false;
    int sign = 1;
    if (s[p] == '+' || s[p] == '-') {
        if (s[p] == '-') sign = -1;
        p++;
    }
    auto num = [&](int64_t& v, int64_t max) {
        const size_t start = p;
        v = 0;
        while (p < s.size() && std::isdigit(static_cast<unsigned char>(s[p]))) {
            v = v * 10 + (s[p++] - '0');
            if (v > max) return false;
        }
        return p > start;
    };
    int64_t h, m = 0, sec = 0;
    if (!num(h, 24 * 7 - 1)) return false;
    if (p < s.size() && s[p] == ':') {
        p++;
        if (!num(m, 59)) return false;
        if (p < s.size() && s[p] == ':') {
            p++;
            if (!num(sec, 60)) return false;
        }
    }
    if (p != s.size()) return false;
    east = -sign * (h * 3600 + m * 60 + sec);
    return true;
}

Unexpected invalid(std::string_view text, std::string_view detail = {})
{
    auto msg = std::format("invalid value for parameter \"TimeZone\": \"{}\"", text);
    if (detail.empty()) return sql_error("22023", std::move(msg));
    return sql_error_detail("22023", std::move(msg), detail);
}

struct Abbrev {
    std::string_view name;   // lower case
    int32_t east;
    bool dst;
    std::string_view zone;   // a dynamic one's
};

constexpr Abbrev Abbrevs[] = {
#include "tz_abbrevs.inc"
};

}

Expected<TimeZone> TimeZone::parse(std::string_view text)
{
    TimeZone z;
    auto fixed = [&](int64_t east) {
        auto [name, abbrev] = offset_name(east);
        z.name_ = std::move(name);
        z.abbrev_ = std::move(abbrev);
        z.east_ = int32_t(east);
        return z;
    };
    if (text.size() >= 8 && lower(text.substr(0, 8)) == "interval") {
        // INTERVAL 'x', the SQL standard's.
        std::string_view v = text.substr(8);
        while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front()))) v.remove_prefix(1);
        if (v.size() < 2 || v.front() != '\'' || v.back() != '\'' || v.substr(1, v.size() - 2).find('\'') != std::string_view::npos) {
            return invalid(text);
        }
        LOGOS_TRY(auto iv, parse_interval(v.substr(1, v.size() - 2)));
        if (iv.months) return invalid(text, "Cannot specify months in time zone interval.");
        if (iv.days) return invalid(text, "Cannot specify days in time zone interval.");
        return fixed(iv.us / USECS_PER_SEC);
    }
    {
        // A number of hours, possibly fractional.
        std::string s(text);
        char* end = nullptr;
        const double hours = std::strtod(s.c_str(), &end);
        if (end != s.c_str() && *end == '\0') {
            // PostgreSQL's: gmtoffset = -hours * SECS_PER_HOUR, a long; its
            // name a POSIX zone's, of 167 hours at most.
            if (!(hours > -168 && hours < 168)) return invalid(text);
            return fixed(-int64_t(-hours * 3600));
        }
    }
    if (const auto* tz = find_zone(text)) {
        z.zone_ = tz;
        z.name_ = zone_names().at(lower(text));
        return z;
    }
    int64_t east = 0;
    std::string abbrev;
    if (!text.empty() && text[0] != ':' && posix_zone(upper(text), abbrev, east)) {
        z.name_ = upper(text);
        z.abbrev_ = std::move(abbrev);
        z.east_ = int32_t(east);
        return z;
    }
    return invalid(text);
}

TimeZone TimeZone::fixed(int32_t east)
{
    TimeZone z;
    auto [name, abbrev] = offset_name(east);
    z.name_ = std::move(name);
    z.abbrev_ = std::move(abbrev);
    z.east_ = east;
    return z;
}

Expected<TimeZone> TimeZone::named(std::string_view text, int64_t local_us)
{
    int32_t east = 0;
    if (!text.empty() && zone_abbrev_prefix(text, local_us, east) == text.size()) return fixed(east);
    if (const auto* tz = find_zone(text)) {
        TimeZone z;
        z.zone_ = tz;
        z.name_ = zone_names().at(lower(text));
        return z;
    }
    int64_t e = 0;
    std::string abbrev;
    if (!text.empty() && text[0] != ':' && posix_zone(upper(text), abbrev, e)) return fixed(int32_t(e));
    return sql_error("22023", std::format("time zone \"{}\" not recognized", text));
}

const TimeZone& TimeZone::utc()
{
    static const TimeZone z = [] {
        TimeZone t;
        t.name_ = "UTC";
        t.abbrev_ = "UTC";
        return t;
    }();
    return z;
}

int32_t TimeZone::offset_at(int64_t utc_us) const
{
    if (!zone_) return east_;
    return int32_t(zone_->get_info(sys_of(utc_us)).offset.count());
}

std::string TimeZone::abbrev_at(int64_t utc_us) const
{
    if (!zone_) return abbrev_;
    return zone_->get_info(sys_of(utc_us)).abbrev;
}

int32_t TimeZone::offset_for_local(int64_t local_us) const
{
    if (!zone_) return east_;
    const auto li = zone_->get_info(local_of(local_us));
    if (li.result == ch::local_info::ambiguous) return int32_t(li.second.offset.count());
    return int32_t(li.first.offset.count());
}

size_t zone_abbrev_prefix(std::string_view s, int64_t local_us, int32_t& east)
{
    size_t len = 0;
    while (len < s.size() && len < 10 && std::isalpha(static_cast<unsigned char>(s[len]))) len++;
    const std::string low = lower(s.substr(0, len));
    for (; len > 0; len--) {
        const std::string_view key(low.data(), len);
        const auto* it = std::lower_bound(std::begin(Abbrevs), std::end(Abbrevs), key,
                                          [](const Abbrev& a, std::string_view k) { return a.name < k; });
        if (it == std::end(Abbrevs) || it->name != key) continue;
        if (it->zone.empty()) {
            east = it->east;
            return len;
        }
        const auto* tz = find_zone(it->zone);
        if (!tz) continue;
        // DetermineTimeZoneAbbrevOffset: the offset the zone had under this
        // abbreviation nearest the time, else its offset then.
        auto same = [&](const ch::sys_info& i) {
            return lower(i.abbrev) == key;
        };
        const auto li = tz->get_info(local_of(local_us));
        if (same(li.first)) {
            east = int32_t(li.first.offset.count());
            return len;
        }
        if (li.result != ch::local_info::unique && same(li.second)) {
            east = int32_t(li.second.offset.count());
            return len;
        }
        auto back = li.first;
        auto ahead = li.first;
        for (int k = 0; k < 64; k++) {
            if (back.begin > ch::sys_seconds::min() + ch::seconds{1}) {
                back = tz->get_info(back.begin - ch::seconds{1});
                if (same(back)) {
                    east = int32_t(back.offset.count());
                    return len;
                }
            }
            if (ahead.end < ch::sys_seconds::max()) {
                ahead = tz->get_info(ahead.end);
                if (same(ahead)) {
                    east = int32_t(ahead.offset.count());
                    return len;
                }
            }
        }
        east = int32_t(li.first.offset.count());
        return len;
    }
    return 0;
}

}
