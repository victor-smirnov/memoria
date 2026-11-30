
// Copyright 2015 Victor Smirnov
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

#include <memoria/core/tools/static_array.hpp>

#include <memoria/core/meta/list.hpp>
#include <memoria/core/exceptions/exceptions.hpp>


#include <memoria/core/packed/tools/packed_allocator_types.hpp>
#include <memoria/core/packed/packed.hpp>

#ifdef HAVE_BOOST
#include <memoria/core/bignum/bigint.hpp>
#endif

#include <memoria/core/strings/string.hpp>

#include <memoria/core/tools/i7_codec.hpp>
#include <memoria/core/tools/elias_codec.hpp>
#include <memoria/core/tools/exint_codec.hpp>

#include <memoria/core/packed/datatype_buffer/packed_datatype_buffer.hpp>

#include <iostream>
#include <tuple>
#include <utility>
#include <type_traits>

namespace memoria {
namespace bt {


template <PkdSearchType SearchType, typename KeyType_, int32_t Indexes_>
struct IdxSearchType {
    static constexpr PkdSearchType  Value = SearchType;
    static constexpr int32_t Indexes      = Indexes_;

    using KeyType = KeyType_;
};

template <typename T> struct FSEBranchStructTF;


template <typename KeyType, int32_t Indexes>
struct FSEBranchStructTF<IdxSearchType<PkdSearchType::SUM, KeyType, Indexes>> {
    using Type = PackedDataTypeBufferT<KeyType, true, Indexes, DTOrdering::SUM>;
};

template <typename KeyType>
struct FSEBranchStructTF<IdxSearchType<PkdSearchType::SUM, KeyType, 0>> {
    using Type = PackedEmptyStruct<KeyType, PkdSearchType::SUM>;
};


template <typename KeyType>
struct FSEBranchStructTF<IdxSearchType<PkdSearchType::MAX, KeyType, 0>> {
    using Type = PackedEmptyStruct<KeyType, PkdSearchType::MAX>;
};






}}

