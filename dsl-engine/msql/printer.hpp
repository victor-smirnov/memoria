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

// Results as psql prints them (docs/msql-design.md, M5): aligned (the
// default), expanded records (\x), unaligned (-A), CSV, JSON. The outputs are
// psql's byte for byte (tests/msql: compared with psql's own).

#include "connection.hpp"

#include <ostream>
#include <string>

namespace memoria::msql {

enum class Format { aligned, unaligned, csv, json };

struct PrintOptions {
    Format format{Format::aligned};
    bool expanded{};          // \x
    bool tuples_only{};       // \t, -t: no header, no footer
    std::string null_text;    // \pset null
    std::string field_sep{"|"};   // unaligned's
    std::string title;        // printed above an aligned table, centered
    bool footer{true};
};

// A table's lines (a result with rows); the command tag is the caller's.
void print_result(const ResultSet& rs, const PrintOptions& o, std::ostream& out);

// psql's right alignment: the numeric types.
bool is_numeric_oid(uint32_t oid) noexcept;

// The columns a string takes on a terminal (UTF-8; East Asian wide: 2).
size_t display_width(std::string_view s) noexcept;

}
