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

// The edge between types and the checker's plain data: the StructCaps of
// every leaf and branch struct of a layout, from the query concepts
// (pkd_query.hpp), with the structs' names by reflection; and checked(),
// which runs check() at compile time and throws its messages.

#include <memoria/prototypes/bt/rides/check.hpp>
#include <memoria/prototypes/bt/rides/pkd_query.hpp>
#include <memoria/prototypes/bt/rides/sequence.hpp>

#include <memoria/core/meta/list.hpp>

#include <array>
#include <meta>
#include <utility>

namespace memoria::bt::rides {

template <std::size_t NL, std::size_t NB>
struct CapsArrays {
    std::array<StructCaps, NL> leafs;
    std::array<StructCaps, NB> branches;
};

namespace detail {

template <typename T>
consteval const char* type_name_of() {
    return std::define_static_string(std::meta::display_string_of(^^T));
}

template <typename List, std::size_t... I>
consteval std::array<StructCaps, sizeof...(I)> caps_list(std::index_sequence<I...>) {
    return std::array<StructCaps, sizeof...(I)>{
        pkd::caps_of<typename meta::at<I, List>::SparseObject>(type_name_of<meta::at<I, List>>())...
    };
}

}

// The caps of a layout (Ctx::layout).
template <typename Layout>
struct LayoutCaps {
    using LeafList = typename Layout::LeafStructList;
    using BranchList = typename Layout::BranchStructList;

    static constexpr std::size_t NL = meta::size<LeafList>;
    static constexpr std::size_t NB = meta::size<BranchList>;

    static constexpr CapsArrays<NL, NB> value{
        detail::caps_list<LeafList>(std::make_index_sequence<NL>()),
        detail::caps_list<BranchList>(std::make_index_sequence<NB>())
    };
};

// check() at compile time: the messages, one per line, as the exception's
// text. The layout and caps are the static tables of the compiler.
template <typename Layout>
consteval bool checked(const Ride& ride)
{
    std::vector<std::string> problems = check(Layout::table, LayoutCaps<Layout>::value, ride);
    if (!problems.empty()) {
        std::string text = problems_text(problems);
        std::u8string what;
        for (char c: text) what.push_back(char8_t(c));
        throw std::meta::exception(what, ^^Ride);
    }
    return true;
}

// The same for a sequence of rides, checked as a whole.
template <typename Layout>
consteval bool checked(const RideSequence& seq)
{
    std::vector<std::string> problems = check(Layout::table, LayoutCaps<Layout>::value, seq);
    if (!problems.empty()) {
        std::string text = problems_text(problems);
        std::u8string what;
        for (char c: text) what.push_back(char8_t(c));
        throw std::meta::exception(what, ^^RideSequence);
    }
    return true;
}

// describe() of a ride on a layout, at run time.
template <typename Layout>
std::string describe(const Ride& ride) {
    return describe(Layout::table, LayoutCaps<Layout>::value, ride);
}

template <typename Layout>
std::string describe(const RideSequence& seq) {
    return describe(Layout::table, LayoutCaps<Layout>::value, seq);
}

}
