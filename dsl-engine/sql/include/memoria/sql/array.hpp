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

// SQL's arrays (docs/sql-pg-compat-design.md, P1): one dimension, lower bound
// 1, of any scalar type. An array value is `Value{type: array}` whose `s` is
// its bytes, read in place, self-describing:
//
//   [u8 the element's TypeId][u32 n] then n elements: [u8 0 null | 1 value]
//   and a value's bytes: boolean 1; integers, dates, times, timestamps,
//   floats 8 (the int64 / the double); numeric 20 (the coefficient's 16, the
//   scale's 4); interval 16 (us, days, months); strings, bytea and nested
//   records [u32 length][bytes]
//
// (little-endian, unaligned). Laws (tests/unit/sql_array_test.cpp): built then
// read gives the elements; array_in(array_out(a)) = a; compare is a total
// order, PostgreSQL's array_cmp (element by element, NULL elements after
// values, then the shorter first); equal arrays hash equal.

#include <memoria/sql/value.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace memoria::sql {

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
    Iterator begin() const noexcept { return Iterator(this, 0, 5); }
    Iterator end() const noexcept { return Iterator(this, n_, bytes_.size()); }

private:
    ArrayView(std::string_view b, TypeId e, size_t n) noexcept: bytes_(b), elem_(e), n_(n) {}
    // The element at byte offset `pos`, and the offset after it.
    Value read(size_t pos, size_t& next) const noexcept;

    std::string_view bytes_;
    TypeId elem_;
    size_t n_;
};

class ArrayBuilder {
public:
    explicit ArrayBuilder(TypeId elem);
    // An element of the array's type (or NULL); a value of another type is the
    // caller's error (cast it first).
    void push(const Value& v);
    size_t size() const noexcept { return n_; }
    // The array's bytes.
    std::string finish() &&;
    Value value(TextPool& pool) &&;

private:
    std::string out_;
    TypeId elem_;
    uint32_t n_{};
};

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
// casts): 22P02 for malformed text, 0A000 for more than one dimension.
Expected<Value> parse_array(std::string_view text, SqlType elem, TextPool& pool);

// PostgreSQL's array_cmp.
int compare_arrays(std::string_view a, std::string_view b) noexcept;
uint64_t hash_array(std::string_view a) noexcept;

// An array cast element by element to `to_elem`.
Expected<Value> cast_array(std::string_view bytes, SqlType to_elem, TextPool& pool, bool assignment);

// The OID of PostgreSQL's array type of `elem` (0 when it has none).
uint32_t pg_array_oid(TypeId elem) noexcept;
// The element type of PostgreSQL's array type `oid`.
std::optional<TypeId> elem_of_array_oid(uint32_t oid) noexcept;

}
