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

// The relation model of Datascope (docs/datascope-design.md, section 2).
//
// A Relation is data (name, doc, columns, access patterns) plus one type-erased
// function, open(bindings) -> Cursor. The metadata is plain and engine-neutral: the
// SQLite adapter reads it in xBestIndex, a Datalog planner will read it for binding
// patterns. A Cursor is the one small interface, and any type with next() and
// column(i) becomes one through make_cursor().
//
// Errors: a cursor does not throw for bad data. A relation that can meet unreadable
// objects has an `error` column and returns a row that carries the error; a query
// over a damaged store returns what is readable. An exception from open() or next()
// is a bug in the relation or a broken precondition (bindings that match no access
// pattern), and an engine adapter reports it as a failed query.
//
// Relation::open() and every step of the cursor it returns (next(), column(), the
// destructor) run inside a memoria::AssertionScope (core/tools/assert.hpp): a
// MEMORIA_ASSERT that fails in container code on corrupt data throws
// memoria::AssertionFailure instead of terminating the process, and the relation
// catches it like any other error and returns it as a value.

#include <memoria/introspect/value.hpp>

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace memoria::introspect {

struct ColumnInfo {
    std::string name;
    ValueType type;
    std::string doc;
};

// A set of column indices (a relation has at most 64 columns).
class ColumnSet {
public:
    static constexpr std::size_t max_columns = 64;

    constexpr ColumnSet() noexcept = default;
    constexpr ColumnSet(std::initializer_list<std::size_t> cols) noexcept {
        for (auto c: cols) insert(c);
    }
    static constexpr ColumnSet from_bits(std::uint64_t bits) noexcept { ColumnSet s; s.bits_ = bits; return s; }

    constexpr void insert(std::size_t c) noexcept { bits_ |= std::uint64_t{1} << c; }
    constexpr void erase(std::size_t c) noexcept { bits_ &= ~(std::uint64_t{1} << c); }
    constexpr bool contains(std::size_t c) const noexcept { return c < max_columns && (bits_ >> c) & 1; }
    constexpr bool empty() const noexcept { return bits_ == 0; }
    constexpr std::size_t size() const noexcept { return static_cast<std::size_t>(std::popcount(bits_)); }
    constexpr bool subset_of(ColumnSet o) const noexcept { return (bits_ & ~o.bits_) == 0; }
    constexpr std::uint64_t bits() const noexcept { return bits_; }

    // The member indices in increasing order.
    std::vector<std::size_t> indices() const {
        std::vector<std::size_t> r;
        for (auto b = bits_; b; b &= b - 1) r.push_back(static_cast<std::size_t>(std::countr_zero(b)));
        return r;
    }

    friend constexpr bool operator==(ColumnSet, ColumnSet) noexcept = default;

private:
    std::uint64_t bits_{};
};

// A way to read a relation: the columns a caller binds on input, the cost of one
// open-and-read-to-the-end and the rows it returns. Units are relative, the same
// across all relations: one row touched costs about 1.
struct AccessPattern {
    ColumnSet bound;
    double cost;
    std::uint64_t rows;
};

// How a bound column is constrained. Only equality now; ranges (lt, le, gt, ge) and
// IN lists go here when a relation needs them, and AccessPattern grows a set of
// range-bindable columns beside `bound`.
enum class BindOp : std::uint8_t {
    eq,   // column = value; a null value means "column IS NULL"
};

struct Binding {
    std::size_t column;
    BindOp op;
    Value value;
};

// The input of open(): constraints on columns. A relation's open() receives the
// columns of exactly one of its access patterns, each constrained by equality.
class Bindings {
public:
    Bindings() = default;
    Bindings(std::initializer_list<std::pair<std::size_t, Value>> eqs) {
        for (auto& [c, v]: eqs) bind(c, v);
    }

    Bindings& bind(std::size_t column, Value v, BindOp op = BindOp::eq) {
        items_.push_back(Binding{column, op, std::move(v)});
        bound_.insert(column);
        return *this;
    }

    // The value `column` must equal, or nullptr when it is free.
    const Value* eq(std::size_t column) const noexcept {
        for (auto& b: items_)
            if (b.column == column && b.op == BindOp::eq) return &b.value;
        return nullptr;
    }

    // True when `v`, the value of `column` in some row, passes every constraint on it.
    bool accepts(std::size_t column, const Value& v) const noexcept {
        for (auto& b: items_)
            if (b.column == column && b.op == BindOp::eq && !(b.value == v)) return false;
        return true;
    }

    ColumnSet bound() const noexcept { return bound_; }
    std::span<const Binding> items() const noexcept { return items_; }
    bool empty() const noexcept { return items_.empty(); }

private:
    std::vector<Binding> items_;
    ColumnSet bound_;
};

// A lazy, forward-only row stream. next() moves to the next row (false at the end);
// column(i) reads a cell of the current row and is valid only after next() returned
// true.
class Cursor {
public:
    virtual ~Cursor() = default;
    virtual bool next() = 0;
    virtual Value column(std::size_t i) const = 0;
};

template <typename C>
concept CursorLike = std::move_constructible<C> && requires(C& c, const C& cc, std::size_t i) {
    { c.next() } -> std::convertible_to<bool>;
    { cc.column(i) } -> std::convertible_to<Value>;
};

template <CursorLike C>
class CursorModel final: public Cursor {
public:
    explicit CursorModel(C c): c_(std::move(c)) {}
    bool next() override { return c_.next(); }
    Value column(std::size_t i) const override { return c_.column(i); }
    C& impl() noexcept { return c_; }

private:
    C c_;
};

template <CursorLike C>
std::unique_ptr<Cursor> make_cursor(C c) {
    return std::make_unique<CursorModel<C>>(std::move(c));
}

// A cursor with no rows (a binding that selects nothing).
std::unique_ptr<Cursor> empty_cursor();

// A cursor over rows materialized in advance.
std::unique_ptr<Cursor> rows_cursor(std::vector<std::vector<Value>> rows);

struct RelationInfo {
    std::string name;
    std::string doc;
    std::vector<ColumnInfo> columns;
    std::vector<AccessPattern> access_patterns;
};

using OpenFn = std::function<std::unique_ptr<Cursor>(const Bindings&)>;

class Relation {
public:
    // Throws std::invalid_argument when the info is malformed: no name, more than 64
    // columns, a duplicate column name, a pattern over a column that does not exist.
    Relation(RelationInfo info, OpenFn open);

    const std::string& name() const noexcept { return info_.name; }
    const std::string& doc() const noexcept { return info_.doc; }
    std::span<const ColumnInfo> columns() const noexcept { return info_.columns; }
    std::span<const AccessPattern> access_patterns() const noexcept { return info_.access_patterns; }
    const RelationInfo& info() const noexcept { return info_; }

    std::optional<std::size_t> column_index(std::string_view name) const noexcept;

    // The index of the pattern whose bound set equals `bound`.
    std::optional<std::size_t> pattern_for(ColumnSet bound) const noexcept;

    // The cheapest pattern whose bound set is a subset of `available`.
    std::optional<std::size_t> best_pattern(ColumnSet available) const noexcept;

    // Opens a cursor. The bound columns of `b` must be exactly some access pattern's
    // (std::invalid_argument otherwise).
    std::unique_ptr<Cursor> open(const Bindings& b) const;

    // The same as open(), for callers that bind any superset of a pattern: binds the
    // cheapest pattern inside b.bound() and filters the rest of `b` on the rows.
    std::unique_ptr<Cursor> open_filtered(const Bindings& b) const;

private:
    RelationInfo info_;
    OpenFn open_;
};

using RelationPtr = std::shared_ptr<const Relation>;

}
