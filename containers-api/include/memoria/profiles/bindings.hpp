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

// An API profile's bindings, value types and policies (descriptor.hpp,
// docs/ctr-api-design.md, section 4), read at compile time:
//
//   api_binds<ApiProfile, T, DT>     the profile binds the C++ type T to DT;
//   ApiValueT<ApiProfile, DT>        the owned value of DT the API returns;
//   api_batch_entries<ApiProfile>    entries per batch of a batch source.
//
// The consteval functions take a description, so one that is not registered
// (a test's) is read as a registered one is. The registry checks the shape
// of the rules (api_rules_error); that each bound datatype is a datatype is
// checked here, where the datatypes are known, on the first query.

#include <memoria/profiles/query.hpp>
#include <memoria/core/datatypes/dt_values.hpp>

#include <meta>
#include <string>
#include <string_view>

namespace memoria::profiles {

namespace detail {

consteval bool is_character_type(info t)
{
    // signed char and unsigned char are int8_t and uint8_t: numbers.
    for (info c: {^^char, ^^wchar_t, ^^char8_t, ^^char16_t, ^^char32_t}) {
        if (t == c) {
            return true;
        }
    }
    return false;
}

consteval bool family_matches(info family, info t)
{
    if (family == ^^any_integer) {
        return std::meta::is_integral_type(t) && (t != ^^bool) && !is_character_type(t);
    }
    if (family == ^^any_floating) {
        return std::meta::is_floating_point_type(t);
    }
    if (family == ^^any_string) {
        return (t != ^^std::nullptr_t) && std::meta::is_convertible_type(t, ^^std::string_view);
    }
    return false;
}

}

// The binding of T to DT in `desc`, or -1. A binding of T itself comes
// before a family's.
consteval int binding_of(const ApiProfileDesc& desc, info t, info dt)
{
    const info type = std::meta::dealias(std::meta::remove_cvref(t));
    const info datatype = std::meta::dealias(dt);

    int family = -1;
    for (std::size_t c = 0; c < desc.bindings.size(); c++) {
        const Term& r = desc.bindings[c];
        if (std::meta::dealias(r.args[1].value) != datatype) {
            continue;
        }
        const info bound = std::meta::dealias(r.args[0].value);
        if (bound == type) {
            return static_cast<int>(c);
        }
        if (family < 0 && detail::family_matches(bound, type)) {
            family = static_cast<int>(c);
        }
    }
    return family;
}

consteval bool binds(const ApiProfileDesc& desc, info t, info dt)
{
    return binding_of(desc, t, dt) >= 0;
}

// The value type `desc` names for DT, or info{} for none.
consteval info value_type_of(const ApiProfileDesc& desc, info dt)
{
    const info datatype = std::meta::dealias(dt);
    for (const Term& r: desc.value_types) {
        if (std::meta::dealias(r.args[0].value) == datatype) {
            return r.args[1].value;
        }
    }
    return info{};
}

// A bound type or a value type's datatype that is not a datatype: empty, or
// the message.
consteval std::string datatypes_error(const ApiProfileDesc& desc)
{
    auto is_datatype = [](info dt) {
        return std::meta::extract<bool>(std::meta::substitute(^^DataType, {std::meta::dealias(dt)}));
    };
    const std::string head = cat("API profile '", desc.name.empty() ? std::string_view("<unnamed>") : desc.name, "': ");

    for (std::size_t c = 0; c < desc.bindings.size(); c++) {
        const Term& r = desc.bindings[c];
        if (!is_datatype(r.args[1].value)) {
            return cat(head, "binding ", detail::number_text(c), " binds ",
                       std::meta::display_string_of(r.args[0].value), " to ",
                       std::meta::display_string_of(r.args[1].value), ", which is not a datatype");
        }
    }
    for (std::size_t c = 0; c < desc.value_types.size(); c++) {
        const Term& r = desc.value_types[c];
        if (!is_datatype(r.args[0].value)) {
            return cat(head, "value type ", detail::number_text(c), " is of ",
                       std::meta::display_string_of(r.args[0].value), ", which is not a datatype");
        }
    }
    return std::string();
}

namespace detail {

template <typename ApiProfile>
struct api_bindings {
    static constexpr const ApiProfileDesc& desc = api_entry<ApiProfile>::desc;
    static constexpr std::string_view error = static_string(datatypes_error(desc));
    static_assert(error.empty(), error);
};

template <typename DT, info V>
struct api_value_type {
    using type = DTValue<DT>;
};

template <typename DT, info V>
    requires (V != info{})
struct api_value_type<DT, V> {
    using type = [: V :];
    static_assert(std::regular<type> && std::constructible_from<type, DTViewT<DT>> && DTViewable<type, DT>,
                  "an API profile's value type of a datatype is a regular type, made of the datatype's view, "
                  "that gives the view back");
};

}

template <typename ApiProfile, typename T, typename DT>
inline constexpr bool api_binds = binds(detail::api_bindings<ApiProfile>::desc, ^^T, ^^DT);

template <typename ApiProfile, typename DT>
using ApiValueT = typename detail::api_value_type<
    DT, value_type_of(detail::api_bindings<ApiProfile>::desc, ^^DT)
>::type;

template <typename ApiProfile>
inline constexpr std::size_t api_batch_entries = static_cast<std::size_t>(api_value<ApiProfile, "batch_entries">);

}
