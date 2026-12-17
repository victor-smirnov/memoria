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

#pragma once

// A session's time zone, PostgreSQL's TimeZone (docs/sql-json-design.md, J3.3): a
// zone of the tz database (std::chrono's), or a fixed offset (a POSIX zone's
// standard part, SET TIME ZONE's hours or interval). Offsets here are seconds
// east of UTC (ISO's sign; PostgreSQL's pg_tz counts west). Times are the
// engine's: microseconds from 2000-01-01 00:00:00.

#include <memoria/core/error.hpp>

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace memoria::sql {

class TimeZone {
public:
    // PostgreSQL's check_timezone: `interval '...'`, a number of hours, a zone's
    // name (any case) or a POSIX zone without daylight rules ("UTC-10",
    // "<+10>-10"); 22023 for another.
    static Expected<TimeZone> parse(std::string_view text);
    static const TimeZone& utc();
    // G9: AT TIME ZONE's zone (PostgreSQL's DecodeTimezoneName): an
    // abbreviation (its offset near `local_us`), a zone's name, a POSIX zone
    // ("+05:30": west); 22023 "time zone \"x\" not recognized" for another.
    static Expected<TimeZone> named(std::string_view text, int64_t local_us);
    // A fixed offset east of UTC, in seconds.
    static TimeZone fixed(int32_t east);

    // As SHOW shows it: the database's spelling, or PostgreSQL's name of an
    // offset ("<+10>-10").
    const std::string& name() const noexcept { return name_; }

    // The offset at a UTC time, and the zone's abbreviation then.
    int32_t offset_at(int64_t utc_us) const;
    std::string abbrev_at(int64_t utc_us) const;
    // The offset of a local time, PostgreSQL's DetermineTimeZoneOffset: a time a
    // transition skips takes the offset before it, a time it repeats the one after.
    int32_t offset_for_local(int64_t local_us) const;

private:
    std::string name_;
    const std::chrono::time_zone* zone_{};
    int32_t east_{};
    std::string abbrev_;
};

// PostgreSQL's DecodeTimezoneAbbrevPrefix: the longest prefix of letters of `s`
// that is an abbreviation of PostgreSQL's Default set; its length (0: none) and
// its offset for the local time `local_us` (a dynamic one's zone's then).
size_t zone_abbrev_prefix(std::string_view s, int64_t local_us, int32_t& east);

}
