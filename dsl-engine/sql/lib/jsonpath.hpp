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

// jsonpath's value (docs/sql-json-design.md, J3.1): a Writ document's image. The root
// is an array [strict, expression]; a node is an array [code, operands...], the code
// PostgreSQL's JsonPathItemType:
//
//   null                      [null]
//   string, key, variable     [code, string]
//   numeric                   [numeric, Numeric]
//   bool                      [bool, boolean]
//   binary operators          [code, left, right]       && || == != < > <= >= + - * / % starts with
//   unary operators           [code, argument]          ! is unknown, unary + -, filter, exists
//   any_array, any_key, root, current, last, the methods without arguments    [code]
//   index_array               [index_array, from, to or null, from, to or null, ...]
//   any                       [any, first, last]        integers, AnyLast for `last`
//   like_regex                [like_regex, expression, pattern, flags]
//   decimal, replace, split_part   [code, first or null, second or null]
//   datetime, time..., trims  [code, argument or null]
//   seq                       [seq, item, accessor, accessor, ...]: PostgreSQL's `next` chain
//
// Reading it is J3.2's (jsonpath_exec.c's executeItem).

#pragma once

#include "pg_regex_raw.hpp"

#include <memoria/sql/json.hpp>
#include <memoria/sql/text_pool.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {
class TimeZone;
struct Notice;
}

namespace memoria::sql::jsonpath {

enum class Jpi: int32_t {
    null_, string, numeric, boolean, and_, or_, not_, is_unknown, equal, not_equal, less, greater,
    less_or_equal, greater_or_equal, add, sub, mul, div, mod, plus, minus, any_array, any_key,
    index_array, any, key, current, root, variable, filter, exists, type, size, abs, floor, ceiling,
    double_, datetime, keyvalue, subscript, last, starts_with, like_regex, bigint, boolean_m, date,
    decimal, integer, number, string_func, time, time_tz, timestamp, timestamp_tz, str_replace,
    str_lower, str_upper, str_ltrim, str_rtrim, str_btrim, str_initcap, str_split_part,
    seq,   // Memoria's: a chain of items
};

// like_regex's flags (JSP_REGEX_*).
inline constexpr int32_t RegexIcase = 1, RegexDotall = 2, RegexMline = 4, RegexWspace = 8, RegexQuote = 16;

// jsonpath_gram.y's jspConvertRegexFlags: like_regex's flags as the regex
// engine's (docs/sql-regex-design.md, R2; `x` refused by the parser before).
inline int like_regex_cflags(int64_t flags) noexcept
{
    namespace f = pgre_raw;
    int c = f::ADVANCED;
    if (flags & RegexIcase) c |= f::ICASE;
    if (flags & RegexQuote) {
        c &= ~f::ADVANCED;
        c |= f::QUOTE;
    }
    else {
        if (!(flags & RegexDotall)) c |= f::NLSTOP;
        if (flags & RegexMline) c |= f::NLANCH;
    }
    return c;
}
// `last` in .**{m to n}.
inline constexpr int64_t AnyLast = 0xFFFFFFFFll;


// A path run over a jsonb (J3.2, PostgreSQL's executeJsonPath): its status and, when
// asked for, the items it found (jsonb images, PostgreSQL's JsonbValueToJsonb).
struct Run {
    enum class Status: uint8_t { ok, not_found, error };
    Status status = Status::not_found;
    std::vector<std::string> items;
    // jsonb_path_match's: the single item a boolean (1, 0) or null (-1); nullopt otherwise.
    std::optional<int> single_bool;
    // Of each item (Want::items), a datetime's value when it is one (J4.2: JSON_VALUE
    // makes it its SQL type's, not its JSON text's).
    struct Datetime {
        uint8_t type;    // dch::Datetime::Type: date, time, timetz, timestamp, timestamptz
        int64_t value;   // days; a time's microseconds; a timetz's local time; a timestamp's; a timestamptz's UTC
        int32_t east;
    };
    std::vector<std::optional<Datetime>> datetimes;
};

// A variable of a datetime type (SQL/JSON's PASSING, J4.2): an item of its own kind,
// not its text (PostgreSQL's JsonItemFromDatum).
struct DatetimeVar {
    std::string name;
    Run::Datetime value;
};

// `vars`: a jsonb image, empty for none. `throw_errors`: not `silent`. `want`: the
// items, an array of them (jsonb_path_query_array's: Run::items its one image) or
// only whether there is one.
enum class Want: uint8_t { status, items, array };
// The session's state a run needs (J3.3): its time zone (UTC when none) and
// whether the path may use it (the *_tz functions'), a sink of warnings.
struct Env {
    const TimeZone* zone{};
    bool use_tz{};
    std::vector<Notice>* notices{};
    const std::vector<DatetimeVar>* datetime_vars{};
};
Expected<Run> run(std::string_view target, std::string_view path, std::string_view vars, bool throw_errors, Want want,
                  const Env& env = {});

}
