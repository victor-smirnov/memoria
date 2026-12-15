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

// The container registry (docs/metaprogramming-design.md, "The generator"):
// the container kinds and their factories, the core instances, and, through
// the profile registry (memoria/profiles/all.hpp), each profile's
// service-container rules. MBT (mbt/main.cpp) reads it by reflection and
// writes one instantiation file per instance and enabled profile; the
// container initialization (init_core_containers, init_store_containers)
// loops over it with `template for`.
//
// The header holds descriptions and declarations of the container types, not
// their implementations, so every generated file includes it to name its
// instance by index: `typename [: generator::instance_type(17) :]`.
//
// Reflection is used at the edges only. instances() monomorphizes the rules
// (memoria/profiles/rules.hpp checks them, realize_rule substitutes);
// plain() extracts the names and headers; the algorithms on that plain data
// are in plan.hpp.

#pragma once

#include <memoria/generator/plan.hpp>
#include <memoria/profiles/all.hpp>

#include <memoria/api/allocation_map/allocation_map_api_factory.hpp>
#include <memoria/api/map/map_api_factory.hpp>
#include <memoria/api/multimap/multimap_api_factory.hpp>
#include <memoria/api/sequence/sequence_api_factory.hpp>
#include <memoria/api/set/set_api_factory.hpp>
#include <memoria/api/vector/vector_api_factory.hpp>

#include <memoria/core/datatypes/core.hpp>
#include <memoria/core/datatypes/writ_doc_dt.hpp>
#include <memoria/core/tools/fixed_array.hpp>
#include <memoria/core/tools/uid_256.hpp>
#include <memoria/core/tools/uid_64.hpp>
#include <memoria/core/tools/uuid.hpp>

#include <meta>
#include <span>
#include <string_view>
#include <vector>

namespace memoria::generator {

using std::meta::info;
using profiles::ProfileDesc;

// A container kind: a container template (^^Map) or class (^^AllocationMap)
// and its factory. `factory` picks the instantiation macro,
// MMA_INSTANTIATE_CTR_BTSS or MMA_INSTANTIATE_CTR_BTFL
// (memoria/api/common/ctr_api.hpp); `headers` are the factory's headers,
// which a generated file includes first.
struct ContainerKind {
    info entity;
    std::string_view factory;
    std::span<const std::string_view> headers;
};

namespace kinds_detail {

inline constexpr std::string_view map[] = {
    "memoria/containers/map/map_factory.hpp",
    "memoria/containers/map/map_impl.hpp",
};
inline constexpr std::string_view set[] = {
    "memoria/containers/set/set_factory.hpp",
    "memoria/containers/set/set_api_impl.hpp",
};
inline constexpr std::string_view vector[] = {
    "memoria/containers/vector/vctr_factory.hpp",
    "memoria/containers/vector/vector_api_impl.hpp",
};
inline constexpr std::string_view multimap[] = {
    "memoria/containers/multimap/multimap_factory.hpp",
    "memoria/containers/multimap/multimap_impl.hpp",
};
inline constexpr std::string_view allocation_map[] = {
    "memoria/containers/allocation_map/allocation_map_factory.hpp",
    "memoria/containers/allocation_map/allocation_map_api_impl.hpp",
    "memoria/containers/allocation_map/allocation_map_impl.hpp",
};
inline constexpr std::string_view sequence[] = {
    "memoria/containers/sequence/sequence_factory.hpp",
    "memoria/containers/sequence/sequence_api_impl.hpp",
};

}

inline constexpr ContainerKind kinds[] = {
    {^^Map,           "BTSS", kinds_detail::map},
    {^^Set,           "BTSS", kinds_detail::set},
    {^^Vector,        "BTSS", kinds_detail::vector},
    {^^Multimap,      "BTFL", kinds_detail::multimap},
    {^^AllocationMap, "BTSS", kinds_detail::allocation_map},
    {^^Sequence,      "BTSS", kinds_detail::sequence},
};

// The core instances, built in the Containers library for every enabled
// profile. The service containers of the stores are rules in the profile
// descriptions (memoria/profiles/defs/service_containers.hpp).
inline constexpr info core_instances[] = {
    ^^Set<FixedArray<16>>,
    ^^Set<Varchar>,
    ^^Set<UUID>,
    ^^Vector<Varchar>,
    ^^Vector<UTinyInt>,
    ^^Map<Varchar, Varchar>,
    ^^Map<BigInt, Varchar>,
    ^^Multimap<Varchar, Varchar>,
    ^^Map<BigInt, BigInt>,
    ^^Map<UID256, UID256>,
    ^^Map<UID256, UID64>,
    ^^Multimap<BigInt, UTinyInt>,
    ^^Multimap<UUID, UTinyInt>,
    ^^Multimap<UBigInt, UBigInt>,
    ^^Map<BigInt, WritDoc>,
    ^^Map<WritKey, WritDoc>,
    ^^Set<WritKey>,
    ^^Multimap<WritKey, UBigInt>,
    ^^Multimap<RowId, UTinyInt>,
    ^^Vector<UBigInt>,          // SS6: a spill's words (docs/session-store-design.md)
};

// One instance: a core instance, or a service container that a profile's
// rule made for that profile.
struct Instance {
    info type;              // without aliases
    Group group;
    int profile;            // -1 for a core instance; else the profile's index in the profile registry
    std::uint32_t source;   // the index in core_instances, or in the profile's service_containers
    int kind;               // the index in kinds, -1 when none matches
};

namespace detail {

// The kind of `type`, or -1.
consteval int kind_of(std::span<const ContainerKind> kinds, info type)
{
    for (std::size_t k = 0; k < kinds.size(); k++) {
        info e = kinds[k].entity;
        if (std::meta::is_template(e)) {
            if (std::meta::has_template_arguments(type) && std::meta::template_of(type) == e) {
                return static_cast<int>(k);
            }
        }
        else if (std::meta::dealias(e) == type) {
            return static_cast<int>(k);
        }
    }
    return -1;
}

// "memoria::Map" for a template, the type's name otherwise.
consteval std::string short_name(info r)
{
    if (std::meta::is_template(r)) {
        return profiles::detail::qualified_name(r);
    }
    if (std::meta::has_template_arguments(r)) {
        return profiles::detail::qualified_name(std::meta::template_of(r));
    }
    return cat(std::meta::display_string_of(r));
}

}

// The instances of a registry: the core instances, then every profile's
// rules in the profile registry's order, each monomorphized on that
// profile's slots. Every profile counts, enabled or not, so that the index
// of an instance does not depend on the build's profile switches. The rules
// must pass rule_error() (all.hpp checks the profile registry).
consteval std::vector<Instance> instances_of(
        std::span<const ContainerKind> kinds,
        std::span<const info> core,
        std::span<const ProfileDesc* const> profiles)
{
    std::vector<Instance> out;
    for (std::size_t c = 0; c < core.size(); c++) {
        info t = std::meta::dealias(core[c]);
        out.push_back(Instance{t, Group::core, -1, static_cast<std::uint32_t>(c), detail::kind_of(kinds, t)});
    }
    for (std::size_t p = 0; p < profiles.size(); p++) {
        const auto& desc = *profiles[p];
        auto table = profiles::slot_table(desc);
        for (std::size_t r = 0; r < desc.service_containers.size(); r++) {
            info t = profiles::realize_rule(desc.service_containers[r], table);
            out.push_back(Instance{t, Group::store, static_cast<int>(p), static_cast<std::uint32_t>(r),
                                   detail::kind_of(kinds, t)});
        }
    }
    return out;
}

inline constexpr std::span<const Instance> instances =
    std::define_static_array(instances_of(kinds, core_instances, profiles::registry));

// The type of instance `index`: a generated file names its container by
//     using CtrName = typename [: generator::instance_type(17) :];
consteval info instance_type(std::size_t index)
{
    return instances[index].type;
}

// The type name of instance `index`.
consteval std::string_view instance_name(std::size_t index)
{
    return profiles::static_string(std::meta::display_string_of(instances[index].type));
}

// The message of a generated file whose indices no longer name the instance
// and profile it was generated for, "" when they do. A generated file
// checks it with static_assert, so that a stale file says so.
consteval std::string_view stale_message(
        std::size_t index, std::string_view expected,
        std::size_t profile, std::string_view expected_profile)
{
    if (index >= instances.size() || instance_name(index) != expected) {
        return profiles::static_string(cat(
            "this file was generated for instance ", number_text(index), ", ", expected, ", but the registry (",
            registry_header, ") has ",
            index < instances.size() ? instance_name(index) : std::string_view("no such instance"),
            " there; rerun CMake to regenerate the instantiation files"));
    }
    if (profile >= profiles::registry.size() || profiles::registry[profile]->name != expected_profile) {
        return profiles::static_string(cat(
            "this file was generated for profile ", number_text(profile), ", ", expected_profile,
            ", but the profile registry (memoria/profiles/all.hpp) has ",
            profile < profiles::registry.size() ? profiles::registry[profile]->name : std::string_view("no such profile"),
            " there; rerun CMake to regenerate the instantiation files"));
    }
    return {};
}


namespace detail {

// The headers of `type` and of its type arguments, recursively. A
// specialization of a class template is found where the template is
// defined (a template's own location is its first declaration).
consteval void type_headers(info type, std::string_view role, std::vector<Header>& out)
{
    type = std::meta::dealias(type);
    if (!std::meta::is_class_type(type)) {
        return;     // fundamental types need no header
    }
    // A specialization named before its template was defined (a rule in a
    // profile description names templates that forward.hpp declares) keeps
    // the location of that declaration until it is instantiated; size_of
    // instantiates it. A type with no visible definition stays where it is
    // declared, and header_error() says so.
    if (std::meta::has_template_arguments(type)) {
        try {
            (void)std::meta::size_of(type);
        }
        catch (const std::meta::exception&) {
        }
    }
    std::string_view file = std::meta::source_location_of(type).file_name();
    std::string name = short_name(type);
    out.push_back(Header{
        std::define_static_string(include_path(file)),
        std::define_static_string(cat("declares ", name, ", ", role))
    });
    if (std::meta::has_template_arguments(type)) {
        std::string arg_role = cat("an argument of ", name);
        for (info a: std::meta::template_arguments_of(type)) {
            if (std::meta::is_type(a)) {
                type_headers(a, arg_role, out);
            }
        }
    }
}

}

// The registry as plain data (plan.hpp). The type headers come from
// std::meta::source_location_of, so they are right only where the types'
// definitions are visible; `with_headers` is false elsewhere (the check
// below, which every generated file compiles).
consteval Plain plain_of(
        std::span<const ContainerKind> kinds,
        std::span<const Instance> insts,
        std::span<const ProfileDesc* const> profiles,
        bool with_headers)
{
    std::vector<KindInfo> ks;
    for (const auto& k: kinds) {
        std::vector<const char*> hs;
        for (auto h: k.headers) hs.push_back(std::define_static_string(h));
        auto a = std::define_static_array(hs);
        ks.push_back(KindInfo{std::define_static_string(detail::short_name(k.entity)),
                              std::define_static_string(k.factory), a.data(), static_cast<std::uint32_t>(a.size())});
    }

    std::vector<ProfileInfo> ps;
    for (const auto* p: profiles) {
        ps.push_back(ProfileInfo{std::define_static_string(p->name), std::define_static_string(p->implementation)});
    }

    std::vector<InstanceInfo> is;
    for (const auto& i: insts) {
        std::string rule, rule_instance, rule_slots;
        if (i.profile >= 0) {
            const auto& desc = *profiles[static_cast<std::size_t>(i.profile)];
            auto nodes = profiles::detail::flatten_rule(desc.service_containers[i.source]);
            auto table = profiles::slot_table(desc);
            rule = profiles::rule_text(nodes);
            rule_instance = profiles::rule_instance_text(nodes, table.slots);
            for (const auto& n: nodes) {
                if (n.kind == profiles::TermKind::slot) {
                    if (!rule_slots.empty()) add(rule_slots, ", ");
                    int s = profiles::find_slot(table.slots, n.text);
                    add(rule_slots, cat(n.text, " = ", s < 0 ? "?" : table.slots[static_cast<std::size_t>(s)].text));
                }
            }
        }
        std::vector<Header> hs;
        if (with_headers) {
            detail::type_headers(i.type, "the container", hs);
        }
        auto a = std::define_static_array(hs);
        is.push_back(InstanceInfo{
            std::define_static_string(std::meta::display_string_of(i.type)),
            i.group, i.profile, i.source, i.kind,
            std::define_static_string(rule), std::define_static_string(rule_instance),
            std::define_static_string(rule_slots),
            a.data(), static_cast<std::uint32_t>(a.size())
        });
    }

    return Plain{std::define_static_array(ks), std::define_static_array(is), std::define_static_array(ps)};
}

// The problems of a registry, in static storage; empty when it is valid.
consteval std::string_view registry_message(const Plain& reg, bool with_headers)
{
    auto e = registry_error(reg, with_headers);
    return e.empty() ? std::string_view() : profiles::static_string(cat("the container registry is not valid:\n", e));
}

namespace detail {
inline constexpr Plain checked = plain_of(kinds, instances, profiles::registry, false);
}

static_assert(registry_message(detail::checked, false).empty(), registry_message(detail::checked, false));

}
