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

// Enum types (docs/sql-pg-gaps-design.md, G3a). A value of one is
// self-describing, so that compare, hash, keys, arrays and records need no
// catalog: `Value{type: enum_}` whose `s` is
//
//   [8 bytes: the label's order key, big-endian, its sign bit flipped] the label
//
// Two values compare as bytes: the key decides (a type's labels have distinct
// keys), as the type's order. The value prints as its label.
//
// A type's description (its OID, name, labels) is interned for the process:
// `SqlType{enum_, mod}` names one by `mod`. Equal descriptions, equal ids;
// an id stays valid (a type changed by ALTER TYPE is a new description).

#include <memoria/sql/types.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

struct EnumLabel {
    int64_t key{};
    std::string label;
    std::string value;   // the value's bytes (enum_value(key, label))
    // H-R3: added by an ALTER TYPE of a transaction not yet committed (the type
    // older): PostgreSQL's unsafe use, its input refused until the commit.
    bool pending{};

    bool operator==(const EnumLabel& o) const noexcept { return key == o.key && label == o.label; }
};

struct EnumDesc {
    uint32_t oid{};          // PostgreSQL's OID of the type
    uint32_t array_oid{};    // of its array type
    std::string name;        // as format_type shows it (qualified outside public)
    bool in_public{};        // public's (qualified while public is off the search path: visible_type_name)
    std::vector<EnumLabel> labels;   // in their order (keys increasing)

    // The label's, or null.
    const EnumLabel* find(std::string_view label) const noexcept;
};

std::string enum_value(int64_t key, std::string_view label);
std::string_view enum_label(std::string_view value) noexcept;
int64_t enum_key(std::string_view value) noexcept;

// The description's id (interned); labels' `value` filled.
int32_t enum_type(EnumDesc d);
// A described type's; a stale or unknown id: an empty one.
const EnumDesc& enum_desc(int32_t id);

// Order keys: a new type's labels at i * Step; one added between two at the
// middle (nullopt: no key between them).
inline constexpr int64_t EnumKeyStep = int64_t(1) << 32;
std::optional<int64_t> enum_key_between(std::optional<int64_t> before, std::optional<int64_t> after) noexcept;

}
