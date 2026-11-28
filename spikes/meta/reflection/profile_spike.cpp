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

// Spike, part B: queries over the reflected CowLite profile, checked
// against today's ProfileTraits<CowLiteProfile>.
//
// Error demos (compile with -DSPIKE_ERROR=N, see docs/metaprogramming-prototype.md):
//   1  misspelled path, static_assert form       profile_type<CowLite, "blokc_id">
//   2  misspelled nested path                    profile_type<CowLite, "store.interfac">
//   3  misspelled path, constexpr exception form typename [: profile_slot(CowLite, "blokc_id") :]
//   4  incomplete profile                        a profile without block_id and store.interface
//   5  value slot read as a type                 profile_type<CowLite, "cow">

#include "cow_lite_profile_meta.hpp"

#include <cstdio>
#include <type_traits>

namespace memoria::spike {

using Traits = ProfileTraits<CowLiteProfile>;

static_assert(profile_complete<CowLite>(), profile_missing_message<CowLite>());

static_assert(std::is_same_v<profile_type<CowLite, "block_id">,        Traits::BlockID>);
static_assert(std::is_same_v<profile_type<CowLite, "block_guid">,      Traits::BlockGUID>);
static_assert(std::is_same_v<profile_type<CowLite, "block">,           Traits::Block>);
static_assert(std::is_same_v<profile_type<CowLite, "api.snapshot_id">, Traits::SnapshotID>);
static_assert(std::is_same_v<profile_type<CowLite, "api.ctr_id">,      Traits::CtrID>);
static_assert(std::is_same_v<profile_type<CowLite, "api.ctr_size">,    Traits::CtrSizeT>);
static_assert(std::is_same_v<profile_type<CowLite, "store.interface">, Traits::StoreType>);
static_assert(std::is_same_v<profile_type<CowLite, "store.block_shared">, Traits::BlockShared>);
static_assert(std::is_same_v<profile_block_ptr<CowLite, Traits::Block>,       Traits::SharedBlockPtr>);
static_assert(std::is_same_v<profile_block_ptr<CowLite, const Traits::Block>, Traits::SharedBlockConstPtr>);
static_assert(profile_value<CowLite, "cow"> == Traits::IsCoW);
static_assert(profile_value<CowLite, "type_hash"> == TypeHashV<CowLiteProfile>);

// The throwing form gives the same type.
static_assert(std::is_same_v<typename [: profile_slot(CowLite, "store.interface") :], Traits::StoreType>);

// A piece of real code: today these read ProfileTraits<Profile>::BlockID etc.
template <typename Profile>
using ProfileBlockIDR = profile_type<profile_of<Profile>, "block_id">;

template <typename Profile>
using ProfileStoreTypeR = profile_type<profile_of<Profile>, "store.interface">;

template <typename Profile>
struct BlockRef {
    ProfileBlockIDR<Profile> id;
    profile_type<profile_of<Profile>, "api.snapshot_id"> snapshot;
};

static_assert(std::is_same_v<ProfileBlockIDR<CowLiteProfile>, ProfileBlockID<CowLiteProfile>>);
static_assert(std::is_same_v<ProfileStoreTypeR<CowLiteProfile>, ProfileStoreType<CowLiteProfile>>);
static_assert(std::is_same_v<decltype(BlockRef<CowLiteProfile>::id), ProfileBlockID<CowLiteProfile>>);

#if SPIKE_ERROR == 1
using E1 = profile_type<CowLite, "blokc_id">;
#elif SPIKE_ERROR == 2
using E2 = profile_type<CowLite, "store.interfac">;
#elif SPIKE_ERROR == 3
using E3 = typename [: profile_slot(CowLite, "blokc_id") :];
#elif SPIKE_ERROR == 4
consteval ProfileSchema broken() {
    ProfileSchema p = CowLite;
    p.block_id = {};
    p.store.interface = {};
    return p;
}
constexpr ProfileSchema Broken = broken();
static_assert(profile_complete<Broken>(), profile_missing_message<Broken>());
#elif SPIKE_ERROR == 5
using E5 = profile_type<CowLite, "cow">;
#endif

} // namespace memoria::spike

int main() {
    using namespace memoria::spike;
    std::fputs(describe_profile<CowLite>(), stdout);
    memoria::spike::BlockRef<memoria::CowLiteProfile> ref{};
    return ref.id.value().value() == 0 ? 0 : 1;
}
