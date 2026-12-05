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

// The second stage of the B-tree container factory: the layout of a
// container's streams for one profile (docs/metaprogramming-design.md,
// "The container factory").
//
// Layout<Profile, Name> checks the spec (validate(), one static_assert that
// lists every problem), computes the table (layout(), plain data), and turns
// the table back into types at the exit: the branch struct of each group, and
// the six structures CtrTF derived with type-level builders before
// (BranchStreamsStructList, LeafStreamsStructList, IteratorBranchNodeEntry,
// LeafRangeOffsetList, LeafRangeList, BranchNodeEntry), each a view of the
// table. tests/golden/ctrtf.txt holds what they must be.
//
// Index ranges (a third StreamTF argument of the old builders) are not part
// of the spec: no container used them. The range views are the ones of
// empty ranges.

#pragma once

#include <memoria/prototypes/bt/factory/spec.hpp>

#include <memoria/prototypes/bt/tools/bt_tools.hpp>
#include <memoria/core/packed/sseq/packed_ssrle_seq.hpp>
#include <memoria/core/packed/misc/packed_sized_struct.hpp>
#include <memoria/core/tools/static_array.hpp>
#include <memoria/core/types/typelist.hpp>

#include <tuple>

namespace memoria::bt::factory {

// The layout in static storage: plain, readable at run time.
struct LayoutTable {
    int streams{};
    int data_streams{};
    std::span<const StreamRow> stream_rows;
    std::span<const GroupRow> groups;
    std::span<const LeafRow> leafs;
    SizeKind leaf_size{};
    SizeKind branch_size{};
    std::span<const char* const> branch_names;   // the branch struct of each group
};

namespace detail {

consteval info type_list(const std::vector<info>& items) { return std::meta::substitute(^^TypeList, items); }
consteval info tuple_of(const std::vector<info>& items) { return std::meta::substitute(^^std::tuple, items); }

}

// The spec with the structure stream the free layout needs after two or more
// data streams: StreamSize and the symbol sequence over the data streams
// (PkdSSRLESeq with one symbol per data stream), indexed by the spec's
// structure_stream() factory or the default one. One data stream: the spec
// as it is.
consteval ContainerSpec with_structure_stream(const ContainerSpec& spec)
{
    const int data = static_cast<int>(spec.streams.size());
    if (data < 2) return spec;

    std::vector<StreamSpec> streams(spec.streams.begin(), spec.streams.end());
    std::vector<SubstreamSpec> subs(spec.substreams.begin(), spec.substreams.end());

    info tf = spec.structure_branch_tf != info{} ? spec.structure_branch_tf : ^^bt::DefaultBranchStructTF;
    streams.push_back(StreamSpec{tf, StreamRole::structure});

    info symbols = std::meta::substitute(^^PkdSSRLESeqT, {
        std::meta::reflect_constant(static_cast<size_t>(data)),
        std::meta::reflect_constant(static_cast<size_t>(spec.structure_index_block)),
        std::meta::reflect_constant(true)
    });
    subs.push_back(SubstreamSpec{data, 0, ^^StreamSize});
    subs.push_back(SubstreamSpec{data, 1, symbols});

    ContainerSpec out = spec;
    out.streams = std::define_static_array(streams);
    out.substreams = std::define_static_array(subs);
    return out;
}

// The branch struct of every group: the stream's factory applied to
// IdxSearchType<search, key, indexes>.
consteval std::vector<info> branch_structs(const SpecTables& t, const LayoutPlain& l)
{
    std::vector<info> out;
    for (const GroupRow& g: l.groups) {
        info idx = std::meta::substitute(^^bt::IdxSearchType, {
            std::meta::reflect_constant(g.search == Search::sum ? PkdSearchType::SUM : PkdSearchType::MAX),
            t.types[g.key],
            std::meta::reflect_constant(static_cast<int32_t>(g.indexes))
        });
        out.push_back(detail::nested_type(std::meta::substitute(t.branch_tfs[g.stream], {idx})));
    }
    return out;
}

consteval SizeKind branch_size(const std::vector<info>& branches)
{
    for (info b: branches) {
        if (detail::var_of<PackedDataTypeSize>(^^PkdStructSizeType, b) == PackedDataTypeSize::VARIABLE) {
            return SizeKind::variable;
        }
    }
    return SizeKind::fixed;
}

consteval LayoutTable layout_table(const SpecTables& t)
{
    LayoutPlain l = layout(t.in);
    std::vector<info> branches = branch_structs(t, l);
    std::vector<const char*> names;
    for (info b: branches) {
        names.push_back(std::define_static_string(std::meta::display_string_of(b)));
    }
    return LayoutTable{
        l.streams,
        l.data_streams,
        std::define_static_array(l.stream_rows),
        std::define_static_array(l.groups),
        std::define_static_array(l.leafs),
        l.leaf_size,
        branch_size(branches),
        std::define_static_array(names)
    };
}

// The views. Each takes the table as a LayoutPlain again (from the static
// rows) so that the same plain data drives all of them.

consteval LayoutPlain plain_of(const LayoutTable& t)
{
    LayoutPlain l;
    l.streams = t.streams;
    l.data_streams = t.data_streams;
    for (const StreamRow& r: t.stream_rows) l.stream_rows.push_back(r);
    for (const GroupRow& g: t.groups) l.groups.push_back(g);
    for (const LeafRow& r: t.leafs) l.leafs.push_back(r);
    l.leaf_size = t.leaf_size;
    return l;
}

// TypeList<stream: TypeList<group: TypeList<leaf structs>>>.
consteval info leaf_streams_struct_list(const SpecTables& t, const LayoutTable& l)
{
    std::vector<info> streams;
    for (int s = 0; s < l.streams; s++) {
        std::vector<info> groups;
        for (const GroupRow& g: l.groups) {
            if (g.stream != s) continue;
            std::vector<info> leafs;
            for (int i = 0; i < g.leafs; i++) {
                leafs.push_back(t.types[l.leafs[g.first_leaf + i].type]);
            }
            groups.push_back(detail::type_list(leafs));
        }
        streams.push_back(detail::type_list(groups));
    }
    return detail::type_list(streams);
}

// TypeList<leaf structs>, by flat index.
consteval info leaf_struct_list(const SpecTables& t, const LayoutTable& l)
{
    std::vector<info> leafs;
    for (const LeafRow& r: l.leafs) {
        leafs.push_back(t.types[r.type]);
    }
    return detail::type_list(leafs);
}

// TypeList<stream: TypeList<branch structs>>.
consteval info branch_streams_struct_list(const std::vector<info>& branches, const LayoutTable& l)
{
    std::vector<info> streams;
    for (int s = 0; s < l.streams; s++) {
        std::vector<info> structs;
        for (const GroupRow& g: l.groups) {
            if (g.stream == s) structs.push_back(branches[g.branch]);
        }
        streams.push_back(detail::type_list(structs));
    }
    return detail::type_list(streams);
}

// std::tuple<per branch struct: std::tuple<EmptyVector<AccumType>>>.
consteval info iterator_branch_node_entry(const std::vector<info>& branches)
{
    std::vector<info> items;
    for (info b: branches) {
        info accum = detail::alias_of(^^AccumType, b);
        items.push_back(detail::tuple_of({std::meta::substitute(^^bt::EmptyVector, {accum})}));
    }
    return detail::tuple_of(items);
}

// TypeList<per leaf struct: IntList<>>.
consteval info leaf_range_offset_list(const LayoutTable& l)
{
    std::vector<info> items;
    for (std::size_t i = 0; i < l.leafs.size(); i++) {
        items.push_back(std::meta::substitute(^^ValueList, {^^int}));
    }
    return detail::type_list(items);
}

// TypeList<per leaf struct: TypeList<>>.
consteval info leaf_range_list(const LayoutTable& l)
{
    std::vector<info> items;
    for (std::size_t i = 0; i < l.leafs.size(); i++) {
        items.push_back(detail::type_list({}));
    }
    return detail::type_list(items);
}

// std::tuple<per branch struct: StaticVector<SearchKeyType, Indexes>>.
consteval info branch_node_entry(const std::vector<info>& branches)
{
    std::vector<info> items;
    for (info b: branches) {
        info key = detail::alias_of(^^PkdSearchKeyType, b);
        auto n = static_cast<int32_t>(detail::var_of<std::size_t>(^^PkdStructIndexes, b));
        items.push_back(std::meta::substitute(^^core::StaticVector, {key, std::meta::reflect_constant(n)}));
    }
    return detail::tuple_of(items);
}

consteval std::vector<info> branch_structs_of(const LayoutTable& l, const SpecTables& t)
{
    return branch_structs(t, plain_of(l));
}

// The layout of container Name for Profile. CtrSizeT is the profile's
// container size type; it takes part in the key rule.
template <typename CtrSizeT, typename Name>
struct LayoutOf {
    static constexpr const ContainerSpec& spec = ctr_spec<Name>;
    static constexpr bool described = has_spec(spec);
    static_assert(described, no_spec_error(^^Name));
    static_assert(!described || is_structure_index_block(spec.structure_index_block),
                  "the structure index block (structure_index_block()) must be a power of two, 64 bytes or more");

    // The spec with the structure stream of the free layout, when it has one.
    static constexpr ContainerSpec full_spec = described ? with_structure_stream(spec) : ContainerSpec{};
    static constexpr SpecTables tables = described ? spec_tables(full_spec, ^^CtrSizeT) : SpecTables{};

    // The plain rows, readable at run time (tables also holds reflections).
    static constexpr SpecIn in = tables.in;

    static constexpr std::string_view problems = described ? static_string(problems_text(validate(tables.in))) : std::string_view();
    static constexpr bool valid = described && problems.empty();
    static_assert(!described || valid, problems);

    static constexpr LayoutTable table = valid ? layout_table(tables) : LayoutTable{};

    static constexpr auto branches = std::define_static_array(valid ? branch_structs_of(table, tables) : std::vector<info>{});

    static consteval std::vector<info> branch_vector() {
        return std::vector<info>(branches.begin(), branches.end());
    }

    using LeafStreamsStructList   = [: valid ? leaf_streams_struct_list(tables, table) : ^^TypeList<> :];
    using BranchStreamsStructList = [: valid ? branch_streams_struct_list(branch_vector(), table) : ^^TypeList<> :];
    using IteratorBranchNodeEntry = [: valid ? iterator_branch_node_entry(branch_vector()) : ^^std::tuple<> :];
    using LeafRangeOffsetList     = [: valid ? leaf_range_offset_list(table) : ^^TypeList<> :];
    using LeafRangeList           = [: valid ? leaf_range_list(table) : ^^TypeList<> :];
    using BranchNodeEntry         = [: valid ? branch_node_entry(branch_vector()) : ^^std::tuple<> :];

    // Every leaf struct and every branch struct in the order of the table's
    // flat indexes, the order of the packed structs in a node.
    using LeafStructList          = [: valid ? leaf_struct_list(tables, table) : ^^TypeList<> :];
    using BranchStructList        = [: valid ? detail::type_list(branch_vector()) : ^^TypeList<> :];
};

}

