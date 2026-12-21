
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

template <typename Key, typename Value>
class Map {
    Key key_;
    Value value_;
public:
    Map(): key_(), value_() {}

    Map(Key key, Value value):
        key_(key), value_(value)
    {}

    const Key& key() const {return key_;}
    const Value value() const {return value_;}
};

template <typename Key, typename Value>
class MapInputBuffer: public CtrBatchInputBase<TL<TL<
        BatchDTBuffer<Key>,
        BatchDTBuffer<Value>
>>>{
    using Base = CtrBatchInputBase<TL<TL<
        BatchDTBuffer<Key>,
        BatchDTBuffer<Value>
    >>>;
public:
    MapInputBuffer(): Base() {}

    BatchDTBuffer<Key>& keys() {
        return Base::template get<0, 1>();
    }

    const BatchDTBuffer<Key>& keys() const {
        return Base::template get<0, 1>();
    }

    BatchDTBuffer<Value>& values() {
        return Base::template get<0, 2>();
    }

    const BatchDTBuffer<Value>& values() const {
        return Base::template get<0, 2>();
    }
};


template <typename Key, typename Value, typename Profile>
struct ICtrApiTypes<Map<Key, Value>, Profile> {
    using CtrInputBuffer = MapInputBuffer<Key, Value>;
};


// A Map of Writ keys is declared with its key type:
// memoria::Map<memoria::WritKey(20ull), V>.
template <typename Value>
struct TypeDeclText<Map<WritKey, Value>> {
    static U8String text(const Map<WritKey, Value>& map) {
        return format_u8("memoria::Map<{}, {}>", writ_key_declaration(map.key()), TypeNameFactory<Value>::name());
    }

    static Map<WritKey, Value> make(const TypeSignature& signature) {
        return Map<WritKey, Value>(value_or_throw(writ_key_of_declaration(signature.declaration(), 0)), Value());
    }
};

template <typename Key, typename Value>
struct TypeHash<Map<Key, Value>>: UInt64Value<
    HashHelper<1100, TypeHashV<Key>, TypeHashV<Value>>
> {};

template <typename Key, typename Value>
struct DataTypeTraits<Map<Key, Value>> {
    using CxxType   = EmptyType;
    using InputView = EmptyType;
    using Ptr       = EmptyType*;


};

}
