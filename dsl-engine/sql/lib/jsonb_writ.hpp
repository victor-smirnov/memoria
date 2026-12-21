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

// jsonb's Writ values (docs/sql-json-design.md, R2): reading an image in
// place, writing a new one. Only with the Logos the probes name.

#pragma once

#include <memoria/sql/json.hpp>
#include <memoria/sql/numeric.hpp>

#include <memoria/core/tools/writ_documents.hpp>

#include <logos/writ/clone.hpp>
#include <logos/writ/document.hpp>

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(LOGOS_WRIT_ORDERED_MAP) && defined(LOGOS_WRIT_VARIABLE_USER_DATATYPES)

#include <logos/writ/arena_string.hpp>
#include <logos/writ/object_array.hpp>
#include <logos/writ/ordered_map.hpp>

namespace memoria::sql::jsonb_writ {

namespace lw = logos::writ;

enum class Kind: uint8_t { null, string, number, boolean, array, object };   // PostgreSQL's order of types

Kind kind_of(lw::AnyVal v) noexcept;
std::string_view str_of(lw::AnyVal v) noexcept;
const lw::ObjectArray* arr_of(lw::AnyVal v) noexcept;
const lw::OrderedMap* map_of(lw::AnyVal v) noexcept;
Numeric num_of(lw::AnyVal v) noexcept;   // a view into the value's bytes

// PostgreSQL's text of a value (jsonb_out's).
void out_value(std::string& out, lw::AnyVal v);

// The root of a jsonb's image; `buffer` holds the image when it is not 8-aligned.
Expected<lw::AnyVal> root_of(std::string_view image, std::vector<uint64_t>& buffer);

// A new jsonb: values built in, or copied into, one document, its image at the end.
class Writer {
public:
    static Expected<Writer> make(size_t capacity);

    Expected<lw::AnyVal> copy(lw::AnyVal src);   // a value of another document
    Expected<lw::AnyVal> string(std::string_view s);
    Expected<lw::AnyVal> number(const Numeric& n);
    static lw::AnyVal boolean(bool b) noexcept;
    Expected<lw::AnyVal> array(std::span<const lw::AnyVal> xs);   // values of this document
    // Pairs of this document's values, any order; the last of equal keys wins.
    Expected<lw::AnyVal> object(std::span<const std::pair<std::string_view, lw::AnyVal>> pairs);

    Expected<std::string> image(lw::AnyVal root);

private:
    explicit Writer(lw::WritCtr&& doc);

    lw::WritCtr doc_;
    std::unique_ptr<lw::DeepCopyState> st_;
    std::string bytes_;
};

// A value of a document as a jsonb image of its own.
Expected<std::string> image_of(lw::AnyVal v);

}

#endif
