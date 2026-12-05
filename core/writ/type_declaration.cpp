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

namespace memoria {

Expected<U8String> normalize_type_declaration(U8StringView type_decl) {
    auto dt = logos::writ::datatype::Datatype::parse(std::string_view(type_decl.data(), type_decl.size()));
    if (!dt) {
        return make_error(ErrorCode::PARSE_ERROR, "not a datatype declaration: {}", dt.error());
    }
    return U8String(dt->to_cxx_string());
}

Expected<U8String> type_declaration_text(U8StringView type_decl) {
    auto dt = logos::writ::datatype::Datatype::parse(std::string_view(type_decl.data(), type_decl.size()));
    if (!dt) {
        return make_error(ErrorCode::PARSE_ERROR, "not a datatype declaration: {}", dt.error());
    }
    return U8String(dt->to_string());
}

}
