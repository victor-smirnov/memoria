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

// The generator's algorithms on plain data (no reflection).
//
// The container registry (registry.hpp) is C++: container kinds, the core
// instances, and the service-container rules of the profiles. Reflection
// turns it into the plain tables below (Plain): one InstanceInfo per
// instance, already monomorphized, with its type's name and headers. The
// functions here do the rest: the rows (an instance for a profile, one
// generated file), the file names, the header list of a file and why each
// header is there, the checks and their messages, and the text of
// `mbt --explain`.
//
// They are constexpr: registry.hpp runs the checks at compile time, MBT
// (mbt/main.cpp) runs the rest when it writes the files, and
// tests/unit/generator_test.cpp runs all of them at run time on the tables
// the compiler built (docs/metaprogramming-design.md, "Debugging
// metaprograms"). Strings are built with add() and cat(), never with
// std::string's constructors or append (memoria/profiles/slots.hpp says why).

#pragma once

#include <memoria/profiles/slots.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::generator {

using profiles::add;
using profiles::cat;

// Where an instance's file goes: the Containers library (instances of
// every profile) or the Stores library (service containers of a profile's
// stores).
enum class Group: std::uint8_t { core, store };

constexpr std::string_view group_name(Group g) noexcept
{
    return g == Group::core ? "core" : "store";
}

constexpr std::string_view group_folder(Group g) noexcept
{
    return g == Group::core ? "containers/generated" : "stores/generated";
}

constexpr std::string_view group_library(Group g) noexcept
{
    return g == Group::core ? "Containers" : "Stores";
}

// The header that declares the registry; every generated file includes it.
inline constexpr std::string_view registry_header = "memoria/generator/registry.hpp";

// Storage. The tables below are built by define_static_array, which needs
// structural types, and std::string_view and std::span are not (their
// members are private; GCC 16.2 rejects them). So the stored fields are
// const char* (from define_static_string, in static storage, never null) and
// a pointer with a count, named with a _c suffix; code reads them only
// through the accessors, which return std::string_view and std::span.

// A header a generated file includes, and why.
struct Header {
    const char* path_c;     // relative to an include directory: "memoria/api/map/map_api_factory.hpp"
    const char* why_c;      // "declares memoria::Map, the container"

    constexpr std::string_view path() const noexcept { return path_c; }
    constexpr std::string_view why() const noexcept { return why_c; }
};

// A container kind: a container template (or class) and its factory.
struct KindInfo {
    const char* name_c;             // "memoria::Map"
    const char* factory_c;          // "BTSS" or "BTFL": the MMA_INSTANTIATE_CTR_ macro
    const char* const* headers_c;   // the factory and its implementation
    std::uint32_t n_headers_c;

    constexpr std::string_view name() const noexcept { return name_c; }
    constexpr std::string_view factory() const noexcept { return factory_c; }
    constexpr std::span<const char* const> headers() const noexcept { return {headers_c, n_headers_c}; }
};

// One container instance, monomorphized.
struct InstanceInfo {
    const char* type_name_c;        // display_string_of the type
    Group group;
    int profile;                    // -1: a core instance, made for every profile; else the profile whose rule made it
    std::uint32_t source;           // core: the index in core_instances; rule: the index in service_containers
    int kind;                       // the index in the kinds, -1 when none matches
    const char* rule_c;             // a rule as written ("memoria::Map<memoria::UID256, block_id>"); "" for core
    const char* rule_instance_c;    // the rule spelled with the profile's slot values; "" for core
    const char* rule_slots_c;       // the slots the rule reads, with their values; "" for core
    const Header* headers_c;        // the headers of the type: the container and each type argument, recursively
    std::uint32_t n_headers_c;

    constexpr std::string_view type_name() const noexcept { return type_name_c; }
    constexpr std::string_view rule() const noexcept { return rule_c; }
    constexpr std::string_view rule_instance() const noexcept { return rule_instance_c; }
    constexpr std::string_view rule_slots() const noexcept { return rule_slots_c; }
    constexpr std::span<const Header> headers() const noexcept { return {headers_c, n_headers_c}; }
};

struct ProfileInfo {
    const char* name_c;             // "CowProfile"
    const char* implementation_c;   // the profile's implementation header

    constexpr std::string_view name() const noexcept { return name_c; }
    constexpr std::string_view implementation() const noexcept { return implementation_c; }
};

// The registry as plain data.
struct Plain {
    std::span<const KindInfo> kinds;
    std::span<const InstanceInfo> instances;
    std::span<const ProfileInfo> profiles;
};

// One generated file: an instance for a profile.
struct Row {
    std::size_t instance;   // index in Plain::instances, the index a generated file names
    std::size_t profile;    // index in Plain::profiles, the profile registry's order
};

constexpr std::string number_text(std::size_t v)
{
    std::string s;
    do {
        s.insert(s.begin(), char('0' + v % 10));
        v /= 10;
    } while (v);
    return s;
}

constexpr bool is_alnum(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

// The file stem of a type name, by the rule of the old MBT: split at
// characters that are not letters or digits, drop the tokens class, struct,
// union and memoria, join. "memoria::Map<memoria::BigInt, memoria::Varchar>"
// gives "MapBigIntVarchar".
constexpr std::string file_stem(std::string_view type_name)
{
    std::string out;
    std::size_t i = 0;
    while (i < type_name.size()) {
        while (i < type_name.size() && !is_alnum(type_name[i])) i++;
        std::size_t start = i;
        while (i < type_name.size() && is_alnum(type_name[i])) i++;
        std::string_view token = type_name.substr(start, i - start);
        if (!token.empty() && token != "class" && token != "struct" && token != "union" && token != "memoria") {
            add(out, token);
        }
    }
    return out;
}

// "MapBigIntVarchar_CowProfile_.cpp"
constexpr std::string file_name(std::string_view type_name, std::string_view profile)
{
    return cat(file_stem(type_name), "_", profile, "_.cpp");
}

constexpr std::string file_name(const Plain& reg, Row row)
{
    return file_name(reg.instances[row.instance].type_name(), reg.profiles[row.profile].name());
}

// "containers/generated/MapBigIntVarchar_CowProfile_.cpp", relative to the
// build directory.
constexpr std::string file_path(const Plain& reg, Row row)
{
    return cat(group_folder(reg.instances[row.instance].group), "/", file_name(reg, row));
}

// The part of a header's path after the last "/include/":
// "/src/core/include/memoria/core/tools/uid_256.hpp" gives
// "memoria/core/tools/uid_256.hpp". "" when there is none.
constexpr std::string_view include_path(std::string_view path) noexcept
{
    constexpr std::string_view root = "/include/";
    for (std::size_t i = path.size(); i >= root.size(); i--) {
        if (path.substr(i - root.size(), root.size()) == root) {
            return path.substr(i);
        }
    }
    return {};
}

// The rows of the profiles that are enabled, in the registry's order: each
// instance, and a core instance once per profile, in the profiles' order.
// `enabled` has one entry per profile.
constexpr std::vector<Row> expand(const Plain& reg, const std::vector<bool>& enabled)
{
    std::vector<Row> rows;
    for (std::size_t i = 0; i < reg.instances.size(); i++) {
        const auto& inst = reg.instances[i];
        if (inst.profile < 0) {
            for (std::size_t p = 0; p < reg.profiles.size(); p++) {
                if (enabled[p]) rows.push_back(Row{i, p});
            }
        }
        else if (enabled[static_cast<std::size_t>(inst.profile)]) {
            rows.push_back(Row{i, static_cast<std::size_t>(inst.profile)});
        }
    }
    return rows;
}

// The rows of every profile.
constexpr std::vector<Row> expand_all(const Plain& reg)
{
    std::vector<Row> rows;
    for (std::size_t i = 0; i < reg.instances.size(); i++) {
        const auto& inst = reg.instances[i];
        if (inst.profile < 0) {
            for (std::size_t p = 0; p < reg.profiles.size(); p++) rows.push_back(Row{i, p});
        }
        else {
            rows.push_back(Row{i, static_cast<std::size_t>(inst.profile)});
        }
    }
    return rows;
}

// Where an instance comes from: "core_instances[6]" or
// "profile 'CowProfile', service_containers[1]".
constexpr std::string origin(const Plain& reg, std::size_t instance)
{
    const auto& inst = reg.instances[instance];
    if (inst.profile < 0) {
        return cat("core_instances[", number_text(inst.source), "]");
    }
    return cat("profile '", reg.profiles[static_cast<std::size_t>(inst.profile)].name(),
               "', service_containers[", number_text(inst.source), "]");
}

// The names of the kinds, joined with ", ".
constexpr std::string kind_names(const Plain& reg)
{
    std::string out;
    for (const auto& k: reg.kinds) {
        if (!out.empty()) add(out, ", ");
        add(out, k.name());
    }
    return out;
}

// The message for an instance whose type is not of a container kind.
constexpr std::string kind_error(const Plain& reg, std::size_t instance)
{
    const auto& inst = reg.instances[instance];
    return cat(origin(reg, instance), ", '", inst.type_name(), "': not a container of a registered kind (kinds: ",
               kind_names(reg), "; the kinds are in ", registry_header, ")");
}

// Headers a type must not be found in: they declare without defining. A
// type MBT sees only there gets a wrong include (mbt/main.cpp includes the
// definitions).
inline constexpr std::string_view declaration_headers[] = {
    "memoria/profiles/forward.hpp",
};

// The message for a type header that cannot be included, or "".
constexpr std::string header_error(const Plain& reg, std::size_t instance)
{
    const auto& inst = reg.instances[instance];
    for (const auto& h: inst.headers()) {
        if (h.path().empty()) {
            return cat(origin(reg, instance), ", '", inst.type_name(), "': ", h.why(),
                       " in a file that is not under an include directory");
        }
        for (auto d: declaration_headers) {
            if (h.path() == d) {
                return cat(origin(reg, instance), ", '", inst.type_name(), "': ", h.why(),
                           " only by a declaration in ", d, "; the program that reads the registry "
                           "(mbt/main.cpp, tests/unit/generator_test.cpp) must include the header that defines it");
            }
        }
    }
    return {};
}

// The message for two rows with one file name, or "". The folder does not
// count: two files of one name would instantiate one container twice, in
// two libraries. All profiles count, enabled or not, so that enabling a
// profile cannot make a clash.
constexpr std::string duplicate_file_error(const Plain& reg, std::span<const Row> rows)
{
    std::vector<std::string> names;
    for (auto r: rows) names.push_back(file_name(reg, r));
    for (std::size_t i = 0; i < rows.size(); i++) {
        const auto& fi = names[i];
        for (std::size_t j = i + 1; j < rows.size(); j++) {
            if (fi == names[j]) {
                const auto& a = reg.instances[rows[i].instance];
                const auto& b = reg.instances[rows[j].instance];
                return cat("two instances make ", fi, ": ", origin(reg, rows[i].instance), ", '", a.type_name(),
                           "', and ", origin(reg, rows[j].instance), ", '", b.type_name(), "'");
            }
        }
    }
    return {};
}

// Every problem of the registry, one per line; "" when it is valid.
// `with_headers` is false where the type headers are not computed (the
// check in registry.hpp, which every generated file compiles).
constexpr std::string registry_error(const Plain& reg, bool with_headers)
{
    std::string out;
    auto add_line = [&](const std::string& msg) {
        if (!msg.empty()) {
            if (!out.empty()) add(out, "\n");
            add(out, msg);
        }
    };
    for (std::size_t i = 0; i < reg.instances.size(); i++) {
        if (reg.instances[i].kind < 0) add_line(kind_error(reg, i));
        if (with_headers) add_line(header_error(reg, i));
    }
    auto rows = expand_all(reg);
    add_line(duplicate_file_error(reg, rows));
    return out;
}

// A header line of a generated file: the path and why it is there.
struct HeaderLine {
    std::string path;
    std::string why;
};

// The headers of a generated file, without repeats, in this order: the
// factory of the container's kind, the type's headers (the container, then
// its arguments), the profile's implementation, the registry. A header that
// two of these need is listed once, with the first reason.
constexpr std::vector<HeaderLine> header_lines(const Plain& reg, Row row)
{
    const auto& inst = reg.instances[row.instance];
    const auto& prof = reg.profiles[row.profile];

    std::vector<HeaderLine> out;
    auto push = [&](std::string_view path, std::string why) {
        for (const auto& h: out) {
            if (h.path == path) return;
        }
        out.push_back(HeaderLine{cat(path), std::move(why)});
    };

    if (inst.kind >= 0) {
        const auto& k = reg.kinds[static_cast<std::size_t>(inst.kind)];
        for (std::string_view h: k.headers()) {
            push(h, cat("the factory of ", k.name(), " (", k.factory(), ")"));
        }
    }
    for (const auto& h: inst.headers()) {
        push(h.path(), cat(h.why()));
    }
    push(prof.implementation(), cat("the implementation of profile ", prof.name(), " (its slot 'implementation')"));
    push(registry_header, cat("the registry; the file names its instance by index"));
    return out;
}

// The text of `mbt --explain`: where a file's instance comes from, its
// profile, factory, folder, and each header with the reason for it.
constexpr std::string explain(const Plain& reg, Row row, bool enabled)
{
    const auto& inst = reg.instances[row.instance];
    const auto& prof = reg.profiles[row.profile];

    std::string out = cat(file_name(reg, row), "\n");
    add(out, cat("  instance ", number_text(row.instance), ": ", inst.type_name(), "\n"));
    if (inst.profile < 0) {
        add(out, cat("  from: ", origin(reg, row.instance), " in ", registry_header,
                     ", a core instance, made for every enabled profile\n"));
    }
    else {
        add(out, cat("  from: ", origin(reg, row.instance), " in the profile's description, the rule ", inst.rule(), "\n"));
        add(out, cat("        monomorphized for ", prof.name(), ": ", inst.rule_instance(), "\n"));
        if (!inst.rule_slots().empty()) {
            add(out, cat("        with ", inst.rule_slots(), "\n"));
        }
    }
    add(out, cat("  profile: ", prof.name(), enabled ? " (enabled)" : " (disabled)", "\n"));
    if (inst.kind >= 0) {
        const auto& k = reg.kinds[static_cast<std::size_t>(inst.kind)];
        add(out, cat("  factory: ", k.factory(), ", the kind of ", k.name(), "; the file calls MMA_INSTANTIATE_CTR_",
                     k.factory(), "\n"));
    }
    add(out, cat("  file: ", file_path(reg, row), " (group ", group_name(inst.group), ", library ",
                 group_library(inst.group), ")\n"));
    add(out, "  headers:\n");
    for (const auto& h: header_lines(reg, row)) {
        add(out, cat("    ", h.path, "\n      ", h.why, "\n"));
    }
    return out;
}

// The position of the profile named `name`, or -1.
constexpr int find_profile(const Plain& reg, std::string_view name) noexcept
{
    for (std::size_t p = 0; p < reg.profiles.size(); p++) {
        if (reg.profiles[p].name() == name) return static_cast<int>(p);
    }
    return -1;
}

// The message for a profile name that is not in the profile registry.
constexpr std::string unknown_profile_error(const Plain& reg, std::string_view name)
{
    std::string list;
    std::string near;
    std::size_t best = 3;
    for (const auto& p: reg.profiles) {
        if (!list.empty()) add(list, ", ");
        add(list, p.name());
        auto d = profiles::edit_distance(name, p.name());
        if (d < best) {
            best = d;
            near = cat(p.name());
        }
    }
    std::string msg = cat("profile '", name, "' is not in the profile registry");
    if (!near.empty()) add(msg, cat("; did you mean '", near, "'?"));
    return cat(msg, " (registered: ", list, "; the registry is memoria/profiles/all.hpp)");
}

// The message for a file of a profile that is disabled.
constexpr std::string disabled_profile_error(std::string_view file, std::string_view profile)
{
    return cat(file, " is an instance of profile '", profile, "', which is disabled (MEMORIA_DISABLED_PROFILES, "
               "mbt --disable ", profile, ")");
}

// The row whose file name is `name` ("MapBigIntVarchar_CowProfile_.cpp",
// the ".cpp" may be left out, and so may a directory: the path of the
// generated file names it too, M-R10), among the rows of every profile; -1 if
// none.
constexpr int find_file(const Plain& reg, std::span<const Row> rows, std::string_view name)
{
    if (const auto slash = name.rfind('/'); slash != std::string_view::npos) name.remove_prefix(slash + 1);
    for (std::size_t r = 0; r < rows.size(); r++) {
        auto f = file_name(reg, rows[r]);
        if (f == name || (f.size() == name.size() + 4 && std::string_view(f).substr(0, name.size()) == name)) {
            return static_cast<int>(r);
        }
    }
    return -1;
}

}
