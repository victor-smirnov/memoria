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

// Spike, part B, hybrid: the same queries as reflection/profile_spike.cpp.
// Error demos: -DSPIKE_ERROR=1 (misspelled path), 2 (misspelled nested path),
// 4 (incomplete document), 5 (value slot read as a type).

#include "cow_lite_profile_doc.hpp"

#include <type_traits>

namespace memoria::hybrid {

using P = CowLiteProfile;

static_assert(std::is_same_v<profile_type<CowLiteProfile, "block_id">,           ProfileBlockID<P>>);
static_assert(std::is_same_v<profile_type<CowLiteProfile, "block_guid">,         ProfileBlockGUID<P>>);
static_assert(std::is_same_v<profile_type<CowLiteProfile, "block">,              ProfileBlockType<P>>);
static_assert(std::is_same_v<profile_type<CowLiteProfile, "api.snapshot_id">,    ProfileSnapshotID<P>>);
static_assert(std::is_same_v<profile_type<CowLiteProfile, "api.ctr_id">,         ProfileCtrID<P>>);
static_assert(std::is_same_v<profile_type<CowLiteProfile, "api.ctr_size">,       ProfileCtrSizeT<P>>);
static_assert(std::is_same_v<profile_type<CowLiteProfile, "store.interface">,    ProfileStoreType<P>>);
static_assert(std::is_same_v<profile_type<CowLiteProfile, "store.block_shared">, ProfileBlockShared<P>>);
static_assert(std::is_same_v<CowLiteDoc::block_ptr<ProfileBlockType<P>>,               ProfileSharedBlockPtr<P>>);
static_assert(profile_value<CowLiteProfile, "cow"> == ProfileIsCoW<P>);
static_assert(profile_value<CowLiteProfile, "type_hash"> == TypeHashV<CowLiteProfile>);

template <typename Profile>
using ProfileBlockIDH = profile_type<Profile, "block_id">;

template <typename Profile>
struct BlockRef {
    ProfileBlockIDH<Profile> id;
    profile_type<Profile, "api.snapshot_id"> snapshot;
};

static_assert(std::is_same_v<ProfileBlockIDH<CowLiteProfile>, ProfileBlockID<CowLiteProfile>>);
static_assert(std::is_same_v<decltype(BlockRef<CowLiteProfile>::id), ProfileBlockID<CowLiteProfile>>);

#if SPIKE_ERROR == 1
using E1 = profile_type<CowLiteProfile, "blokc_id">;
#elif SPIKE_ERROR == 2
using E2 = profile_type<CowLiteProfile, "store.interfac">;
#elif SPIKE_ERROR == 4
struct BrokenDoc {
    static constexpr std::string_view name = "Broken";
    using types = type_list<CowLiteProfile>;
    static constexpr Slot slots[] = {
        {"tag", SlotKind::Type, 0, 0},
        {"cow", SlotKind::Bool, -1, 1},
    };
};
static_assert(missing<BrokenDoc>(profile_required_slots).size() == 0, missing<BrokenDoc>(profile_required_slots));
#elif SPIKE_ERROR == 5
using E5 = profile_type<CowLiteProfile, "cow">;
#endif

} // namespace memoria::hybrid

int main() {
    memoria::hybrid::BlockRef<memoria::CowLiteProfile> ref{};
    return ref.id.value().value() == 0 ? 0 : 1;
}
