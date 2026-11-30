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

// The third stage of the B-tree container factory on plain data: which parts
// a container is assembled from, and the check that no two of them define
// the same member (docs/metaprogramming-design.md, "The container factory",
// "Parts").
//
// assembly.hpp reads the parts' annotations (part_info) and their members by
// reflection into PartIn and MemberIn rows; the functions here select and
// check. They are constexpr, so the compiler runs them for every container
// and tests/unit/factory_parts_test.cpp runs them at run time on the same
// rows.
//
// No reflection here; clangd can parse it.

#pragma once

#include <memoria/profiles/config.hpp>
#include <memoria/prototypes/bt/factory/layout_plain.hpp>

#include <algorithm>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::bt {

// A part's access level: read parts are in the read-only container and see
// it as their container type; write parts are in the writable container.
enum class Access: std::uint8_t { read, write };

// When the factory selects a part.
enum class When: std::uint8_t {
    always,
    cow,                // the profile is copy-on-write (its `cow` slot)
    no_cow,
    branch_fixed,       // every branch struct has a fixed size
    branch_variable,
    leaf_fixed,         // every leaf struct has a fixed size
    leaf_variable,
};

// The annotation of a part, written MEMORIA_PART(bt::Access::read, bt::When::cow):
// [[=bt::part_info{...}]]. The macro keeps part headers short; clangd, which
// has no annotations, sees through it less than through the brackets.
// A part with `overrides` derives from the candidate parts it replaces: they
// are not selected, and its members hide theirs. It is the one way for two
// parts to define a member of one name.
struct part_info {
    Access access{Access::read};
    When when{When::always};
    bool overrides{false};
};

#define MEMORIA_PART(...) [[=::memoria::bt::part_info{__VA_ARGS__}]]

constexpr std::string_view access_name(Access a) noexcept {
    return a == Access::read ? "read" : "write";
}

constexpr std::string_view when_text(When w) noexcept
{
    switch (w) {
        case When::always:          return "always";
        case When::cow:             return "the profile is copy-on-write";
        case When::no_cow:          return "the profile is not copy-on-write";
        case When::branch_fixed:    return "the branch structs have a fixed size";
        case When::branch_variable: return "a branch struct has a variable size";
        case When::leaf_fixed:      return "the leaf structs have a fixed size";
        case When::leaf_variable:   return "a leaf struct has a variable size";
    }
    return "?";
}

}

namespace memoria::bt::factory {

// One candidate part.
struct PartIn {
    const char* name;       // bt::FindPart
    const char* origin;     // where its list is: "bt", "btss", "btfl", or the container
    Access access;
    When when;
    int overrides;          // the candidate it replaces, or -1
};

// What part selection depends on.
struct Selection {
    bool cow;
    SizeKind branch;
    SizeKind leaf;
};

constexpr bool holds(When w, const Selection& s) noexcept
{
    switch (w) {
        case When::always:          return true;
        case When::cow:             return s.cow;
        case When::no_cow:          return !s.cow;
        case When::branch_fixed:    return s.branch == SizeKind::fixed;
        case When::branch_variable: return s.branch == SizeKind::variable;
        case When::leaf_fixed:      return s.leaf == SizeKind::fixed;
        case When::leaf_variable:   return s.leaf == SizeKind::variable;
    }
    return false;
}

// The candidates of access level `access` whose condition holds, in the
// order of the candidate list, without the ones a selected part overrides.
constexpr std::vector<int> select_parts(std::span<const PartIn> parts, Access access, const Selection& s)
{
    std::vector<bool> on(parts.size());
    for (std::size_t i = 0; i < parts.size(); i++) {
        on[i] = parts[i].access == access && holds(parts[i].when, s);
    }
    for (std::size_t i = 0; i < parts.size(); i++) {
        if (on[i] && parts[i].overrides >= 0) {
            on[static_cast<std::size_t>(parts[i].overrides)] = false;
        }
    }

    std::vector<int> out;
    for (std::size_t i = 0; i < parts.size(); i++) {
        if (on[i]) out.push_back(static_cast<int>(i));
    }
    return out;
}

// The overrides that do not hold: a part that overrides a candidate of
// another access level, or one that is not selected when the overriding
// part is.
constexpr std::vector<std::string> override_problems(std::string_view ctr, std::span<const PartIn> parts, const Selection& s)
{
    std::vector<std::string> out;
    for (const PartIn& p: parts) {
        if (p.overrides < 0) continue;
        const PartIn& base = parts[static_cast<std::size_t>(p.overrides)];
        if (base.access != p.access) {
            out.push_back(cat(ctr, ": part ", p.name, " (", access_name(p.access), ") overrides ", base.name,
                              " (", access_name(base.access), "); a part can override only a part of its own access level"));
        }
        else if (holds(p.when, s) && !holds(base.when, s)) {
            out.push_back(cat(ctr, ": part ", p.name, " overrides ", base.name, ", which is not selected (",
                              when_text(base.when), " does not hold)"));
        }
    }
    return out;
}

// A member function or data member a part declares.
struct MemberIn {
    int part;               // an index into the candidate list
    const char* name;
};

constexpr bool contains_name(std::span<const char* const> names, std::string_view name) noexcept
{
    for (const char* n: names) {
        if (std::string_view(n) == name) return true;
    }
    return false;
}

// Two selected parts declaring a member of one name: each pair once, in the
// order of the members. A name an adaptor declares is not a duplicate: the
// adaptor's member hides the parts' and names the one it forwards to. The
// check of the writable container skips the pairs of two read parts, which
// the check of the read-only one reports.
namespace detail {

// The rows of the selected parts' members, sorted by name, then by row.
constexpr std::vector<int> sorted_members(std::span<const MemberIn> members, std::span<const int> selected, std::size_t parts)
{
    std::vector<bool> sel(parts);
    for (int s: selected) sel[static_cast<std::size_t>(s)] = true;

    std::vector<int> out;
    for (std::size_t i = 0; i < members.size(); i++) {
        if (sel[static_cast<std::size_t>(members[i].part)]) out.push_back(static_cast<int>(i));
    }
    std::sort(out.begin(), out.end(), [&](int a, int b) {
        std::string_view na = members[a].name, nb = members[b].name;
        return na < nb || (na == nb && a < b);
    });
    return out;
}

constexpr std::vector<std::string_view> sorted_names(std::span<const char* const> names)
{
    std::vector<std::string_view> out(names.begin(), names.end());
    std::sort(out.begin(), out.end());
    return out;
}

constexpr bool sorted_contains(const std::vector<std::string_view>& names, std::string_view name)
{
    auto it = std::lower_bound(names.begin(), names.end(), name);
    return it != names.end() && *it == name;
}

}

constexpr std::vector<std::string> duplicate_members(
        std::string_view ctr,
        std::span<const PartIn> parts,
        std::span<const MemberIn> members,
        std::span<const int> selected,
        std::span<const char* const> adaptor_names = {},
        bool skip_read_pairs = false)
{
    const std::vector<int> rows = detail::sorted_members(members, selected, parts.size());
    const std::vector<std::string_view> adaptors = detail::sorted_names(adaptor_names);

    // Per name, the first two rows of different parts; reported in the
    // order of the second row.
    std::vector<std::pair<int, int>> pairs;
    for (std::size_t g = 0; g < rows.size();)
    {
        std::size_t h = g + 1;
        std::string_view name = members[rows[g]].name;
        while (h < rows.size() && std::string_view(members[rows[h]].name) == name) h++;

        if (!detail::sorted_contains(adaptors, name)) {
            for (std::size_t b = g + 1; b < h; b++) {
                int i = rows[b];
                int found = -1;
                for (std::size_t a = g; a < b; a++) {
                    int j = rows[a];
                    if (members[j].part == members[i].part) continue;
                    if (skip_read_pairs && parts[members[i].part].access == Access::read
                                        && parts[members[j].part].access == Access::read) continue;
                    found = j;
                    break;
                }
                if (found >= 0) {
                    pairs.push_back({found, i});
                    break;
                }
            }
        }
        g = h;
    }
    std::sort(pairs.begin(), pairs.end(), [](auto& a, auto& b) { return a.second < b.second; });

    std::vector<std::string> out;
    for (auto [j, i]: pairs) {
        out.push_back(cat(ctr, ": member '", members[i].name, "' is defined by two parts, ",
                          parts[members[j].part].name, " and ", parts[members[i].part].name));
    }
    return out;
}

// The members of selected parts that have the name of a virtual function of
// the container's interface which no adaptor declares. Such a member would
// not override it: parts take the container as an explicit object
// parameter, and those functions are not virtual. One message per name.
constexpr std::vector<std::string> unforwarded_members(
        std::string_view ctr,
        std::span<const PartIn> parts,
        std::span<const MemberIn> members,
        std::span<const int> selected,
        std::span<const char* const> interface_names,
        std::span<const char* const> adaptor_names)
{
    const std::vector<int> rows = detail::sorted_members(members, selected, parts.size());
    const std::vector<std::string_view> iface = detail::sorted_names(interface_names);
    const std::vector<std::string_view> adaptors = detail::sorted_names(adaptor_names);

    std::vector<int> found;
    for (std::size_t g = 0; g < rows.size();)
    {
        std::size_t h = g + 1;
        std::string_view name = members[rows[g]].name;
        while (h < rows.size() && std::string_view(members[rows[h]].name) == name) h++;
        if (detail::sorted_contains(iface, name) && !detail::sorted_contains(adaptors, name)) {
            found.push_back(rows[g]);
        }
        g = h;
    }
    std::sort(found.begin(), found.end());

    std::vector<std::string> out;
    for (int i: found) {
        out.push_back(cat(ctr, ": part ", parts[members[i].part].name, " defines '", members[i].name,
                          "', a virtual function of the container's interface, which no adaptor overrides"));
    }
    return out;
}

// The parts of a container as text, a line per part with where it comes from
// and why it was selected.
constexpr std::string parts_text(std::span<const PartIn> parts, std::span<const int> selected)
{
    std::string out;
    for (int i: selected) {
        const PartIn& p = parts[i];
        add(out, cat("  ", p.name, " (", access_name(p.access), ", from ", p.origin));
        if (p.when != When::always) {
            add(out, cat("; selected because ", when_text(p.when)));
        }
        if (p.overrides >= 0) {
            add(out, cat("; overrides ", parts[p.overrides].name));
        }
        add(out, ")\n");
    }
    return out;
}

}
