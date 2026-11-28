
// Copyright 2011-2025 Victor Smirnov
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



#include <memoria/core/strings/string.hpp>

#include <memoria/core/flat_map/flat_hash_map.hpp>
#include <memoria/core/reflection/reflection.hpp>

#include <memoria/core/tools/generic_error.hpp>


#include <memoria/core/reflection/type_signature.hpp>

#include <memoria/core/tools/sha256.hpp>


#include <memory>

namespace memoria {

using TypeCodeMap = ska::flat_hash_map<UID256, std::shared_ptr<TypeReflection>>;

namespace {

TypeCodeMap& type_code_map() {
    static TypeCodeMap map;
    return map;
}

}

Expected<TypeReflection*> get_type_reflection(const UID256& type_hash)
{
    const auto& map = type_code_map();

    auto ii = map.find(type_hash);
    if (ii != map.end()) {
        return ii->second.get();
    }
    return make_error(ErrorCode::NOT_FOUND, "no type with type code {} is registered", type_hash);
}

bool has_type_reflection(const UID256& type_hash)
{
    return type_code_map().find(type_hash) != type_code_map().end();
}

void register_type_reflection(const UID256& type_code, TypeReflection& type_reflection) {
    type_code_map()[type_code] = type_reflection.shared_from_this();
}

void register_type_reflection_256(TypeReflection& type_reflection) {
    // A C++ type name: one Writ can't parse is a programming error.
    register_type_reflection(value_or_terminate(compute_full_type_hash(type_reflection.str())), type_reflection);
}

Expected<TypeReflection*> get_type_reflection(const TypeSignature& typedecl) {
    UID256 hash = compute_full_type_hash_normalized(typedecl.name());
    MEMORIA_TRY_CONTEXT(TypeReflection* reflection, get_type_reflection(hash), "type {}", typedecl.name());
    return reflection;
}

Expected<UID256> compute_full_type_hash(U8StringView type_decl) {
    LOGOS_TRY(U8String normalized, normalize_type_declaration(type_decl));
    return compute_full_type_hash_normalized(normalized);
}

// The 32 hash bytes as four little-endian 64-bit atoms.
UID256 compute_full_type_hash_normalized(U8StringView normalized) {
    const Sha256::Digest hash_buf = Sha256::hash(std::string_view(normalized.data(), normalized.size()));

    UID256 uid;
    auto atoms = uid.atoms();
    for (int atom = 0; atom < 4; atom++) {
        atoms[atom] = 0;
        for (size_t c = 0; c < 8; c++) {
            atoms[atom] |= ((uint64_t)hash_buf[c + atom * 8]) << (c * 8);
        }
    }
    uid.set_type(UID256::Type::TYPE1);
    return uid;
}

}
