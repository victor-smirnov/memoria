// Copyright 2019 Victor Smirnov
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

#include <memoria/core/types.hpp>

#include <memoria/core/memory/smart_ptrs.hpp>
#include <memoria/core/strings/string.hpp>
#include <memoria/core/strings/string_buffer.hpp>
#include <memoria/core/tools/type_name.hpp>

#include <memoria/core/types/typelist.hpp>
#include <memoria/core/memory/memory.hpp>

#include <memoria/core/reflection/reflection.hpp>



#include <unordered_map>

namespace memoria {

// A container's type declaration in its canonical text: the declaration's
// to_cxx_string (ADR 0062 R11g). A container factory is found by this text and
// its instance by the text's hash, so make_normalized is the only way to make one.
// The declaration itself, with constructor arguments (the runtime parameters of
// a type, TypeDeclText), is kept too.
class TypeSignature {
    U8String name_;
    U8String declaration_;

    TypeSignature(U8String name, U8String declaration):
        name_(std::move(name)), declaration_(std::move(declaration))
    {}

public:
    const U8String& name() const {
        return name_;
    }

    // The declaration's to_string: constructor arguments kept.
    const U8String& declaration() const {
        return declaration_;
    }

    bool equals(const TypeSignature& other) const {
        return name_ == other.name_;
    }

    bool operator==(const TypeSignature& other) const {
        return name_ == other.name_;
    }

    // ErrorCode::PARSE_ERROR when `str` is not a datatype declaration.
    static Expected<TypeSignature> make_normalized(U8StringView str) {
        LOGOS_TRY(U8String name, normalize_type_declaration(str));
        LOGOS_TRY(U8String declaration, type_declaration_text(str));
        return TypeSignature(std::move(name), std::move(declaration));
    }
};


// The signature of a C++ type. The name comes from the compiler, so a name
// that Writ can't parse is a programming error and terminates.
template<typename T>
TypeSignature make_datatype_signature(T obj)
{
    auto name = TypeDeclText<T>::text(obj);
    return value_or_terminate(TypeSignature::make_normalized(name));
}

template<typename T>
TypeSignature make_datatype_signature()
{
    auto name = TypeNameFactory<T>::name();
    return value_or_terminate(TypeSignature::make_normalized(name));
}

template<typename T>
U8String make_datatype_signature_string()
{
    auto name = TypeNameFactory<T>::name();
    return value_or_terminate(normalize_type_declaration(name));
}

}
