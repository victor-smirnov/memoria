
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

#include <memoria/core/packed/tools/packed_allocator_types.hpp>
#include <memoria/core/tools/accessors.hpp>

#include <memoria/core/packed/datatype_buffer/packed_datatype_buffer.hpp>

#include <memoria/api/common/packed_api.hpp>

#include <memoria/core/packed/misc/packed_map_so.hpp>

#include <type_traits>

namespace memoria {

template <typename KeyDataType, typename ValueDataType>
class PackedMap: public PackedAllocator {
    using Base = PackedAllocator;
public:
    using MyType = PackedMap;

    static constexpr uint32_t VERSION = 1;

    using KeysPkdStruct = PackedDataTypeBufferT<KeyDataType, true, 1, DTOrdering::MAX>;
    using ValuesPkdStruct = PackedDataTypeBufferT<ValueDataType, false, 1, DTOrdering::UNORDERED>;

    using KeyView   = DTTViewType<KeyDataType>;
    using ValueView = DTTViewType<ValueDataType>;

    using SparseObject = PackedMapSO<PackedMap>;

    using FieldsList = meta::concat<
                typename Base::FieldsList,
                typename KeysPkdStruct::FieldsList,
                typename ValuesPkdStruct::FieldsList,
                ConstValue<uint32_t, VERSION>
    >;

    enum {KEYS, VALUES, STRUCTS_NUM__};

    using Base::block_size;

    KeysPkdStruct* keys() {
        return this->template get<KeysPkdStruct>(KEYS);
    }

    const KeysPkdStruct* keys() const {
        return this->template get<KeysPkdStruct>(KEYS);
    }


    const ValuesPkdStruct* values() const {
        return this->template get<ValuesPkdStruct>(VALUES);
    }

    ValuesPkdStruct* values() {
        return this->template get<ValuesPkdStruct>(VALUES);
    }



    static size_t empty_size()
    {
        size_t parent_size = PackedAllocator::empty_size(STRUCTS_NUM__);
        return parent_size + KeysPkdStruct::empty_size() + ValuesPkdStruct::empty_size();
    }



    void init() noexcept
    {
        Base::init(empty_size(), STRUCTS_NUM__);

        allocate_empty<KeysPkdStruct>(KEYS);
        allocate_empty<ValuesPkdStruct>(VALUES);
    }

    size_t size() const
    {
        return keys()->size();
    }

    // Load-time validation, for a map with `available` bytes (its slot): the
    // allocator, the keys and values buffers are valid and have the same
    // size. Fails with ErrorCode::CORRUPT_DATA.
    Expected<void> validate(size_t available) const
    {
        constexpr const char* NAME = "PackedMap";

        LOGOS_TRY_VOID(Base::validate(available));
        LOGOS_TRY_VOID(Base::validate_elements(STRUCTS_NUM__, NAME));
        MEMORIA_TRY_VOID_CONTEXT(validate_packed_slot<KeysPkdStruct>(this, KEYS, true), "{}: the keys", NAME);
        MEMORIA_TRY_VOID_CONTEXT(validate_packed_slot<ValuesPkdStruct>(this, VALUES, true), "{}: the values", NAME);

        if (keys()->size() != values()->size()) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "{}: {} keys, {} values", NAME, keys()->size(), values()->size()
            );
        }

        return {};
    }




    template <typename SerializationData>
    void serialize(SerializationData& buf) const
    {
        Base::serialize(buf);

        keys()->serialize(buf);
        return values()->serialize(buf);
    }

    template <typename DeserializationData>
    void deserialize(DeserializationData& buf)
    {
        Base::deserialize(buf);
        if constexpr (requires { buf.overrun; }) {
            if (buf.overrun) {
                return;     // its allocator refused (M-R20): nothing is read through it
            }
        }

        keys()->deserialize(buf);
        return values()->deserialize(buf);
    }
};

template <typename KeyDataType, typename ValueDataType>
struct PackedStructTraits<PackedMap<KeyDataType, ValueDataType>> {

};

}
