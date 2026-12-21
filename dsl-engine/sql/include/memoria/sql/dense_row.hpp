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

// DenseSQLRow (docs/sql-tables-design.md, T5): a table's row as the heap keeps
// it. 8-aligned words, read in place (unaligned reads: a row's bytes are where
// the container's leaf has them):
//
//   word 0     [16 bits: n, the row's columns][48 bits: the non-null map, columns 0..47]
//   words 1..k the map continued, 64 bits a word (n > 48)
//   slots      a word a non-null column, in column order: a fixed-width value, or
//              a reference [32 bits: the offset in words from the extension's
//              start][1 bit: external (T6)] to the extension
//   extension  the values of variable length, each 8-aligned
//
// The values: boolean 0/1; integers int64; real a float's bits, double precision
// a double's; dates, times and timestamps int64 in the catalog's units (C18);
// numeric 3 words (the 128-bit coefficient; the scale, the kind, the long form
// and its sign: docs/sql-numeric-design.md), a long one's first word its
// digits' size and the digits after the 3 words; interval 2 words (months
// and days as two int32, microseconds); text, varchar, char and bytea a Writ
// string's body (the varint of the length, then the bytes).
//
// Laws (tests/unit/sql_dense_row_test.cpp): a row written then read gives its
// values, NULLs included, for every type and every count of columns; a column
// past the row's n reads its default (ADD COLUMN, T-h).

#include <memoria/sql/value.hpp>

#include <memoria/core/error.hpp>

#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

namespace memoria::sql::dense {

// Whether a type's value is in its slot (else in the extension).
bool in_slot(TypeId t) noexcept;

// Large values (T6, T-g): a row above LargeRow bytes has its largest strings
// and bytes of at least LargeValue bytes moved out, largest first, until it
// is within LargeRow; a moved value's slot is a reference with bit 32 set to
// two words of the extension: the value's RID where it went, its length.
inline constexpr size_t LargeRow = 2048;
inline constexpr size_t LargeValue = 64;

// Where a moved value goes: its RID there. Errors are thrown (the containers').
using PutLarge = std::function<uint64_t (std::span<const uint8_t>)>;
// A moved value read whole: a view valid while the row is being read.
using GetLarge = std::function<Expected<std::string_view> (uint64_t rid, size_t size)>;

// The row's bytes (a multiple of 8) appended to `out`, of `types`' columns;
// with `put`, its large values moved out.
void encode(std::span<const SqlType> types, std::span<const Value> row, std::vector<uint8_t>& out,
            const PutLarge* put = nullptr);

// The size of the row's bytes, nothing moved out.
size_t encoded_size(std::span<const SqlType> types, std::span<const Value> row);

// The row's columns into `row` (its size the types'): a column the row does
// not have reads `missing[c]` (NULL when none); `used` (null: all) the columns
// decoded, the others NULL. Strings are views into `bytes`, moved values
// views `get` gives (a moved value of a column not used is not read).
Expected<void> decode(std::span<const SqlType> types, std::span<const uint8_t> bytes, std::span<Value> row,
                      const std::vector<uint8_t>* used = nullptr, std::span<const Value> missing = {},
                      const GetLarge* get = nullptr);

// The RIDs of the row's moved values, appended to `rids`.
Expected<void> moved_values(std::span<const SqlType> types, std::span<const uint8_t> bytes, std::vector<uint64_t>& rids);

}
