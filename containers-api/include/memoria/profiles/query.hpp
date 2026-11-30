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

// Queries over the registered profiles, by the profile's tag type and a
// dotted path:
//
//   profile_type<P, "block_id">                  a type slot
//   profile_type<P, "api.ctr_id">                a slot of P's API profile
//   profile_template<P, "store.block_ptr", T>    a template slot applied to T
//   profile_value<P, "cow">                      a flag, number or string slot
//   api_type<A, "ctr_id">                        a type slot of an API profile
//   profile_name<P>, api_profile_name<A>         the description's name
//   describe<P>(), describe_registry()           the slots as text
//
// A misspelled path, a slot of the other kind or a tag that is not
// registered is one static_assert naming the profile, the path and the
// closest slot; the message comes from slots.hpp.

#pragma once

#include <memoria/profiles/all.hpp>

#include <algorithm>
#include <cstddef>


namespace memoria::profiles {

namespace detail {

// The position of the description with tag `tag` in the registry, or -1.
consteval int find_profile(info tag)
{
    for (std::size_t c = 0; c < registry.size(); c++) {
        if (std::meta::dealias(registry[c]->tag) == std::meta::dealias(tag)) {
            return static_cast<int>(c);
        }
    }
    return -1;
}

consteval int find_api_profile(info tag)
{
    for (std::size_t c = 0; c < api_registry.size(); c++) {
        if (std::meta::dealias(api_registry[c]->tag) == std::meta::dealias(tag)) {
            return static_cast<int>(c);
        }
    }
    return -1;
}

// The description of the profile with tag `Tag` and its table. A tag that is
// not registered fails here, once. The pointers of the registry are only
// dereferenced, never compared (see no_api_profile in descriptor.hpp).
template <typename Tag>
struct profile_entry {
    static constexpr int index = find_profile(^^Tag);
    static constexpr bool found = index >= 0;
    static constexpr std::string_view error = found ? std::string_view() : static_string(
        unregistered_error("profile", std::meta::display_string_of(^^Tag),
                           names_of(std::span<const ProfileDesc* const>(registry)), registry_header));
    static_assert(error.empty(), error);

    static constexpr std::string_view what = "profile";
    static constexpr const ProfileDesc& desc = *registry[found ? index : 0];
    static constexpr std::string_view name = desc.name;
    static constexpr SlotTable table = slot_table(desc);
};

template <typename Tag>
struct api_entry {
    static constexpr int index = find_api_profile(^^Tag);
    static constexpr bool found = index >= 0;
    static constexpr std::string_view error = found ? std::string_view() : static_string(
        unregistered_error("API profile", std::meta::display_string_of(^^Tag),
                           names_of(std::span<const ApiProfileDesc* const>(api_registry)), registry_header));
    static_assert(error.empty(), error);

    static constexpr std::string_view what = "API profile";
    static constexpr const ApiProfileDesc& desc = *api_registry[found ? index : 0];
    static constexpr std::string_view name = desc.name;
    static constexpr SlotTable table = slot_table(desc);
};

// One lookup. The path is copied out of the template argument first: under
// UBSan's null checks GCC 16.2 does not take the address of a template
// parameter object as a constant (docs/metaprogramming-design.md, step 0).
template <typename Entry, fixed_string Path, Want W>
struct slot_query {
    static constexpr auto path_copy = Path;
    static constexpr std::string_view path = path_copy.view();

    static constexpr std::string_view error = !Entry::found ? std::string_view() : static_string(
        lookup_error(Entry::table.slots, Entry::what, Entry::name, path, W));
    static_assert(error.empty(), error);

    static constexpr bool ok = Entry::found && error.empty();
    static constexpr int index = ok ? find_slot(Entry::table.slots, path) : -1;
    static constexpr Slot slot = ok ? Entry::table.slots[index] : Slot{};
    static constexpr info value = ok ? Entry::table.values[index] : info{};
};

template <typename Q>
consteval auto value_of()
{
    if constexpr (Q::slot.kind == SlotKind::flag) {
        return Q::slot.number != 0;
    }
    else if constexpr (Q::slot.kind == SlotKind::number) {
        return Q::slot.number;
    }
    else {
        return Q::ok ? std::string_view(Q::slot.text) : std::string_view();
    }
}

template <typename Q>
struct type_of_query {
    using type = [: Q::ok ? Q::value : ^^void :];
};

template <typename Q, typename... Args>
struct template_of_query {
    using type = [: Q::ok ? std::meta::substitute(Q::value, {^^Args...}) : ^^void :];
};

}

template <typename Profile, fixed_string Path>
using profile_type = typename detail::type_of_query<
    detail::slot_query<detail::profile_entry<Profile>, Path, Want::type>
>::type;

template <typename Profile, fixed_string Path, typename... Args>
using profile_template = typename detail::template_of_query<
    detail::slot_query<detail::profile_entry<Profile>, Path, Want::template_>, Args...
>::type;

template <typename Profile, fixed_string Path>
inline constexpr auto profile_value = detail::value_of<
    detail::slot_query<detail::profile_entry<Profile>, Path, Want::value>
>();

template <typename ApiProfile, fixed_string Path>
using api_type = typename detail::type_of_query<
    detail::slot_query<detail::api_entry<ApiProfile>, Path, Want::type>
>::type;

template <typename ApiProfile, fixed_string Path>
inline constexpr auto api_value = detail::value_of<
    detail::slot_query<detail::api_entry<ApiProfile>, Path, Want::value>
>();

template <typename Profile>
inline constexpr std::string_view profile_name = detail::profile_entry<Profile>::name;

template <typename ApiProfile>
inline constexpr std::string_view api_profile_name = detail::api_entry<ApiProfile>::name;

// The plain table of a profile, readable at run time (tests, describe).
template <typename Profile>
inline constexpr std::span<const Slot> profile_slots = detail::profile_entry<Profile>::table.slots;

template <typename ApiProfile>
inline constexpr std::span<const Slot> api_profile_slots = detail::api_entry<ApiProfile>::table.slots;

template <typename T>
inline constexpr bool is_profile = detail::find_profile(^^T) >= 0;

template <typename T>
inline constexpr bool is_api_profile = detail::find_api_profile(^^T) >= 0;


// Checks that profile P has the API profile A: code that takes both as
// template arguments can state that they belong together.
template <typename Profile, typename ApiProfile>
struct require_api {
    static constexpr std::string_view error = static_string(api_mismatch_error(
        profile_name<Profile>, detail::profile_entry<Profile>::desc.api->name, api_profile_name<ApiProfile>));
    static_assert(error.empty(), error);
    static constexpr bool value = error.empty();
};

template <typename Profile, typename ApiProfile>
inline constexpr bool require_api_v = require_api<Profile, ApiProfile>::value;


// ID factories, from the ID types: T::make_random(), and for a CoW block ID
// the random GUID it wraps.
template <typename T>
struct RandomID {
    static T make() { return T::make_random(); }
};

template <typename GUID>
struct RandomID<CowBlockID<GUID>> {
    static CowBlockID<GUID> make() { return CowBlockID<GUID>{GUID::make_random()}; }
};

template <typename Profile>
auto make_random_ctr_id() { return RandomID<profile_type<Profile, "api.ctr_id">>::make(); }

template <typename Profile>
auto make_random_snapshot_id() { return RandomID<profile_type<Profile, "api.snapshot_id">>::make(); }

template <typename Profile>
auto make_random_block_id() { return RandomID<profile_type<Profile, "block_id">>::make(); }


// The slots of a profile as text: path, kind, derived or not, value.
template <typename Profile>
consteval std::string_view describe()
{
    using E = detail::profile_entry<Profile>;
    return static_string(cat("profile ", E::name, "\n", describe_slots(E::table.slots, "  ")));
}

template <typename ApiProfile>
consteval std::string_view describe_api()
{
    using E = detail::api_entry<ApiProfile>;
    return static_string(cat("API profile ", E::name, "\n", describe_slots(E::table.slots, "  ")));
}

// Every registered description, API profiles first, in registry order.
consteval std::string_view describe_registry()
{
    std::string out;
    for (const auto* a: api_registry) {
        add(out, cat("API profile ", a->name, "\n", describe_slots(slot_table(*a).slots, "  ")));
    }
    for (const auto* p: registry) {
        add(out, cat("profile ", p->name, "\n", describe_slots(slot_table(*p).slots, "  ")));
    }
    return static_string(out);
}

}
