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

// Profile descriptions (docs/metaprogramming-design.md, "Descriptions as
// values"). A profile is a constexpr value of ProfileDesc, an API profile one
// of ApiProfileDesc. Type slots are std::meta::info, scalar slots are plain
// members, sub-structures group related slots. The descriptions are in
// defs/, the registry of all of them in all.hpp, the queries in query.hpp.
//
// Reflection is used at the two edges only: flatten() turns a description
// into a table of plain Slot rows (slots.hpp), on which the algorithms run;
// derive() computes the derived slots with std::meta::substitute after the
// plain check of their inputs.

#pragma once

#include <memoria/profiles/config.hpp>
#include <memoria/profiles/forward.hpp>
#include <memoria/profiles/slots.hpp>
#include <memoria/profiles/rules.hpp>

#include <cstdint>
#include <initializer_list>
#include <meta>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace memoria::profiles {

using std::meta::info;

// Slot annotations. They have no members: GCC 16.2 fails a later
// define_static_array ("reflect_constant failed") after an annotation with a
// const char* member is read.

// The slot is computed by derive() unless the author writes it.
struct derived_slot_t {
    constexpr bool operator==(const derived_slot_t&) const = default;
};
inline constexpr derived_slot_t derived_slot{};

// The slot holds a class template, not a type.
struct template_slot_t {
    constexpr bool operator==(const template_slot_t&) const = default;
};
inline constexpr template_slot_t template_slot{};


// A type term of a container rule (rules.hpp), written with rule::fixed,
// rule::slot and rule::apply. The arguments of an apply are in static
// storage (define_static_array), so a rule can be a constant.
struct Term {
    TermKind kind{};
    info value{};                   // fixed: the type; apply: the template
    const char* slot{};             // slot: the path, in static storage
    const Term* args{};             // apply: its arguments
    std::size_t n_args{};
};

namespace rule {

// A type named in the rule.
consteval Term fixed(info type)
{
    return Term{TermKind::fixed, type, std::define_static_string(std::string_view()), nullptr, 0};
}

// A type slot of the profile the rule is monomorphized for: "block_id",
// "api.tag".
consteval Term slot(std::string_view path)
{
    return Term{TermKind::slot, info{}, std::define_static_string(path), nullptr, 0};
}

// A template applied to terms: apply(^^Map, {fixed(^^UID256), slot("block_id")}).
consteval Term apply(info tmpl, std::initializer_list<Term> args)
{
    std::vector<Term> v(args);
    auto a = std::define_static_array(v);
    return Term{TermKind::apply, tmpl, std::define_static_string(std::string_view()), a.data(), a.size()};
}

// A list of rules in static storage, for ProfileDesc::service_containers.
consteval std::span<const Term> rules(std::initializer_list<Term> list)
{
    std::vector<Term> v(list);
    return std::define_static_array(v);
}

}

// What a container's user sees: the identifier and size types. The ID
// factories are not slots; make_random_ctr_id() and the others (query.hpp)
// derive them from the ID types.
// What an API profile tells the containers' generic layer about its
// clients (docs/ctr-api-design.md, section 4), as rules:
//
//   bindings:    rule::apply(^^bind, {rule::fixed(^^T), rule::fixed(^^DT)}):
//                the API takes a value of the C++ type T as a value of the
//                datatype DT, where the conversion (DTConvert<DT, T>,
//                api/common/dt_input.hpp) loses nothing. T may be a family:
//                any_integer (the integer types but bool, char and the
//                charN_t, wchar_t), any_floating, any_string (the types that convert
//                to std::string_view). A view, a ref and a value of DT, and
//                a type other than a number that converts to the view, need
//                no binding.
//   value_types: rule::apply(^^value_type, {rule::fixed(^^DT), rule::fixed(^^V)}):
//                the owned value of DT the API returns is V, not DTValue<DT>.
//   batch_entries: entries a batch source puts in one batch.
template <typename T, typename DT> struct bind;
template <typename DT, typename V> struct value_type;

struct any_integer;
struct any_floating;
struct any_string;

struct ApiProfileDesc {
    std::string_view name{};        // the C++ name of the tag: "CoreApiProfile"
    std::uint64_t type_hash{};      // TypeHash of the tag, stored on disk
    info tag{};                     // the tag type the code is templated on
    info snapshot_id{};             // snapshot (version) identifier
    info ctr_id{};                  // container identifier
    info ctr_size{};                // container size and position type
    std::span<const Term> bindings{};       // C++ types taken as values of datatypes
    std::span<const Term> value_types{};    // owned values returned, where not DTValue<DT>
    std::uint64_t batch_entries{};  // entries a batch source puts in one batch
};

// The store interface the containers call and the block pointers it hands out.
struct StoreDesc {
    [[=template_slot]] info interface{};                // template <Profile>: IStore or ICowStore
    [[=derived_slot]] info type{};                      // interface<tag>
    [[=derived_slot]] info block_shared{};              // per-block shared state
    [[=derived_slot, =template_slot]] info block_ptr{}; // template <Target, Store, BlockShared>
};

// What ProfileDesc::api points to until it is set: a description without a
// name. Not a null pointer: under UBSan's null checks GCC 16.2 cannot compare
// an object's address with nullptr, or two different addresses, in a
// constant expression (docs/metaprogramming-design.md, step 2). The code
// here tests names and compares reflections instead.
inline constexpr ApiProfileDesc no_api_profile{};

// An implementation profile: how blocks are identified, stored and shared.
struct ProfileDesc {
    std::string_view name{};        // the C++ name of the tag: "CowProfile"
    std::uint64_t type_hash{};      // TypeHash of the tag, stored on disk
    info tag{};                     // the tag type the code is templated on
    const ApiProfileDesc* api = &no_api_profile;    // the API profile; its slots are "api.*"
    bool cow{};                     // copy on write: chooses the CoW parts, serializers and block pointers
    info block_guid{};              // globally unique part of a block ID
    info block_id{};                // block ID as stored in nodes
    [[=derived_slot]] info block{}; // the block header type
    StoreDesc store{};
    // The header with the profile's block types and serializers
    // ("memoria/profiles/impl/cow_profile.hpp"); every generated
    // instantiation of the profile includes it.
    std::string_view implementation{};
    // The containers the profile's stores need, as rules over its slots
    // (rules.hpp). The generator makes one instance per rule for this
    // profile, in the stores library.
    std::span<const Term> service_containers{};
};


namespace detail {

// Not inline: internal linkage is enough, one copy per TU.
constexpr auto uctx = std::meta::access_context::unchecked();

consteval bool has_annotation(info member, info type)
{
    for (auto a: std::meta::annotations_of(member)) {
        if (std::meta::remove_cv(std::meta::type_of(a)) == type) {
            return true;
        }
    }
    return false;
}

consteval std::string number_text(std::uint64_t v)
{
    std::string s;
    do {
        s.insert(s.begin(), char('0' + v % 10));
        v /= 10;
    } while (v);
    return s;
}

consteval std::u8string to_u8(std::string_view s)
{
    std::u8string out;
    for (char c: s) out.push_back(char8_t(c));
    return out;
}

// "memoria::Map" for the template Map: display_string_of() of a template
// prints its whole declaration.
consteval std::string qualified_name(info r)
{
    std::vector<std::string_view> scopes;
    for (info p = std::meta::parent_of(r); p != ^^::; p = std::meta::parent_of(p)) {
        scopes.push_back(std::meta::has_identifier(p) ? std::meta::identifier_of(p) : std::string_view("(anonymous)"));
    }
    std::string out;
    for (std::size_t c = scopes.size(); c > 0; c--) {
        add(out, scopes[c - 1]);
        add(out, "::");
    }
    add(out, std::meta::identifier_of(r));
    return out;
}

consteval void flatten_term(const Term& t, std::vector<RuleNode>& out)
{
    switch (t.kind) {
        case TermKind::fixed:
            out.push_back(RuleNode{TermKind::fixed, std::define_static_string(std::meta::display_string_of(t.value)), 0});
            break;
        case TermKind::slot:
            out.push_back(RuleNode{TermKind::slot, t.slot, 0});
            break;
        case TermKind::apply:
            out.push_back(RuleNode{TermKind::apply, std::define_static_string(qualified_name(t.value)),
                                   static_cast<std::uint32_t>(t.n_args)});
            for (std::size_t c = 0; c < t.n_args; c++) {
                flatten_term(t.args[c], out);
            }
            break;
    }
}

// A rule as plain rows, in prefix order (rules.hpp).
consteval std::vector<RuleNode> flatten_rule(const Term& t)
{
    std::vector<RuleNode> out;
    flatten_term(t, out);
    return out;
}

// A description flattened: the plain rows, the reflected value of each row
// (null for rows that are not type or template slots), and the problems found
// on the way (a template slot holding a type, or the other way round).
struct Flat {
    std::vector<Slot> slots;
    std::vector<info> values;
    std::string errors;
};

template <typename T>
consteval void flatten_into(const T& obj, std::string_view prefix, Flat& out)
{
    template for (constexpr info m: std::define_static_array(std::meta::nonstatic_data_members_of(^^T, uctx))) {
        using M = std::remove_cv_t<typename [: std::meta::type_of(m) :]>;

        const std::string path_s = cat(prefix, std::meta::identifier_of(m));
        const char* path = std::define_static_string(path_s);
        const bool derived = has_annotation(m, ^^derived_slot_t);

        if constexpr (std::is_same_v<M, info>) {
            const info v = obj.[:m:];
            const bool want_template = has_annotation(m, ^^template_slot_t);
            const bool set = v != info{};
            if (set && want_template != std::meta::is_template(v)) {
                if (!out.errors.empty()) add(out.errors, "; ");
                add(out.errors, cat("slot '", path_s, "' must hold a ", want_template ? "template" : "type",
                                    ", it holds ", std::meta::display_string_of(v)));
            }
            out.slots.push_back(Slot{
                path, want_template ? SlotKind::template_ : SlotKind::type, set, derived, 0,
                std::define_static_string(set ? std::meta::display_string_of(v) : std::string_view())
            });
            out.values.push_back(v);
        }
        else if constexpr (std::is_same_v<M, bool>) {
            const bool v = obj.[:m:];
            out.slots.push_back(Slot{path, SlotKind::flag, true, derived, v ? 1u : 0u,
                                     std::define_static_string(std::string_view(v ? "true" : "false"))});
            out.values.push_back(info{});
        }
        else if constexpr (std::is_same_v<M, std::uint64_t>) {
            // Zero is "not set": a type hash of zero is no hash.
            const std::uint64_t v = obj.[:m:];
            out.slots.push_back(Slot{path, SlotKind::number, v != 0, derived, v,
                                     std::define_static_string(number_text(v))});
            out.values.push_back(info{});
        }
        else if constexpr (std::is_same_v<M, std::string_view>) {
            const std::string_view v = obj.[:m:];
            out.slots.push_back(Slot{path, SlotKind::text, !v.empty(), derived, 0, std::define_static_string(v)});
            out.values.push_back(info{});
        }
        else if constexpr (std::is_same_v<M, std::span<const Term>>) {
            // Container rules: always set (a profile may have none); the
            // text is the rules as written, joined with "; ".
            const std::span<const Term> v = obj.[:m:];
            std::string text;
            for (std::size_t c = 0; c < v.size(); c++) {
                if (c) add(text, "; ");
                add(text, rule_text(flatten_rule(v[c])));
            }
            if (v.empty()) add(text, "(none)");
            out.slots.push_back(Slot{path, SlotKind::rules, true, derived, v.size(), std::define_static_string(text)});
            out.values.push_back(info{});
        }
        else if constexpr (std::is_pointer_v<M>) {
            // A reference to another description (ProfileDesc::api): a group
            // whose members are those of the description it points to. It
            // is set when that description has a name.
            const auto& v = *obj.[:m:];
            const bool set = !v.name.empty();
            out.slots.push_back(Slot{path, SlotKind::group, set, derived, 0, std::define_static_string(v.name)});
            out.values.push_back(info{});
            if (set) {
                flatten_into(v, cat(path_s, "."), out);
            }
        }
        else if constexpr (std::is_class_v<M>) {
            out.slots.push_back(Slot{path, SlotKind::group, true, derived, 0, std::define_static_string(std::string_view())});
            out.values.push_back(info{});
            flatten_into(obj.[:m:], cat(path_s, "."), out);
        }
        else {
            static_assert(std::is_same_v<M, info>, "a profile description member must be info, bool, "
                          "uint64_t, std::string_view, std::span<const Term>, a pointer to a description "
                          "or a sub-structure");
        }
    }
}

template <typename T>
consteval Flat flatten(const T& desc)
{
    Flat f;
    flatten_into(desc, "", f);
    return f;
}

}

// A string kept in static storage, as a string_view.
consteval std::string_view static_string(std::string_view s)
{
    return std::string_view(std::define_static_string(s), s.size());
}

// The flattened description in static storage. `slots` is plain data and
// can be read at run time; `values` holds the reflected types.
struct SlotTable {
    std::span<const Slot> slots;
    std::span<const info> values;
    std::string_view errors;    // empty, or the problems flatten() found
};

template <typename T>
consteval SlotTable slot_table(const T& desc)
{
    auto f = detail::flatten(desc);
    return SlotTable{
        std::define_static_array(f.slots),
        std::define_static_array(f.values),
        static_string(f.errors)
    };
}

// A rule as plain rows in static storage (rules.hpp).
consteval std::span<const RuleNode> rule_nodes(const Term& t)
{
    return std::define_static_array(detail::flatten_rule(t));
}

// The type that rule `t` makes for the profile whose table is `table`,
// without aliases. The rule must pass rule_error() on that table first; that
// check is plain, this is the reflection at its exit.
consteval info realize_rule(const Term& t, const SlotTable& table)
{
    switch (t.kind) {
        case TermKind::fixed:
            return std::meta::dealias(t.value);
        case TermKind::slot:
            return std::meta::dealias(table.values[static_cast<std::size_t>(find_slot(table.slots, t.slot))]);
        case TermKind::apply: {
            std::vector<info> args;
            for (std::size_t c = 0; c < t.n_args; c++) {
                args.push_back(realize_rule(t.args[c], table));
            }
            return std::meta::dealias(std::meta::substitute(t.value, args));
        }
    }
    return info{};
}

// Fills the derived slots the author left unset (slots.hpp, derived_rules,
// in that order). The inputs are checked first on the plain table; a missing
// input is an error naming the profile and both slots, thrown as
// std::meta::exception, so it points at the description being derived.
consteval ProfileDesc derive(ProfileDesc d)
{
    auto f = detail::flatten(d);
    const std::string_view name = d.name.empty() ? std::string_view("<unnamed>") : d.name;
    if (!f.errors.empty()) {
        throw std::meta::exception(detail::to_u8(cat("profile '", name, "': ", f.errors)), ^^ProfileDesc);
    }
    auto err = derivation_error(f.slots, name);
    if (!err.empty()) {
        throw std::meta::exception(detail::to_u8(err), ^^ProfileDesc);
    }

    if (d.block == info{}) {
        d.block = std::meta::substitute(^^AbstractPage, {d.block_id, d.api->snapshot_id});
    }
    if (d.store.type == info{}) {
        d.store.type = std::meta::substitute(d.store.interface, {d.tag});
    }
    if (d.store.block_shared == info{}) {
        d.store.block_shared = std::meta::substitute(^^PageShared, {d.store.type, d.block, d.block_id});
    }
    if (d.store.block_ptr == info{}) {
        d.store.block_ptr = d.cow ? ^^CowSharedBlockPtr : ^^NoCowSharedBlockPtr;
    }
    return d;
}

// What is wrong with the shape of an API profile's bindings and value
// types: empty, or the first problem. Each rule is the template applied to
// two named types; a binding is not repeated, a datatype has one value
// type. That the datatypes are datatypes, bindings.hpp checks where the
// datatypes are known.
consteval std::string api_rules_error(const ApiProfileDesc& desc)
{
    auto two_types = [](const Term& r, info tmpl) {
        return r.kind == TermKind::apply && r.value == tmpl && r.n_args == 2 &&
               r.args[0].kind == TermKind::fixed && std::meta::is_type(r.args[0].value) &&
               r.args[1].kind == TermKind::fixed && std::meta::is_type(r.args[1].value);
    };
    auto same = [](info a, info b) { return std::meta::dealias(a) == std::meta::dealias(b); };
    auto name = [](info t) { return std::string(std::meta::display_string_of(t)); };

    for (std::size_t c = 0; c < desc.bindings.size(); c++) {
        const Term& r = desc.bindings[c];
        if (!two_types(r, ^^bind)) {
            return cat("binding ", detail::number_text(c), " is not bind<T, DT> of two types");
        }
        for (std::size_t d = 0; d < c; d++) {
            const Term& o = desc.bindings[d];
            if (same(o.args[0].value, r.args[0].value) && same(o.args[1].value, r.args[1].value)) {
                return cat("binding ", detail::number_text(c), " repeats binding ", detail::number_text(d),
                           ": ", name(r.args[0].value), " to ", name(r.args[1].value));
            }
        }
    }

    for (std::size_t c = 0; c < desc.value_types.size(); c++) {
        const Term& r = desc.value_types[c];
        if (!two_types(r, ^^value_type)) {
            return cat("value type ", detail::number_text(c), " is not value_type<DT, V> of two types");
        }
        for (std::size_t d = 0; d < c; d++) {
            if (same(desc.value_types[d].args[0].value, r.args[0].value)) {
                return cat("value types ", detail::number_text(d), " and ", detail::number_text(c),
                           " are both of ", name(r.args[0].value));
            }
        }
    }
    return std::string();
}

}
