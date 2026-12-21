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

// Query output of the datascope CLI: an aligned table, JSON lines or CSV.

#include <memoria/introspect/catalog.hpp>

#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::datascope {

enum class Format { table, jsonl, csv };

std::optional<Format> parse_format(std::string_view name);
std::string_view to_string(Format f) noexcept;

// Receives one statement's result: columns(), then row() per row, then end().
//
//   table: a header, a rule and the rows, columns padded to their widest cell
//          (numbers right-aligned, NULL for null, control characters escaped),
//          then "(N rows)"; the rows are buffered until end()
//   jsonl: one JSON object per row, keyed by column name (a repeated name gets a
//          ":2", ":3" suffix); bytes as hex strings
//   csv:   RFC 4180, a header line, null as an empty field, bytes as x'..'
class ResultPrinter {
public:
    virtual ~ResultPrinter() = default;
    virtual void columns(const std::vector<std::string>& names) = 0;
    virtual void row(const std::vector<introspect::Value>& values) = 0;
    virtual void end() = 0;
};

std::unique_ptr<ResultPrinter> make_printer(Format f, std::ostream& out);

// A relation's schema as text: name, doc, columns (type, doc) and access patterns.
void describe(const introspect::Relation& r, std::ostream& out);

}
