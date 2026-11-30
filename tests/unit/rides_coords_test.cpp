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

// The typed coordinates of rides (bt/rides/coords.hpp): no implicit way in
// or between kinds, the arithmetic that makes sense, the level shift, and
// the typed queries of the allocation map's leaf, where item 1 found a
// swapped (level, rank) pair and level-0 positions used as units.

#include <memoria/containers/allocation_map/allocation_map_factory.hpp>
#include <memoria/profiles/impl/cow_lite_profile.hpp>

#include <memoria/prototypes/bt/rides/coords.hpp>

#include <catch2/catch_test_macros.hpp>

#include <type_traits>

using namespace memoria;
using namespace memoria::bt::rides;

namespace {

using AlcL = bt::factory::LayoutOf<ProfileCtrSizeT<CowLiteProfile>, AllocationMap>;

// ---------------------------------------------------------------------------
// Typed coordinates

static_assert(std::is_trivially_copyable_v<StreamPos<0>>);
static_assert(std::is_trivially_copyable_v<Rank>);
static_assert(std::is_trivially_copyable_v<UnitPos>);
static_assert(sizeof(StreamPos<0>) == sizeof(uint64_t));
static_assert(sizeof(Rank) == sizeof(uint64_t));
static_assert(sizeof(Count) == sizeof(uint64_t));

// No implicit way in or between kinds.
static_assert(!std::is_convertible_v<uint64_t, Rank>);
static_assert(!std::is_convertible_v<uint64_t, StreamPos<0>>);
static_assert(!std::is_convertible_v<Rank, Count>);
static_assert(!std::is_convertible_v<StreamPos<0>, StreamPos<1>>);
static_assert(!std::is_convertible_v<UnitCount, Count>);
static_assert(!std::is_constructible_v<Level, Rank>);

// The arithmetic that makes sense, and nothing else.
template <typename A, typename B> concept Adds = requires (A a, B b) { a + b; };
template <typename A, typename B> concept Subtracts = requires (A a, B b) { a - b; };
template <typename A, typename B> concept Compares = requires (A a, B b) { a < b; };

static_assert(requires (StreamPos<0> p, Count c) { { p + c } -> std::same_as<StreamPos<0>>; });
static_assert(requires (StreamPos<0> a, StreamPos<0> b) { { a - b } -> std::same_as<Count>; });
static_assert(requires (Rank a, Rank b) { { a + b } -> std::same_as<Rank>; });
static_assert(requires (UnitPos p, UnitCount c) { { p + c } -> std::same_as<UnitPos>; });
static_assert(!Subtracts<StreamPos<0>, StreamPos<1>>);
static_assert(!Adds<StreamPos<0>, StreamPos<0>>);
static_assert(!Adds<Rank, Count>);
static_assert(!Adds<StreamPos<0>, UnitCount>);
static_assert(!Compares<StreamPos<0>, UnitPos>);
static_assert(!Compares<Rank, Level>);
static_assert(!Compares<Rank, Count>);

// The level shift.
static_assert(units_at(StreamPos<0>{1000}, Level{3}) == UnitPos{125, Level{3}});
static_assert(level0(UnitPos{125, Level{3}}) == StreamPos<0>{1000});
static_assert(level0(UnitCount{4, Level{2}}) == Count{16});
static_assert(units_in(Count{17}, Level{2}) == UnitCount{4, Level{2}});

// The typed queries of the allocation map's leaf: a level-0 position is not
// a unit, a rank is not a level (the item 1 bugs, as compile errors).
template <typename SO>
constexpr bool alcmap_typed =
    requires (const SO& so, UnitPos u, Rank r) { { so.rank(u) } -> std::same_as<Rank>; so.select0(u, r); } &&
    !requires (const SO& so, StreamPos<0> p) { so.rank(p); } &&
    !requires (const SO& so, Level l, Rank r) { so.select0(r, l); } &&
    !requires (const SO& so, StreamPos<0> p, Rank r) { so.select0(p, r); } &&
    requires (const SO& so, UnitPos u) { { so.count_free(u) } -> std::same_as<UnitCount>; };

using AlcLeafSO = typename meta::at<1, typename AlcL::LeafStructList>::SparseObject;
static_assert(alcmap_typed<AlcLeafSO>);

TEST_CASE("rides: typed coordinates", "[rides]")
{
    StreamPos<0> p{100};
    p = p + Count{5};
    CHECK(p.value() == 105);
    CHECK((StreamPos<0>{105} - StreamPos<0>{100}) == Count{5});

    UnitCount run{3, Level{2}};
    UnitPos u = units_at(StreamPos<0>{40}, Level{2});
    CHECK(level0(u + run) == StreamPos<0>{52});
    CHECK(as_rank(run) == Rank{3});
    CHECK(to_string(u) == "10@L2");
}

}
