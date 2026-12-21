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

// The error paths of the profile queries and descriptions. Built without
// PROFILE_ERROR, this file must compile and the program prints the registry;
// with -DPROFILE_ERROR=N it must fail with the message CMakeLists.txt here
// expects:
//
//    1  misspelled path                        profile_type<CowLiteProfile, "blokc_id">
//    2  misspelled nested path                 profile_type<CowLiteProfile, "store.interfac">
//    3  misspelled path in the API profile     profile_type<CowProfile, "api.ctr_idd">
//    4  a type that is not a registered profile
//    5  a type that is not a registered API profile
//    6  a value slot read as a type            profile_type<CowLiteProfile, "cow">
//    7  a type slot read as a value            profile_value<CowLiteProfile, "block_id">
//    8  a missing slot                          a registry with a profile without block_guid
//    9  a derived slot without its input       derive() of a profile without block_id
//   10  a template slot holding a type          .store.interface = ^^ICowStore<...>
//   11  an API profile not in the registry      a profile whose api is a copy of core_api
//   12  an API profile mismatch                 require_api<CowProfile, OtherApiProfile>
//   13  two profiles with one name              a registry with CowProfile twice
//   14  a service-container rule with a         a registry with a profile whose rule
//       misspelled slot                         reads block_idd
//   15  a binding repeated                      a registry with an API profile that
//                                               binds int to BigInt twice
//   16  a value the API profile does not take   Map<BigInt, BigInt>::upsert_key(uint64_t, ...)

// Only the descriptions and the queries: they need the templates they name
// declared, not defined (memoria/profiles/forward.hpp). Error 16 is of the
// containers' API.
#include <memoria/profiles/query.hpp>
#if PROFILE_ERROR == 16
#include <memoria/api/map/map_api.hpp>
#endif

#include <cstdio>

namespace memoria::profile_errors {

using namespace memoria::profiles;

struct NotAProfile {};

// The queries that work, for contrast.
static_assert(std::is_same_v<profile_type<CowLiteProfile, "block_id">, CowBlockID<UID64>>);
static_assert(std::is_same_v<profile_type<CowProfile, "api.ctr_id">, UID256>);
static_assert(profile_value<CowLiteProfile, "cow">);
static_assert(!is_profile<NotAProfile>);
static_assert(require_api_v<CowProfile, CoreApiProfile>);

#if PROFILE_ERROR == 1
using E = profile_type<CowLiteProfile, "blokc_id">;
#elif PROFILE_ERROR == 2
using E = profile_type<CowLiteProfile, "store.interfac">;
#elif PROFILE_ERROR == 3
using E = profile_type<CowProfile, "api.ctr_idd">;
#elif PROFILE_ERROR == 4
using E = profile_type<NotAProfile, "block_id">;
#elif PROFILE_ERROR == 5
using E = api_type<NotAProfile, "ctr_id">;
#elif PROFILE_ERROR == 6
using E = profile_type<CowLiteProfile, "cow">;
#elif PROFILE_ERROR == 7
constexpr auto e = profile_value<CowLiteProfile, "block_id">;
#elif PROFILE_ERROR == 8
struct BrokenTag {};
inline constexpr ProfileDesc broken = derive({
    .name       = "Broken",
    .type_hash  = 1,
    .tag        = ^^BrokenTag,
    .api        = &defs::core_api,
    .cow        = true,
    .block_id   = ^^CowBlockID<UID64>,
    .store      = { .interface = ^^ICowStore },
    .implementation = "memoria/profiles/impl/cow_lite_profile.hpp",
});
inline constexpr std::array<const ProfileDesc*, 1> broken_registry{&broken};
static_assert(registry_message(api_registry, broken_registry).empty(), registry_message(api_registry, broken_registry));
#elif PROFILE_ERROR == 9
struct BrokenTag {};
inline constexpr ProfileDesc broken = derive({
    .name       = "Broken",
    .type_hash  = 1,
    .tag        = ^^BrokenTag,
    .api        = &defs::core_api,
    .cow        = true,
    .block_guid = ^^UID64,
    .store      = { .interface = ^^ICowStore },
});
#elif PROFILE_ERROR == 10
struct BrokenTag {};
inline constexpr ProfileDesc broken = derive({
    .name       = "Broken",
    .type_hash  = 1,
    .tag        = ^^BrokenTag,
    .api        = &defs::core_api,
    .cow        = true,
    .block_guid = ^^UID64,
    .block_id   = ^^CowBlockID<UID64>,
    .store      = { .interface = ^^ICowStore<CowLiteProfile> },
});
#elif PROFILE_ERROR == 11
inline constexpr ApiProfileDesc stray_api = defs::core_api;
struct StrayTag {};
inline constexpr ProfileDesc stray = derive({
    .name       = "Stray",
    .type_hash  = 1,
    .tag        = ^^StrayTag,
    .api        = &stray_api,
    .cow        = true,
    .block_guid = ^^UID64,
    .block_id   = ^^CowBlockID<UID64>,
    .store      = { .interface = ^^ICowStore },
});
inline constexpr std::array<const ProfileDesc*, 1> stray_registry{&stray};
static_assert(registry_message(api_registry, stray_registry).empty(), registry_message(api_registry, stray_registry));
#elif PROFILE_ERROR == 12
// A second API profile, registered in a local registry: CowProfile has the
// other one.
struct OtherApiProfile {};
inline constexpr ApiProfileDesc other_api {
    .name        = "OtherApiProfile",
    .type_hash   = 2,
    .tag         = ^^OtherApiProfile,
    .snapshot_id = ^^UID64,
    .ctr_id      = ^^UID64,
    .ctr_size    = ^^::uint64_t,
};
static_assert(api_mismatch_error(profile_name<CowProfile>, profiles::detail::profile_entry<CowProfile>::desc.api->name,
                                 other_api.name).empty(),
              static_string(api_mismatch_error(profile_name<CowProfile>,
                                               profiles::detail::profile_entry<CowProfile>::desc.api->name, other_api.name)));
#elif PROFILE_ERROR == 13
inline constexpr std::array<const ProfileDesc*, 2> twice{&defs::cow, &defs::cow};
static_assert(registry_message(api_registry, twice).empty(), registry_message(api_registry, twice));
#elif PROFILE_ERROR == 14
struct BrokenTag {};
inline constexpr ProfileDesc broken = derive({
    .name       = "Broken",
    .type_hash  = 1,
    .tag        = ^^BrokenTag,
    .api        = &defs::core_api,
    .cow        = true,
    .block_guid = ^^UID64,
    .block_id   = ^^CowBlockID<UID64>,
    .store      = { .interface = ^^ICowStore },
    .implementation = "memoria/profiles/impl/cow_lite_profile.hpp",
    .service_containers = rule::rules({rule::apply(^^Map, {rule::fixed(^^UID256), rule::slot("block_idd")})}),
});
inline constexpr std::array<const ProfileDesc*, 1> broken_registry{&broken};
static_assert(registry_message(api_registry, broken_registry).empty(), registry_message(api_registry, broken_registry));
#elif PROFILE_ERROR == 15
inline constexpr ApiProfileDesc repeated {
    .name        = "Repeated",
    .type_hash   = 2,
    .tag         = ^^NotAProfile,
    .snapshot_id = ^^UID256,
    .ctr_id      = ^^UID256,
    .ctr_size    = ^^::uint64_t,
    .bindings    = rule::rules({
        rule::apply(^^bind, {rule::fixed(^^int), rule::fixed(^^BigInt)}),
        rule::apply(^^bind, {rule::fixed(^^int), rule::fixed(^^BigInt)}),
    }),
    .batch_entries = 1,
};
inline constexpr std::array<const ApiProfileDesc*, 2> apis{&defs::core_api, &repeated};
static_assert(registry_message(apis, registry).empty(), registry_message(apis, registry));
#elif PROFILE_ERROR == 16
void upsert(ICtrApi<Map<BigInt, BigInt>, CoreApiProfile>& map) {
    map.upsert_key(uint64_t{1}, int64_t{2});
}
#endif

}

int main()
{
    constexpr std::string_view d = memoria::profiles::describe_registry();
    std::fwrite(d.data(), 1, d.size(), stdout);
    return 0;
}
