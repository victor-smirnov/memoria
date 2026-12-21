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

// Spike (docs/metaprogramming-prototype.md, part B): a profile is a value of
// a plain struct. Type slots are std::meta::info members, scalar slots are
// plain members, sub-structures are nested structs. Queries go by a dotted
// path and are resolved with reflection over the struct's members.
// Needs g++-16 -std=c++26 -freflection.

#pragma once

#include <meta>
#include <string>
#include <string_view>
#include <vector>
#include <algorithm>

namespace memoria::spike {

// A string usable as a template argument: profile_type<P, "store.interface">.
template <std::size_t N>
struct fixed_string {
    char data[N]{};
    consteval fixed_string(const char (&s)[N]) { std::copy_n(s, N, data); }
    constexpr std::string_view view() const { return {data, N - 1}; }
};

// Slot annotations. A slot without one is required.
struct optional_slot_t { bool operator==(const optional_slot_t&) const = default; };
inline constexpr optional_slot_t optional_slot{};

// A one-line description of a slot, shown by describe().
struct doc_t {
    const char* text;
};
consteval doc_t doc(std::string_view s) { return doc_t{std::define_static_string(s)}; }

namespace detail {

// Not inline: the g++-16 snapshot rejects inline variables of consteval-only
// type ("odr-used inline variable is not defined"); see the doc.
constexpr auto uctx = std::meta::access_context::unchecked();

consteval std::vector<std::meta::info> slots_of(std::meta::info type) {
    return std::meta::nonstatic_data_members_of(type, uctx);
}

consteval bool is_info(std::meta::info member) {
    return std::meta::dealias(std::meta::type_of(member)) == std::meta::dealias(^^std::meta::info);
}

consteval bool is_sub_struct(std::meta::info member) {
    auto t = std::meta::dealias(std::meta::type_of(member));
    return std::meta::is_class_type(t);
}

consteval bool is_optional(std::meta::info member) {
    for (auto a : std::meta::annotations_of(member)) {
        if (std::meta::type_of(a) == ^^const optional_slot_t) return true;
    }
    return false;
}

consteval std::string to_text(unsigned long long v) {
    std::string s;
    do { s.insert(s.begin(), char('0' + v % 10)); v /= 10; } while (v);
    return s;
}

consteval std::string slot_list(std::meta::info type) {
    std::string out;
    for (auto m : slots_of(type)) {
        if (!out.empty()) out += ", ";
        out += std::meta::identifier_of(m);
    }
    return out;
}

// Edit distance, for "did you mean" in path errors.
consteval std::size_t distance(std::string_view a, std::string_view b) {
    std::vector<std::size_t> row(b.size() + 1);
    for (std::size_t j = 0; j <= b.size(); j++) row[j] = j;
    for (std::size_t i = 1; i <= a.size(); i++) {
        std::size_t diag = row[0];
        row[0] = i;
        for (std::size_t j = 1; j <= b.size(); j++) {
            std::size_t up = row[j];
            row[j] = std::min({row[j] + 1, row[j - 1] + 1, diag + (a[i - 1] == b[j - 1] ? 0 : 1)});
            diag = up;
        }
    }
    return row[b.size()];
}

consteval std::string suggestion(std::meta::info type, std::string_view name) {
    std::string best;
    std::size_t best_d = 3;   // suggest only close names
    for (auto m : slots_of(type)) {
        auto d = distance(name, std::meta::identifier_of(m));
        if (d < best_d) { best_d = d; best = std::meta::identifier_of(m); }
    }
    return best.empty() ? std::string{} : "; did you mean '" + best + "'?";
}

// The result of a path lookup: a reflection of the slot's content (the
// stored type for a type slot, a constant for a scalar slot), or an error.
struct lookup_result {
    std::meta::info value{};
    const char* error{};
};

consteval lookup_result fail(std::string_view profile, std::string_view path, std::string msg) {
    return {{}, std::define_static_string(
        "profile '" + std::string(profile) + "', path '" + std::string(path) + "': " + msg)};
}

template <typename T>
consteval lookup_result lookup(const T& obj, std::string_view profile, std::string_view full_path,
                               std::string_view path, std::string_view at = {})
{
    auto dot  = path.find('.');
    auto head = path.substr(0, dot);
    auto rest = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
    auto here = std::string(at) + (at.empty() ? "" : ".") + std::string(head);

    template for (constexpr auto m : std::define_static_array(slots_of(^^T))) {
        if (std::meta::identifier_of(m) == head) {
            if constexpr (is_sub_struct(m)) {
                if (rest.empty()) {
                    return fail(profile, full_path, "'" + here + "' is a sub-structure, not a slot; its slots are: " +
                                slot_list(std::meta::type_of(m)));
                }
                return lookup(obj.[:m:], profile, full_path, rest, here);
            }
            else {
                if (!rest.empty()) {
                    return fail(profile, full_path, "'" + here + "' is a slot, not a sub-structure");
                }
                if constexpr (is_info(m)) {
                    return {obj.[:m:], nullptr};
                }
                else {
                    return {std::meta::reflect_constant(obj.[:m:]), nullptr};
                }
            }
        }
    }

    return fail(profile, full_path, "no slot '" + std::string(head) + "'" +
                (at.empty() ? std::string{} : " in '" + std::string(at) + "'") + suggestion(^^T, head) +
                " (slots: " + slot_list(^^T) + ")");
}

consteval std::u8string to_u8(std::string_view s) {
    std::u8string out;
    for (char c : s) out.push_back(char8_t(c));
    return out;
}

// The throwing variant: the same lookup, errors as constexpr exceptions.
template <typename T>
consteval std::meta::info lookup_or_throw(const T& obj, std::string_view path) {
    auto r = lookup(obj, std::meta::display_string_of(^^T), path, path);
    if (r.error) throw std::meta::exception(to_u8(r.error), ^^T);
    return r.value;
}

template <const auto& Profile>
consteval std::string_view profile_name() { return std::meta::display_string_of(std::meta::reflect_object(Profile)); }

template <const auto& Profile, fixed_string Path>
struct type_slot {
    static constexpr lookup_result r0 = lookup(Profile, profile_name<Profile>(), Path.view(), Path.view());
    static constexpr lookup_result r  = r0.error || std::meta::is_type(r0.value) ? r0
        : fail(profile_name<Profile>(), Path.view(), "the slot holds a value, not a type; use profile_value");
    static_assert(r.error == nullptr, std::string_view(r.error ? r.error : ""));
    using type = [: r.error ? ^^void : r.value :];
};

template <const auto& Profile, fixed_string Path>
struct value_slot {
    static constexpr lookup_result r0 = lookup(Profile, profile_name<Profile>(), Path.view(), Path.view());
    static constexpr lookup_result r  = r0.error || !std::meta::is_type(r0.value) ? r0
        : fail(profile_name<Profile>(), Path.view(), "the slot holds a type, not a value; use profile_type");
    static_assert(r.error == nullptr, std::string_view(r.error ? r.error : ""));
    static constexpr auto value = [: r.error ? std::meta::reflect_constant(0) : r.value :];
};

// Completeness: every required type slot must be set (a null info is "not
// set"); the message lists every missing path.
template <typename T>
consteval void collect_missing(const T& obj, std::string prefix, std::string& out) {
    template for (constexpr auto m : std::define_static_array(slots_of(^^T))) {
        std::string path = prefix + std::string(std::meta::identifier_of(m));
        if constexpr (is_sub_struct(m)) {
            collect_missing(obj.[:m:], path + ".", out);
        }
        else if constexpr (is_info(m)) {
            if (obj.[:m:] == std::meta::info{} && !is_optional(m)) {
                if (!out.empty()) out += ", ";
                out += path;
            }
        }
    }
}

template <typename T>
consteval const char* missing_slots(const T& obj) {
    std::string out;
    collect_missing(obj, "", out);
    if (out.empty()) return nullptr;
    return std::define_static_string("profile is incomplete; missing slots: " + out);
}

template <typename T>
consteval void describe_into(const T& obj, std::string prefix, std::string& out) {
    template for (constexpr auto m : std::define_static_array(slots_of(^^T))) {
        std::string path = prefix + std::string(std::meta::identifier_of(m));
        if constexpr (is_sub_struct(m)) {
            describe_into(obj.[:m:], path + ".", out);
        }
        else if constexpr (is_info(m)) {
            out += path + " = " + (obj.[:m:] == std::meta::info{} ? std::string("<unset>")
                                   : std::string(std::meta::display_string_of(obj.[:m:]))) + "\n";
        }
        else {
            out += path + " = " + to_text(obj.[:m:]) + "\n";
        }
    }
}

} // namespace detail

template <const auto& Profile, fixed_string Path>
using profile_type = typename detail::type_slot<Profile, Path>::type;

template <const auto& Profile, fixed_string Path>
inline constexpr auto profile_value = detail::value_slot<Profile, Path>::value;

// Throwing form: typename [: profile_slot(P, "block_id") :].
template <typename T>
consteval std::meta::info profile_slot(const T& profile, std::string_view path) {
    return detail::lookup_or_throw(profile, path);
}

template <const auto& Profile>
consteval bool profile_complete() { return detail::missing_slots(Profile) == nullptr; }

template <const auto& Profile>
consteval std::string_view profile_missing_message() {
    auto m = detail::missing_slots(Profile);
    return m ? std::string_view(m) : std::string_view{};
}

template <const auto& Profile>
consteval const char* describe_profile() {
    std::string out;
    detail::describe_into(Profile, "", out);
    return std::define_static_string(out);
}

} // namespace memoria::spike
