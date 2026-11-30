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

// Compile-fail tests of the ride checker (bt/rides/check.hpp): each
// RIDES_ERROR value is a description that does not fit its container, and
// CMakeLists.txt expects the checker's message in the compiler's output.
// Without RIDES_ERROR the file compiles: the standard rides fit.
// tests/unit/rides_test.cpp checks the same messages at run time.

#include <memoria/containers/allocation_map/allocation_map_factory.hpp>
#include <memoria/containers/map/map_factory.hpp>
#include <memoria/containers/multimap/multimap_factory.hpp>
#include <memoria/containers/sequence/sequence_factory.hpp>
#include <memoria/profiles/impl/cow_lite_profile.hpp>

#include <memoria/prototypes/bt/rides/caps.hpp>
#include <memoria/prototypes/bt/rides/standard.hpp>

#ifndef RIDES_ERROR
#define RIDES_ERROR 0
#endif

namespace memoria::rides_errors {

using namespace memoria::bt::rides;

template <typename Name>
using L = bt::factory::LayoutOf<ProfileCtrSizeT<CowLiteProfile>, Name>;

using MapL = L<Map<BigInt, BigInt>>;
using SeqL = L<Sequence<4>>;
using MultimapL = L<Multimap<UBigInt, UBigInt>>;
using AlcL = L<AllocationMap>;

#if RIDES_ERROR == 0
static_assert(checked<MapL>(standard::find_ge));
static_assert(checked<MapL>(standard::skip_bw));
static_assert(checked<SeqL>(standard::select_bw<2, SeqOpType::EQ_NLT>));
static_assert(checked<SeqL>(ride_of(standard::select_eq_nlt<1>)));
static_assert(checked<AlcL>(standard::select0<4>));
static_assert(checked<MultimapL>(standard::next_key_with_values));
static_assert(checked<MultimapL>(standard::seek_key));
static_assert(checked<SeqL>(standard::rank_range<1, SeqOpType::EQ>));
static_assert(checked<MultimapL>(standard::values_window));
#elif RIDES_ERROR == 1
// An unknown path.
constexpr Ride r = ride({.name = "e1", .guide = ge(max(path(3, 1)))});
static_assert(checked<MapL>(r));
#elif RIDES_ERROR == 2
// A measure branches do not index: a Map's values.
constexpr Ride r = ride({.name = "e2", .guide = gt(size(stream(0))), .also = {sum(path(0, 2))}});
static_assert(checked<MapL>(r));
#elif RIDES_ERROR == 3
// A predicate with no lowering for the aggregate.
constexpr Ride r = ride({.name = "e3", .guide = ge(count(path(0, 1), symbol(1)))});
static_assert(checked<SeqL>(r));
#elif RIDES_ERROR == 4
// A start mode the guide cannot do: MAX from a position.
constexpr Ride r = ride({.name = "e4", .start = from_position(forward), .guide = ge(max(path(0, 1)))});
static_assert(checked<MapL>(r));
#elif RIDES_ERROR == 5
// A missing operation, named with the measure and the struct.
constexpr Ride r = ride({.name = "e5", .start = from_position(backward), .guide = reaches(free_units(path(0, 1), 2))});
static_assert(checked<AlcL>(r));
#elif RIDES_ERROR == 6
// A guide over measures of two streams: side accumulators translate between
// streams, a guide does not.
struct AnyOf {
    constexpr bool operator()(uint64_t a, uint64_t b, uint64_t t) const noexcept { return a + b > t; }
};
constexpr auto r = ride(Ride{.name = "e6", .guide = custom("any_of", count(structure, symbol(0)), size(stream(1)))}, AnyOf{});
static_assert(checked<MultimapL>(ride_of(r)));
#elif RIDES_ERROR == 7
// An uptree prefix with a guide.
constexpr Ride r = ride({.name = "e7", .start = uptree_prefix, .guide = gt(size(stream(0))), .also = {size(stream(0))}});
static_assert(checked<SeqL>(r));
#elif RIDES_ERROR == 8
// A sequence step that reads a side accumulator the step before does not
// have.
constexpr RideSequence s = ride_sequence({.name = "e8", .steps = {{&standard::seek, argument()}, {&standard::skip_fw, side_plus_argument(1)}}});
static_assert(checked<MapL>(s));
#elif RIDES_ERROR == 9
// A sequence step that takes nothing from the step before.
constexpr RideSequence s = ride_sequence({.name = "e9", .steps = {{&standard::seek, argument()}, {&standard::find_ge, argument()}}});
static_assert(checked<MapL>(s));
#endif

}

int main() { return 0; }
