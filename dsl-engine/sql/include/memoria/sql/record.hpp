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

// Anonymous records (docs/sql-pg-compat-design.md, P2): `Value{type: record}`
// whose `s` is its fields' bytes, self-describing:
//
//   [u32 n] then n fields: [u8 the field's TypeId] and the value as an array's
//   element (memoria/sql/array.hpp, detail::put_value)
//
// The fields' names are the bound expression's, not the value's. Laws
// (tests/unit/sql_array_test.cpp): built then read gives the fields; compare
// is field by field, NULL after values; equal records hash equal.

#include <memoria/sql/value.hpp>

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

std::string make_record(std::span<const Value> fields);
// The fields (strings are views into `bytes`); empty when they are not a record.
std::vector<Value> record_fields(std::string_view bytes);

// PostgreSQL's record_out: (1,"a b",), a field quoted when empty or with
// (),"\ or white space, " and \ doubled in it.
std::string format_record(std::string_view bytes);
int compare_records(std::string_view a, std::string_view b) noexcept;
uint64_t hash_record(std::string_view a) noexcept;

// A record's shape: its fields' names and types, where the binder knows them
// (ROW(...)'s f1, f2, ...; a function's result, _pg_expandarray's x, n). Interned
// for the process: `SqlType{record, mod}` names one by `mod` (-1: none known),
// so that it goes with a column through plans and subqueries. Equal shapes,
// equal ids; an id stays valid.
struct RecordField {
    std::string name;
    SqlType type;
};

int32_t record_shape(std::span<const RecordField> fields);
// Its fields; empty for -1.
std::span<const RecordField> record_shape_fields(int32_t id);

// G3c (docs/sql-pg-gaps-design.md): a composite type's shape names the type:
// its OIDs and its name as format_type shows it. Two types of the same fields
// are two shapes. An anonymous shape's name is null.
struct RecordName {
    uint32_t oid{};
    uint32_t array_oid{};
    std::string name;
    bool in_public{};   // public's (visible_type_name)
};
int32_t record_shape(std::span<const RecordField> fields, const RecordName& name);
const RecordName* record_shape_name(int32_t id);

// PostgreSQL's record_in: "(a,,"b c")" as its fields' texts (an empty unquoted
// field: NULL); an error (22P02 malformed record literal) when it is not one.
Expected<std::vector<std::optional<std::string>>> parse_record_text(std::string_view text);

}
