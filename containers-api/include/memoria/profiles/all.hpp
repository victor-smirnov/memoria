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

// The registry: every API profile and every implementation profile. A
// profile is added with one file in defs/ and one line here. The queries
// (query.hpp) find a profile by its tag type in this registry; a tag that is
// not here is a compile error naming the registered profiles.
//
// The order is the order of describe() and of the loops over profiles
// (InitProfileMetadata).

#pragma once

#include <memoria/profiles/defs/api/core.hpp>
#include <memoria/profiles/defs/cow.hpp>
#include <memoria/profiles/defs/cow_lite.hpp>
#include <memoria/profiles/defs/no_cow.hpp>

#include <array>

namespace memoria::profiles {

inline constexpr std::array<const ApiProfileDesc*, 1> api_registry {
    &defs::core_api,
};

inline constexpr std::array<const ProfileDesc*, 3> registry {
    &defs::cow,
    &defs::cow_lite,
    &defs::no_cow,
};

inline constexpr std::string_view registry_header = "memoria/profiles/all.hpp";

namespace detail {

template <typename Desc>
consteval std::string_view name_or_unnamed(const Desc& d)
{
    return d.name.empty() ? std::string_view("<unnamed>") : d.name;
}

template <typename Desc>
consteval std::span<const char* const> names_of(std::span<const Desc* const> descs)
{
    std::vector<const char*> names;
    for (const auto* d: descs) {
        names.push_back(std::define_static_string(name_or_unnamed(*d)));
    }
    return std::define_static_array(names);
}

}

// The problems of a registry, "" when there are none: an incomplete
// description, a slot of the wrong kind, a profile whose API profile is not
// registered, two descriptions with one name, tag or type hash. all.hpp checks
// the registry above with it; the tests check broken ones.
consteval std::string registry_error(
        std::span<const ApiProfileDesc* const> apis,
        std::span<const ProfileDesc* const> profiles)
{
    std::string out;
    auto add = [&](const std::string& msg) {
        if (!msg.empty()) {
            if (!out.empty()) profiles::add(out, "\n");
            profiles::add(out, msg);
        }
    };

    auto api_names = detail::names_of(apis);
    auto profile_names = detail::names_of(profiles);

    for (const auto* a: apis) {
        auto name = detail::name_or_unnamed(*a);
        auto t = slot_table(*a);
        add(completeness_error(t.slots, "API profile", name));
        if (!t.errors.empty()) add(cat("API profile '", name, "': ", t.errors));
        auto rules = api_rules_error(*a);
        if (!rules.empty()) add(cat("API profile '", name, "': ", rules));
    }

    for (const auto* p: profiles) {
        auto name = detail::name_or_unnamed(*p);
        auto t = slot_table(*p);
        add(completeness_error(t.slots, "profile", name));
        if (!t.errors.empty()) add(cat("profile '", name, "': ", t.errors));

        for (std::size_t r = 0; r < p->service_containers.size(); r++) {
            add(rule_error(profiles::detail::flatten_rule(p->service_containers[r]), t.slots, name, r));
        }

        if (!p->api->name.empty()) {
            bool found = false;
            for (const auto* a: apis) {
                found = found || std::meta::reflect_object(*a) == std::meta::reflect_object(*p->api);
            }
            if (!found) {
                add(api_unregistered_error(name, p->api->name, api_names));
            }
        }
    }

    auto dup_api = duplicate_name(api_names);
    if (!dup_api.empty()) add(cat("two API profiles are named '", dup_api, "'"));
    auto dup = duplicate_name(profile_names);
    if (!dup.empty()) add(cat("two profiles are named '", dup, "'"));

    std::vector<std::uint64_t> hashes;
    std::vector<std::string_view> all_names;
    for (std::size_t c = 0; c < apis.size(); c++) {
        hashes.push_back(apis[c]->type_hash);
        all_names.push_back(api_names[c]);
    }
    for (std::size_t c = 0; c < profiles.size(); c++) {
        hashes.push_back(profiles[c]->type_hash);
        all_names.push_back(profile_names[c]);
    }
    auto dh = duplicate_value(hashes);
    if (dh.first >= 0) {
        add(cat("'", all_names[dh.first], "' and '", all_names[dh.second],
                "' have the same type hash ", detail::number_text(hashes[dh.first])));
    }

    for (std::size_t i = 0; i < profiles.size(); i++) {
        for (std::size_t j = i + 1; j < profiles.size(); j++) {
            if (profiles[i]->tag != info{} &&
                std::meta::dealias(profiles[i]->tag) == std::meta::dealias(profiles[j]->tag)) {
                add(cat("profiles '", profile_names[i], "' and '", profile_names[j], "' have the same tag ",
                        std::meta::display_string_of(profiles[i]->tag)));
            }
        }
    }
    return out;
}

// The registry_error() message in static storage, with a first line; empty
// when the registry is valid.
consteval std::string_view registry_message(
        std::span<const ApiProfileDesc* const> apis,
        std::span<const ProfileDesc* const> profiles)
{
    auto e = registry_error(apis, profiles);
    return e.empty() ? std::string_view() : static_string(cat("the profile registry is not valid:\n", e));
}

static_assert(registry_message(api_registry, registry).empty(), registry_message(api_registry, registry));

}
