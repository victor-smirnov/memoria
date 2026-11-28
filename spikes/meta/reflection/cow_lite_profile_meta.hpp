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

// Spike, part B: the profile schema and CowLiteProfile written as a value.

#pragma once

#include "profile_meta.hpp"

#include <memoria/profiles/impl/cow_lite_profile.hpp>

namespace memoria::spike {

using std::meta::info;

// The schema: what every profile has. Members without a default are slots a
// profile must fill; completeness is checked by profile_complete().
struct ApiSlots {
    [[=doc("snapshot (version) identifier")]]       info snapshot_id;
    [[=doc("container identifier")]]                info ctr_id;
    [[=doc("container size and position type")]]    info ctr_size;
};

struct StoreSlots {
    [[=doc("store interface the containers call")]]                        info interface;
    [[=doc("per-block shared state")]]                                     info block_shared;
    [[=doc("block pointer template <Target, Store, BlockShared>")]]        info block_ptr;
};

struct ProfileSchema {
    [[=doc("the C++ tag type of the profile")]]          info tag;
    ApiSlots   api;
    [[=doc("globally unique part of a block ID")]]       info block_guid;
    [[=doc("block ID as stored in nodes")]]              info block_id;
    [[=doc("the block header type")]]                    info block;
    StoreSlots store;
    [[=doc("copy-on-write store"), =optional_slot]]      info cow_ops;   // unused here, shows an optional slot
    bool       cow{};
    uint64_t   type_hash{};
};

// The API part shared by all profiles today (CoreApiProfile).
consteval ApiSlots core_api() {
    return ApiSlots{
        .snapshot_id = ^^UID256,
        .ctr_id      = ^^UID256,
        .ctr_size    = ^^uint64_t,
    };
}

// A CoW profile is a function of its tag and block GUID type: the derived
// slots are computed, not restated.
consteval ProfileSchema cow_profile(info tag, info guid, uint64_t hash) {
    ProfileSchema p{};
    p.tag        = tag;
    p.api        = core_api();
    p.block_guid = guid;
    p.block_id   = std::meta::substitute(^^CowBlockID, {guid});
    p.block      = std::meta::substitute(^^AbstractPage, {p.block_id, p.api.snapshot_id});
    p.store.interface    = std::meta::substitute(^^ICowStore, {tag});
    p.store.block_shared = std::meta::substitute(^^PageShared, {p.store.interface, p.block, p.block_id});
    p.store.block_ptr    = ^^CowSharedBlockPtr;
    p.cow        = true;
    p.type_hash  = hash;
    return p;
}

// Not inline, see profile_meta.hpp (uctx).
constexpr ProfileSchema CowLite = cow_profile(^^CowLiteProfile, ^^UID64, 348752398579234857ull);

// Tag type to profile value; the bridge for code templated on the tag.
template <typename Tag> constexpr ProfileSchema profile_of = {};
template <> constexpr ProfileSchema profile_of<CowLiteProfile> = CowLite;

// Apply a template slot to a target type, the way SharedBlockPtrTF does.
template <const auto& Profile, typename Target>
using profile_block_ptr = [: std::meta::substitute(Profile.store.block_ptr,
                                                    {^^Target, Profile.store.interface, Profile.store.block_shared}) :];

} // namespace memoria::spike
