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

// The first two stages of the B-tree container factory, validate() and
// layout() (memoria/prototypes/bt/factory/layout_plain.hpp), run at run time
// on the rows the compiler extracted from the container specs, and on those
// rows changed into the specs the compile-fail tests (tests/factory) give
// the compiler, with the same messages. A layout that goes wrong can be
// stepped through here.

#include <memoria/containers/map/map_factory.hpp>
#include <memoria/containers/multimap/multimap_factory.hpp>
#include <memoria/prototypes/bt/factory/paths.hpp>

#include <memoria/core/strings/string.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::bt::factory;

namespace {

using MapLayout = LayoutOf<ProfileCtrSizeT<CowProfile>, Map<BigInt, Varchar>>;
using MultimapLayout = LayoutOf<ProfileCtrSizeT<CowProfile>, Multimap<BigInt, UTinyInt>>;

// A copy of the rows the compiler extracted, which the test can change.
struct SpecCopy {
    std::vector<StreamIn> streams;
    std::vector<LeafIn> leafs;
    std::vector<TypeRow> types;
    SpecIn in;

    explicit SpecCopy(const SpecIn& from):
        streams(from.streams.begin(), from.streams.end()),
        leafs(from.leafs.begin(), from.leafs.end()),
        types(from.types.begin(), from.types.end()),
        in(from)
    {
        update();
    }

    SpecIn& update() {
        in.streams = streams;
        in.leafs = leafs;
        in.types = types;
        return in;
    }

    int type(std::string_view name) const {
        for (std::size_t i = 0; i < types.size(); i++) {
            if (std::string_view(types[i].name) == name) return static_cast<int>(i);
        }
        return -1;
    }
};

}

TEST_CASE("factory: the rows of the Map spec", "[factory]")
{
    const SpecIn& in = MapLayout::in;

    CHECK(std::string_view(in.name) == "memoria::Map<memoria::BigInt, memoria::Varchar>");
    REQUIRE(in.streams.size() == 1);
    CHECK(std::string_view(in.streams[0].branch_tf) == "memoria::map::MapBranchStructTF");
    CHECK(in.streams[0].is_template);

    REQUIRE(in.leafs.size() == 3);
    CHECK(type_name(in, in.ctr_size) == "long unsigned int");

    CHECK(in.leafs[0].packed);
    CHECK(in.leafs[0].search == Search::sum);
    CHECK(in.leafs[0].indexes == 1);
    CHECK(type_name(in, in.leafs[0].key) == "long int");

    CHECK(in.leafs[1].group == 1);
    CHECK(in.leafs[1].search == Search::max);
    CHECK(in.leafs[1].indexes == 1);
    CHECK(type_name(in, in.leafs[1].key) == "memoria::BigInt");

    CHECK(in.leafs[2].group == 2);
    CHECK(in.leafs[2].search == Search::max);
    CHECK(in.leafs[2].indexes == 0);
    CHECK(in.leafs[2].size == SizeKind::variable);
    CHECK(type_name(in, in.leafs[2].key) == "memoria::Varchar");

    CHECK(validate(in).empty());
}

TEST_CASE("factory: layout() at run time is the table the compiler computed", "[factory]")
{
    auto check = [](const SpecIn& in, const LayoutTable& table) {
        LayoutPlain l = layout(in);
        CHECK(l.streams == table.streams);
        CHECK(l.leaf_size == table.leaf_size);
        REQUIRE(l.groups.size() == table.groups.size());
        for (std::size_t i = 0; i < l.groups.size(); i++) {
            CHECK(l.groups[i].stream == table.groups[i].stream);
            CHECK(l.groups[i].group == table.groups[i].group);
            CHECK(l.groups[i].branch == table.groups[i].branch);
            CHECK(l.groups[i].search == table.groups[i].search);
            CHECK(l.groups[i].key == table.groups[i].key);
            CHECK(l.groups[i].indexes == table.groups[i].indexes);
            CHECK(l.groups[i].first_leaf == table.groups[i].first_leaf);
            CHECK(l.groups[i].leafs == table.groups[i].leafs);
        }
        REQUIRE(l.leafs.size() == table.leafs.size());
        for (std::size_t i = 0; i < l.leafs.size(); i++) {
            CHECK(l.leafs[i].leaf == table.leafs[i].leaf);
            CHECK(l.leafs[i].substream == table.leafs[i].substream);
            CHECK(l.leafs[i].branch == table.leafs[i].branch);
            CHECK(l.leafs[i].offset == table.leafs[i].offset);
        }
    };

    check(MapLayout::in, MapLayout::table);
    check(MultimapLayout::in, MultimapLayout::table);
}

TEST_CASE("factory: the layout of Map<BigInt, Varchar>", "[factory]")
{
    const SpecIn& in = MapLayout::in;
    LayoutPlain l = layout(in);

    REQUIRE(l.groups.size() == 3);
    // StreamSize: SUM over the larger of its key (int64_t) and CtrSizeT (uint64_t), the first on a tie.
    CHECK(l.groups[0].search == Search::sum);
    CHECK(type_name(in, l.groups[0].key) == "long unsigned int");
    CHECK(l.groups[0].indexes == 1);
    // The key: MAX over BigInt, one index.
    CHECK(l.groups[1].search == Search::max);
    CHECK(type_name(in, l.groups[1].key) == "memoria::BigInt");
    CHECK(l.groups[1].indexes == 1);
    // The value: not indexed.
    CHECK(type_name(in, l.groups[2].key) == "memoria::Varchar");
    CHECK(l.groups[2].indexes == 0);
    CHECK(l.leaf_size == SizeKind::variable);

    CHECK(layout_text(in, l, MapLayout::table.branch_names) ==
        "  stream 0: data, 3 groups, 3 leaf structs\n"
        "  stream 0 group 0: leaf { memoria::PackedSizedStruct<long int, 1, memoria::PkdSearchType::SUM> @0 } -> branch 0 SUM long unsigned int x1: "
            "memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<long unsigned int, true, 1, memoria::DTOrdering::SUM> >\n"
        "  stream 0 group 1: leaf { memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::BigInt, true, 1, memoria::DTOrdering::MAX> > @0 } -> branch 1 MAX memoria::BigInt x1: "
            "memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::BigInt, true, 1, memoria::DTOrdering::MAX> >\n"
        "  stream 0 group 2: leaf { memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::Varchar, false, 1, memoria::DTOrdering::UNORDERED> > @0 } -> branch 2 MAX memoria::Varchar x0: "
            "memoria::PackedEmptyStruct<memoria::Varchar, memoria::PkdSearchType::MAX>\n");
}

TEST_CASE("factory: one layout for the free layout and its single-stream case", "[factory]")
{
    // Map: one data stream, no structure stream.
    LayoutPlain m = layout(MapLayout::in);
    REQUIRE(m.stream_rows.size() == 1);
    CHECK(m.data_streams == 1);
    CHECK(m.stream_rows[0].role == StreamRole::data);
    CHECK(!has_structure_stream(m));
    CHECK(!has_structure_stream(MapLayout::table));

    // Multimap: two data streams and the structure stream the layout added,
    // StreamSize and the symbol sequence over the two data streams.
    const SpecIn& in = MultimapLayout::in;
    LayoutPlain l = layout(in);
    REQUIRE(l.stream_rows.size() == 3);
    CHECK(l.data_streams == 2);
    CHECK(l.stream_rows[0].role == StreamRole::data);
    CHECK(l.stream_rows[1].role == StreamRole::data);
    CHECK(l.stream_rows[2].role == StreamRole::structure);
    CHECK(has_structure_stream(l));
    CHECK(has_structure_stream(MultimapLayout::table));
    CHECK(std::string_view(in.streams[2].branch_tf) == "memoria::multimap::MMapBranchStructTF");
    REQUIRE(l.stream_rows[2].leafs == 2);
    const LeafRow& symbols = l.leafs[static_cast<std::size_t>(l.stream_rows[2].first_leaf + 1)];
    CHECK(type_name(in, symbols.type) == "memoria::PkdSSRLESeq<memoria::PkdSSRLSeqTypes<2, 256, true> >");

    // Paths are (stream, substream, column) in data and structure streams alike.
    CHECK(find_leaf(l, 1, 1) == 3);
    CHECK(l.leafs[3].columns == 0);     // the values are not indexed
    CHECK(find_leaf(l, 0, 1) == 1);
    CHECK(l.leafs[1].columns == 1);     // the keys are
    CHECK(find_leaf(l, 2, 1) == 5);
    CHECK(l.leafs[5].columns == 2);
    CHECK(l.leafs[5].offset == 0);
}

TEST_CASE("factory: groups of several leaf structs", "[factory]")
{
    // The Map rows with the key and the value in one SUM group: the group's
    // key is the largest of its keys and the size type, its indexes the sum.
    SpecCopy c(MapLayout::in);
    c.leafs[1].search = Search::sum;
    c.leafs[2].search = Search::sum;
    c.leafs[2].group = 1;
    c.leafs[2].indexes = 2;
    c.types.push_back(TypeRow{"wide", 16});
    c.leafs[2].key = static_cast<int>(c.types.size() - 1);
    SpecIn& in = c.update();

    REQUIRE(validate(in).empty());
    LayoutPlain l = layout(in);
    REQUIRE(l.groups.size() == 2);
    CHECK(l.groups[1].leafs == 2);
    CHECK(l.groups[1].indexes == 3);
    CHECK(type_name(in, l.groups[1].key) == "wide");
    REQUIRE(l.leafs.size() == 3);
    CHECK(l.leafs[1].offset == 0);
    CHECK(l.leafs[2].offset == 1);
    CHECK(l.leafs[2].branch == 1);
    CHECK(l.leafs[2].substream == 2);
}

TEST_CASE("factory: the messages of validate()", "[factory]")
{
    const std::string head = "memoria::Map<memoria::BigInt, memoria::Varchar>: ";

    {
        SpecCopy c(MapLayout::in);
        c.leafs.erase(c.leafs.begin());
        for (auto& l: c.leafs) l.group--;
        auto p = validate(c.update());
        REQUIRE(p.size() == 1);
        CHECK(p[0] == head + "stream 0, group 0: the first packed struct of a stream must have SUM search type, "
            "memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::BigInt, true, 1, memoria::DTOrdering::MAX> > "
            "has MAX; prepend StreamSize (PackedSizedStruct)");
    }
    {
        SpecCopy c(MapLayout::in);
        c.leafs[1].group = 0;
        c.leafs[2].group = 1;
        auto p = validate(c.update());
        REQUIRE(p.size() == 1);
        CHECK(p[0] == head + "stream 0, group 0: packed structs of one group must have the same search type, "
            "memoria::PackedSizedStruct<long int, 1, memoria::PkdSearchType::SUM> has SUM and "
            "memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::BigInt, true, 1, memoria::DTOrdering::MAX> > has MAX");
    }
    {
        SpecCopy c(MapLayout::in);
        c.leafs[1].packed = false;
        c.leafs[2].group = 3;
        c.streams.push_back(StreamIn{"memoria::bt::Nothing", false});
        auto p = validate(c.update());
        REQUIRE(p.size() == 4);
        CHECK(p[0] == head + "stream 0, group 1: "
            "memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::BigInt, true, 1, memoria::DTOrdering::MAX> > "
            "is not a packed struct (no PackedStructTraits)");
        CHECK(p[1] == head + "stream 0, group 2 is empty; groups are numbered from 0 without gaps");
        CHECK(p[2] == head + "stream 1: the branch struct factory memoria::bt::Nothing is not a class template");
        CHECK(p[3] == head + "stream 1 has no packed structs");
    }
    {
        SpecCopy c(MapLayout::in);
        c.streams.clear();
        c.leafs.clear();
        auto p = validate(c.update());
        REQUIRE(p.size() == 1);
        CHECK(p[0] == head + "a container needs at least one data stream");
    }
}

TEST_CASE("factory: container parameters", "[factory]")
{
    std::vector<std::string_view> names{"key", "value"};
    CHECK(param_error("memoria::Map<memoria::BigInt, memoria::Varchar>", names, "kye") ==
          "container 'memoria::Map<memoria::BigInt, memoria::Varchar>': no parameter 'kye'; did you mean 'key'? (parameters: key, value)");
    CHECK(param_error("memoria::AllocationMap", {}, "key") ==
          "container 'memoria::AllocationMap': no parameter 'key' (it has no parameters)");

    static_assert(std::is_same_v<ctr_param<Map<BigInt, Varchar>, "key">, BigInt>);
    static_assert(std::is_same_v<ctr_param<Map<BigInt, Varchar>, "value">, Varchar>);
}

TEST_CASE("factory: substream paths, at run time and in the compiler's table", "[factory]")
{
    // The same lookups on the rows layout() computes now and on the static
    // table the compiler computed, for one data stream and for the free layout.
    auto check = [](const auto& l) {
        CHECK(path_error(l, PathIn{0, 0, 0}, true).empty());
        CHECK(path_error(l, PathIn{2, 2, 1}, true).empty());
        CHECK(path_error(l, PathIn{2, 2, 1}, false).empty());

        CHECK(path_range(l, PathIn{0, 0, 0}, true).start == 0);
        CHECK(path_range(l, PathIn{0, 0, 0}, true).end == 6);
        CHECK(path_range(l, PathIn{1, 1, 0}, true).start == 2);
        CHECK(path_range(l, PathIn{1, 1, 0}, true).end == 4);
        CHECK(path_range(l, PathIn{2, 1, 1}, true).start == 3);
        CHECK(path_range(l, PathIn{2, 1, 1}, true).end == 4);
        CHECK(path_range(l, PathIn{1, 2, 0}, false).start == 4);
        CHECK(path_range(l, PathIn{1, 2, 0}, false).end == 6);

        CHECK(stream_first_leaf(l, 2) == 4);
        CHECK(stream_leafs(l, 2) == 2);
        CHECK(stream_first_branch(l, 1) == 2);
        CHECK(stream_branches(l, 1) == 2);

        // The symbol sequence of the structure stream: leaf 5, indexed by branch 5 from column 0.
        LeafRow symbols = leaf_of(l, PathIn{2, 2, 1});
        CHECK(symbols.leaf == 5);
        CHECK(symbols.branch == 5);
        CHECK(symbols.offset == 0);

        PathIn p = leaf_path(l, 3);
        CHECK(p.length == 2);
        CHECK(p.stream == 1);
        CHECK(p.substream == 1);
        PathIn b = branch_path_of_leaf(l, PathIn{2, 1, 1});
        CHECK(b.stream == 1);
        CHECK(b.substream == 1);
        CHECK(path_text(b) == "IntList<1, 1>");
    };
    check(layout(MultimapLayout::in));
    check(MultimapLayout::table);

    LayoutPlain m = layout(MapLayout::in);
    CHECK(path_range(m, PathIn{1, 0, 0}, true).end == 3);
    CHECK(path_range(MapLayout::table, PathIn{1, 0, 0}, true).end == 3);
    CHECK(leaf_of(m, PathIn{1, 0, 0}).leaf == 0);

    // The types nodes and shuttles read are the same lookups.
    using MP = Paths<MultimapLayout>;
    STATIC_CHECK(std::is_same_v<MP::LeafStreamStarts, IntList<0, 2, 4>>);
    STATIC_CHECK(std::is_same_v<MP::BranchStreamStarts, IntList<0, 2, 4>>);
    STATIC_CHECK(std::is_same_v<MP::BranchStreamRanges, TypeList<IntList<0, 1>, IntList<2, 3>, IntList<4, 5>>>);
    STATIC_CHECK(std::is_same_v<MP::LeafPath<3>, IntList<1, 1>>);
    STATIC_CHECK(std::is_same_v<MP::BranchPathOfLeaf<IntList<2, 1>>, IntList<2, 1>>);
    STATIC_CHECK(MP::leaf_index<IntList<2>> == 4);
    STATIC_CHECK(MP::branch_range<IntList<>>.end == 6);
    STATIC_CHECK(std::is_same_v<AddToIndexes<4, IntList<0, 1>>, IntList<4, 5>>);
}

TEST_CASE("factory: substream paths in groups of several leaf structs", "[factory]")
{
    // The Map rows with the key and the value in one group: leaf substream
    // 2 is column 1 of branch struct 1.
    SpecCopy c(MapLayout::in);
    c.leafs[1].search = Search::sum;
    c.leafs[2].search = Search::sum;
    c.leafs[2].group = 1;
    c.leafs[2].indexes = 2;
    LayoutPlain l = layout(c.update());

    CHECK(path_error(l, PathIn{2, 0, 2}, true).empty());
    CHECK(path_error(l, PathIn{2, 0, 2}, false) ==
          "branch path IntList<0, 2>: stream 0 has 2 branch structs, no substream 2");
    LeafRow r = leaf_of(l, PathIn{2, 0, 2});
    CHECK(r.branch == 1);
    CHECK(r.offset == 1);
    PathIn b = branch_path_of_leaf(l, PathIn{2, 0, 2});
    CHECK(b.stream == 0);
    CHECK(b.substream == 1);
    CHECK(path_range(l, PathIn{1, 0, 0}, false).end == 2);
}

TEST_CASE("factory: the messages of path_error()", "[factory]")
{
    const LayoutTable& t = MapLayout::table;
    CHECK(path_error(t, PathIn{2, 0, 5}, true) == "leaf path IntList<0, 5>: stream 0 has 3 leaf structs, no substream 5");
    CHECK(path_error(t, PathIn{1, 3, 0}, true) == "leaf path IntList<3>: no stream 3, the layout has 1 streams");
    CHECK(path_error(t, PathIn{3, 0, 0}, false) ==
          "branch path of 3 elements: a path is IntList<>, IntList<stream> or IntList<stream, substream>");
}
