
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


#pragma once

#include <memoria/core/types.hpp>

#include <memoria/core/types/typelist.hpp>
#include <memoria/core/tools/bitmap.hpp>
#include <memoria/core/meta/type_hash.hpp>

#include <fmt/format.h>

#include <tuple>

namespace memoria {

struct TypeHashes {
    enum {SCALAR = 1, ARRAY, CONST_VALUE};
};

// Type Code value 0 means 'no code'

template <> struct TypeHash<int8_t>:    UInt64Value<1> {};
template <> struct TypeHash<uint8_t>:   UInt64Value<2> {};
template <> struct TypeHash<int16_t>:   UInt64Value<3> {};
template <> struct TypeHash<uint16_t>:  UInt64Value<4> {};
template <> struct TypeHash<int32_t>:   UInt64Value<5> {};
template <> struct TypeHash<uint32_t>:  UInt64Value<6> {};
template <> struct TypeHash<int64_t>:   UInt64Value<7> {};
template <> struct TypeHash<uint64_t>:  UInt64Value<8> {};
template <> struct TypeHash<float>:     UInt64Value<9> {};
template <> struct TypeHash<double>:    UInt64Value<10> {};
template <> struct TypeHash<void>:      UInt64Value<11> {};

// Core datatypes: 20 - 44 (the datatype catalog, memoria/core/datatypes/catalog.hpp)


// The hash of a sequence of values (meta::type_hash), for TypeHash
// specializations of templates: the template's own number first, then the
// hashes or values of its arguments.
template <uint64_t Base, uint64_t ... Values>
constexpr uint64_t HashHelper = meta::type_hash({Base, Values...});


template <typename T, T V>
struct TypeHash<ConstValue<T, V>> {
    static constexpr uint64_t Value = HashHelper<TypeHashV<T>, TypeHashes::CONST_VALUE, V>;
};


template <typename T, size_t Size>
struct TypeHash<T[Size]> {
    static constexpr uint64_t Value = HashHelper<TypeHashV<T>, TypeHashes::ARRAY, Size>;
};


}
