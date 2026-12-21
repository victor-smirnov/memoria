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

// JSON for datascope: requests are read with Writ's text_parse (SDN is a superset of
// JSON), responses are written by JsonWriter.

#include <memoria/introspect/value.hpp>

#include <logos/writ/document.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::datascope {

// Appends compact JSON to a string. Commas are placed by the writer; a key() must
// precede each value inside an object. Strings are escaped per RFC 8259 (", \ and
// control characters; other characters are written as UTF-8), and invalid UTF-8 is
// replaced by U+FFFD so the output is always valid JSON. Non-finite reals are null.
class JsonWriter {
public:
    JsonWriter& begin_object();
    JsonWriter& end_object();
    JsonWriter& begin_array();
    JsonWriter& end_array();
    JsonWriter& key(std::string_view k);

    JsonWriter& null();
    JsonWriter& value(bool v);
    JsonWriter& value(std::int64_t v);
    JsonWriter& value(std::uint64_t v);
    JsonWriter& value(int v) { return value(static_cast<std::int64_t>(v)); }
    JsonWriter& value(double v);
    JsonWriter& value(std::string_view v);
    JsonWriter& value(const char* v) { return value(std::string_view(v)); }
    JsonWriter& value(const std::string& v) { return value(std::string_view(v)); }

    // A relation value: integer and real as numbers, text and identifier as strings,
    // bytes as a lowercase hex string, null as null.
    JsonWriter& value(const introspect::Value& v);

    // A parsed Writ value as JSON (null, bool, numbers, strings, arrays, maps).
    JsonWriter& value(const logos::writ::Object& o);

    // A JSON text written as is (it must be one complete JSON value).
    JsonWriter& raw(std::string_view json);

    const std::string& str() const noexcept { return out_; }
    std::string take() noexcept { return std::move(out_); }

private:
    void before_value();

    std::string out_;
    // One entry per open container: true while it has no element yet.
    std::vector<bool> first_;
    bool after_key_ = false;
};

// `s` as a JSON string literal, quotes included.
std::string json_quote(std::string_view s);

// A parsed JSON document (Writ). parse_json() returns nullopt and sets `error` when
// the text is not valid; the parser accepts SDN, a superset of JSON (unquoted keys,
// NaN, typed literals), which a JSON-RPC peer never sends.
struct JsonDoc {
    logos::writ::WritCtr doc;
    logos::writ::Object root() const { return doc.root_object(); }
};

std::optional<JsonDoc> parse_json(std::string_view text, std::string* error = nullptr);

}
