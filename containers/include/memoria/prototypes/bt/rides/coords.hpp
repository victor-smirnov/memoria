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

// Typed coordinates of rides (docs/btfl-rides-design.md, "Item 2: done").
//
// A ride moves between kinds of numbers that are all integers in the old
// code: a position in a data stream, a position in the structure stream, a
// count of symbols (a rank), a number of elements, an allocation map level,
// and positions and counts in units of a level. Item 1 found the allocation
// map passing a level where a rank was expected and level-0 positions where
// units of a level were. Here each kind is its own type:
//
//   StreamPos<S>   a position in stream S of the layout (data or structure)
//   Count          a number of elements (a size, a distance of positions)
//   Rank           a number of symbols of a class (or free units of a level)
//   Level          an allocation map level
//   UnitPos        a position in units of a level; it carries the level
//   UnitCount      a number of units of a level; it carries the level
//
// A value is made from an integer explicitly and read with value(). The
// arithmetic is the one that makes sense (a position plus a count is a
// position, two positions give a count, ranks add up); everything else does
// not compile. The conversions between kinds are explicit functions: the
// level shift (units_at, level0), and the rides' rank and select, which turn
// a position into a rank and back.
//
// Every type is a trivially copyable struct of one or two integers, with
// constexpr inline members: a value in a register at -O2. Two values of
// different levels in one operation are a bug of the caller; it is checked
// with an assertion, since the level of a unit is known at run time only.
//
// The typed boundary: rides, the packed-struct query adaptors
// (pkd_query.hpp) and the allocation map's ride paths use these types; the
// container API (ICtrApi) keeps raw integers.

#include <compare>
#include <cstddef>
#include <cstdint>
#include <string>

#ifndef MEMORIA_RIDES_ASSERT
#include <cassert>
#define MEMORIA_RIDES_ASSERT(cond) assert(cond)
#endif

namespace memoria::bt::rides {

using CoordValue = uint64_t;

// A position in stream S of the layout. The structure stream of a BTFL
// layout is a stream like the data streams (its index is the number of data
// streams), so its positions are StreamPos of that index.
template <int S>
struct StreamPos {
    CoordValue v{};

    constexpr StreamPos() = default;
    constexpr explicit StreamPos(CoordValue x) noexcept: v(x) {}

    static constexpr int stream = S;

    constexpr CoordValue value() const noexcept { return v; }
    constexpr auto operator<=>(const StreamPos&) const = default;
};

// A number of elements.
struct Count {
    CoordValue v{};

    constexpr Count() = default;
    constexpr explicit Count(CoordValue x) noexcept: v(x) {}

    constexpr CoordValue value() const noexcept { return v; }
    constexpr auto operator<=>(const Count&) const = default;

    constexpr Count& operator+=(Count o) noexcept { v += o.v; return *this; }
    constexpr Count& operator-=(Count o) noexcept { v -= o.v; return *this; }
};

// A number of symbols of a class: what rank() returns and select() takes.
struct Rank {
    CoordValue v{};

    constexpr Rank() = default;
    constexpr explicit Rank(CoordValue x) noexcept: v(x) {}

    constexpr CoordValue value() const noexcept { return v; }
    constexpr auto operator<=>(const Rank&) const = default;

    constexpr Rank& operator+=(Rank o) noexcept { v += o.v; return *this; }
    constexpr Rank& operator-=(Rank o) noexcept { v -= o.v; return *this; }
};

// An allocation map level: a unit of level L is 2^L level-0 bits.
struct Level {
    uint32_t v{};

    constexpr Level() = default;
    constexpr explicit Level(uint32_t x) noexcept: v(x) {}

    constexpr uint32_t value() const noexcept { return v; }
    constexpr auto operator<=>(const Level&) const = default;
};

// A position in units of a level.
struct UnitPos {
    CoordValue v{};
    Level level{};

    constexpr UnitPos() = default;
    constexpr UnitPos(CoordValue x, Level l) noexcept: v(x), level(l) {}

    constexpr CoordValue value() const noexcept { return v; }
    constexpr bool operator==(const UnitPos&) const = default;
    constexpr auto operator<=>(const UnitPos& o) const noexcept {
        MEMORIA_RIDES_ASSERT(level == o.level);
        return v <=> o.v;
    }
};

// A number of units of a level.
struct UnitCount {
    CoordValue v{};
    Level level{};

    constexpr UnitCount() = default;
    constexpr UnitCount(CoordValue x, Level l) noexcept: v(x), level(l) {}

    constexpr CoordValue value() const noexcept { return v; }
    constexpr bool operator==(const UnitCount&) const = default;
    constexpr auto operator<=>(const UnitCount& o) const noexcept {
        MEMORIA_RIDES_ASSERT(level == o.level);
        return v <=> o.v;
    }

    constexpr UnitCount& operator+=(UnitCount o) noexcept {
        MEMORIA_RIDES_ASSERT(level == o.level);
        v += o.v;
        return *this;
    }
    constexpr UnitCount& operator-=(UnitCount o) noexcept {
        MEMORIA_RIDES_ASSERT(level == o.level);
        v -= o.v;
        return *this;
    }
};

// ---------------------------------------------------------------------------
// Arithmetic

template <int S>
constexpr StreamPos<S> operator+(StreamPos<S> p, Count c) noexcept { return StreamPos<S>{p.v + c.v}; }

template <int S>
constexpr StreamPos<S> operator-(StreamPos<S> p, Count c) noexcept { return StreamPos<S>{p.v - c.v}; }

template <int S>
constexpr Count operator-(StreamPos<S> a, StreamPos<S> b) noexcept { return Count{a.v - b.v}; }

constexpr Count operator+(Count a, Count b) noexcept { return Count{a.v + b.v}; }
constexpr Count operator-(Count a, Count b) noexcept { return Count{a.v - b.v}; }

constexpr Rank operator+(Rank a, Rank b) noexcept { return Rank{a.v + b.v}; }
constexpr Rank operator-(Rank a, Rank b) noexcept { return Rank{a.v - b.v}; }

constexpr UnitPos operator+(UnitPos p, UnitCount c) noexcept {
    MEMORIA_RIDES_ASSERT(p.level == c.level);
    return UnitPos{p.v + c.v, p.level};
}

constexpr UnitCount operator-(UnitPos a, UnitPos b) noexcept {
    MEMORIA_RIDES_ASSERT(a.level == b.level);
    return UnitCount{a.v - b.v, a.level};
}

constexpr UnitCount operator+(UnitCount a, UnitCount b) noexcept {
    MEMORIA_RIDES_ASSERT(a.level == b.level);
    return UnitCount{a.v + b.v, a.level};
}

constexpr UnitCount operator-(UnitCount a, UnitCount b) noexcept {
    MEMORIA_RIDES_ASSERT(a.level == b.level);
    return UnitCount{a.v - b.v, a.level};
}

// ---------------------------------------------------------------------------
// The level shift: the only way between level-0 positions (stream 0 of the
// allocation map) and units of a level: units_at() rounds down (the unit
// holding a bit), units_from() up (the first unit starting there).

// The unit of `level` that holds level-0 position `p`.
constexpr UnitPos units_at(StreamPos<0> p, Level level) noexcept {
    return UnitPos{p.v >> level.v, level};
}

// The first unit of `level` that starts at or after level-0 position `p`.
// A unit counts at its first level-0 bit: the units before `p` are the units
// below this one.
constexpr UnitPos units_from(StreamPos<0> p, Level level) noexcept {
    return UnitPos{(p.v + ((CoordValue{1} << level.v) - 1)) >> level.v, level};
}

// The units of `level` in `c` level-0 elements (whole units only).
constexpr UnitCount units_in(Count c, Level level) noexcept {
    return UnitCount{c.v >> level.v, level};
}

// The first level-0 position of a unit.
constexpr StreamPos<0> level0(UnitPos u) noexcept {
    return StreamPos<0>{u.v << u.level.v};
}

// The level-0 elements of a number of units.
constexpr Count level0(UnitCount c) noexcept {
    return Count{c.v << c.level.v};
}

// A count of free units of a level is a rank of "free unit of the level";
// the two meet where a run length is compared with a rank.
constexpr Rank as_rank(UnitCount c) noexcept { return Rank{c.v}; }
constexpr UnitCount as_units(Rank r, Level level) noexcept { return UnitCount{r.v, level}; }

// ---------------------------------------------------------------------------
// Text, for messages and traces.

inline std::string to_string(Count c) { return std::to_string(c.v); }
inline std::string to_string(Rank r) { return "rank " + std::to_string(r.v); }
inline std::string to_string(Level l) { return "level " + std::to_string(l.v); }
inline std::string to_string(UnitPos u) { return std::to_string(u.v) + "@L" + std::to_string(u.level.v); }
inline std::string to_string(UnitCount u) { return std::to_string(u.v) + "@L" + std::to_string(u.level.v); }

template <int S>
std::string to_string(StreamPos<S> p) { return "s" + std::to_string(S) + ":" + std::to_string(p.v); }

}
