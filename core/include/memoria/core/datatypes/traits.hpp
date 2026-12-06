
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

#include <memoria/core/datatypes/core.hpp>
#include <memoria/core/datatypes/dt_values.hpp>
#include <memoria/core/datatypes/dt_span.hpp>



#include <memoria/core/strings/string_buffer.hpp>
#include <memoria/core/tools/type_name.hpp>
#include <memoria/core/integer/accumulator_common.hpp>

#include <memoria/core/memory/shared_ptr.hpp>

namespace memoria {


template <typename FromType, typename ToType>
struct DatatypeConverter;

template <typename Type, typename Selector = EmptyType>
struct DatatypeComparator;

template <typename Type, typename Selector = EmptyType>
struct DatatypeEqualityComparator;

template <typename LeftType, typename RightType, typename Selector = EmptyType>
struct CrossDatatypeComparator;

template <typename LeftType, typename RightType, typename Selector = EmptyType>
struct CrossDatatypeEqualityComparator;

template <typename Type>
struct FromPlainStringConverter;

template <typename Type>
struct ToPlainStringConverter;


struct NumericDatatype;




template <typename T> struct DataTypeTraits {
    static constexpr bool isDataType = false;
};


template <typename T>
using DTTViewType = typename DataTypeTraits<T>::ViewType;

template <typename T>
using DTViewArg = typename DataTypeTraits<T>::ViewType;


template <typename T>
using DTTAtomType = typename DataTypeTraits<T>::AtomType;

template <typename T>
using DTTTypeDimensionsTuple = typename DataTypeTraits<T>::TypeDimensionsTuple;

template <typename T>
using DTTDataDimensionsTuple = typename DataTypeTraits<T>::DataDimensionsTuple;



// The views a DTSpan<T> keeps.
template <typename T>
using DTSpanStorage = DTViewT<T>;


template <typename T>
constexpr bool DTTisDataType = DataTypeTraits<T>::isDataType;




namespace dtt_ {
    template <typename TypedimensionsList, typename DataDimenstionsList>
    struct DTTIsNDFixedSize: std::integral_constant<bool, false> {};

    template <typename T>
    struct DTTIsNDFixedSize<std::tuple<>, std::tuple<const T*>>: std::integral_constant<bool, true> {};
}

template <typename DataType>
constexpr bool DTTIsNDFixedSize = dtt_::DTTIsNDFixedSize<
    DTTTypeDimensionsTuple<DataType>,
    DTTDataDimensionsTuple<DataType>
>::value;


template <typename T> struct DataTypeTraitsBase {
    static constexpr bool isDataType    = true;
    static constexpr bool isArithmetic  = false;
    static constexpr bool isFixedSize   = false;

    using DatumSelector = EmptyType;
};



struct FixedSizeDataTypeTag {};


template <typename T, typename DataType>
struct MinimalDataTypeTraits: DataTypeTraitsBase<DataType>
{
    using ViewType = T;


    using ExtData = EmptyType;

    using TypeDimensionsList  = TL<>;
    using TypeDimensionsTuple = meta::as_tuple<TypeDimensionsList>;

    using DataDimensionsList  = TL<const T*>;
    using DataDimensionsTuple = meta::as_tuple<DataDimensionsList>;
};

template <typename T, typename DataType>
struct ArithmeticMinimalDataTypeTraits: MinimalDataTypeTraits<T, DataType> {
    static constexpr bool isArithmetic = true;
};


template <typename T, typename DataType, typename LDST = T>
struct FixedSizeDataTypeTraits: DataTypeTraitsBase<DataType>
{
    // The value is its own view, ref and value (dt_values.hpp).
    using ViewType  = T;

    static constexpr bool isFixedSize = true;


    using ExtData = EmptyType;

    using TypeDimensionsList  = TL<>;
    using TypeDimensionsTuple = meta::as_tuple<TypeDimensionsList>;

    using DataDimensionsList  = TL<const T*>;
    using DataDimensionsTuple = meta::as_tuple<DataDimensionsList>;

    using DatumSelector = FixedSizeDataTypeTag;

    static TypeDimensionsTuple describe_type(const DataType& data_type) {
        return TypeDimensionsTuple{};
    }

    static DataDimensionsTuple describe_data(const ViewType* view) {
        return DataDimensionsTuple{view};
    }

    static TypeDimensionsTuple describe_type(ViewType view) {
        return TypeDimensionsTuple{};
    }


    static ViewType make_view(const DataDimensionsTuple& data)
    {
        return *std::get<0>(data);
    }

    static ViewType make_view(const TypeDimensionsTuple& type, const DataDimensionsTuple& data)
    {
        return *std::get<0>(data);
    }
};

template <typename T, typename DataType, typename LDST = T>
struct ArithmeticFixedSizeDataTypeTraits: FixedSizeDataTypeTraits<T, DataType, LDST> {
    static constexpr bool isArithmetic = true;
};



template <typename DataType, typename Buffer>
class FixedSizeSparseObjectBuilder {
    Buffer* buffer_;

    using ViewType = DTTViewType<DataType>;

    ViewType value_;

public:
    FixedSizeSparseObjectBuilder(Buffer* buffer):
        buffer_(buffer),
        value_()
    {}

    FixedSizeSparseObjectBuilder(FixedSizeSparseObjectBuilder&&) = delete;
    FixedSizeSparseObjectBuilder(const FixedSizeSparseObjectBuilder&) = delete;

    const ViewType& view() const {
        return value_;
    }

    const ViewType& value() const {
        return value_;
    }

    ViewType& value() {
        return value_;
    }


    void build()
    {
        buffer_->append(value_);
        value_ = ViewType{};
    }

    bool is_empty() const {
        return true;
    }
};


template <>
struct DataTypeTraits<TinyInt>: ArithmeticFixedSizeDataTypeTraits<int8_t, TinyInt> {};

template <>
struct DataTypeTraits<UTinyInt>: ArithmeticFixedSizeDataTypeTraits<uint8_t, UTinyInt> {};


template <>
struct DataTypeTraits<SmallInt>: ArithmeticFixedSizeDataTypeTraits<int16_t, SmallInt> {};

template <>
struct DataTypeTraits<USmallInt>: ArithmeticFixedSizeDataTypeTraits<uint16_t, USmallInt> {};


template <>
struct DataTypeTraits<Integer>: ArithmeticFixedSizeDataTypeTraits<int32_t, Integer> {};

template <>
struct DataTypeTraits<UInteger>: ArithmeticFixedSizeDataTypeTraits<uint32_t, UInteger> {};

template <>
struct DataTypeTraits<BigInt>: ArithmeticFixedSizeDataTypeTraits<int64_t, BigInt> {};

template <>
struct DataTypeTraits<UBigInt>: ArithmeticFixedSizeDataTypeTraits<uint64_t, UBigInt> {};

template <>
struct DataTypeTraits<RowId>: ArithmeticFixedSizeDataTypeTraits<uint64_t, RowId> {};

template <>
struct DataTypeTraits<Real>: ArithmeticFixedSizeDataTypeTraits<float, Real> {};

template <>
struct DataTypeTraits<Double>: ArithmeticFixedSizeDataTypeTraits<double, Double> {};

template <>
struct DataTypeTraits<Timestamp>: FixedSizeDataTypeTraits<int64_t, Timestamp> {};

template <>
struct DataTypeTraits<TimestampWithTZ>: FixedSizeDataTypeTraits<int64_t, TimestampWithTZ> {};

template <>
struct DataTypeTraits<Time>: FixedSizeDataTypeTraits<int64_t, Time> {};   // microseconds (catalog.hpp)

template <>
struct DataTypeTraits<TimeWithTZ>: FixedSizeDataTypeTraits<int64_t, TimeWithTZ> {};

template <>
struct DataTypeTraits<Date>: FixedSizeDataTypeTraits<int64_t, Date> {};

template <>
struct DataTypeTraits<Boolean>: FixedSizeDataTypeTraits<bool, Boolean, uint8_t> {};


template <>
struct DataTypeTraits<int32_t>: ArithmeticFixedSizeDataTypeTraits<int32_t, Integer> {};

template <>
struct DataTypeTraits<int64_t>: ArithmeticFixedSizeDataTypeTraits<int64_t, int64_t> {};

template <>
struct DataTypeTraits<uint64_t>: ArithmeticFixedSizeDataTypeTraits<uint64_t, uint64_t> {};


#ifdef MMA_HAS_INT128
template <>
struct DataTypeTraits<UInt128T>: ArithmeticFixedSizeDataTypeTraits<UInt128T, UInt128T> {};

template <>
struct DataTypeTraits<Int128T>: ArithmeticFixedSizeDataTypeTraits<Int128T, Int128T> {};
#endif


template <>
struct DataTypeTraits<UAcc64T>: ArithmeticFixedSizeDataTypeTraits<UAcc64T, UAcc64T> {};

template <>
struct DataTypeTraits<UAcc128T>: ArithmeticFixedSizeDataTypeTraits<UAcc128T, UAcc128T> {};

template <>
struct DataTypeTraits<UAcc192T>: ArithmeticFixedSizeDataTypeTraits<UAcc192T, UAcc192T> {};

template <>
struct DataTypeTraits<UAcc256T>: ArithmeticFixedSizeDataTypeTraits<UAcc256T, UAcc256T> {};



template <>
struct DataTypeTraits<CoreApiProfileDT>: DataTypeTraitsBase<CoreApiProfileDT>
{


    using ViewType = CoreApiProfile; // Probably, hasn't been defined yet
};



namespace arena {

template <typename DT, typename SelectorTag = typename DataTypeTraits<DT>::DatumSelector>
class ArenaDataTypeContainer;

}





template <typename Type>
struct DatatypeComparator<Type, NumericDatatype> {
    // -1, 0 or 1: a difference would overflow or truncate (int64, double).
    static int32_t compare(const DTTViewType<Type>& left, const DTTViewType<Type>& right) noexcept {
        return (right < left) - (left < right);
    }
};

template <typename Type>
struct DatatypeEqualityComparator<Type, NumericDatatype> {
    static bool equals(const DTTViewType<Type>& left, const DTTViewType<Type>& right) noexcept {
        return right == left;
    }
};

template <typename Selector>
struct DatatypeEqualityComparator<Boolean, Selector> {
    static bool equals(const DTTViewType<Boolean>& left, const DTTViewType<Boolean>& right) noexcept {
        return right == left;
    }
};


template <typename LeftType, typename RightType>
struct CrossDatatypeComparator<LeftType, RightType, NumericDatatype> {
    static int32_t compare(const DTTViewType<LeftType>& left, const DTTViewType<RightType>& right) noexcept {
        return (right < left) - (left < right);
    }
};

template <typename LeftType, typename RightType>
struct CrossDatatypeEqualityComparator<LeftType, RightType, NumericDatatype> {
    static bool equals(const DTTViewType<LeftType>& left, const DTTViewType<RightType>& right) noexcept {
        return right == left;
    }
};



}
