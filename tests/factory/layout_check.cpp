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

// The layout of a spec with groups of several leaf structs, which no
// container has, against what the type-level builders computed before the
// layout replaced them (the containers' own structures are in
// tests/golden/ctrtf.txt). Compiling the file is the test.

#include <memoria/containers/allocation_map/allocation_map_api_impl.hpp>
#include <memoria/containers/allocation_map/allocation_map_factory.hpp>
#include <memoria/containers/map/map_factory.hpp>
#include <memoria/containers/multimap/multimap_factory.hpp>
#include <memoria/containers/sequence/sequence_factory.hpp>
#include <memoria/containers/set/set_factory.hpp>
#include <memoria/containers/vector/vctr_factory.hpp>

#include <memoria/core/tools/fixed_array.hpp>
#include <memoria/core/tools/uuid.hpp>
#include <memoria/store/swmr/common/swmr_store_datatypes.hpp>

#include <memoria/core/strings/string.hpp>
#include <memoria/core/tools/uid_256.hpp>
#include <memoria/core/tools/uid_64.hpp>

#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>
#include <memoria/profiles/impl/no_cow_profile.hpp>

#include <cstdio>
#include <type_traits>

namespace memoria {

struct GroupedTest {};

using GroupSum1 = PackedDataTypeBufferT<UBigInt, true, 1, DTOrdering::SUM>;
using GroupSum2 = PackedDataTypeBufferT<BigInt, true, 2, DTOrdering::SUM>;
using GroupMax  = PackedDataTypeBufferT<BigInt, true, 1, DTOrdering::MAX>;

// What the type-level builders computed for these streams with CtrSizeT
// int64_t, before they were removed.
template <PkdSearchType S, typename K, int32_t N>
using Branch = PackedDataTypeBufferT<K, true, N, S == PkdSearchType::SUM ? DTOrdering::SUM : DTOrdering::MAX>;

struct OldLayout {
    using BranchStreamsStructList = TL<
        TL<Branch<PkdSearchType::SUM, int64_t, 1>, Branch<PkdSearchType::SUM, int64_t, 3>, Branch<PkdSearchType::MAX, BigInt, 1>>,
        TL<Branch<PkdSearchType::SUM, int64_t, 1>, Branch<PkdSearchType::SUM, int64_t, 5>>,
        TL<Branch<PkdSearchType::SUM, int64_t, 1>, Branch<PkdSearchType::SUM, int64_t, 2>>
    >;
    using LeafStreamsStructList = TL<
        TL<TL<StreamSize>, TL<GroupSum1, GroupSum2>, TL<GroupMax>>,
        TL<TL<StreamSize>, TL<GroupSum2, GroupSum1, GroupSum2>>,
        TL<TL<StreamSize>, TL<PkdSSRLESeqT<2, 256, true>>>
    >;
    using E = std::tuple<bt::EmptyVector<int64_t>>;
    using IteratorBranchNodeEntry = std::tuple<E, E, E, E, E, E, E>;
    using V = ValueList<int>;
    using LeafRangeOffsetList = TL<V, V, V, V, V, V, V, V, V, V>;
    using LeafRangeList = TL<TL<>, TL<>, TL<>, TL<>, TL<>, TL<>, TL<>, TL<>, TL<>, TL<>>;
    using BranchNodeEntry = std::tuple<
        core::StaticVector<int64_t, 1>, core::StaticVector<int64_t, 3>, core::StaticVector<int64_t, 1>,
        core::StaticVector<int64_t, 1>, core::StaticVector<int64_t, 5>,
        core::StaticVector<int64_t, 1>, core::StaticVector<int64_t, 2>
    >;
};

template <typename CtrSizeT>
constexpr bool same_grouped_layout()
{
    using New = bt::factory::LayoutOf<CtrSizeT, GroupedTest>;
    using Old = OldLayout;

    static_assert(std::is_same_v<typename New::BranchStreamsStructList, typename Old::BranchStreamsStructList>);
    static_assert(std::is_same_v<typename New::LeafStreamsStructList,   typename Old::LeafStreamsStructList>);
    static_assert(std::is_same_v<typename New::IteratorBranchNodeEntry, typename Old::IteratorBranchNodeEntry>);
    static_assert(std::is_same_v<typename New::LeafRangeOffsetList,     typename Old::LeafRangeOffsetList>);
    static_assert(std::is_same_v<typename New::LeafRangeList,           typename Old::LeafRangeList>);
    static_assert(std::is_same_v<typename New::BranchNodeEntry,         typename Old::BranchNodeEntry>);
    return true;
}

}

namespace memoria::bt::factory {

template <>
inline constexpr ContainerSpec ctr_spec<GroupedTest> = SpecBuilder(^^GroupedTest)
    .stream(^^bt::DefaultBranchStructTF)
        .group({^^StreamSize})
        .group({^^GroupSum1, ^^GroupSum2})
        .group({^^GroupMax})
    .stream(^^bt::DefaultBranchStructTF)
        .group({^^StreamSize})
        .group({^^GroupSum2, ^^GroupSum1, ^^GroupSum2})
    .build();

}

namespace memoria {

static_assert(same_grouped_layout<int64_t>());


}

int main()
{
    std::puts("the layout of grouped leaf structs is the one of the old builders");
    return 0;
}
