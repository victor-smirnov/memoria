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

// Dates, times, timestamps, intervals and bytes of SQL (docs/sql-engine-design.md,
// 6.5, R5), as PostgreSQL's: a date is days from 2000-01-01, a time microseconds
// from midnight, a timestamp microseconds from 2000-01-01 00:00:00 (timestamptz:
// UTC, the only zone), an interval months, days and microseconds apart (a month
// is 30 days only when spans are compared). Input and output are PostgreSQL's
// ISO style ("postgres" intervals).

#include <memoria/core/error.hpp>
#include <memoria/sql/numeric.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace memoria::sql {

struct Interval {
    int64_t us{};
    int32_t days{};
    int32_t months{};

    constexpr bool operator==(const Interval&) const noexcept = default;
};

constexpr int64_t USECS_PER_SEC = 1000000;
constexpr int64_t USECS_PER_MINUTE = 60 * USECS_PER_SEC;
constexpr int64_t USECS_PER_HOUR = 60 * USECS_PER_MINUTE;
constexpr int64_t USECS_PER_DAY = 24 * USECS_PER_HOUR;
// 1970-01-01 in days from 2000-01-01.
constexpr int64_t UNIX_EPOCH_DAYS = -10957;

// -infinity and infinity of date and of the timestamps (PostgreSQL's
// DATEVAL_NOBEGIN/NOEND, DT_NOBEGIN/NOEND): the type's extremes, before and
// after every finite value (docs/sql-engine-design.md, 6.5).
constexpr int64_t DATE_NOBEGIN = INT32_MIN;
constexpr int64_t DATE_NOEND = INT32_MAX;
constexpr int64_t TS_NOBEGIN = INT64_MIN;
constexpr int64_t TS_NOEND = INT64_MAX;
constexpr bool date_finite(int64_t days) noexcept { return days != DATE_NOBEGIN && days != DATE_NOEND; }
constexpr bool ts_finite(int64_t us) noexcept { return us != TS_NOBEGIN && us != TS_NOEND; }
// G9: -infinity and infinity of interval (PostgreSQL 17's INTERVAL_NOBEGIN,
// INTERVAL_NOEND): every field at its extreme; a finite value is never one.
constexpr Interval IV_NOBEGIN{INT64_MIN, INT32_MIN, INT32_MIN};
constexpr Interval IV_NOEND{INT64_MAX, INT32_MAX, INT32_MAX};
constexpr bool iv_nobegin(Interval v) noexcept { return v == IV_NOBEGIN; }
constexpr bool iv_noend(Interval v) noexcept { return v == IV_NOEND; }
constexpr bool iv_finite(Interval v) noexcept { return !iv_nobegin(v) && !iv_noend(v); }
// A value of the type: in PostgreSQL's range, or infinite (a binary input's check).
bool date_valid(int64_t days) noexcept;
bool ts_valid(int64_t us) noexcept;

// The engine's value of a temporal type and the catalog's (C18: Date, Time,
// Timestamp, TimestampWithTZ count from 1970-01-01, catalog.hpp's DTUserRepr);
// the infinite values kept.
constexpr int64_t catalog_days(int64_t days) noexcept { return days - (date_finite(days) ? UNIX_EPOCH_DAYS : 0); }
constexpr int64_t engine_days(int64_t days) noexcept { return days + (date_finite(days) ? UNIX_EPOCH_DAYS : 0); }
constexpr int64_t catalog_us(int64_t us) noexcept { return us - (ts_finite(us) ? UNIX_EPOCH_DAYS * USECS_PER_DAY : 0); }
constexpr int64_t engine_us(int64_t us) noexcept { return us + (ts_finite(us) ? UNIX_EPOCH_DAYS * USECS_PER_DAY : 0); }

// Days from 2000-01-01 of a proleptic Gregorian date (year 0 is 1 BC).
int64_t days_of(int64_t y, int m, int d) noexcept;
void civil_of(int64_t days, int64_t& y, int& m, int& d) noexcept;
int days_in_month(int64_t y, int m) noexcept;

Expected<int64_t> parse_date(std::string_view text);
Expected<int64_t> parse_time(std::string_view text);
Expected<int64_t> parse_timestamp(std::string_view text, bool tz);
Expected<Interval> parse_interval(std::string_view text);
Expected<std::string> parse_bytea(std::string_view text);

std::string format_date(int64_t days);
std::string format_time(int64_t us);
std::string format_timestamp(int64_t us, bool tz);
std::string format_interval(Interval v);
std::string format_bytea(std::string_view bytes);
// G5: a uuid's text (8-4-4-4-12, lower case) and its 16 bytes from a text
// (PostgreSQL's string_to_uuid: braces, upper case, no hyphens, a hyphen
// after any group of four digits); none: not a uuid.
std::string format_uuid(std::string_view bytes);
std::optional<std::string> parse_uuid(std::string_view text);

// An interval's span for comparisons: a month 30 days, a day 24 hours.
__int128 interval_span(Interval v) noexcept;
int compare_intervals(Interval a, Interval b) noexcept;
uint64_t hash_interval(Interval v) noexcept;

// Arithmetic, PostgreSQL's (range errors 22008).
Expected<int64_t> timestamp_plus(int64_t ts, Interval v);   // months, then days, then time
Expected<Interval> timestamp_minus(int64_t a, int64_t b);     // days and time (justify_hours)
Expected<Interval> interval_plus(Interval a, Interval b);
Expected<Interval> interval_neg(Interval a);
Expected<Interval> interval_mul(Interval a, double f);
Expected<Interval> interval_div(Interval a, double f);
int64_t time_plus(int64_t t, Interval v) noexcept;            // modulo a day
Expected<Interval> age(int64_t a, int64_t b);                 // symbolic: years, months, days
Expected<Interval> justify_days(Interval v);
Expected<Interval> justify_hours(Interval v);
Expected<Interval> justify_interval(Interval v);

// extract(field FROM x): numeric. kind: 'd' date, 't' time, 's' timestamp, 'z'
// timestamptz, 'i' interval; x the value's integer (or the interval).
Expected<Numeric> extract_field(std::string_view field, char kind, int64_t x, Interval iv);
// extract's sign of an infinite date or timestamp (PostgreSQL's
// NonFiniteTimestampTzPart): 1 or -1 for the unbounded fields (epoch, julian,
// year, decade, century, millennium, isoyear), 0 (NULL) for another.
Expected<int> infinite_part(std::string_view field, char kind, bool negative);
// date_trunc(field, x) of a timestamp ('s', 'z') or an interval ('i').
Expected<int64_t> trunc_timestamp(std::string_view field, char kind, int64_t ts);
Expected<Interval> trunc_interval(std::string_view field, Interval v);

// bytea's encode and decode (hex, base64, escape).
Expected<std::string> encode_bytes(std::string_view bytes, std::string_view format);
Expected<std::string> decode_bytes(std::string_view text, std::string_view format);

}
