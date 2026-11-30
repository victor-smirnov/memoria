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

// Spike, part C: Map<BigInt, Varchar> layout computed with reflection, checked
// against the structures CtrTF computed then, which the container factory's
// layout (bt::Layout, prototypes/bt/factory) computes now.
//
// Error demos (-DSPIKE_ERROR=N):
//   1  a stream without StreamSize (its first struct is MAX)
//   2  a group mixing SUM and MAX structs
//   3  a leaf "struct" that is not a packed struct

#include "ctr_layout.hpp"

#include <memoria/profiles/impl/cow_profile.hpp>
#include <memoria/containers/map/map_factory.hpp>

#include <cstdio>
#include <type_traits>

namespace memoria::spike::ctr {

// What a container author writes: Map<K, V> as a value.
consteval ContainerSpec map_spec(info key, info value) {
    SpecBuilder b{"Map<" + std::string(std::meta::display_string_of(key)) + ", " +
                  std::string(std::meta::display_string_of(value)) + ">", ^^uint64_t};
    b.stream(^^map::MapBranchStructTF)
        .group({^^StreamSize})
        .group({detail::nested_type(std::meta::substitute(^^map::MapKeyStructTF, {key}))})
        .group({detail::nested_type(std::meta::substitute(^^map::MapValueStructTF, {value}))});
    return b.build();
}

constexpr ContainerSpec MapSpec = map_spec(^^BigInt, ^^Varchar);
static_assert(validate(MapSpec) == nullptr, std::string_view(validate(MapSpec) ? validate(MapSpec) : ""));
constexpr Layout MapLayout = layout_of(MapSpec);

// The factory's answers.
using TF = bt::Layout<CowProfile, Map<BigInt, Varchar>>;

using BranchStreamsStructList = [: branch_streams_struct_list(MapLayout) :];
using LeafStreamsStructList   = [: leaf_streams_struct_list(MapSpec) :];
using IteratorBranchNodeEntry = [: iterator_branch_node_entry(MapLayout) :];
using LeafRangeOffsetList     = [: leaf_range_offset_list(MapLayout) :];
using LeafRangeList           = [: leaf_range_list(MapLayout) :];
using BranchNodeEntry         = [: branch_node_entry(MapLayout) :];

static_assert(std::is_same_v<BranchStreamsStructList, TF::BranchStreamsStructList>);
static_assert(std::is_same_v<LeafStreamsStructList,   TF::LeafStreamsStructList>);
static_assert(std::is_same_v<IteratorBranchNodeEntry, TF::IteratorBranchNodeEntry>);
static_assert(std::is_same_v<LeafRangeOffsetList,     TF::LeafRangeOffsetList>);
static_assert(std::is_same_v<LeafRangeList,           TF::LeafRangeList>);
static_assert(std::is_same_v<BranchNodeEntry,         TF::BranchNodeEntry>);

// define_aggregate: the branch entry with named members.
struct MapBranchEntry;
consteval { define_branch_entry(^^MapBranchEntry, MapLayout); }
static_assert(std::is_same_v<decltype(MapBranchEntry::s0_g0), std::tuple_element_t<0, TF::BranchNodeEntry>>);
static_assert(std::is_same_v<decltype(MapBranchEntry::s0_g1), std::tuple_element_t<1, TF::BranchNodeEntry>>);
static_assert(std::is_same_v<decltype(MapBranchEntry::s0_g2), std::tuple_element_t<2, TF::BranchNodeEntry>>);

// The same spec function gives other Map instances.
constexpr ContainerSpec MapSpec2 = map_spec(^^UBigInt, ^^BigInt);
constexpr Layout MapLayout2 = layout_of(MapSpec2);
using TF2 = bt::Layout<CowProfile, Map<UBigInt, BigInt>>;
static_assert(std::is_same_v<typename [: branch_streams_struct_list(MapLayout2) :], TF2::BranchStreamsStructList>);
static_assert(std::is_same_v<typename [: branch_node_entry(MapLayout2) :], TF2::BranchNodeEntry>);
static_assert(std::is_same_v<typename [: iterator_branch_node_entry(MapLayout2) :], TF2::IteratorBranchNodeEntry>);

#if SPIKE_ERROR == 1
consteval ContainerSpec bad1() {
    SpecBuilder b{"Map<BigInt, Varchar> without StreamSize", ^^uint64_t};
    b.stream(^^map::MapBranchStructTF)
        .group({detail::nested_type(std::meta::substitute(^^map::MapKeyStructTF, {^^BigInt}))})
        .group({detail::nested_type(std::meta::substitute(^^map::MapValueStructTF, {^^Varchar}))});
    return b.build();
}
constexpr ContainerSpec Bad = bad1();
static_assert(validate(Bad) == nullptr, std::string_view(validate(Bad) ? validate(Bad) : ""));
#elif SPIKE_ERROR == 2
consteval ContainerSpec bad2() {
    SpecBuilder b{"Map<BigInt, Varchar> with a mixed group", ^^uint64_t};
    b.stream(^^map::MapBranchStructTF)
        .group({^^StreamSize, detail::nested_type(std::meta::substitute(^^map::MapKeyStructTF, {^^BigInt}))})
        .group({detail::nested_type(std::meta::substitute(^^map::MapValueStructTF, {^^Varchar}))});
    return b.build();
}
constexpr ContainerSpec Bad = bad2();
constexpr Layout BadLayout = layout_of(Bad);   // throwing form
#elif SPIKE_ERROR == 3
consteval ContainerSpec bad3() {
    SpecBuilder b{"Map<BigInt, int64_t>", ^^uint64_t};
    b.stream(^^map::MapBranchStructTF).group({^^StreamSize}).group({^^int64_t});
    return b.build();
}
constexpr ContainerSpec Bad = bad3();
static_assert(validate(Bad) == nullptr, std::string_view(validate(Bad) ? validate(Bad) : ""));
#endif

} // namespace memoria::spike::ctr

int main() {
    using namespace memoria::spike::ctr;
    std::fputs(describe(MapSpec, MapLayout), stdout);
    std::fputs(describe(MapSpec2, MapLayout2), stdout);
    return 0;
}
