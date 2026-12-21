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

// The first two stages of the B-tree container factory on plain data: the
// checks of a container spec and the layout of its streams
// (docs/metaprogramming-design.md, "The container factory").
//
// spec.hpp turns a ContainerSpec into a SpecIn by reflection: one row per
// leaf packed struct with the traits the layout needs (search type, key type,
// number of indexes, size kind), and a table of the types the rows refer to
// with their sizes. validate() and layout() work on that data only. They are
// constexpr, so the compiler runs them on the spec of every container, and
// tests/factory runs them at run time on the same rows. Every error message
// of the spec is built here.
//
// The layout has one row per group of leaf structs (that is, per branch
// struct) and one per leaf struct. The rules are the ones of the type-level
// builders it replaces (BTStreamDescritorsBuilder and BuildKeyMetadataList):
//
// - a struct's key is its SearchKeyDataType; for a SUM struct, the larger of
//   it and the container's size type (the first on a tie);
// - a group's search type is its first struct's; its key is, for SUM, the
//   larger of the size type and the largest of its structs' keys, for MAX,
//   its first struct's key; its number of indexes is the sum of its structs';
// - the branch struct of a group is the stream's branch struct factory
//   applied to IdxSearchType<search, key, indexes>;
// - a struct's first index in its branch struct is the sum of the indexes of
//   the structs before it in the group.
//
// No reflection here; clangd can parse it.

#pragma once

#include <memoria/profiles/slots.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::bt::factory {

using profiles::add;
using profiles::cat;

// The B-tree layout of every container is the free layout (BTFL): one or
// more data streams laid over each other in the same nodes, and, with more
// than one, a structure stream after them: a searchable symbol sequence
// that says how the data streams interleave and translates positions
// between them. A single data stream needs no symbol sequence: the tree
// handles that case where it differs (has_structure_stream()).

// What a stream of the layout is.
enum class StreamRole: std::uint8_t { data, structure };

constexpr std::string_view to_string(StreamRole r) noexcept {
    return r == StreamRole::data ? "data" : "structure";
}

enum class Search: std::uint8_t { sum, max };
enum class SizeKind: std::uint8_t { fixed, variable };

constexpr std::string_view to_string(Search s) noexcept {
    return s == Search::sum ? "SUM" : "MAX";
}

constexpr std::string_view to_string(SizeKind s) noexcept {
    return s == SizeKind::fixed ? "fixed" : "variable";
}

// A number as decimal text.
constexpr std::string num(long long v)
{
    std::string digits;
    bool neg = v < 0;
    unsigned long long u = neg ? 0ull - static_cast<unsigned long long>(v) : static_cast<unsigned long long>(v);
    do {
        digits.push_back(static_cast<char>('0' + u % 10));
        u /= 10;
    }
    while (u);

    std::string out;
    if (neg) out.push_back('-');
    for (std::size_t i = digits.size(); i > 0; i--) {
        out.push_back(digits[i - 1]);
    }
    return out;
}

// A type the rows refer to: its name (for messages and descriptions) and its
// size (for the key rule).
struct TypeRow {
    const char* name;
    std::size_t size;
};

// A leaf packed struct of the spec, as the layout sees it. When `packed` is
// false the type has no PackedStructTraits and the traits are not set.
struct LeafIn {
    int stream;
    int group;
    int type;           // the struct itself, an index into SpecIn::types
    bool packed;
    Search search;      // PkdKeySearchType
    int key;            // PkdSearchKeyDataType, an index into SpecIn::types
    int search_key;     // PkdSearchKeyType, an index into SpecIn::types
    int indexes;        // PkdStructIndexes
    SizeKind size;      // PkdStructSizeType
};

struct StreamIn {
    const char* branch_tf;  // the branch struct factory's name
    bool is_template;       // it is a class template
    StreamRole role;
};

struct SpecIn {
    const char* name;                   // the container
    int ctr_size;                       // the profile's CtrSizeT, an index into types
    std::span<const StreamIn> streams;
    std::span<const LeafIn> leafs;      // by stream, then group, then position in the group
    std::span<const TypeRow> types;
};

constexpr std::string_view type_name(const SpecIn& in, int type) {
    return type >= 0 && static_cast<std::size_t>(type) < in.types.size() ? std::string_view(in.types[type].name) : std::string_view("?");
}

constexpr std::string where(int stream, int group) {
    return cat("stream ", num(stream), ", group ", num(group));
}

// The problems of a spec, each one message in the spec's terms. Empty when
// the spec is valid; layout() needs a valid spec.
constexpr std::vector<std::string> validate(const SpecIn& in)
{
    std::vector<std::string> out;
    auto problem = [&](const std::string& what) {
        out.push_back(cat(in.name, ": ", what));
    };

    if (in.streams.empty()) {
        problem("a container needs at least one data stream");
        return out;
    }

    for (std::size_t s = 0; s < in.streams.size(); s++)
    {
        const int stream = static_cast<int>(s);
        if (!in.streams[s].is_template) {
            problem(cat("stream ", num(stream), ": the branch struct factory ", in.streams[s].branch_tf,
                        " is not a class template"));
        }

        int groups = 0;
        for (const LeafIn& l: in.leafs) {
            if (l.stream == stream && l.group + 1 > groups) {
                groups = l.group + 1;
            }
        }
        if (groups == 0) {
            problem(cat("stream ", num(stream), " has no packed structs"));
            continue;
        }

        for (int g = 0; g < groups; g++)
        {
            // A copy, not a pointer: under UBSan's null checks GCC 16.2 cannot
            // compare the address of a static object in a constant expression.
            LeafIn first{};
            bool have_first = false;
            for (const LeafIn& l: in.leafs)
            {
                if (l.stream != stream || l.group != g) continue;

                if (!l.packed) {
                    problem(cat(where(stream, g), ": ", type_name(in, l.type),
                                " is not a packed struct (no PackedStructTraits)"));
                    continue;
                }

                if (!have_first) {
                    first = l;
                    have_first = true;
                    if (g == 0 && l.search != Search::sum) {
                        problem(cat(where(stream, g), ": the first packed struct of a stream must have SUM search type, ",
                                    type_name(in, l.type), " has ", to_string(l.search),
                                    "; prepend StreamSize (PackedSizedStruct)"));
                    }
                    continue;
                }

                if (l.search != first.search) {
                    problem(cat(where(stream, g), ": packed structs of one group must have the same search type, ",
                                type_name(in, first.type), " has ", to_string(first.search), " and ",
                                type_name(in, l.type), " has ", to_string(l.search)));
                }
                else if (l.search == Search::max && l.search_key != first.search_key) {
                    problem(cat(where(stream, g), ": MAX packed structs of one group must have the same key type, ",
                                type_name(in, first.type), " has ", type_name(in, first.search_key), " and ",
                                type_name(in, l.type), " has ", type_name(in, l.search_key)));
                }
            }
            if (!have_first) {
                bool any = false;
                for (const LeafIn& l: in.leafs) {
                    if (l.stream == stream && l.group == g) any = true;
                }
                if (!any) {
                    problem(cat(where(stream, g), " is empty; groups are numbered from 0 without gaps"));
                }
            }
        }
    }
    return out;
}

// The message of a lookup of a container parameter that is not there.
constexpr std::string param_error(std::string_view ctr, std::span<const std::string_view> names, std::string_view name)
{
    std::string list;
    std::string_view best;
    std::size_t best_d = 3;
    for (std::string_view n: names) {
        if (!list.empty()) add(list, ", ");
        add(list, n);
        std::size_t d = profiles::edit_distance(name, n);
        if (d < best_d && d < name.size()) {
            best_d = d;
            best = n;
        }
    }
    std::string out = cat("container '", ctr, "': no parameter '", name, "'");
    if (!best.empty()) add(out, cat("; did you mean '", best, "'?"));
    add(out, names.empty() ? std::string(" (it has no parameters)") : cat(" (parameters: ", list, ")"));
    return out;
}

// All problems as one text, one per line.
constexpr std::string problems_text(const std::vector<std::string>& problems)
{
    std::string out;
    for (std::size_t i = 0; i < problems.size(); i++) {
        if (i) out.push_back('\n');
        add(out, problems[i]);
    }
    return out;
}


// One group of leaf structs, that is, one branch struct.
struct GroupRow {
    int stream;
    int group;
    int branch;         // the branch struct's index in the flat list of all streams
    Search search;      // IdxSearchType<search, key, indexes>
    int key;            // an index into SpecIn::types
    int indexes;
    int first_leaf;     // its leaf structs are LeafRow first_leaf .. first_leaf + leafs - 1
    int leafs;
};

// One leaf struct. A measure is named uniformly by (stream, substream,
// column): the leaf struct `substream` of `stream`, its index `column` (0
// to columns - 1), which the branch struct `branch` holds at index
// offset + column. The same path names a measure of a data stream and of
// the structure stream.
struct LeafRow {
    int stream;
    int group;
    int position;       // in its group
    int leaf;           // the struct's index in the flat list of all streams
    int substream;      // its index in its stream
    int branch;         // its group's branch struct
    int offset;         // its first index in the branch struct
    int columns;        // its indexes
    int type;           // an index into SpecIn::types
};

// One stream: what it is, its groups and its leaf structs.
struct StreamRow {
    int stream;
    StreamRole role;
    int first_group;
    int groups;
    int first_leaf;
    int leafs;
};

struct LayoutPlain {
    int streams{};
    int data_streams{};
    std::vector<StreamRow> stream_rows;
    std::vector<GroupRow> groups;
    std::vector<LeafRow> leafs;
    SizeKind leaf_size{SizeKind::fixed};    // variable when any leaf struct is
};

// Whether the layout has a structure stream, the symbol sequence after the
// data streams. Without one there is a single data stream, and translating a
// position between streams is the identity. A template over the table, so it
// runs on LayoutPlain at run time and on the compiler's LayoutTable.
template <typename Table>
constexpr bool has_structure_stream(const Table& t) noexcept {
    return t.streams > t.data_streams;
}

// SelectMaxType: the larger of two types, the first on a tie.
constexpr int select_max(const SpecIn& in, int t1, int t2) {
    return in.types[t1].size < in.types[t2].size ? t2 : t1;
}

constexpr LayoutPlain layout(const SpecIn& in)
{
    LayoutPlain out;
    out.streams = static_cast<int>(in.streams.size());
    for (const StreamIn& st: in.streams) {
        if (st.role == StreamRole::data) out.data_streams++;
    }

    int branch = 0;
    int leaf = 0;
    for (int stream = 0; stream < out.streams; stream++)
    {
        StreamRow srow{stream, in.streams[static_cast<std::size_t>(stream)].role,
                       static_cast<int>(out.groups.size()), 0, static_cast<int>(out.leafs.size()), 0};
        int substream = 0;
        for (int g = 0; ; g++)
        {
            // Copies of the group's rows (see validate() for why not pointers).
            std::vector<LeafIn> group;
            for (const LeafIn& l: in.leafs) {
                if (l.stream == stream && l.group == g) group.push_back(l);
            }
            if (group.empty()) break;

            const Search search = group[0].search;

            // The keys of the structs as BuildKeyMetadataList computes them,
            // then their SUP from the right (GetSUPSearchKeyType).
            std::vector<int> keys;
            int indexes = 0;
            for (const LeafIn& l: group) {
                keys.push_back(l.search == Search::sum ? select_max(in, in.ctr_size, l.key) : l.key);
                indexes += l.indexes;
            }
            int sup = keys.back();
            for (std::size_t i = keys.size() - 1; i > 0; i--) {
                sup = select_max(in, keys[i - 1], sup);
            }
            const int key = search == Search::sum ? select_max(in, in.ctr_size, sup) : group[0].key;

            out.groups.push_back(GroupRow{stream, g, branch, search, key, indexes,
                                          static_cast<int>(out.leafs.size()), static_cast<int>(group.size())});

            int offset = 0;
            for (std::size_t p = 0; p < group.size(); p++) {
                out.leafs.push_back(LeafRow{stream, g, static_cast<int>(p), leaf, substream, branch, offset,
                                            group[p].indexes, group[p].type});
                if (group[p].size == SizeKind::variable) {
                    out.leaf_size = SizeKind::variable;
                }
                offset += group[p].indexes;
                leaf++;
                substream++;
            }
            branch++;
        }
        srow.groups = static_cast<int>(out.groups.size()) - srow.first_group;
        srow.leafs = static_cast<int>(out.leafs.size()) - srow.first_leaf;
        out.stream_rows.push_back(srow);
    }
    return out;
}

// The leaf struct at `substream` of `stream`, or -1.
constexpr int find_leaf(const LayoutPlain& l, int stream, int substream) noexcept
{
    for (std::size_t i = 0; i < l.leafs.size(); i++) {
        if (l.leafs[i].stream == stream && l.leafs[i].substream == substream) return static_cast<int>(i);
    }
    return -1;
}

// Paths. Nodes, sparse objects and shuttles name a substream by a path, as
// the type IntList<...>: IntList<> is every substream of the node,
// IntList<stream> the substreams of one stream, IntList<stream, substream>
// one substream. In a leaf the substream is a leaf struct (LeafRow::substream);
// in a branch it is a branch struct, numbered in its stream (GroupRow::group).
// The lookups below translate paths to the flat indexes of the node's
// packed structs and back. They read only the table, which is the same for a
// single data stream (BTSS) and for the free layout (BTFL).
struct PathIn {
    int length;         // 0, 1 or 2
    int stream;
    int substream;
};

// Flat indexes [start, end).
struct IndexRange {
    int start;
    int end;
};

template <typename L>
constexpr int stream_leafs(const L& l, int stream) noexcept {
    return l.stream_rows[static_cast<std::size_t>(stream)].leafs;
}

template <typename L>
constexpr int stream_first_leaf(const L& l, int stream) noexcept {
    return l.stream_rows[static_cast<std::size_t>(stream)].first_leaf;
}

// A stream's branch structs are its groups.
template <typename L>
constexpr int stream_branches(const L& l, int stream) noexcept {
    return l.stream_rows[static_cast<std::size_t>(stream)].groups;
}

template <typename L>
constexpr int stream_first_branch(const L& l, int stream) noexcept {
    return l.groups[static_cast<std::size_t>(l.stream_rows[static_cast<std::size_t>(stream)].first_group)].branch;
}

constexpr std::string path_text(PathIn p)
{
    std::string out = "IntList<";
    if (p.length > 0) add(out, num(p.stream));
    if (p.length > 1) add(out, cat(", ", num(p.substream)));
    out.push_back('>');
    return out;
}

// What is wrong with a path into the leaf structs (leaf = true) or the
// branch structs; empty when it names something.
template <typename L>
constexpr std::string path_error(const L& l, PathIn p, bool leaf)
{
    const char* what = leaf ? "leaf" : "branch";
    if (p.length < 0 || p.length > 2) {
        return cat(what, " path of ", num(p.length), " elements: a path is IntList<>, IntList<stream> or ",
                   "IntList<stream, substream>");
    }
    const int streams = static_cast<int>(l.stream_rows.size());
    if (p.length >= 1 && (p.stream < 0 || p.stream >= streams)) {
        return cat(what, " path ", path_text(p), ": no stream ", num(p.stream), ", the layout has ",
                   num(streams), " streams");
    }
    if (p.length == 2) {
        const int n = leaf ? stream_leafs(l, p.stream) : stream_branches(l, p.stream);
        if (p.substream < 0 || p.substream >= n) {
            return cat(what, " path ", path_text(p), ": stream ", num(p.stream), " has ", num(n), " ",
                       what, " structs, no substream ", num(p.substream));
        }
    }
    return {};
}

// The flat indexes a path covers. The path must be valid.
template <typename L>
constexpr IndexRange path_range(const L& l, PathIn p, bool leaf) noexcept
{
    if (p.length == 0) {
        return IndexRange{0, static_cast<int>(leaf ? l.leafs.size() : l.groups.size())};
    }
    const int first = leaf ? stream_first_leaf(l, p.stream) : stream_first_branch(l, p.stream);
    if (p.length == 1) {
        return IndexRange{first, first + (leaf ? stream_leafs(l, p.stream) : stream_branches(l, p.stream))};
    }
    return IndexRange{first + p.substream, first + p.substream + 1};
}

// The leaf struct of a path of one or two elements (the first one of a
// stream for IntList<stream>). The path must be valid.
template <typename L>
constexpr LeafRow leaf_of(const L& l, PathIn p) noexcept {
    return l.leafs[static_cast<std::size_t>(path_range(l, p, true).start)];
}

// The path of a flat leaf struct index, and of a flat branch struct index.
template <typename L>
constexpr PathIn leaf_path(const L& l, int leaf) noexcept {
    const LeafRow r = l.leafs[static_cast<std::size_t>(leaf)];
    return PathIn{2, r.stream, r.substream};
}

template <typename L>
constexpr PathIn branch_path(const L& l, int branch) noexcept {
    const GroupRow g = l.groups[static_cast<std::size_t>(branch)];
    return PathIn{2, g.stream, g.group};
}

// The branch struct that holds the indexes of the leaf struct at a path.
template <typename L>
constexpr PathIn branch_path_of_leaf(const L& l, PathIn leaf) noexcept {
    return branch_path(l, leaf_of(l, leaf).branch);
}

// The layout as text: a line per group with its leaf structs, its index
// type and its branch struct (by index; describe adds the type names).
constexpr std::string layout_text(const SpecIn& in, const LayoutPlain& l, std::span<const char* const> branch_names = {})
{
    std::string out;
    for (const StreamRow& r: l.stream_rows) {
        add(out, cat("  stream ", num(r.stream), ": ", to_string(r.role), ", ", num(r.groups), " groups, ",
                     num(r.leafs), " leaf structs\n"));
    }
    for (const GroupRow& g: l.groups)
    {
        add(out, cat("  stream ", num(g.stream), " group ", num(g.group), ": leaf {"));
        for (int i = 0; i < g.leafs; i++) {
            const LeafRow& r = l.leafs[g.first_leaf + i];
            add(out, cat(i ? ", " : " ", type_name(in, r.type), " @", num(r.offset)));
        }
        add(out, cat(" } -> branch ", num(g.branch), " ", to_string(g.search), " ", type_name(in, g.key), " x", num(g.indexes)));
        if (static_cast<std::size_t>(g.branch) < branch_names.size()) {
            add(out, cat(": ", branch_names[g.branch]));
        }
        out.push_back('\n');
    }
    return out;
}

}
