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

// Container rules on plain data (no reflection).
//
// A profile lists the service containers its stores need as rules over its
// slots (ProfileDesc::service_containers, descriptor.hpp): a rule is a type
// term, written with rule::fixed, rule::slot and rule::apply, such as
// Map<UID256, block_id>. Each profile monomorphizes its rules on its own
// slots, so CowProfile and CowLiteProfile, whose block_id differ, get two
// different Map instances from one rule.
//
// Reflection flattens a rule into RuleNode rows (prefix order: an apply row
// is followed by its arguments). The functions here check a rule against a
// profile's slot table and print it; the generator (memoria/generator)
// calls them at compile time, and tests/unit/generator_test.cpp at run time
// on the same rows. Strings are built with add() and cat() (slots.hpp says
// why).

#pragma once

#include <memoria/profiles/slots.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace memoria::profiles {

enum class TermKind: std::uint8_t {
    fixed,  // a type named in the rule
    slot,   // a type slot of the profile, by path
    apply,  // a template applied to the terms that follow
};

constexpr std::string_view to_string(TermKind kind) noexcept
{
    switch (kind) {
        case TermKind::fixed: return "fixed";
        case TermKind::slot:  return "slot";
        case TermKind::apply: return "apply";
    }
    return "?";
}

// One term of a flattened rule. The strings are in static storage and never
// null.
struct RuleNode {
    TermKind kind;
    const char* text;       // fixed: the type's name; slot: the path; apply: the template's name
    std::uint32_t n_args;   // apply: how many terms follow as its arguments
};

// The position after the term that starts at `pos`, or -1 when the rows end
// inside it.
constexpr int term_end(std::span<const RuleNode> nodes, std::size_t pos) noexcept
{
    if (pos >= nodes.size()) {
        return -1;
    }
    std::size_t next = pos + 1;
    if (nodes[pos].kind == TermKind::apply) {
        for (std::uint32_t c = 0; c < nodes[pos].n_args; c++) {
            int e = term_end(nodes, next);
            if (e < 0) return -1;
            next = static_cast<std::size_t>(e);
        }
    }
    return static_cast<int>(next);
}

namespace detail {

// Prints the term at `pos` and returns the position after it. `slots` is
// empty to print slot paths, or a profile's table to print slot values.
constexpr std::size_t print_term(std::string& out, std::span<const RuleNode> nodes, std::size_t pos,
                                 std::span<const Slot> slots)
{
    const RuleNode& n = nodes[pos];
    std::size_t next = pos + 1;
    switch (n.kind) {
        case TermKind::fixed:
            add(out, n.text);
            break;
        case TermKind::slot: {
            int idx = slots.empty() ? -1 : find_slot(slots, n.text);
            add(out, idx < 0 ? std::string_view(n.text) : std::string_view(slots[static_cast<std::size_t>(idx)].text));
            break;
        }
        case TermKind::apply:
            add(out, n.text);
            add(out, "<");
            for (std::uint32_t c = 0; c < n.n_args; c++) {
                if (c) add(out, ", ");
                next = print_term(out, nodes, next, slots);
            }
            // GCC's display_string_of spelling: "> >".
            add(out, !out.empty() && out.back() == '>' ? " >" : ">");
            break;
    }
    return next;
}

constexpr std::string number(std::size_t v)
{
    std::string s;
    do {
        s.insert(s.begin(), char('0' + v % 10));
        v /= 10;
    } while (v);
    return s;
}

}

// The rule as written: "memoria::Map<memoria::UID256, block_id>". The rows
// must be well formed (rule_error).
constexpr std::string rule_text(std::span<const RuleNode> nodes)
{
    std::string out;
    if (!nodes.empty()) {
        detail::print_term(out, nodes, 0, {});
    }
    return out;
}

// The rule with each slot replaced by its value in `slots`:
// "memoria::Map<memoria::UID256, memoria::CowBlockID<memoria::UID64>>". This
// is what the rule makes for that profile, spelled from the slot texts; the
// generator names the instance by the type itself.
constexpr std::string rule_instance_text(std::span<const RuleNode> nodes, std::span<const Slot> slots)
{
    std::string out;
    if (!nodes.empty()) {
        detail::print_term(out, nodes, 0, slots);
    }
    return out;
}

// The paths of the slots a rule reads, in order, joined with ", ".
constexpr std::string rule_slots(std::span<const RuleNode> nodes)
{
    std::string out;
    for (const auto& n: nodes) {
        if (n.kind == TermKind::slot) {
            if (!out.empty()) add(out, ", ");
            add(out, n.text);
        }
    }
    return out;
}

// "" when rule `index` of `profile` can be monomorphized on the profile's
// slot table, else what is wrong: the rows are not one term, an apply has
// no arguments, or a slot it reads does not exist or does not hold a type
// (with the closest slot, as the queries say it).
constexpr std::string rule_error(
        std::span<const RuleNode> nodes,
        std::span<const Slot> slots,
        std::string_view profile,
        std::size_t index)
{
    const std::string head = cat("profile '", profile, "', service_containers[", detail::number(index), "]");

    if (nodes.empty()) {
        return cat(head, ": the rule is empty");
    }
    int end = term_end(nodes, 0);
    if (end < 0) {
        return cat(head, ": the rule ends inside a template's arguments");
    }
    if (static_cast<std::size_t>(end) != nodes.size()) {
        return cat(head, ": the rule has more than one term");
    }

    const std::string text = rule_text(nodes);
    for (const auto& n: nodes) {
        if (n.kind == TermKind::apply && n.n_args == 0) {
            return cat(head, " (", text, "): ", n.text, " is applied to no arguments");
        }
        if (n.kind == TermKind::slot) {
            auto e = lookup_error(slots, "profile", profile, n.text, Want::type);
            if (!e.empty()) {
                return cat(head, " (", text, "): ", e);
            }
        }
    }
    return {};
}

}
