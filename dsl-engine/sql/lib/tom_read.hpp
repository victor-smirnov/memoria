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

// Reading a parse's Writ TOM tree (docs/sql-engine-design.md, 6.7): the parsers
// generated in peg_gen's AST mode return their nodes as tiny object maps keyed by
// the grammar's %fields, the node's code (%nodes) in the map's schema type code;
// a token as an interned string of its text; a repetition as an array.

#pragma once

#include <logos/writ/view.hpp>

#include <cstdint>
#include <string_view>
#include <vector>

namespace memoria::sql::tom {

using logos::writ::AnyVal;

inline const logos::writ::TinyObjectMap* map_of(AnyVal v) noexcept
{
    return logos::writ::is_ref_of(v, logos::writ::tc::TINYMAP)
               ? reinterpret_cast<const logos::writ::TinyObjectMap*>(v.resolve())
               : nullptr;
}

// A node's code; -1 for anything else (a token's text, an array, null).
inline int32_t code(AnyVal v) noexcept
{
    const auto* m = map_of(v);
    return m ? int32_t(uint32_t(m->schema_type_code())) : -1;
}

inline AnyVal get(AnyVal v, uint8_t key) noexcept
{
    const auto* m = map_of(v);
    return m ? m->get(key) : AnyVal{};
}

inline bool has(AnyVal v, uint8_t key) noexcept
{
    return !get(v, key).is_null();
}

// A token's text; empty for anything else.
inline std::string_view text(AnyVal v) noexcept
{
    if (!logos::writ::is_ref_of(v, logos::writ::tc::STRING)) return {};
    return reinterpret_cast<const logos::writ::ArenaString*>(v.resolve())->view();
}

// An array's elements, nulls skipped; none for anything else.
inline std::vector<AnyVal> elements(AnyVal v)
{
    std::vector<AnyVal> r;
    if (logos::writ::is_ref_of(v, logos::writ::tc::ARRAY)) {
        const auto* a = reinterpret_cast<const logos::writ::ObjectArray*>(v.resolve());
        for (uint64_t i = 0; i < a->size(); i++) {
            AnyVal x = a->get(i);
            if (!x.is_null()) r.push_back(x);
        }
    }
    return r;
}

// A node's place: SRC_SPAN (`key`), the first byte's offset << 23 | the length.
inline uint64_t span(AnyVal v, uint8_t key) noexcept
{
    AnyVal s = get(v, key);
    return s.is_value() ? uint64_t(s.as_value<int64_t>()) : 0;
}

inline size_t span_start(uint64_t span) noexcept { return size_t(span >> 23); }

// The length; a saturated one (8 MiB) is unknown, size_t(-1).
inline size_t span_length(uint64_t span) noexcept
{
    constexpr uint64_t max = (uint64_t(1) << 23) - 1;
    return (span & max) == max ? size_t(-1) : size_t(span & max);
}

}
