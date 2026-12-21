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

// Range and multirange types (docs/sql-pg-gaps-design.md, G14): PostgreSQL's
// rangetypes.c and multirangetypes.c.
//
// A range's bytes: a flags byte (PostgreSQL's RANGE_* and RangeDiscrete), the
// subtype's TypeId, then each finite bound in array.hpp's element encoding.
// A multirange's: the subtype's TypeId, the discrete flag, a 4-byte count, then
// each range as a 4-byte length and its bytes, canonical (sorted, no empty
// range, none overlapping or adjacent to the next).

#include <memoria/sql/types.hpp>
#include <memoria/sql/value.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

class TextPool;

inline constexpr uint8_t RangeEmpty = 0x01;
inline constexpr uint8_t RangeLbInc = 0x02;
inline constexpr uint8_t RangeUbInc = 0x04;
inline constexpr uint8_t RangeLbInf = 0x08;
inline constexpr uint8_t RangeUbInf = 0x10;
// Not PostgreSQL's: the type is discrete (its bounds kept as [a, b)), so a
// value is canonicalized without its type's description.
inline constexpr uint8_t RangeDiscrete = 0x40;

struct RangeDesc {
    uint32_t oid{};            // the range type's OID
    uint32_t array_oid{};
    uint32_t mr_oid{};         // its multirange type's
    uint32_t mr_array_oid{};
    std::string name;          // as format_type shows it
    std::string mr_name;
    SqlType subtype;
    bool discrete{};           // int4range, int8range, daterange: canonical [a, b)
    bool in_public{}, mr_in_public{};   // public's (visible_type_name)
};

// The built-in ranges' descriptions (their ids).
inline constexpr int32_t Int4Range = 0;
inline constexpr int32_t NumRange = 1;
inline constexpr int32_t TsRange = 2;
inline constexpr int32_t TstzRange = 3;
inline constexpr int32_t DateRange = 4;
inline constexpr int32_t Int8Range = 5;
inline constexpr int32_t BuiltinRanges = 6;

// A description's id (one per distinct description; never reused).
int32_t range_type(RangeDesc d);

// G15: the collation the thread's range operations compare text bounds under
// (a range type's COLLATE, its subtype's coll), set for an operation.
extern thread_local uint16_t tl_range_coll;
class RangeCollScope {
public:
    explicit RangeCollScope(uint16_t coll) noexcept: saved_(tl_range_coll) { tl_range_coll = coll; }
    ~RangeCollScope() { tl_range_coll = saved_; }
    RangeCollScope(const RangeCollScope&) = delete;
    RangeCollScope& operator=(const RangeCollScope&) = delete;

private:
    uint16_t saved_;
};
const RangeDesc& range_desc(int32_t id);
// The description whose range (multi = false) or multirange OID it is.
std::optional<int32_t> range_of_oid(uint32_t oid, bool multi) noexcept;
// A built-in's by its name ("int4range", "int4multirange").
std::optional<SqlType> builtin_range_named(std::string_view name) noexcept;
// The built-in range of a subtype (anyrange's from anyelement's), if any.
std::optional<int32_t> builtin_range_of(TypeId subtype) noexcept;

struct RangeBound {
    Value v;            // the value when finite
    bool inf{true};
    bool inc{};
};

struct Range {
    bool empty{};
    RangeBound lo, hi;
};

TypeId range_subtype(std::string_view bytes) noexcept;
bool range_discrete(std::string_view bytes) noexcept;
// The range in the bytes (its values view the bytes).
Range range_of(std::string_view bytes) noexcept;
// R1 (range_serialize, the canonical function): its bytes, or 22000 when lower > upper.
Expected<std::string> make_range(TypeId subtype, bool discrete, Range r);
std::string empty_range(TypeId subtype, bool discrete);

// range_cmp_bounds: a against b, each a lower or an upper bound.
int range_cmp_bounds(const RangeBound& a, bool a_lower, const RangeBound& b, bool b_lower) noexcept;
int compare_ranges(std::string_view a, std::string_view b) noexcept;
uint64_t hash_range(std::string_view a) noexcept;

std::string format_range(std::string_view bytes);
// range_in, the type's description's.
Expected<Value> parse_range(std::string_view text, int32_t desc, TextPool& pool);
// The constructor's flags ("[)", ...): 42601 otherwise.
Expected<std::pair<bool, bool>> range_flags(std::string_view flags);

// R4's predicates (range_ops.c), on ranges of one type.
enum class RangePred: uint8_t { contains, contained, overlaps, before, after, overleft, overright, adjacent };
bool range_test(RangePred p, const Range& a, const Range& b, TypeId subtype, bool discrete) noexcept;
bool range_contains_elem(const Range& r, const Value& v) noexcept;
// a + b (merge: range_merge's, contiguous or not), a * b, a - b.
Expected<std::string> range_union(std::string_view a, std::string_view b, bool merge);
Expected<std::string> range_intersect(std::string_view a, std::string_view b);
Expected<std::string> range_minus(std::string_view a, std::string_view b);

// ---- multiranges

std::string make_multirange(TypeId subtype, bool discrete, std::span<const std::string> ranges);   // canonicalizes
TypeId multirange_subtype(std::string_view bytes) noexcept;
bool multirange_discrete(std::string_view bytes) noexcept;
std::vector<std::string_view> multirange_ranges(std::string_view bytes);
std::string format_multirange(std::string_view bytes);
Expected<Value> parse_multirange(std::string_view text, int32_t desc, TextPool& pool);
int compare_multiranges(std::string_view a, std::string_view b) noexcept;
// The ranges' union, intersection, difference (multirange_union, ...: never fail).
std::string multirange_setop(char op, std::string_view a, std::string_view b);
// The smallest range holding the multirange (range_merge(anymultirange)).
std::string multirange_span(std::string_view a);

// R4's predicates on any of a range, a multirange (of one range type) and an
// element (contains and contained only): range_ops.c and multirangetypes.c's.
bool range_predicate(RangePred p, const Value& a, const Value& b) noexcept;
uint64_t hash_multirange(std::string_view a) noexcept;

}
