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

// The state of Datalog's functors over a program's run (5.5).

#pragma once

#include <memoria/sql/value.hpp>

#include <cstdint>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace memoria::sql {

struct TextHash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};

struct DlState {
    int64_t autoinc{};

    // match's patterns, compiled once; nullopt for a malformed one.
    std::unordered_map<std::string, std::optional<std::regex>, TextHash, std::equal_to<>> regexes;

    // ord's ordinals: a symbol's number in the order the program first saw it,
    // as Soufflé's symbol table numbers it. Only the input's symbols (facts,
    // the program's constants) are numbered up front; another is numbered when
    // ord first asks for it. The symbols themselves are values in batches.
    std::unordered_map<std::string, int64_t, TextHash, std::equal_to<>> ordinals;

    const std::regex* regex(std::string_view pattern)
    {
        auto it = regexes.find(pattern);
        if (it == regexes.end()) {
            std::optional<std::regex> re;
            try {
                re.emplace(std::string(pattern));
            }
            catch (const std::regex_error&) {
            }
            it = regexes.emplace(std::string(pattern), std::move(re)).first;
        }
        return it->second ? &*it->second : nullptr;
    }

    int64_t ordinal(std::string_view s)
    {
        auto it = ordinals.find(s);
        if (it == ordinals.end()) {
            it = ordinals.emplace(std::string(s), int64_t(ordinals.size())).first;
        }
        return it->second;
    }
};

// The values' text as Soufflé writes and reads them (5.5).
std::string dl_format(const Value& v);
std::optional<Value> dl_parse(TypeId t, std::string_view text);

}
