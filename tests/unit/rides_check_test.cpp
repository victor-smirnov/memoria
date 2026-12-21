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

// The ride checker (bt/rides/check.hpp) run at run time on the tables the
// compiler built for real containers, and on changed copies of them, with
// the messages the compile-fail tests (tests/rides) expect at compile time.

#include <memoria/containers/allocation_map/allocation_map_factory.hpp>
#include <memoria/containers/map/map_factory.hpp>
#include <memoria/containers/multimap/multimap_factory.hpp>
#include <memoria/containers/sequence/sequence_factory.hpp>
#include <memoria/profiles/impl/cow_lite_profile.hpp>

#include <memoria/prototypes/bt/rides/caps.hpp>
#include <memoria/prototypes/bt/rides/standard.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::bt::rides;

namespace {

namespace rs = memoria::bt::rides::standard;

template <typename Name>
using LayoutT = bt::factory::LayoutOf<ProfileCtrSizeT<CowLiteProfile>, Name>;

using MapL = LayoutT<Map<BigInt, BigInt>>;
using SeqL = LayoutT<Sequence<4>>;
using MultimapL = LayoutT<Multimap<UBigInt, UBigInt>>;
using AlcL = LayoutT<AllocationMap>;

// ---------------------------------------------------------------------------
// The checker on plain data

// The compiler's table as plain vectors, which a test can change.
struct LayoutCopy {
    bt::factory::LayoutPlain l;
    std::vector<StructCaps> leafs;
    std::vector<StructCaps> branches;

    template <typename Layout>
    static LayoutCopy of()
    {
        LayoutCopy c;
        const auto& t = Layout::table;
        c.l.streams = t.streams;
        c.l.data_streams = t.data_streams;
        c.l.stream_rows.assign(t.stream_rows.begin(), t.stream_rows.end());
        c.l.groups.assign(t.groups.begin(), t.groups.end());
        c.l.leafs.assign(t.leafs.begin(), t.leafs.end());
        const auto& caps = LayoutCaps<Layout>::value;
        c.leafs.assign(caps.leafs.begin(), caps.leafs.end());
        c.branches.assign(caps.branches.begin(), caps.branches.end());
        return c;
    }

    std::vector<std::string> check(const Ride& r) const {
        struct Caps { const std::vector<StructCaps>& leafs; const std::vector<StructCaps>& branches; } caps{leafs, branches};
        return memoria::bt::rides::check(l, caps, r);
    }
};

// The rides of standard.hpp fit the containers they are for: at compile
// time on the compiler's tables, and at run time on the copies.
static_assert(check(MapL::table, LayoutCaps<MapL>::value, rs::find_ge).empty());
static_assert(check(MapL::table, LayoutCaps<MapL>::value, rs::skip_bw).empty());
static_assert(check(SeqL::table, LayoutCaps<SeqL>::value, rs::select_bw<3, SeqOpType::EQ_NLT>).empty());
static_assert(check(SeqL::table, LayoutCaps<SeqL>::value, rs::rank_uptree<1, SeqOpType::GE>).empty());
static_assert(check(AlcL::table, LayoutCaps<AlcL>::value, rs::select0<8>).empty());
static_assert(check(MultimapL::table, LayoutCaps<MultimapL>::value, rs::next_key_with_values).empty());
static_assert(check(MultimapL::table, LayoutCaps<MultimapL>::value, rs::seek_key).empty());

std::string one(const std::vector<std::string>& v) {
    return v.size() == 1 ? v[0] : "(" + std::to_string(v.size()) + " messages) " + problems_text(v);
}

TEST_CASE("rides: the checker accepts the standard rides", "[rides]")
{
    auto map = LayoutCopy::of<MapL>();
    auto seq = LayoutCopy::of<SeqL>();
    auto alc = LayoutCopy::of<AlcL>();
    auto mm = LayoutCopy::of<MultimapL>();

    for (const Ride* r: {&rs::find_ge, &rs::find_gt, &rs::find_sum_ge, &rs::seek, &rs::skip_fw, &rs::skip_bw, &rs::end}) {
        INFO(r->name);
        CHECK(map.check(*r).empty());
    }
    for (const Ride* r: {&rs::find_sum_ge, &rs::seek, &rs::skip_fw, &rs::skip_bw, &rs::end}) {
        INFO(r->name);
        CHECK(seq.check(*r).empty());
        CHECK(alc.check(*r).empty());
    }
    // A Sequence has no keys.
    CHECK(seq.check(rs::find_ge).size() == 1);
    CHECK(seq.check(rs::select<0, SeqOpType::LE>).empty());
    CHECK(seq.check(rs::select_fw<2, SeqOpType::NEQ>).empty());
    CHECK(seq.check(rs::seek_rank<3, SeqOpType::GT>).empty());
    CHECK(seq.check(rs::skip_fw_count<1, SeqOpType::EQ>).empty());
    CHECK(seq.check(ride_of(rs::select_eq_nlt<2>)).empty());
    CHECK(alc.check(rs::select0<0>).empty());
    CHECK(alc.check(rs::seek_free_units<5>).empty());
    CHECK(mm.check(rs::next_key_with_values).empty());
    CHECK(mm.check(rs::seek_key).empty());
    CHECK(mm.check(rs::find_ge).empty());
}

TEST_CASE("rides: the checker's messages", "[rides]")
{
    auto map = LayoutCopy::of<MapL>();
    auto seq = LayoutCopy::of<SeqL>();
    auto alc = LayoutCopy::of<AlcL>();
    auto mm = LayoutCopy::of<MultimapL>();

    const std::string map_key = "memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::BigInt, true, 1, memoria::DTOrdering::MAX> >";

    // An unknown path.
    CHECK(one(map.check(ride({.name = "r", .guide = ge(max(path(3, 1)))}))) ==
          "ride 'r': guide: max(stream 3, substream 1, column 0): unknown path: no stream 3, the layout has 1 streams");
    CHECK(one(map.check(ride({.name = "r", .guide = ge(max(path(0, 4)))}))) ==
          "ride 'r': guide: max(stream 0, substream 4, column 0): unknown path: stream 0 has 3 leaf structs, no substream 4");
    CHECK(one(seq.check(ride({.name = "r", .guide = reaches(count(path(0, 1), symbol(4)))}))) ==
          "ride 'r': guide: count(stream 0, substream 1, symbol 4): unknown path: the leaf struct "
          "memoria::PkdSSRLESeq<memoria::PkdSSRLSeqTypes<4, 256, true> > has 4 symbols, no symbol 4");
    CHECK(one(map.check(ride({.name = "r", .guide = reaches(count(structure, symbol(0)))}))) ==
          "ride 'r': guide: count(structure, symbol 0): the layout has no structure stream (it has 1 data stream)");

    // A measure branches do not index.
    CHECK(one(map.check(ride({.name = "r", .also = {sum(path(0, 2))}}))) ==
          "ride 'r': side accumulator 0: sum(stream 0, substream 2, column 0): branches do not index it: the leaf struct "
          "memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::BigInt, false, 1, memoria::DTOrdering::UNORDERED> > "
          "has no indexes, and its branch struct is memoria::PackedEmptyStruct<memoria::BigInt, memoria::PkdSearchType::MAX>");

    // A measure of the wrong aggregate for its column.
    CHECK(one(map.check(ride({.name = "r", .guide = ge(sum(path(0, 1)))}))) ==
          "ride 'r': guide: sum(stream 0, substream 1, column 0): the column is indexed by MAX in branches (" + map_key +
          "), the measure is SUM");
    CHECK(one(map.check(ride({.name = "r", .guide = reaches(count(path(0, 0), symbol(0)))}))) ==
          "ride 'r': guide: count(stream 0, substream 0, symbol 0): the leaf struct memoria::PackedSizedStruct<long int, 1, "
          "memoria::PkdSearchType::SUM> is a size struct, not a symbol struct; COUNT needs one");

    // A predicate with no lowering for the aggregate.
    CHECK(one(seq.check(ride({.name = "r", .guide = ge(count(path(0, 1), symbol(1)))}))) ==
          "ride 'r': guide count(stream 0, substream 1, symbol 1) >= target: ge has no lowering for COUNT; a COUNT guide "
          "reaches a rank (reaches)");
    CHECK(one(map.check(ride({.name = "r", .guide = reaches(size(stream(0)))}))) ==
          "ride 'r': guide size(stream 0) reaches rank: reaches has no lowering for SUM; a SUM guide is ge or gt");
    CHECK(one(seq.check(ride({.name = "r", .guide = ge(sum(path(0, 1, 2)))}))) ==
          "ride 'r': guide: sum(stream 0, substream 1, column 2): the leaf struct memoria::PkdSSRLESeq<memoria::PkdSSRLSeqTypes<4, "
          "256, true> > (symbol sequence) has no search_fw for SUM; the guide searches with it (and it is not the size, which "
          "needs no search)");
    CHECK(one(map.check(ride({.name = "r", .guide = custom("p", max(path(0, 1)))}))) ==
          "ride 'r': guide p(max(stream 0, substream 1, column 0), target): a custom predicate reads additive prefixes; "
          "max(stream 0, substream 1, column 0) is MAX");

    // A start mode the guide cannot do.
    CHECK(one(map.check(ride({.name = "r", .start = from_position(forward), .guide = ge(max(path(0, 1)))}))) ==
          "ride 'r': guide max(stream 0, substream 1, column 0) >= target from a position forward: MAX structs have no "
          "start-relative search (" + map_key + " answers find_fw_ge/gt from its first child only); a MAX guide starts from the root");
    CHECK(one(alc.check(ride({.name = "r", .start = from_position(backward), .guide = reaches(free_units(path(0, 1), 2))}))) ==
          "ride 'r': guide: count(stream 0, substream 1, symbol 2): the leaf struct memoria::PkdAllocationMap<memoria::PkdAllocationMapTypes> "
          "(allocation map) has no search_bw for COUNT; the guide selects with it");
    CHECK(one(map.check(ride({.name = "r", .start = from_position(forward), .guide = rightmost()}))) ==
          "ride 'r': guide rightmost: a leftmost or rightmost descent starts from the root, not from a position forward");
    CHECK(one(seq.check(ride({.name = "r", .start = uptree_prefix, .guide = gt(size(stream(0))), .also = {size(stream(0))}}))) ==
          "ride 'r': guide size(stream 0) > target: an uptree prefix searches nothing; its guide must be leftmost");
    CHECK(one(seq.check(ride({.name = "r", .start = uptree_prefix}))) ==
          "ride 'r': an uptree prefix with no side accumulators computes nothing");

    // Side accumulators the ride cannot add.
    CHECK(one(map.check(ride({.name = "r", .guide = ge(max(path(0, 1))), .also = {max(path(0, 1))}}))) ==
          "ride 'r': side accumulator max(stream 0, substream 1, column 0): a side accumulator adds prefixes; MAX is not additive");
    CHECK(one(seq.check(ride({.name = "r", .guide = gt(size(stream(0))), .also = {count(path(0, 1), symbols(SeqOpType::EQ_NLT, 1))}}))) ==
          "ride 'r': side accumulator count(stream 0, substream 1, symbol 1 EQ_NLT): EQ_NLT is not a symbol class");
    // Stream translation: a side accumulator of another stream is fine, a
    // guide over two streams is not.
    CHECK(mm.check(ride({.name = "r", .start = from_position(forward), .guide = reaches(count(structure, symbol(0))),
                         .also = {size(stream(1))}})).empty());
    CHECK(one(mm.check(ride({.name = "r", .guide = custom("p", count(structure, symbol(0)), size(stream(1)))}))) ==
          "ride 'r': guide p(count(structure, symbol 0), size(stream 1), target): its measures are in streams 2 and 1; "
          "a leaf position is in one stream");
    {
        // The structure stream's symbols without the operations a
        // translation needs.
        auto m2 = mm;
        const size_t syms = static_cast<size_t>(m2.l.stream_rows[2].first_leaf + 1);
        m2.leafs[syms].count &= ~q_search_fw;
        auto v = m2.check(ride({.name = "r", .guide = gt(size(stream(0))), .also = {size(stream(1))}}));
        REQUIRE(v.size() == 1);
        CHECK(v[0].starts_with("ride 'r': side accumulator size(stream 1) is in stream 1, the ride's positions are in stream 0: "
                               "the leaf struct memoria::PkdSSRLESeq<"));
        CHECK(v[0].ends_with(" of the structure stream has no search_fw for COUNT; translating selects with it"));
        // From the structure stream to a data stream needs rank alone.
        const Ride from_structure = ride({.name = "r", .start = from_position(forward), .guide = gt(size(structure)),
                                          .also = {size(stream(1))}});
        CHECK(m2.check(from_structure).empty());
        m2.leafs[syms].count &= ~q_prefix;
        auto w = m2.check(from_structure);
        REQUIRE(w.size() == 1);
        CHECK(w[0].ends_with(" of the structure stream has no prefix for COUNT; translating ranks with it"));
    }

    // A missing operation of a struct, named with the measure and the struct.
    {
        auto s2 = seq;
        s2.leafs[1].count &= ~q_search_bw;
        CHECK(one(s2.check(rs::select_bw<1, SeqOpType::EQ>)) ==
              "ride 'select_bw': guide: count(stream 0, substream 1, symbol 1): the leaf struct memoria::PkdSSRLESeq<"
              "memoria::PkdSSRLSeqTypes<4, 256, true> > (symbol sequence) has no search_bw for COUNT; the guide selects with it");
        s2.branches[1].count &= ~q_nlt;
        auto v = s2.check(rs::select<1, SeqOpType::EQ_NLT>);
        REQUIRE(v.size() == 1);
        CHECK(v[0].find("the branch struct memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<long unsigned int, true, 4, "
                        "memoria::DTOrdering::SUM> > (SUM buffer) has no EQ_NLT search for COUNT") != std::string::npos);
    }

    // A symbol class over a branch struct that holds other columns.
    {
        auto s2 = seq;
        s2.l.groups[1].indexes = 5;
        CHECK(one(s2.check(rs::select<1, SeqOpType::LT>)) ==
              "ride 'select': guide: count(stream 0, substream 1, symbols < 1): a symbol class adds columns 0 to 4 of the branch "
              "struct memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<long unsigned int, true, 4, "
              "memoria::DTOrdering::SUM> >, which holds other columns besides the 4 symbols (they start at 0)");
        CHECK(s2.check(rs::select<1, SeqOpType::EQ>).empty());
    }
}

// ---------------------------------------------------------------------------
// Sequences of rides

constexpr Ride bad_max_from_position = ride({.name = "bad", .start = from_position(forward), .guide = ge(max(path(0, 1)))});

static_assert(check(SeqL::table, LayoutCaps<SeqL>::value, rs::rank_range<1, SeqOpType::EQ>).empty());
static_assert(check(MultimapL::table, LayoutCaps<MultimapL>::value, rs::values_window).empty());

std::vector<std::string> check_seq(const LayoutCopy& c, const RideSequence& s)
{
    struct Caps { const std::vector<StructCaps>& leafs; const std::vector<StructCaps>& branches; } caps{c.leafs, c.branches};
    return memoria::bt::rides::check(c.l, caps, s);
}

TEST_CASE("rides: the checker of sequences", "[rides]")
{
    auto map = LayoutCopy::of<MapL>();
    auto seq = LayoutCopy::of<SeqL>();
    auto mm = LayoutCopy::of<MultimapL>();

    CHECK(check_seq(seq, rs::rank_range<2, SeqOpType::LT>).empty());
    CHECK(check_seq(mm, rs::values_window).empty());

    CHECK(one(check_seq(map, ride_sequence({.name = "s"}))) == "sequence 's': it has no rides");
    CHECK(one(check_seq(map, ride_sequence({.name = "s", .steps = {{&rs::seek, argument_minus_guide()}}}))) ==
          "sequence 's', step 0: its target comes from the step before it, and there is none");
    CHECK(one(check_seq(map, ride_sequence({.name = "s", .steps = {{&rs::seek, argument()}, {&rs::skip_fw, side_plus_argument(2)}}}))) ==
          "sequence 's', step 1: its target reads side accumulator 2 of step 0, which has 0 side accumulators");
    CHECK(one(check_seq(map, ride_sequence({.name = "s", .steps = {{&rs::seek, argument()}, {&rs::find_sum_ge, argument()}}}))) ==
          "sequence 's', step 1: it takes nothing from step 0: it starts from the root and its target is an argument; "
          "run it as a ride of its own");
    CHECK(one(check_seq(map, ride_sequence({.name = "s", .steps = {{&rs::end, argument()}, {&rs::skip_bw, argument_minus_guide()}}}))) ==
          "sequence 's', step 1: its target is the argument minus the guide of step 0, and that guide (rightmost) "
          "accumulates nothing");
    CHECK(one(check_seq(map, ride_sequence({.name = "s", .steps = {{&rs::find_ge, argument()}, {&rs::find_gt, side_plus_argument(0)}}}))) ==
          "sequence 's', step 1: its guide max(stream 0, substream 1, column 0) > target takes a key, not a number from step 0");
    CHECK(one(check_seq(map, ride_sequence({.name = "s", .steps = {{&rs::seek, argument()}, {&bad_max_from_position, argument()}}}))) ==
          "sequence 's', step 1: ride 'bad': guide max(stream 0, substream 1, column 0) >= target from a position forward: MAX "
          "structs have no start-relative search (memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::BigInt, "
          "true, 1, memoria::DTOrdering::MAX> > answers find_fw_ge/gt from its first child only); a MAX guide starts from the root");
    {
        RideSequence s = ride_sequence({.name = "s", .steps = {{&rs::seek, argument()}}});
        s.steps[2] = SeqStep{&rs::skip_fw, argument()};
        CHECK(one(check_seq(map, s)) == "sequence 's', step 2: it follows an empty step");
    }
    {
        // A start translated between streams needs the structure symbols.
        auto m2 = mm;
        const size_t syms = static_cast<size_t>(m2.l.stream_rows[2].first_leaf + 1);
        m2.leafs[syms].count &= ~q_search_fw;
        bool found = false;
        for (const std::string& v: check_seq(m2, rs::values_window)) {
            found = found || v.starts_with("sequence 'values_window', step 1: it starts where step 0 ended, in stream 0, and its "
                                           "positions are in stream 2: the leaf struct memoria::PkdSSRLESeq<");
        }
        CHECK(found);
    }
}

}
