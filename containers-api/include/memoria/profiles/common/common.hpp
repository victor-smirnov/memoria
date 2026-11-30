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
#include <memoria/profiles/query.hpp>

namespace memoria {

// Short names for the profile queries (memoria/profiles/query.hpp), by the
// profile's tag type. Profile is an implementation profile (CowProfile),
// ApiProfileT an API profile (CoreApiProfile).

template <typename Profile>
using ApiProfile = profiles::profile_type<Profile, "api.tag">;

template <typename Profile>
using ProfileBlockType = profiles::profile_type<Profile, "block">;

template <typename Profile>
using ProfileStoreType = profiles::profile_type<Profile, "store.type">;

template <typename Profile>
using ProfileBlockID = profiles::profile_type<Profile, "block_id">;

template <typename Profile>
using ProfileBlockGUID = profiles::profile_type<Profile, "block_guid">;

template <typename Profile>
using ProfileCtrID = profiles::profile_type<Profile, "api.ctr_id">;

template <typename ApiProfileT>
using ApiProfileCtrID = profiles::api_type<ApiProfileT, "ctr_id">;

template <typename Profile>
using ProfileSnapshotID = profiles::profile_type<Profile, "api.snapshot_id">;

template <typename ApiProfileT>
using ApiProfileSnapshotID = profiles::api_type<ApiProfileT, "snapshot_id">;

template <typename Profile>
using ProfileCtrSizeT = profiles::profile_type<Profile, "api.ctr_size">;

template <typename ApiProfileT>
using ApiProfileCtrSizeT = profiles::api_type<ApiProfileT, "ctr_size">;

template <typename Profile>
using ProfileBlockShared = profiles::profile_type<Profile, "store.block_shared">;

// The shared block pointer of the profile to a block of type BlockT.
template <typename Profile, typename BlockT>
using ProfileSharedBlockPtrTF = profiles::profile_template<
    Profile, "store.block_ptr", BlockT, ProfileStoreType<Profile>, ProfileBlockShared<Profile>
>;

template <typename Profile>
using ProfileSharedBlockPtr = ProfileSharedBlockPtrTF<Profile, ProfileBlockType<Profile>>;

template <typename Profile>
using ProfileSharedBlockConstPtr = ProfileSharedBlockPtrTF<Profile, const ProfileBlockType<Profile>>;

template <typename Profile>
inline constexpr bool ProfileIsCoW = profiles::profile_value<Profile, "cow">;

// The type hash of every registered profile and API profile is its
// description's type_hash.
template <typename T>
    requires (profiles::is_profile<T>)
struct TypeHash<T>: UInt64Value<profiles::profile_value<T, "type_hash">> {};

template <typename T>
    requires (profiles::is_api_profile<T>)
struct TypeHash<T>: UInt64Value<profiles::api_value<T, "type_hash">> {};

template <typename ID> struct IDTools;

}
