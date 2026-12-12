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

// An index's key (docs/sql-tables-design.md, T3 as revised at T-e): the
// columns' values as bytes whose bytewise order (memcmp, then the shorter
// first) is SQL's order of the values, column after column, the row's RID
// last. The container (a Set<Varchar>) compares keys knowing nothing of their
// types. A column is self-delimiting:
//
//   integers, booleans, dates, times, timestamps, an interval's span:
//              0x80 + n, then the n bytes of the value big-endian (a negative:
//              0x80 - n, then the complement of its magnitude's), n the fewest
//   floats     0x30, then the double's bits big-endian, the sign flipped (a
//              negative: all bits); -0 as 0, NaN above +inf
//   numeric    0x40, a class (0x10 -Infinity, 0x20 negative, 0x30 zero, 0x40
//              positive, 0x50 Infinity, 0x60 NaN); a non-zero value's decimal
//              exponent as an integer and its digits in pairs (+ 1), ended by
//              0x00; a negative's exponent negated, its bytes complemented
//   strings    0x20, the bytes with 0x00 as 0x00 0xFF, then 0x00 0x00
//              (char(n) without its pad; bytea as its bytes)
//   arrays     0x50, the elements' keys, then 0x00 (docs/sql-gin-design.md, G1)
//   jsonb      0x60, the tokens of compareJsonbContainers' walk: an array's 0x90,
//              its count, 0x00 raw scalar / 0x01; an object's 0x91, its count; a
//              key 0x82 and its string; a scalar its rank (null 0x80, string 0x82,
//              number 0x83, boolean 0x84) and its value (G1)
//   NULL       0xF0: after every value (PostgreSQL's NULLS LAST)
//
// Equal SQL values give equal bytes. Every row is in an index, NULLs or not
// (a lookup by the leading columns finds the rows with NULLs after them); no
// equality finds a NULL, and a range stops at it.
//
// Laws (tests/unit/sql_dense_key_test.cpp): the bytes' order is SQL's order
// of the values, of single columns and of tuples; equal values give equal
// bytes; a prefix orders before its extensions; the RID reads back.

#include <memoria/sql/value.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace memoria::sql::dense {

inline constexpr uint8_t NullCode = 0xF0;

// The key bytes of a value, appended (NULL: NullCode).
void key_append(const Value& v, std::string& out);

// An integer's key bytes, appended (the RID's, an interval's span).
void key_append_int(__int128 x, std::string& out);
// A numeric's key, after its type's code (its order is the values').
void key_append_numeric(const Numeric& n, std::string& out);

// The bytes of the column that starts at `at`, or 0 when they are not a
// column (a key cut short, corrupt).
size_t key_column_size(std::string_view key, size_t at) noexcept;

// The integer column that starts at `at`, or nothing.
std::optional<int64_t> key_int(std::string_view key, size_t at) noexcept;

// The key's last column, an integer (the RID), its columns from `at` on: or
// nothing.
std::optional<int64_t> key_rid(std::string_view key, size_t at) noexcept;

}
