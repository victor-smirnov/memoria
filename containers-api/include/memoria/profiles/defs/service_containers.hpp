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

// The service containers of the copy-on-write stores (SWMR, the in-memory
// CoW store, OLTP), as rules over a profile's slots. CowProfile and
// CowLiteProfile both list these; each monomorphizes them on its own slots,
// so the block map is Map<UID256, CowBlockID<UID256>> for one and
// Map<UID256, CowBlockID<UID64>> for the other, and the snapshot history map
// names the API profile of the profile it is made for.

#pragma once

#include <memoria/profiles/descriptor.hpp>

#include <memoria/core/datatypes/core.hpp>
#include <memoria/profiles/common/child_ref.hpp>

namespace memoria::profiles::defs {

inline constexpr std::span<const Term> cow_service_containers = rule::rules({
    // The free-space map of a store.
    rule::fixed(^^AllocationMap),
    // Block ID to file position (the block map).
    rule::apply(^^Map, {rule::fixed(^^UID256), rule::slot("block_id")}),
    // The history of snapshots.
    rule::apply(^^Map, {
        rule::fixed(^^UID256),
        rule::apply(^^SnapshotMetadataDT, {rule::apply(^^DataTypeFromProfile, {rule::slot("api.tag")})})
    }),
    // Sequences of 2 and 4 symbols. No store uses them today; the sequence
    // tests (tests/reactor) do, and they were listed for the CoW profiles
    // before the rules.
    rule::fixed(^^Sequence<2>),
    rule::fixed(^^Sequence<4>),
    // The directory of SWMR and OLTP: a container's ID to its root and the
    // root's hash (docs/merkle-design.md 2.3).
    rule::apply(^^Map, {rule::fixed(^^UID256), rule::apply(^^ChildRef, {rule::slot("block_id")})}),
});

}
