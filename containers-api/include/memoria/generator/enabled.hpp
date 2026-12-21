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

// The profiles this build is made for. Every profile of the registry
// (memoria/profiles/all.hpp) is built unless CMake's MEMORIA_DISABLED_PROFILES
// names it; CMake writes that list into profile_switches.hpp and passes it to
// MBT as --disable, so the generated files and the C++ below agree. A name
// that is not a registered profile stops the compile here.
//
// The rows are plan.hpp's expand(), the function MBT runs, so the
// initialization loops over the same instances MBT writes files for.

#pragma once

#include <memoria/generator/registry.hpp>
#include <memoria/generator/profile_switches.hpp>

#include <span>
#include <string_view>
#include <vector>

namespace memoria::generator {

// "" when every name in `disabled` is a registered profile.
consteval std::string switches_error(const Plain& reg, std::span<const std::string_view> disabled)
{
    std::string out;
    for (auto name: disabled) {
        if (find_profile(reg, name) < 0) {
            if (!out.empty()) add(out, "\n");
            add(out, cat("MEMORIA_DISABLED_PROFILES: ", unknown_profile_error(reg, name)));
        }
    }
    return out;
}

consteval std::string_view switches_message(const Plain& reg, std::span<const std::string_view> disabled)
{
    auto e = switches_error(reg, disabled);
    return e.empty() ? std::string_view() : profiles::static_string(cat("the profile switches are not valid:\n", e));
}

static_assert(switches_message(detail::checked, switches::disabled_profiles).empty(),
              switches_message(detail::checked, switches::disabled_profiles));

// One flag per profile of the registry.
consteval std::vector<bool> enabled_flags(const Plain& reg, std::span<const std::string_view> disabled)
{
    std::vector<bool> flags(reg.profiles.size(), true);
    for (auto name: disabled) {
        int p = find_profile(reg, name);
        if (p >= 0) flags[static_cast<std::size_t>(p)] = false;
    }
    return flags;
}

namespace detail {

consteval std::vector<const ProfileDesc*> enabled_list()
{
    auto flags = enabled_flags(checked, switches::disabled_profiles);
    std::vector<const ProfileDesc*> out;
    for (std::size_t p = 0; p < profiles::registry.size(); p++) {
        if (flags[p]) out.push_back(profiles::registry[p]);
    }
    return out;
}

}

// The enabled profiles, in the registry's order.
inline constexpr std::span<const ProfileDesc* const> enabled_profiles = std::define_static_array(detail::enabled_list());

// Whether the build is made for profile P (a profile tag; one that is not
// registered is an error naming the registered ones).
template <typename Profile>
inline constexpr bool profile_enabled =
    enabled_flags(detail::checked, switches::disabled_profiles)[
        static_cast<std::size_t>(profiles::detail::profile_entry<Profile>::index)];

// An instance for an enabled profile, as types.
struct EnabledInstance {
    info type;      // the container
    info profile;   // the profile's tag
};

namespace detail {

consteval std::vector<EnabledInstance> enabled_instances_of(Group group)
{
    auto rows = expand(checked, enabled_flags(checked, switches::disabled_profiles));
    std::vector<EnabledInstance> out;
    for (auto r: rows) {
        if (instances[r.instance].group == group) {
            out.push_back(EnabledInstance{instances[r.instance].type, profiles::registry[r.profile]->tag});
        }
    }
    return out;
}

consteval std::vector<info> types_of(Group group)
{
    std::vector<info> out;
    for (const auto& i: enabled_instances_of(group)) {
        bool seen = false;
        for (auto t: out) seen = seen || t == i.type;
        if (!seen) out.push_back(i.type);
    }
    return out;
}

}

// The rows of a group for the enabled profiles, in MBT's order: one
// generated file each.
template <Group G>
inline constexpr std::span<const EnabledInstance> enabled_instances =
    std::define_static_array(detail::enabled_instances_of(G));

// The container types of a group's rows, each once, in the order of first
// use.
template <Group G>
inline constexpr std::span<const info> instance_types = std::define_static_array(detail::types_of(G));

}
