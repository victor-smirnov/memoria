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

// The algorithms behind the profile queries, on plain data (no reflection).
//
// A profile description (descriptor.hpp) is flattened by reflection into a
// table of Slot rows, one per member, with dotted paths ("store.type"). The
// functions here work on that table: path lookup, the closest slot for a
// misspelled path, completeness, the inputs of derived slots, and the
// registry checks. They are constexpr, so the compiler runs them on the
// table of a registered profile, and tests/unit/profile_slots_test.cpp runs
// them at run time on the same table (docs/metaprogramming-design.md,
// "Debugging metaprograms"). Every error message of the queries is built
// here.
//
// This header has no reflection; clangd and clang can parse it.
//
// Strings are built one character at a time (add(), cat()). Under UBSan's
// null checks (the asan preset) GCC 16.2 cannot compare the address of a
// static object with null in a constant expression, and std::string's
// constructors, append(), operator+ and std::string_view's find() all do
// that with their pointer argument. push_back() and indexing do not.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <span>
#include <string>
#include <string_view>

namespace memoria::profiles {

constexpr void add(std::string& out, std::string_view s)
{
    for (char c: s) {
        out.push_back(c);
    }
}

// The concatenation of the arguments, each convertible to std::string_view.
template <typename... Parts>
constexpr std::string cat(const Parts&... parts)
{
    std::string out;
    (add(out, std::string_view(parts)), ...);
    return out;
}

constexpr std::size_t find_char(std::string_view s, char c, std::size_t pos = 0) noexcept
{
    for (std::size_t i = pos; i < s.size(); i++) {
        if (s[i] == c) return i;
    }
    return std::string_view::npos;
}

constexpr std::size_t rfind_char(std::string_view s, char c) noexcept
{
    for (std::size_t i = s.size(); i > 0; i--) {
        if (s[i - 1] == c) return i - 1;
    }
    return std::string_view::npos;
}

constexpr bool contains(std::string_view hay, std::string_view needle) noexcept
{
    for (std::size_t i = 0; i + needle.size() <= hay.size(); i++) {
        if (hay.substr(i, needle.size()) == needle) return true;
    }
    return false;
}

enum class SlotKind: std::uint8_t {
    group,      // a sub-structure ("store") or the API profile ("api")
    type,       // a type
    template_,  // a class template, applied by profile_template
    flag,       // bool
    number,     // uint64_t
    text,       // a string
    rules,      // container rules (rules.hpp), read by the generator
};

constexpr std::string_view to_string(SlotKind kind) noexcept
{
    switch (kind) {
        case SlotKind::group:     return "group";
        case SlotKind::type:      return "type";
        case SlotKind::template_: return "template";
        case SlotKind::flag:      return "flag";
        case SlotKind::number:    return "number";
        case SlotKind::text:      return "text";
        case SlotKind::rules:     return "rules";
    }
    return "?";
}

// One member of a flattened description. The strings are in static storage
// and never null.
struct Slot {
    const char* path;       // "block_id", "store.type", "api.ctr_id"
    SlotKind kind;
    bool set;               // false: the member has no value
    bool derived;           // computed from other slots (descriptor.hpp, derive)
    std::uint64_t number;   // the value of a flag or number slot
    const char* text;       // the value as text: a type or template name, a number, a string
};

// What the caller of a lookup expects the slot to hold.
enum class Want: std::uint8_t { any, type, template_, value };

constexpr std::string_view parent_of(std::string_view path) noexcept
{
    auto dot = rfind_char(path, '.');
    return dot == std::string_view::npos ? std::string_view{} : path.substr(0, dot);
}

constexpr std::string_view leaf_of(std::string_view path) noexcept
{
    auto dot = rfind_char(path, '.');
    return dot == std::string_view::npos ? path : path.substr(dot + 1);
}

// Levenshtein distance. Slot names are short; for names of 63 characters or
// more it only tells equal from different.
constexpr std::size_t edit_distance(std::string_view a, std::string_view b) noexcept
{
    if (a.size() >= 63 || b.size() >= 63) {
        return a == b ? 0 : std::max(a.size(), b.size());
    }
    std::size_t prev[64]{};
    std::size_t cur[64]{};
    for (std::size_t j = 0; j <= b.size(); j++) prev[j] = j;
    for (std::size_t i = 1; i <= a.size(); i++) {
        cur[0] = i;
        for (std::size_t j = 1; j <= b.size(); j++) {
            std::size_t subst = prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1);
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, subst});
        }
        for (std::size_t j = 0; j <= b.size(); j++) prev[j] = cur[j];
    }
    return prev[b.size()];
}

// The row of `path`, or -1.
constexpr int find_slot(std::span<const Slot> slots, std::string_view path) noexcept
{
    for (std::size_t c = 0; c < slots.size(); c++) {
        if (std::string_view(slots[c].path) == path) {
            return static_cast<int>(c);
        }
    }
    return -1;
}

// The names of the direct members of `group` ("" is the top level), joined
// with ", ".
constexpr std::string members_of(std::span<const Slot> slots, std::string_view group)
{
    std::string out;
    for (const auto& s: slots) {
        std::string_view path(s.path);
        if (parent_of(path) == group) {
            if (!out.empty()) add(out, ", ");
            add(out, leaf_of(path));
        }
    }
    return out;
}

// The member of `group` closest to `name`, or "" when none is close (an edit
// distance of 2 or less, and less than the length of the name).
constexpr std::string closest_member(std::span<const Slot> slots, std::string_view group, std::string_view name)
{
    std::string best;
    std::size_t best_d = 3;
    for (const auto& s: slots) {
        std::string_view path(s.path);
        if (parent_of(path) == group) {
            auto leaf = leaf_of(path);
            auto d = edit_distance(name, leaf);
            if (d < best_d && d < name.size()) {
                best_d = d;
                best = cat(leaf);
            }
        }
    }
    return best;
}

// The message of a failed lookup of `path` in the table of `profile`, or ""
// when the lookup succeeds. `what` names the kind of description ("profile"
// or "API profile").
constexpr std::string lookup_error(
        std::span<const Slot> slots,
        std::string_view what,
        std::string_view profile,
        std::string_view path,
        Want want = Want::any)
{
    const std::string head = cat(what, " '", profile, "', path '", path, "': ");

    if (path.empty()) {
        return cat(head, "the path is empty");
    }

    // Walk the path one step at a time, so that the message names the first
    // step that does not exist.
    std::size_t pos = 0;
    while (true) {
        auto dot = find_char(path, '.', pos);
        std::string_view prefix = path.substr(0, dot);
        std::string_view group  = parent_of(prefix);
        std::string_view name   = leaf_of(prefix);

        if (name.empty()) {
            return cat(head, "the path has an empty step");
        }

        int idx = find_slot(slots, prefix);
        if (idx < 0) {
            std::string msg = cat(head, "no slot '", name, "'");
            if (!group.empty()) {
                add(msg, cat(" in '", group, "'"));
            }
            auto near = closest_member(slots, group, name);
            if (!near.empty()) {
                add(msg, cat("; did you mean '", near, "'?"));
            }
            return cat(msg, " (slots: ", members_of(slots, group), ")");
        }

        const Slot& s = slots[static_cast<std::size_t>(idx)];
        if (dot == std::string_view::npos) {
            if (s.kind == SlotKind::group) {
                return cat(head, "'", prefix, "' is a sub-structure, not a slot; its slots are: ",
                           members_of(slots, prefix));
            }
            if (!s.set) {
                return cat(head, "the slot is not set");
            }
            bool is_value = s.kind == SlotKind::flag || s.kind == SlotKind::number || s.kind == SlotKind::text;
            if (s.kind == SlotKind::rules && want != Want::any) {
                return cat(head, "the slot holds container rules, which the generator reads (memoria/generator)");
            }
            switch (want) {
                case Want::any:
                    break;
                case Want::type:
                    if (is_value) return cat(head, "the slot holds a value, not a type; use profile_value");
                    if (s.kind == SlotKind::template_) return cat(head, "the slot holds a template, not a type; use profile_template");
                    break;
                case Want::template_:
                    if (is_value) return cat(head, "the slot holds a value, not a template; use profile_value");
                    if (s.kind == SlotKind::type) return cat(head, "the slot holds a type, not a template; use profile_type");
                    break;
                case Want::value:
                    if (s.kind == SlotKind::type) return cat(head, "the slot holds a type, not a value; use profile_type");
                    if (s.kind == SlotKind::template_) return cat(head, "the slot holds a template, not a value; use profile_template");
                    break;
            }
            return {};
        }

        if (s.kind != SlotKind::group) {
            return cat(head, "'", prefix, "' is a slot, not a sub-structure");
        }
        if (!s.set) {
            return cat(head, "'", prefix, "' is not set");
        }
        pos = dot + 1;
    }
}

// The paths of the slots without a value, joined with ", "; "" when the
// description is complete. A group without a value (an API profile that is
// not set) counts as a missing slot; its members are not listed.
constexpr std::string missing_slots(std::span<const Slot> slots)
{
    std::string out;
    for (const auto& s: slots) {
        if (!s.set) {
            if (!out.empty()) add(out, ", ");
            add(out, s.path);
        }
    }
    return out;
}

constexpr std::string completeness_error(std::span<const Slot> slots, std::string_view what, std::string_view profile)
{
    auto missing = missing_slots(slots);
    if (missing.empty()) {
        return {};
    }
    return cat(what, " '", profile, "' is incomplete; missing slots: ", missing);
}


// A derived slot and the slots it is computed from. derive() (descriptor.hpp)
// applies the rules in this order, and a rule may read a slot an earlier rule
// computed. The computation itself (std::meta::substitute) is there; the
// inputs are data, checked here before anything is substituted.
struct DerivedRule {
    std::string_view target;
    std::string_view inputs[3];
    int n_inputs;
    std::string_view how;   // what derive() computes, for messages
};

inline constexpr DerivedRule derived_rules[] = {
    {"block",              {"block_id", "api.snapshot_id"},     2, "AbstractPage<block_id, api.snapshot_id>"},
    {"store.type",         {"store.interface", "tag"},          2, "store.interface<tag>"},
    {"store.block_shared", {"store.type", "block", "block_id"}, 3, "PageShared<store.type, block, block_id>"},
    {"store.block_ptr",    {"cow"},                             1, "CowSharedBlockPtr if cow, else NoCowSharedBlockPtr"},
};

// The index of the rule that computes `target`, or -1.
constexpr int rule_of(std::string_view target) noexcept
{
    for (std::size_t c = 0; c < std::size(derived_rules); c++) {
        if (derived_rules[c].target == target) {
            return static_cast<int>(c);
        }
    }
    return -1;
}

// Checks that every derived slot the author left unset can be computed: its
// inputs are set, or computed by an earlier rule. "" when they all can, else
// the first failure. Also checks that the rules and the slots marked derived
// in the description agree.
constexpr std::string derivation_error(std::span<const Slot> slots, std::string_view profile)
{
    const std::string head = cat("profile '", profile, "': ");

    for (const auto& s: slots) {
        if (s.derived && rule_of(s.path) < 0) {
            return cat(head, "slot '", s.path, "' is marked derived, but no rule computes it");
        }
    }

    std::string computed;   // "|path|path|", the targets of the rules so far
    auto is_set = [&](std::string_view path) {
        int idx = find_slot(slots, path);
        if (idx >= 0 && slots[static_cast<std::size_t>(idx)].set) {
            return true;
        }
        return contains(computed, cat("|", path, "|"));
    };

    for (const auto& r: derived_rules) {
        int idx = find_slot(slots, r.target);
        if (idx < 0) {
            return cat(head, "the rule for '", r.target, "' names a slot the description does not have");
        }
        if (!slots[static_cast<std::size_t>(idx)].derived) {
            return cat(head, "slot '", r.target, "' has a rule but is not marked derived");
        }
        if (!slots[static_cast<std::size_t>(idx)].set) {
            for (int c = 0; c < r.n_inputs; c++) {
                std::string_view in = r.inputs[c];
                if (find_slot(slots, in) < 0) {
                    return cat(head, "the rule for '", r.target, "' reads '", in, "', which the description does not have");
                }
                if (!is_set(in)) {
                    return cat(head, "slot '", r.target, "' is derived as ", r.how, ", but '", in, "' is not set");
                }
            }
        }
        add(computed, cat("|", r.target, "|"));
    }
    return {};
}


// Registry checks. `names` are the names of the registered descriptions.

// "memoria::CowProfileT<int>" -> "CowProfileT": the name a "did you mean" compares.
constexpr std::string_view short_type_name(std::string_view type_name) noexcept
{
    auto lt = find_char(type_name, '<');
    auto base = type_name.substr(0, lt);
    auto colon = rfind_char(base, ':');
    return colon == std::string_view::npos ? base : base.substr(colon + 1);
}

// The message for a type used as a profile that is not in the registry.
constexpr std::string unregistered_error(
        std::string_view what,      // "profile" or "API profile"
        std::string_view type_name, // the C++ type used as the profile
        std::span<const char* const> names,
        std::string_view registry_header)
{
    std::string list;
    std::string near;
    std::size_t best_d = 3;
    for (const char* n: names) {
        if (!list.empty()) add(list, ", ");
        add(list, n);
        auto d = edit_distance(short_type_name(type_name), n);
        if (d < best_d) {
            best_d = d;
            near = cat(n);
        }
    }
    std::string msg = cat("'", type_name, "' is not a registered ", what);
    if (!near.empty()) {
        add(msg, cat("; did you mean '", near, "'?"));
    }
    return cat(msg, " (registered: ", list, "; the registry is ", registry_header, ")");
}

// The message for a profile whose API profile is not `expected`.
constexpr std::string api_mismatch_error(std::string_view profile, std::string_view actual, std::string_view expected)
{
    if (actual == expected) {
        return {};
    }
    return cat("profile '", profile, "' has API profile '", actual, "', not '", expected, "'");
}

// The message for a profile whose `api` refers to a description that is not
// in the registry. A description with a registered name is a copy, not the
// registered one; the message says so.
constexpr std::string api_unregistered_error(
        std::string_view profile,
        std::string_view api,
        std::span<const char* const> api_names)
{
    std::string list;
    bool same_name = false;
    for (const char* n: api_names) {
        if (!list.empty()) add(list, ", ");
        add(list, n);
        same_name = same_name || std::string_view(n) == api;
    }
    std::string msg = cat("profile '", profile, "' refers to API profile '", api, "', which is not in the registry");
    if (same_name) {
        add(msg, " (it is another description with the name of a registered one)");
    }
    return cat(msg, "; registered API profiles: ", list);
}

// The first name that occurs twice in `names`, or "".
constexpr std::string duplicate_name(std::span<const char* const> names)
{
    for (std::size_t i = 0; i < names.size(); i++) {
        for (std::size_t j = i + 1; j < names.size(); j++) {
            if (std::string_view(names[i]) == std::string_view(names[j])) {
                return cat(names[i]);
            }
        }
    }
    return {};
}

// The first value that occurs twice, as its two positions, or {-1, -1}.
struct DuplicatePair { int first; int second; };

constexpr DuplicatePair duplicate_value(std::span<const std::uint64_t> values) noexcept
{
    for (std::size_t i = 0; i < values.size(); i++) {
        for (std::size_t j = i + 1; j < values.size(); j++) {
            if (values[i] == values[j]) {
                return {static_cast<int>(i), static_cast<int>(j)};
            }
        }
    }
    return {-1, -1};
}

// The text of a table, one slot per line, for describe().
constexpr std::string describe_slots(std::span<const Slot> slots, std::string_view indent)
{
    std::string out;
    for (const auto& s: slots) {
        add(out, indent);
        add(out, s.path);
        if (s.kind == SlotKind::group) {
            add(out, s.set ? ":\n" : ": <unset>\n");
            continue;
        }
        add(out, cat(" (", to_string(s.kind), s.derived ? ", derived" : "", ") = ", s.set ? s.text : "<unset>", "\n"));
    }
    return out;
}

}
