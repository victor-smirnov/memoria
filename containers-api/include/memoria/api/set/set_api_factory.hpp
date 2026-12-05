
// Copyright 2019-2025 Victor Smirnov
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

#include <memoria/core/datatypes/traits.hpp>

#include <memoria/core/reflection/typehash.hpp>
#include <memoria/core/reflection/type_signature.hpp>
#include <memoria/api/common/ctr_api_btss.hpp>
#include <memoria/api/common/ctr_input_btss.hpp>
#include <memoria/api/common/writ_key_input.hpp>

namespace memoria {

template <typename Key>
class Set {
    Key key_;
public:
    Set(): key_() {}
    Set(Key key):
        key_(key)
    {}

    const Key& key() const {return key_;}
};

template <typename Key, typename Profile>
struct ICtrApiTypes<Set<Key>, Profile> {
    using CtrInputBuffer = BatchDTBuffer<Key>;
};

// A Set of Writ keys is declared with its key type:
// memoria::Set<memoria::WritKey(20ull)>.
template <>
struct TypeDeclText<Set<WritKey>> {
    static U8String text(const Set<WritKey>& set) {
        return format_u8("memoria::Set<{}>", writ_key_declaration(set.key()));
    }

    static Set<WritKey> make(const TypeSignature& signature) {
        return Set<WritKey>(value_or_throw(writ_key_of_declaration(signature.declaration(), 0)));
    }
};


template <typename Key>
struct TypeHash<Set<Key>>: UInt64Value<
    HashHelper<1101, TypeHashV<Key>>
> {};

template <typename Key>
struct DataTypeTraits<Set<Key>> {
    using CxxType   = EmptyType;
    using InputView = EmptyType;
    using Ptr       = EmptyType*;


};

}
