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

// Spike, part B, hybrid. Written by hand as a stand-in for what a generator
// would emit from this Writ document (profiles/cow_lite.sdn, not in the tree):
//
//   @Profile = {
//     "name": "CowLite", "tag": <type: "memoria::CowLiteProfile">,
//     "api":   { "snapshot_id": <type: "memoria::UID256">, "ctr_id": <type: "memoria::UID256">,
//                "ctr_size": <type: "uint64_t"> },
//     "block_guid": <type: "memoria::UID64">,
//     "block_id":   <type: "memoria::CowBlockID<memoria::UID64>">,
//     "block":      <type: "memoria::AbstractPage<$block_id, $api.snapshot_id>">,
//     "store": { "interface":    <type: "memoria::ICowStore<$tag>">,
//                "block_shared": <type: "memoria::PageShared<$store.interface, $block, $block_id>">,
//                "block_ptr":    <template: "memoria::CowSharedBlockPtr<_, $store.interface, $store.block_shared>"> },
//     "cow": true, "type_hash": 348752398579234857
//   }
//
// The generator expands the $references, so every type below is spelled in
// full; the C++ compiler checks the spellings only when this file is compiled.

#pragma once

#include "profile_doc.hpp"

#include <memoria/profiles/impl/cow_lite_profile.hpp>

namespace memoria::hybrid {

// ---- generated from profiles/schema.sdn ----
inline constexpr std::string_view profile_required_slots[] = {
    "tag", "api.snapshot_id", "api.ctr_id", "api.ctr_size", "block_guid", "block_id", "block",
    "store.interface", "store.block_shared", "store.block_ptr", "cow", "type_hash",
};

// ---- generated from profiles/cow_lite.sdn ----
struct CowLiteDoc {
    static constexpr std::string_view name = "CowLite";

    using types = type_list<
        /* 0 */ CowLiteProfile,
        /* 1 */ UID256,
        /* 2 */ uint64_t,
        /* 3 */ UID64,
        /* 4 */ CowBlockID<UID64>,
        /* 5 */ AbstractPage<CowBlockID<UID64>, UID256>,
        /* 6 */ ICowStore<CowLiteProfile>,
        /* 7 */ PageShared<ICowStore<CowLiteProfile>, AbstractPage<CowBlockID<UID64>, UID256>, CowBlockID<UID64>>
    >;

    static constexpr Slot slots[] = {
        {"tag",                SlotKind::Type, 0, 0},
        {"api.snapshot_id",    SlotKind::Type, 1, 0},
        {"api.ctr_id",         SlotKind::Type, 1, 0},
        {"api.ctr_size",       SlotKind::Type, 2, 0},
        {"block_guid",         SlotKind::Type, 3, 0},
        {"block_id",           SlotKind::Type, 4, 0},
        {"block",              SlotKind::Type, 5, 0},
        {"store.interface",    SlotKind::Type, 6, 0},
        {"store.block_shared", SlotKind::Type, 7, 0},
        {"store.block_ptr",    SlotKind::Template, -1, 0},
        {"cow",                SlotKind::Bool, -1, 1},
        {"type_hash",          SlotKind::U64,  -1, 348752398579234857ull},
    };

    // Template slots cannot live in the table; the generator emits an alias.
    template <typename Target>
    using block_ptr = CowSharedBlockPtr<Target, ICowStore<CowLiteProfile>,
        PageShared<ICowStore<CowLiteProfile>, AbstractPage<CowBlockID<UID64>, UID256>, CowBlockID<UID64>>>;
};

template <> struct profile_doc<CowLiteProfile> { using type = CowLiteDoc; };

static_assert(missing<CowLiteDoc>(profile_required_slots).size() == 0, missing<CowLiteDoc>(profile_required_slots));

} // namespace memoria::hybrid
