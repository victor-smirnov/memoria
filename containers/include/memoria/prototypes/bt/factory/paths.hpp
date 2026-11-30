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

// Substream paths as types, for nodes, sparse objects and shuttles. A path
// is IntList<>, IntList<stream> or IntList<stream, substream> (see "Paths" in
// layout_plain.hpp); Paths<Layout> answers every question about a path by a
// lookup in the layout table of Layout (a LayoutOf). The lookups are the
// plain functions of layout_plain.hpp, which tests/unit/factory_layout_test.cpp
// runs at run time on the same tables. A path that names nothing is an error
// thrown as std::meta::exception, with the message of path_error().
//
// There is one table for every container, so the paths of a single data
// stream (BTSS) and of the free layout (BTFL) are looked up the same way.

#pragma once

#include <memoria/prototypes/bt/factory/layout.hpp>

#include <memoria/core/types.hpp>

#include <meta>
#include <utility>

namespace memoria::bt::factory {

template <typename Path> struct PathOf;

template <int32_t... Is>
struct PathOf<IntList<Is...>> {
    static constexpr PathIn value = [] {
        constexpr int32_t v[] = {Is..., 0, 0};
        return PathIn{static_cast<int>(sizeof...(Is)), v[0], v[1]};
    }();
};

// The path, checked against the table.
consteval PathIn checked_path(const LayoutTable& t, PathIn p, bool leaf)
{
    std::string error = path_error(t, p, leaf);
    if (!error.empty()) {
        std::u8string what;
        for (char c: error) what.push_back(char8_t(c));
        throw std::meta::exception(what, ^^PathIn);
    }
    return p;
}

namespace detail {

template <int Start, typename Seq> struct IndexListH;

template <int Start, int... Is>
struct IndexListH<Start, std::integer_sequence<int, Is...>> {
    using Type = IntList<(Start + Is)...>;
};

}

// IntList<start, ..., end - 1>.
template <int Start, int End>
using IndexList = typename detail::IndexListH<Start, std::make_integer_sequence<int, End - Start>>::Type;

template <int Base, typename List> struct AddToIndexesH;

template <int Base, int32_t... Is>
struct AddToIndexesH<Base, IntList<Is...>> {
    using Type = IntList<(Base + Is)...>;
};

// Every index of List plus Base.
template <int Base, typename List>
using AddToIndexes = typename AddToIndexesH<Base, List>::Type;

template <PathIn P>
using PathType = std::conditional_t<P.length == 0, IntList<>,
                 std::conditional_t<P.length == 1, IntList<P.stream>, IntList<P.stream, P.substream>>>;

template <typename Layout>
struct Paths {
    static constexpr const LayoutTable& table = Layout::table;

    static constexpr int streams = table.streams;
    static constexpr int leafs = static_cast<int>(table.leafs.size());
    static constexpr int branches = static_cast<int>(table.groups.size());

    // The flat leaf structs a leaf path covers, and the flat branch structs a
    // branch path covers.
    template <typename Path>
    static constexpr IndexRange leaf_range = path_range(table, checked_path(table, PathOf<Path>::value, true), true);

    template <typename Path>
    static constexpr IndexRange branch_range = path_range(table, checked_path(table, PathOf<Path>::value, false), false);

    // The first of them.
    template <typename Path>
    static constexpr int leaf_index = leaf_range<Path>.start;

    template <typename Path>
    static constexpr int branch_index = branch_range<Path>.start;

    // The row of the leaf struct at a path, and at a flat index.
    template <typename Path>
    static constexpr LeafRow leaf = table.leafs[static_cast<std::size_t>(leaf_index<Path>)];

    template <int Leaf>
    static constexpr LeafRow leaf_at = table.leafs[static_cast<std::size_t>(Leaf)];

    // The path of a flat leaf struct index and of a flat branch struct index.
    template <int Leaf>
    using LeafPath = PathType<leaf_path(table, Leaf)>;

    template <int Branch>
    using BranchPath = PathType<branch_path(table, Branch)>;

    // The path of the branch struct that indexes the leaf struct at a path.
    template <typename LeafPathT>
    using BranchPathOfLeaf = BranchPath<leaf<LeafPathT>.branch>;

    // A leaf struct's column `column` is column offset + column of its branch struct.
    template <typename LeafPathT>
    static constexpr int leaf_offset = leaf<LeafPathT>.offset;

    static constexpr int stream_first_leaf(int stream) { return factory::stream_first_leaf(table, stream); }
    static constexpr int stream_leafs(int stream) { return factory::stream_leafs(table, stream); }
    static constexpr int stream_first_branch(int stream) { return factory::stream_first_branch(table, stream); }
    static constexpr int stream_branches(int stream) { return factory::stream_branches(table, stream); }

    template <std::size_t... S>
    static auto leaf_starts(std::index_sequence<S...>) -> IntList<factory::stream_first_leaf(table, S)...>;

    template <std::size_t... S>
    static auto branch_starts(std::index_sequence<S...>) -> IntList<factory::stream_first_branch(table, S)...>;

    template <std::size_t... S>
    static auto leaf_ranges(std::index_sequence<S...>) -> TypeList<
        IndexList<factory::stream_first_leaf(table, S),
                  factory::stream_first_leaf(table, S) + factory::stream_leafs(table, S)>...
    >;

    template <std::size_t... S>
    static auto branch_ranges(std::index_sequence<S...>) -> TypeList<
        IndexList<factory::stream_first_branch(table, S),
                  factory::stream_first_branch(table, S) + factory::stream_branches(table, S)>...
    >;

    // The first leaf struct and the first branch struct of every stream.
    using LeafStreamStarts   = decltype(leaf_starts(std::make_index_sequence<static_cast<std::size_t>(streams)>()));
    using BranchStreamStarts = decltype(branch_starts(std::make_index_sequence<static_cast<std::size_t>(streams)>()));

    // The leaf structs and the branch structs of every stream, one IntList per stream.
    using LeafStreamRanges   = decltype(leaf_ranges(std::make_index_sequence<static_cast<std::size_t>(streams)>()));
    using BranchStreamRanges = decltype(branch_ranges(std::make_index_sequence<static_cast<std::size_t>(streams)>()));
};

}
