
// Copyright 2022 Victor Smirnov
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

#include <memoria/core/error.hpp>
#include <memoria/core/tools/uid_256.hpp>
#include <memoria/core/tools/any.hpp>
#include <memoria/core/strings/u8_string.hpp>
#include <memoria/core/tools/type_name.hpp>

#include <memory>
#include <typeinfo>

namespace memoria {

class TypeSignature;

// A datatype declaration's canonical text (its to_cxx_string, ADR 0062 R11g);
// ErrorCode::PARSE_ERROR when `type_decl` is not one.
Expected<U8String> normalize_type_declaration(U8StringView type_decl);
// The SHA-256 of the canonical text: of `type_decl` normalized first, or of
// `normalized`, already canonical, as it is.
Expected<UID256> compute_full_type_hash(U8StringView type_decl);
UID256 compute_full_type_hash_normalized(U8StringView normalized);

// The declaration's text with its constructor arguments (to_string): what a
// container type with runtime parameters is made from.
Expected<U8String> type_declaration_text(U8StringView type_decl);

// Both forms of a declaration (normalize_type_declaration's and
// type_declaration_text's) from one parse, cached per thread by the text.
struct TypeDeclarationForms {
    U8String normalized;
    U8String text;
};
Expected<TypeDeclarationForms> type_declaration_forms(U8StringView type_decl);

// A container type's declaration from an instance of it, and the instance
// from the declaration: the C++ type's name, and a default instance. A type
// with runtime parameters (the key type of Map<WritKey, V>) spells them as
// constructor arguments, which the canonical name drops: its factory is
// found by the name, its instance made from the declaration.
template <typename T>
struct TypeDeclText {
    static U8String text(const T&) {
        return TypeNameFactory<T>::name();
    }

    static T make(const TypeSignature&) {
        return T{};
    }
};

// Registers Uid256 and Uid64 as Writ user datatypes (tools/writ_datatypes.hpp).
void register_writ_datatypes();

// A container type's reflection: its canonical name and a factory of its C++
// instance, found by the SHA-256 of the name (ADR 0062 R11h: what Hermes's
// hooks left).
class TypeReflection: public std::enable_shared_from_this<TypeReflection> {
public:
    virtual ~TypeReflection() noexcept = default;

    virtual const std::type_info& type_info() const noexcept = 0;
    virtual U8String str() const = 0;

    virtual Any create_cxx_instance(const TypeSignature&) = 0;
};

template <typename T>
class CtrTypeReflectionImpl: public TypeReflection {
public:
    const std::type_info& type_info() const noexcept override {
        return typeid(T);
    }

    U8String str() const override {
        return TypeNameFactory<T>::name();
    }

    Any create_cxx_instance(const TypeSignature& signature) override {
        return Any(TypeDeclText<T>::make(signature));
    }
};

// ErrorCode::NOT_FOUND when no type with this hash is registered.
Expected<TypeReflection*> get_type_reflection(const UID256& type_hash);
bool has_type_reflection(const UID256& type_hash);

void register_type_reflection(const UID256& type_code, TypeReflection& type_reflection);
void register_type_reflection_256(TypeReflection& type_reflection);

// The reflection of a container type, by its signature; ErrorCode::NOT_FOUND
// when the type is not registered. (Not Expected<Any>: std::expected<std::any>
// does not compile, std::any being constructible from the expected itself.)
Expected<TypeReflection*> get_type_reflection(const TypeSignature& typedecl);

template <typename T>
void register_ctr_type_reflection()
{
    auto timpl = std::make_shared<CtrTypeReflectionImpl<T>>();
    register_type_reflection_256(*timpl);
}

}
