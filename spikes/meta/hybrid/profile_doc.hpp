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

// Spike (docs/metaprogramming-prototype.md, part B, hybrid): the hand-written
// library half of the clang path. A generator (MBT, from a Writ document)
// emits, per profile, a constexpr slot table and a closed type list
// (cow_lite_profile_doc.hpp is what it would write). Queries are consteval
// lookups over the table; errors are static_assert with computed messages.
// Builds with clang-21/22 and g++-16 at -std=c++26; no reflection.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace memoria::hybrid {

template <typename... T> struct type_list {};

template <std::size_t N>
struct fixed_string {
    char data[N]{};
    consteval fixed_string(const char (&s)[N]) { std::copy_n(s, N, data); }
    constexpr std::string_view view() const { return {data, N - 1}; }
};

enum class SlotKind : std::uint8_t { Type, Bool, U64, Template };

struct Slot {
    std::string_view path;
    SlotKind kind;
    int type_index;          // into Doc::types, for Type slots
    std::uint64_t value;     // for Bool and U64 slots
};

// A message buffer for static_assert(cond, msg): msg.data() and msg.size()
// are constant expressions.
struct Message {
    char buf[1024]{};
    std::size_t len{};

    constexpr Message& add(std::string_view s) {
        for (char c : s) if (len < sizeof(buf)) buf[len++] = c;
        return *this;
    }
    constexpr const char* data() const { return buf; }
    constexpr std::size_t size() const { return len; }
};

namespace detail {

template <typename Doc>
consteval int find(std::string_view path) {
    for (std::size_t i = 0; i < std::size(Doc::slots); i++) {
        if (Doc::slots[i].path == path) return int(i);
    }
    return -1;
}

consteval std::size_t distance(std::string_view a, std::string_view b) {
    std::size_t row[64]{};
    if (b.size() >= 64) return 64;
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

template <typename Doc>
consteval Message not_found(std::string_view path) {
    Message m;
    m.add("profile '").add(Doc::name).add("', path '").add(path).add("': no such slot");
    std::string_view best;
    std::size_t best_d = 3;
    for (auto& s : Doc::slots) {
        auto d = distance(path, s.path);
        if (d < best_d) { best_d = d; best = s.path; }
    }
    if (!best.empty()) m.add("; did you mean '").add(best).add("'?");
    m.add(" (slots: ");
    for (std::size_t i = 0; i < std::size(Doc::slots); i++) {
        if (i) m.add(", ");
        m.add(Doc::slots[i].path);
    }
    return m.add(")");
}

template <typename Doc>
consteval Message wrong_kind(std::string_view path, std::string_view what) {
    Message m;
    return m.add("profile '").add(Doc::name).add("', path '").add(path).add("': ").add(what);
}

template <int I, typename List> struct at;
template <int I, typename... T> struct at<I, type_list<T...>> { using type = T...[I]; };
template <typename... T> struct at<-1, type_list<T...>> { using type = void; };

template <typename Doc, fixed_string Path>
struct type_slot {
    static constexpr int idx = find<Doc>(Path.view());
    static_assert(idx >= 0, not_found<Doc>(Path.view()));
    static constexpr bool ok = idx >= 0 && Doc::slots[idx].kind == SlotKind::Type;
    static_assert(idx < 0 || ok, wrong_kind<Doc>(Path.view(), "the slot holds a value, not a type; use profile_value"));
    using type = typename at<ok ? Doc::slots[ok ? idx : 0].type_index : -1, typename Doc::types>::type;
};

template <typename Doc, fixed_string Path>
struct value_slot {
    static constexpr int idx = find<Doc>(Path.view());
    static_assert(idx >= 0, not_found<Doc>(Path.view()));
    static constexpr bool ok = idx >= 0 && Doc::slots[idx].kind != SlotKind::Type;
    static_assert(idx < 0 || ok, wrong_kind<Doc>(Path.view(), "the slot holds a type, not a value; use profile_type"));
    static constexpr std::uint64_t value = ok ? Doc::slots[idx].value : 0;
};

} // namespace detail

// The tag-to-document map; the generator specializes it.
template <typename Tag> struct profile_doc;

template <typename Tag, fixed_string Path>
using profile_type = typename detail::type_slot<typename profile_doc<Tag>::type, Path>::type;

template <typename Tag, fixed_string Path>
inline constexpr auto profile_value = detail::value_slot<typename profile_doc<Tag>::type, Path>::value;

// Completeness against the schema's required paths (the generator checks this
// too, with positions in the document; this is the C++-side restatement).
template <typename Doc, std::size_t N>
consteval Message missing(const std::string_view (&required)[N]) {
    Message m;
    for (auto r : required) {
        if (detail::find<Doc>(r) < 0) {
            if (m.size() == 0) m.add("profile '").add(Doc::name).add("' is incomplete; missing slots: ");
            else m.add(", ");
            m.add(r);
        }
    }
    return m;
}

} // namespace memoria::hybrid
