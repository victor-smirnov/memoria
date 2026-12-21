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

// JSON text, PostgreSQL's (docs/sql-json-design.md, R1, R4): its lexer and
// recursive descent (src/common/jsonapi.c) with its errors — "invalid input
// syntax for type json" (22P02) or "unsupported Unicode escape sequence"
// (22P05), the DETAIL and the CONTEXT ("JSON data, line N: ...") of
// PostgreSQL's — and json's text written as PostgreSQL writes it.

#pragma once

#include <memoria/sql/numeric.hpp>
#include <memoria/sql/text_pool.hpp>

#include <memoria/core/error.hpp>

#include <string>
#include <string_view>

namespace memoria::sql {

enum class JsonScalar: uint8_t { string, number, true_, false_, null };

// What a parse tells (PostgreSQL's JsonSemAction). An error a handler returns
// ends the parse with it.
class JsonEvents {
public:
    virtual ~JsonEvents() = default;
    virtual Expected<void> object_start() { return {}; }
    virtual Expected<void> object_end() { return {}; }
    virtual Expected<void> array_start() { return {}; }
    virtual Expected<void> array_end() { return {}; }
    // A field's name, its escapes decoded (with `decode`; else its raw text).
    virtual Expected<void> key(std::string_view) { return {}; }
    // A scalar: a string decoded (with `decode`; else its raw text between the
    // quotes), a number's text as written, true, false, null.
    virtual Expected<void> scalar(JsonScalar, std::string_view) { return {}; }
    // After a value (a scalar or a whole object or array): its text as
    // written, without the whitespace around it. Off unless wants_raw().
    virtual bool wants_raw() const { return false; }
    virtual Expected<void> raw(std::string_view) { return {}; }
};

// Parses `text`. `decode`: PostgreSQL's need_escapes — strings are decoded,
// and \u escapes checked (surrogate pairs, \u0000 refused): jsonb's and
// the functions'; json's input checks only the syntax. `events` may be null.
Expected<void> json_parse(std::string_view text, JsonEvents* events, bool decode);

// `s` as a JSON string, quoted (PostgreSQL's escape_json).
void json_escape(std::string& out, std::string_view s);

// jsonb (R2): a Writ document's image. Needs the ordered Writ map and
// variable-size user datatypes of Logos (jsonb_supported(); else 0A000).
bool jsonb_supported() noexcept;
// numeric in Writ documents: Memoria's user datatype (numeric.hpp's bytes),
// registered once.
inline constexpr uint64_t WritNumericCode = (uint64_t(1) << 32) + 0x6E756D65726963ull;   // + "numeric"
Expected<void> register_writ_numeric();
// jsonb_in: PostgreSQL's input (keys unique, the last kept, in jsonb's order).
Expected<std::string> jsonb_in(std::string_view text);
// jsonb_out: JsonbToCString's text.
Expected<std::string> jsonb_out(std::string_view image);
// compareJsonbContainers' order; equal values hash equal.
int jsonb_compare(std::string_view a, std::string_view b) noexcept;
uint64_t jsonb_hash(std::string_view a) noexcept;
// A jsonb's T3 key bytes after its code (docs/sql-gin-design.md, G1): the tokens of
// compareJsonbContainers' walk, ordered as it orders them.
void jsonb_key_append(std::string_view image, std::string& out);

// A jsonb's top-level value, a scalar's (jsonb's casts to numbers and
// boolean: PostgreSQL's jsonb_numeric, jsonb_bool, ...). `kind` is
// PostgreSQL's word for it: "null", "string", "numeric", "boolean", "array",
// "object". A number's digits are kept in `pool`.
struct JsonbScalar {
    std::string_view kind;
    Numeric n{};
    bool b{};
};
Expected<JsonbScalar> jsonb_scalar(std::string_view image, TextPool& pool);

// jsonpath (J3.1): a Writ document's image (lib/jsonpath.hpp). jsonpath_in is
// PostgreSQL's parse with its errors (42601 "... of jsonpath input", 22P02 for an
// empty path); jsonpath_out printJsonPathItem's text.
Expected<std::string> jsonpath_in(std::string_view text);
Expected<std::string> jsonpath_out(std::string_view image);

}
