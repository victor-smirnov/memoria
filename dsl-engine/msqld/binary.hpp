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

// The engine's values in PostgreSQL's binary formats (docs/msql-design.md, M4):
// what a driver asks for in Bind's format codes. The engine keeps dates, times,
// timestamps and intervals as PostgreSQL does (days and microseconds from
// 2000-01-01), so those are their integers; numeric goes through its text.

#include <memoria/sql/value.hpp>
#include <memoria/core/error.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace memoria::msqld {

// A result column's type OID: the engine's (sql::pg_type_oid); an unresolved
// literal's as text, as PostgreSQL's.
uint32_t result_oid(sql::SqlType t) noexcept;

// A value (not NULL) in the binary format of its type's OID; nothing for a type
// without one here.
std::optional<std::string> to_binary(const sql::Value& v);

// A parameter sent in binary as a value: of the OID's type when the engine
// has it (its strings in `keep`); ErrorCode as 22P03 for malformed bytes or an
// OID without a binary format here.
Expected<sql::Value> from_binary(uint32_t oid, std::string_view bytes, std::string& keep);

// numeric's binary format (base-10000 digits) from and to its text.
std::optional<std::string> numeric_text_to_binary(std::string_view text);
std::optional<std::string> numeric_binary_to_text(std::string_view bytes);

}
