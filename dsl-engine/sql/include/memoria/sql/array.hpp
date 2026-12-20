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

// SQL's arrays (docs/sql-pg-compat-design.md, P1; shapes:
// docs/sql-pg-gaps-design.md, G12), of any scalar type. An array value is
// `Value{type: array}` whose `s` is its bytes, read in place, self-describing:
//
//   [u8 the element's TypeId | ShapedBit]
//     shaped: [u8 ndim][ndim x u32 length][ndim x i32 lower bound]
//   [u32 n] then n elements (row-major): [u8 0 null | 1 value]
//   and a value's bytes: boolean 1; integers, dates, times, timestamps,
//   floats 8 (the int64 / the double); numeric 20 (the coefficient's 16, the
//   scale's 4); interval 16 (us, days, months); strings, bytea and nested
//   records [u32 length][bytes]
//
// (little-endian, unaligned). An array without ShapedBit is one-dimensional
// with lower bound 1 (P1's), or empty (no dimensions); a builder writes that
// form whenever the shape is one of those (equal arrays are equal bytes).
// Laws (tests/unit/sql_array_test.cpp): built then read gives the elements and
// the shape; array_in(array_out(a)) = a; compare is a total order,
// PostgreSQL's array_cmp (element by element, NULL elements after values, then
// the shorter first, then the dimensions); equal arrays hash equal.

#include <memoria/sql/value.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace memoria::sql {

// PostgreSQL's MAXDIM.
inline constexpr int MaxArrayDims = 6;
// PostgreSQL's MaxArraySize: the most elements an array holds.
inline constexpr uint64_t MaxArrayItems = 134217727;

// An array's dimensions: ndim 0 an empty array's.
struct ArrayShape {
    int ndim{};
    uint32_t dims[MaxArrayDims]{};
    int32_t lbs[MaxArrayDims]{};

    // One dimension of `n` elements, lower bound 1 (none: empty).
    static ArrayShape linear(size_t n) noexcept
    {
        ArrayShape s;
        if (n) s.ndim = 1, s.dims[0] = uint32_t(n), s.lbs[0] = 1;
        return s;
    }
    size_t count() const noexcept
    {
        if (!ndim) return 0;
        size_t n = 1;
        for (int d = 0; d < ndim; d++) n *= dims[d];
        return n;
    }
    // P1's form: one dimension from 1, or empty.
    bool plain() const noexcept { return ndim == 0 || (ndim == 1 && lbs[0] == 1); }
    bool operator==(const ArrayShape& o) const noexcept
    {
        if (ndim != o.ndim) return false;
        for (int d = 0; d < ndim; d++) {
            if (dims[d] != o.dims[d] || lbs[d] != o.lbs[d]) return false;
        }
        return true;
    }
};

// Whether `bytes` are an array's: a known element type, and every element
// inside them, the last ending at their end. Arrays read from a store or a
// file are checked with it (M-R18: their element count and lengths were
// trusted, and read past the cell); ArrayView reads without bounds.
bool valid_array(std::string_view bytes) noexcept;

class ArrayView {
public:
    // An array's bytes (Value::s); nullopt when they are not one.
    static std::optional<ArrayView> of(std::string_view bytes) noexcept;

    TypeId elem() const noexcept { return elem_; }
    size_t size() const noexcept { return n_; }
    // G12: its dimensions (P1's form: one from 1, or none when empty).
    ArrayShape shape() const noexcept;
    int ndim() const noexcept { return shaped() ? int(uint8_t(bytes_[1])) : n_ ? 1 : 0; }
    bool shaped() const noexcept { return start_ != 5; }
    // docs/sql-pg-dump-design.md: an int2vector's or an oidvector's.
    bool vector() const noexcept;
    // The elements' bytes (after the header).
    std::string_view elements() const noexcept { return bytes_.substr(start_); }

    // Element i (0-based): strings are views into the array's bytes.
    Value operator[](size_t i) const noexcept;

    class Iterator {
    public:
        Value operator*() const noexcept;
        Iterator& operator++() noexcept;
        bool operator==(const Iterator& o) const noexcept { return at_ == o.at_; }

    private:
        friend class ArrayView;
        Iterator(const ArrayView* a, size_t at, size_t pos) noexcept: a_(a), at_(at), pos_(pos) {}
        const ArrayView* a_;
        size_t at_;    // the element's index
        size_t pos_;   // its byte offset
    };
    Iterator begin() const noexcept { return Iterator(this, 0, start_); }
    Iterator end() const noexcept { return Iterator(this, n_, bytes_.size()); }

private:
    ArrayView(std::string_view b, TypeId e, size_t n, size_t start) noexcept: bytes_(b), elem_(e), n_(n), start_(start) {}
    // The element at byte offset `pos`, and the offset after it.
    Value read(size_t pos, size_t& next) const noexcept;

    std::string_view bytes_;
    TypeId elem_;
    size_t n_;
    size_t start_;   // the first element's offset
};

class ArrayBuilder {
public:
    explicit ArrayBuilder(TypeId elem);
    // An element of the array's type (or NULL); a value of another type is the
    // caller's error (cast it first).
    void push(const Value& v);
    size_t size() const noexcept { return n_; }
    // G12: the array's dimensions (their count the elements pushed: the
    // caller's to keep); not given: one dimension from 1.
    void set_shape(const ArrayShape& s) noexcept { shape_ = s, has_shape_ = true; }
    // The array's bytes.
    std::string finish() &&;
    Value value(TextPool& pool) &&;

private:
    std::string out_;
    TypeId elem_;
    uint32_t n_{};
    ArrayShape shape_;
    bool has_shape_{};
};

// The high bit of an array's first byte: a shape follows (G12).
inline constexpr uint8_t ArrayShapedBit = 0x80;
// The next bit (docs/sql-pg-dump-design.md, 2): PostgreSQL's int2vector or
// oidvector, its text the elements apart by spaces; the rest the element's TypeId.
inline constexpr uint8_t ArrayVectorBit = 0x40;
inline constexpr uint8_t ArrayElemMask = 0x3f;

// An array of int2 or oid as a vector: one dimension from 0, ArrayVectorBit
// set (an empty one's too); nullopt for another array or a NULL element
// (PostgreSQL's "array must not contain nulls").
std::optional<std::string> array_as_vector(std::string_view bytes);
// A vector's array without the mark (its lower bound 0 kept); another array's bytes as they are.
std::string vector_as_array(std::string_view bytes);

// An array's bytes with another shape (of the same element count), its
// elements' bytes copied.
std::string reshape_array(std::string_view bytes, const ArrayShape& s);

// PostgreSQL's array_dims: [1:2][1:3]; empty: none.
std::string array_dims_text(const ArrayShape& s);

// G12: the element at `idx` (one index a dimension, from its lower bound);
// none when their count is not the array's ndim or one is outside
// (array_get_element's NULL).
std::optional<Value> array_element(const ArrayView& a, std::span<const int64_t> idx) noexcept;

// G12: array_get_slice: the elements within [lo[d], hi[d]] of each dimension
// d < lo.size() (the rest whole), in order, lower bounds 1; empty when a range
// misses or there are more ranges than dimensions.
std::string array_slice(const ArrayView& a, std::span<const int64_t> lo, std::span<const int64_t> hi);

// G12: PostgreSQL's array_cat (`||` of two arrays of one element type): along
// the first dimension, N with N, N with N-1 or N-1 with N; 2202E otherwise.
Expected<std::string> concat_arrays(std::string_view x, std::string_view y);
// array_append (front: array_prepend): an empty array or one dimension
// (its lower bound kept), 22000 otherwise.
Expected<std::string> push_array(std::string_view a, const Value& v, bool front);
// G12: an assignment to a[i][j]... (array_set_element) or, `slice`, to
// a[lo:hi][...] (array_set_slice): `base` the array (NULL: an empty one) of
// `elem`; an index ArrayNoBound when not given (a slice's); `v` an element of
// `elem`, or for a slice an array of it (NULL: the array kept, nullopt). A
// one-dimensional array grows (NULLs between), a multidimensional one not
// (2202E "array subscript out of range"); PostgreSQL's errors.
inline constexpr int64_t ArrayNoBound = INT64_MIN;
Expected<std::optional<std::string>> assign_array(const Value& base, TypeId elem, bool slice, std::span<const int64_t> lo,
                                                  std::span<const int64_t> hi, const Value& v);

// G12: array_agg(anyarray)'s step (accumArrayResultArr's): `state` the result
// so far (empty before the first), kept a whole array after each; 22004 for
// a NULL, 2202E for an empty one or another shape.
Expected<void> array_agg_array_push(std::string& state, const Value& v);

// ARRAY[sub, ...] of arrays (ExecEvalArrayExpr's): one dimension more, the
// subarrays of one shape; NULL or empty ones: all, an empty array, else 2202E.
Expected<std::string> stack_arrays(TypeId elem, std::span<const Value> subs);

namespace detail {
// One value's bytes as an array's element or a record's field: [u8 0 | 1]
// then the value's (above).
void put_value(std::string& out, TypeId t, const Value& v);
// The value at `pos` of type `t`, and the offset after it (strings are views
// into `bytes`).
Value get_value(std::string_view bytes, size_t pos, TypeId t, size_t& next) noexcept;
}

// The bytes of an empty array of `elem`.
std::string empty_array(TypeId elem);

// PostgreSQL's array_out: {1,2,NULL}, an element quoted when empty, "NULL" in
// any case, or with {}," \ or white space.
std::string format_array(std::string_view bytes);

// PostgreSQL's array_in for an array of `elem` (its mod for the elements'
// casts): 22P02 for malformed text (PostgreSQL's DETAILs), 54000 past
// MaxArrayDims or MaxArrayItems.
Expected<Value> parse_array(std::string_view text, SqlType elem, TextPool& pool);

// PostgreSQL's array_cmp: the elements, then their count, then the shapes.
int compare_arrays(std::string_view a, std::string_view b) noexcept;
// G15: so, the elements' strings by a collation.
int compare_arrays(std::string_view a, std::string_view b, uint16_t coll) noexcept;
uint64_t hash_array(std::string_view a) noexcept;

// An array cast element by element to `to_elem`.
Expected<Value> cast_array(std::string_view bytes, SqlType to_elem, TextPool& pool, bool assignment);

// The OID of PostgreSQL's array type of `elem` (0 when it has none).
uint32_t pg_array_oid(TypeId elem) noexcept;
// The element type of PostgreSQL's array type `oid`.
std::optional<TypeId> elem_of_array_oid(uint32_t oid) noexcept;

}
