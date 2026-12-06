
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
#include <memoria/core/exceptions/exceptions.hpp>
#include <memoria/core/strings/format.hpp>
#include <memoria/core/reflection/typehash.hpp>

#include <any>

namespace memoria {

struct TinyInt   {};
struct UTinyInt  {};

struct SmallInt  {};
struct USmallInt {};

struct Integer   {};
struct UInteger  {};

struct BigInt    {};
struct UBigInt   {};

struct Real      {};
struct Double    {};

struct Varchar   {};
struct Timestamp {};
struct TimestampWithTZ {};
struct Date      {};
struct Time      {};
struct TimeWithTZ {};
struct Boolean   {};

struct Uid256    {};
struct Uid64     {};

// Bytes (SQL's bytea): ordered bytewise, then by length. Its Writ form is an
// ArrayU8; its dense form (DatatypeOps) the varint of its length and its bytes.
struct Binary    {};

// A span of time as SQL's interval: months, days and microseconds, ordered and
// equal by the span (a month as 30 days), as PostgreSQL's: '1 mon' = '30 days'.
// A Writ user datatype of 16 bytes: {int64 us; int32 days; int32 months}.
struct Interval  {};

// A row id: the key of a Multimap<RowId, Value>, a heap of rows whose ids the
// container gives (docs/sql-tables-design.md, T2, C20). As a value: uint64_t,
// 0 for no row.
struct RowId     {};

// TODO: May be datatypes, but
// should not have unprefixed aliases
struct UID64CowBlockID {};
struct UID256CowBlockID {};

template <typename ProfileDT> struct ProfileFromDataTypeTF;
template <typename Profile> struct DataTypeFromProfileTF;

struct CoreApiProfileDT {};

template <>
struct ProfileFromDataTypeTF<CoreApiProfileDT>: std::type_identity<CoreApiProfile> {};

template <>
struct DataTypeFromProfileTF<CoreApiProfile>: std::type_identity<CoreApiProfileDT> {};

template <typename DT>
using ProfileFromDataType = typename ProfileFromDataTypeTF<DT>::type;

template <typename DT>
using DataTypeFromProfile = typename DataTypeFromProfileTF<DT>::type;

enum class ViewKind {
    BY_VALUE, BY_REF
};



// A Writ decimal (its value carries its scale): a key type of WritKey,
// no container stores it natively.
struct Decimal {};

enum class DTOrdering {
    SUM, MAX, UNORDERED
};

template <typename DataType, typename Buffer> class SparseObjectBuilder;


template <>
struct TypeHash<TinyInt>:  UInt64Value<20>  {};

template <>
struct TypeHash<UTinyInt>: UInt64Value<21>  {};

template <>
struct TypeHash<SmallInt>: UInt64Value<22>  {};

template <>
struct TypeHash<USmallInt>: UInt64Value<24> {};

template <>
struct TypeHash<Integer>:  UInt64Value<23>  {};

template <>
struct TypeHash<UInteger>: UInt64Value<25>  {};

template <>
struct TypeHash<BigInt>:   UInt64Value<26>  {};

template <>
struct TypeHash<UBigInt>:  UInt64Value<27>  {};

template <>
struct TypeHash<Varchar>:  UInt64Value<28>  {};

template <>
struct TypeHash<Real>:     UInt64Value<30>  {};

template <>
struct TypeHash<Double>: UInt64Value<31>    {};

template <>
struct TypeHash<Timestamp>: UInt64Value<32> {};

template <>
struct TypeHash<TimestampWithTZ>: UInt64Value<33> {};

template <>
struct TypeHash<Date>: UInt64Value<34>      {};

template <>
struct TypeHash<Time>: UInt64Value<35>      {};

template <>
struct TypeHash<TimeWithTZ>: UInt64Value<36> {};

template <>
struct TypeHash<Boolean>: UInt64Value<37>   {};

template <>
struct TypeHash<Decimal>: UInt64Value<39> {};


template <>
struct TypeHash<Uid256>: UInt64Value<40> {};

template <>
struct TypeHash<Uid64>: UInt64Value<42> {};

template <>
struct TypeHash<Binary>: UInt64Value<46> {};

template <>
struct TypeHash<Interval>: UInt64Value<47> {};

template <>
struct TypeHash<RowId>: UInt64Value<48> {};


template <>
struct TypeHash<CoreApiProfileDT>: UInt64Value<75796829474235345ull> {};

using IntegerNumericDatatypes = TL<
    TinyInt, SmallInt, Integer, BigInt,
    UTinyInt, USmallInt, UInteger, UBigInt
>;

using RealNumericDatatypes = TL<
    Real, Double
>;

using AllNumericDatatypes = meta::concat<
    IntegerNumericDatatypes, RealNumericDatatypes
>;


}
