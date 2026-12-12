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

// PostgreSQL's datetime templates (src/backend/utils/adt/formatting.c, the DCH
// part; docs/sql-json-design.md, J3.3): to_char of the temporal types,
// to_timestamp and to_date of a template, and parse_datetime, jsonpath's
// .datetime(template). The locale is C's (TM's names are English).

#include <memoria/core/error.hpp>
#include <memoria/sql/datetime.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

class TimeZone;

namespace dch {

struct KeyWord;

// A template's item (PostgreSQL's FormatNode).
struct Node {
    enum class Type: uint8_t { end, action, character, separator, space };
    Type type{Type::end};
    std::string character;   // one character of the template (a UTF-8 sequence)
    uint8_t suffix{};
    const KeyWord* key{};
};

// A parsed template. `strict`: the SQL standard's mode (jsonpath's), its
// separators "-./,':; " only; 22007 for another.
struct Format {
    std::vector<Node> nodes;
    bool strict{};
    static Expected<Format> parse(std::string_view fmt, bool strict);
};

// parse_datetime's value: the type the template's fields make.
struct Datetime {
    enum class Type: uint8_t { date, time, timetz, timestamp, timestamptz };
    Type type{};
    int64_t value{};    // days; a time's microseconds; a timetz's local time; a timestamp's; a timestamptz's UTC
    int32_t east{};     // timetz's and timestamptz's offset (seconds east)
    int32_t typmod{-1}; // FFn's precision
};

// PostgreSQL's parse_datetime (errors of the input: 22007, 22008, 22009).
Expected<Datetime> parse_datetime(std::string_view text, const Format& fmt);

}

// to_timestamp(text, text): the zone the text gives, else the session's.
Expected<int64_t> to_timestamp_fmt(std::string_view text, std::string_view fmt, const TimeZone& session);
// to_date(text, text)
Expected<int64_t> to_date_fmt(std::string_view text, std::string_view fmt);
// to_char: nothing (NULL) for an empty template or an infinite value.
Expected<std::optional<std::string>> to_char_timestamp(int64_t us, std::string_view fmt);
Expected<std::optional<std::string>> to_char_timestamptz(int64_t utc_us, std::string_view fmt, const TimeZone& session);
Expected<std::optional<std::string>> to_char_interval(Interval v, std::string_view fmt);

}
