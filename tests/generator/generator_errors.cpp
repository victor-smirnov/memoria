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

// The compile-time error paths of the container registry
// (memoria/generator/registry.hpp). Built without GENERATOR_ERROR, this file
// must compile and the program prints the number of instances; with
// -DGENERATOR_ERROR=N it must fail with the message CMakeLists.txt here
// expects:
//
//    1  an unknown type in the registry       a core instance that is not a container
//    2  a rule that makes two instances       a profile whose rule makes the file of a
//       with one file name                    core instance
//    3  a profile not in the registry         MEMORIA_DISABLED_PROFILES names NoCowProfil

#include <memoria/generator/enabled.hpp>

#include <cstdio>

namespace memoria::generator_errors {

using namespace memoria::generator;
using namespace memoria::profiles;

struct NotAContainer {};

#if GENERATOR_ERROR == 1
inline constexpr info core[] = {^^Map<BigInt, Varchar>, ^^NotAContainer};
inline constexpr std::span<const Instance> insts = std::define_static_array(instances_of(kinds, core, registry));
inline constexpr Plain reg = plain_of(kinds, insts, registry, false);
static_assert(registry_message(reg, false).empty(), registry_message(reg, false));
#elif GENERATOR_ERROR == 2
// Like NoCowProfile, with a block map rule: its block_id is UID256, so the
// rule makes Map<UID256, UID256>, a core instance.
struct DupTag {};
inline constexpr ProfileDesc dup = derive({
    .name       = "DupProfile",
    .type_hash  = 3,
    .tag        = ^^DupTag,
    .api        = &defs::core_api,
    .cow        = false,
    .block_guid = ^^UID256,
    .block_id   = ^^UID256,
    .store      = { .interface = ^^IStore },
    .implementation = "memoria/profiles/impl/no_cow_profile.hpp",
    .service_containers = rule::rules({rule::apply(^^Map, {rule::fixed(^^UID256), rule::slot("block_id")})}),
});
inline constexpr std::array<const ProfileDesc*, 2> profs{&defs::cow, &dup};
inline constexpr std::span<const Instance> insts = std::define_static_array(instances_of(kinds, core_instances, profs));
inline constexpr Plain reg = plain_of(kinds, insts, profs, false);
static_assert(registry_message(reg, false).empty(), registry_message(reg, false));
#elif GENERATOR_ERROR == 3
inline constexpr std::string_view disabled[] = {"CowProfile", "NoCowProfil"};
static_assert(switches_message(generator::detail::checked, disabled).empty(),
              switches_message(generator::detail::checked, disabled));
#endif

}

int main()
{
    std::printf("%zu instances\n", memoria::generator::instances.size());
    return 0;
}
