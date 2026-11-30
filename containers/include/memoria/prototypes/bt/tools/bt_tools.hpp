
// Copyright 2012 Victor Smirnov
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

#include <memoria/core/tools/optional.hpp>
#include <memoria/core/packed/tools/packed_dispatcher.hpp>

#include <memoria/prototypes/bt/bt_names.hpp>

#include <memoria/prototypes/bt/tools/bt_tools_core.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_core.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_index_range.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_streamdescr_factory.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_streamdescr_factory.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_vector_tuple.hpp>

#include <memoria/api/map/map_api.hpp>

#include <memoria/core/packed/packed.hpp>

#include <ostream>
#include <tuple>

namespace memoria {
namespace bt {


enum class SplitStatus {NONE, LEFT, RIGHT};

template <typename CtrSizeT>
class SplitResult {
    SplitStatus type_;
    CtrSizeT stream_idx_;
public:
    SplitResult(SplitStatus type, CtrSizeT stream_idx):
        type_(type), stream_idx_(stream_idx)
    {}

    SplitResult(SplitStatus type): type_(type), stream_idx_() {}

    SplitStatus type() const {return type_;}
    CtrSizeT stream_idx() const {return stream_idx_;}
};




template <int32_t StreamIdx> struct StreamTag {};

template <int32_t Streams, int32_t Idx = 0>
struct ForEachStream {
    template <typename Fn, typename... Args>
    static auto process(int32_t stream, Fn&& fn, Args&&... args)
    {
        if (stream == Idx)
        {
            return fn.template process<Idx>(std::forward<Args>(args)...);
        }
        else {
            return ForEachStream<Streams, Idx + 1>::process(stream, std::forward<Fn>(fn), std::forward<Args>(args)...);
        }
    }
};


template <int32_t Idx>
struct ForEachStream<Idx, Idx> {
    template <typename Fn, typename... Args>
    static auto process(int32_t stream, Fn&& fn, Args&&... args)
    {
        if (stream == Idx)
        {
            return fn.template process<Idx>(std::forward<Args>(args)...);
        }
        else {
            panic("Requested stream {} not found", stream);
        }
    }
};











template <typename T> struct DefaultBranchStructTF;

template <typename KeyType>
struct DefaultBranchStructTF<IdxSearchType<PkdSearchType::MAX, KeyType, 0>> {
    using Type = PackedEmptyStruct<KeyType, PkdSearchType::MAX>;
};

template <typename KeyType>
struct DefaultBranchStructTF<IdxSearchType<PkdSearchType::SUM, KeyType, 0>> {
    using Type = PackedEmptyStruct<KeyType, PkdSearchType::SUM>;
};


template <typename KeyType, int32_t Indexes>
struct DefaultBranchStructTF<IdxSearchType<PkdSearchType::SUM, KeyType, Indexes>>
{
    static_assert(
            IsExternalizable<KeyType>::value,
            "Type must either has ValueCodec or FieldFactory defined"
    );

    //FIXME: Extend KeyType to contain enough space to represent practically large sums
    //Should be done systematically on the level of BT

    using Type = PackedDataTypeBufferT<KeyType, true, Indexes, DTOrdering::SUM>;
    static_assert(PkdStructIndexes<Type> == Indexes, "Packed struct has different number of indexes than requested");
};

template <typename KeyType, int32_t Indexes>
struct DefaultBranchStructTF<IdxSearchType<PkdSearchType::MAX, KeyType, Indexes>> {

    static_assert(Indexes <= 1, "");

    using Type = PackedDataTypeBufferT<KeyType, Indexes == 1, 1, DTOrdering::MAX>;

    static_assert(PkdStructIndexes<Type> == Indexes, "Packed struct has different number of indexes than requested");
};




template <typename StateTuple, size_t Idx = 0, size_t Max = std::tuple_size_v<StateTuple> - 1>
struct UpdateStateInitializer {
    static void process(StateTuple& tuple) {
        std::get<Idx>(tuple).set_allocator_state(
            &std::get<Max>(tuple)
        );

        UpdateStateInitializer<StateTuple, Idx + 1, Max>::process(tuple);
    }
};


template <typename StateTuple, size_t Max>
struct UpdateStateInitializer<StateTuple, Max, Max> {
    static void process(StateTuple&) {}
};

template <typename... Args>
PackedAllocatorUpdateState& get_allocator_update_state(std::tuple<Args...>& state) {
    return std::get<sizeof...(Args) - 1>(state);
}

}}
