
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


#include <memoria/core/packed/sseq/packed_ssrle_seq.hpp>

#include <memoria/core/packed/datatype_buffer/packed_datatype_opt_buffer_so.hpp>
#include <memoria/core/packed/datatype_buffer/packed_datatype_buffer.hpp>

#include <memoria/api/common/packed_api.hpp>

#include <type_traits>

namespace memoria {

template <typename Types>
class PackedDataTypeOptBuffer;

template <typename DataType, bool Indexed, size_t Columns, DTOrdering Ordering>
struct PackedDataTypeOptBufferTypes {};

template <typename DataType, bool Indexed, size_t Columns, DTOrdering Ordering>
using PackedDataTypeOptBufferT = PackedDataTypeOptBuffer<PackedDataTypeOptBufferTypes<DataType, Indexed, Columns, Ordering>>;


template <typename DataType, bool Indexed, size_t Columns, DTOrdering Ordering>
class PackedDataTypeOptBuffer<PackedDataTypeOptBufferTypes<DataType, Indexed, Columns, Ordering>>: public PackedAllocator {
    using Base = PackedAllocator;
public:

    using MyType = PackedDataTypeOptBuffer;

    static constexpr uint32_t VERSION = 1;

    static constexpr size_t Blocks = Columns;
    static constexpr size_t Indexes = Indexed ? Columns : 0;

    using Array     = PackedDataTypeBufferT<DataType, Indexed, Columns, Ordering>;
    using Bitmap    = PkdSSRLESeqT<2, 256, true> ;//  PkdFSSeq<typename PkdFSSeqTF<1>::Type>;

    using FieldsList = meta::concat<
                typename Base::FieldsList,
                typename Array::FieldsList,
                typename Bitmap::FieldsList,
                ConstValue<uint32_t, VERSION>
    >;

    enum {BITMAP, ARRAY, STRUCTS_NUM__};

    using IndexValue = typename Array::ViewType;
    using ArrayValue = typename Array::ViewType;

    using Value      = Optional<typename Array::ViewType>;
    using Values     = core::StaticVector<Value, Blocks>;

    using ExtData = DTTTypeDimensionsTuple<typename Array::DataType>;
    using SparseObject = PackedDataTypeOptBufferSO<ExtData, MyType>;

    using Base::block_size;

    Bitmap* bitmap() {
        return this->template get<Bitmap>(BITMAP);
    }

    const Bitmap* bitmap() const  {
        return this->template get<Bitmap>(BITMAP);
    }

    Array* array() {
        return this->template get<Array>(ARRAY);
    }

    const Array* array() const  {
        return this->template get<Array>(ARRAY);
    }

    static constexpr size_t default_size(size_t available_space)
    {
        return empty_size();
    }

    void init_default(size_t block_size)  {
        return init();
    }

    static size_t empty_size()
    {
        size_t parent_size = PackedAllocator::empty_size(STRUCTS_NUM__);
        return parent_size + Bitmap::empty_size() + Array::empty_size();
    }


    static size_t compute_block_size(size_t capacity)
    {
        return Bitmap::compute_block_size(capacity) + Array::empty_size();
    }

    size_t compute_block_size(const MyType* other) const
    {
        return MyType::compute_block_size(size() + other->size());
    }

    void init()
    {
        size_t capacity = 0;
        Base::init(compute_block_size(capacity), STRUCTS_NUM__);

        size_t bitmap_block_size = Bitmap::compute_block_size(capacity);

        auto bitmap = allocate_space<Bitmap>(BITMAP, bitmap_block_size);

        bitmap->init(bitmap_block_size);

        auto array = allocate_space<Array>(ARRAY, Array::empty_size());

        return array->init();
    }

    size_t size() const
    {
        return bitmap()->size();
    }

    // Load-time validation, for a buffer with `available` bytes (its slot):
    // the allocator, the bitmap (a PkdSSRLESeq) and the array (a
    // PackedDataTypeBuffer) are valid, and the array has a value for each 1
    // in the bitmap. Fails with ErrorCode::CORRUPT_DATA.
    Expected<void> validate(size_t available) const
    {
        constexpr const char* NAME = "PackedDataTypeOptBuffer";

        LOGOS_TRY_VOID(Base::validate(available));
        LOGOS_TRY_VOID(Base::validate_elements(STRUCTS_NUM__, NAME));
        MEMORIA_TRY_VOID_CONTEXT(validate_packed_slot<Bitmap>(this, BITMAP, true), "{}: the bitmap", NAME);
        MEMORIA_TRY_VOID_CONTEXT(validate_packed_slot<Array>(this, ARRAY, true), "{}: the array", NAME);

        typename Bitmap::ExtData bitmap_ext{};
        typename Bitmap::SparseObject bitmap_so(&bitmap_ext, const_cast<Bitmap*>(bitmap()));
        size_t values = static_cast<size_t>(bitmap_so.rank_eq(1));
        if (values != array()->size()) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "{}: the bitmap has {} values, the array has {}", NAME, values, array()->size()
            );
        }

        return {};
    }






    template <typename SerializationData>
    void serialize(SerializationData& buf) const
    {
        Base::serialize(buf);

        bitmap()->serialize(buf);
        return array()->serialize(buf);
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

        bitmap()->deserialize(buf);
        return array()->deserialize(buf);
    }



protected:


};

template <typename DataType, bool Indexed, size_t Columns, DTOrdering Ordering_>
struct PackedStructTraits<PackedDataTypeOptBuffer<PackedDataTypeOptBufferTypes<DataType, Indexed, Columns, Ordering_>>> {
    using SearchKeyDataType = DataType;

    using AccumType = DTTViewType<SearchKeyDataType>;
    using SearchKeyType = Optional<DTTViewType<SearchKeyDataType>>;

    static constexpr DTOrdering Ordering = Ordering_;

    static constexpr PackedDataTypeSize DataTypeSize = PackedDataTypeSize::VARIABLE;

    static constexpr PkdSearchType KeySearchType = PkdSearchType::MAX;
    static constexpr size_t Indexes = Indexed ? Columns : 0;
};

}
