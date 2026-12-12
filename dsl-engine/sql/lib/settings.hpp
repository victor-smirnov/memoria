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

// PostgreSQL's run-time parameters the engine knows (SET, RESET, SHOW; the
// startup message's; msqld's ParameterStatus: docs/msql-design.md, M3, M4).
// search_path is the storage's (it binds names); the others are texts.

#include <memoria/core/error.hpp>

#include <span>
#include <string>
#include <string_view>

namespace memoria::sql {

struct ParamDef {
    enum class Kind {
        any,        // any text is kept and shown (application_name, extra_float_digits, ...)
        fixed,      // read only: SET fails (server_version, ...)
        one_of,     // the values the engine follows, compared ignoring case; the first is shown
        timezone,   // PostgreSQL's zones (timezone.hpp); timestamptz is shown in UTC (msql-design M4)
        boolean,    // on or off, PostgreSQL's spellings of them (true, yes, 1, ...); the engine does not read it
        // PostgreSQL's parse_int, parse_real, enum (Q-R27: any text was kept):
        integer,    // an integer in [min, max], in `unit` (a number with a unit's name converted); shown in the largest unit that divides it
        real,       // a number in [min, max]
        enumeration,   // one of `accepted`, ignoring case; shown as written there
    };
    // An integer's unit (GUC_UNIT_*): its base, the units a value may name.
    enum class Unit { none, ms, kB, blocks };
    std::string_view name;          // as PostgreSQL spells it (DateStyle)
    std::string_view value;         // the default
    Kind kind{};
    bool reported{};                // in ParameterStatus
    std::span<const std::string_view> accepted{};   // one_of's, enumeration's
    Unit unit{};
    double min{}, max{};
};

// By name ignoring case; nothing for an unknown one.
const ParamDef* find_param(std::string_view name);
std::span<const ParamDef> params();

// The value SET stores (one_of's normalized), or the error PostgreSQL gives.
Expected<std::string> check_setting(const ParamDef& p, std::string_view value);

// application_name as PostgreSQL keeps it: non-printable bytes as \xNN, 63 bytes.
std::string clean_application_name(std::string_view value);

}
