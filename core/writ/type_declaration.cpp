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

// ADR 0062 R11g: datatype declarations parsed by Writ/C++.

#include <memoria/core/reflection/reflection.hpp>
#include <memoria/core/error.hpp>

#include <logos/writ/datatype.hpp>

#include <string>
#include <unordered_map>

namespace memoria {

Expected<U8String> normalize_type_declaration(U8StringView type_decl) {
    auto dt = logos::writ::datatype::Datatype::parse(std::string_view(type_decl.data(), type_decl.size()));
    if (!dt) {
        return make_error(ErrorCode::PARSE_ERROR, "not a datatype declaration: {}", dt.error());
    }
    return U8String(dt->to_cxx_string());
}

Expected<TypeDeclarationForms> type_declaration_forms(U8StringView type_decl)
{
    // Parsed once a text a thread (C19 of docs/sql-engine-design.md: a
    // container's find made and parsed its type's signature every time, ~100,000
    // instructions); a bounded cache, emptied when full.
    thread_local std::unordered_map<std::string, TypeDeclarationForms> cache;
    const std::string key(type_decl.data(), type_decl.size());
    if (auto it = cache.find(key); it != cache.end()) {
        return it->second;
    }
    auto dt = logos::writ::datatype::Datatype::parse(std::string_view(key));
    if (!dt) {
        return make_error(ErrorCode::PARSE_ERROR, "not a datatype declaration: {}", dt.error());
    }
    TypeDeclarationForms forms{U8String(dt->to_cxx_string()), U8String(dt->to_string())};
    if (cache.size() >= 4096) {
        cache.clear();
    }
    cache.emplace(key, forms);
    return forms;
}

Expected<U8String> type_declaration_text(U8StringView type_decl) {
    auto dt = logos::writ::datatype::Datatype::parse(std::string_view(type_decl.data(), type_decl.size()));
    if (!dt) {
        return make_error(ErrorCode::PARSE_ERROR, "not a datatype declaration: {}", dt.error());
    }
    return U8String(dt->to_string());
}

}
