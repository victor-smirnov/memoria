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

// The relation of the table model (docs/sql-engine-design.md, 3.2 and 3.8): a
// schema, the orders the rows can come in, the access patterns, and open(pattern,
// bindings) -> a cursor of row batches.
//
// A relation outlives its cursors, and a cursor's batch is valid until the next
// next(). Cells may borrow from the relation's data (row documents it holds) or
// from the batch's arena.

#include <memoria/tables/types.hpp>

#include <logos/writ/document.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::tables {

struct Column {
    std::string name;
    ColType type;
    bool nullable{true};
};

struct SortKey {
    uint32_t column{};
    bool desc{};
    friend bool operator==(const SortKey&, const SortKey&) = default;
};

using Order = std::vector<SortKey>;

struct Schema {
    std::vector<Column> columns;
    // Unique column sets.
    std::vector<ColumnSet> keys;
    // The orders a pattern can give its rows in.
    std::vector<Order> orders;
    // The row types of row<R> and relation<R> columns, if any.
    std::shared_ptr<const TableHeader> types;

    uint32_t arity() const noexcept { return static_cast<uint32_t>(columns.size()); }
    std::optional<uint32_t> column_index(std::string_view name) const noexcept;
};

// A way to read a relation: the columns bound by equality, at most one column
// with a range, the order of the rows, and estimates (relative units: a row
// touched costs about 1).
struct AccessPattern {
    ColumnSet eq;
    std::optional<uint32_t> range;
    std::optional<uint32_t> order;
    double cost{};
    uint64_t rows{};
};

struct Bound {
    lw::AnyVal value;
    bool inclusive{};
};

// The input of open(): a value for each eq column of the pattern, and the bounds
// of its range column (each optional). The values are borrowed: their documents
// outlive the cursor.
class Bindings {
public:
    Bindings& eq(uint32_t column, lw::AnyVal v);
    Bindings& lo(lw::AnyVal v, bool inclusive = true) { lo_ = Bound{v, inclusive}; return *this; }
    Bindings& hi(lw::AnyVal v, bool inclusive = false) { hi_ = Bound{v, inclusive}; return *this; }

    ColumnSet eq_columns() const noexcept { return eq_cols_; }
    // The value bound to the column; a programming error when it is not bound.
    lw::AnyVal eq_value(uint32_t column) const;
    const std::optional<Bound>& lo() const noexcept { return lo_; }
    const std::optional<Bound>& hi() const noexcept { return hi_; }
    bool has_range() const noexcept { return lo_ || hi_; }

    // Whether a row passes the bindings, with `range` the pattern's range column.
    bool accepts(const Schema& schema, std::optional<uint32_t> range, std::span<const lw::AnyVal> row) const;

private:
    ColumnSet eq_cols_;
    std::vector<std::pair<uint32_t, lw::AnyVal>> eqs_;
    std::optional<Bound> lo_;
    std::optional<Bound> hi_;
};

// Rows of a relation, row-major, with an arena for the values a cursor makes.
class RowBatch {
public:
    explicit RowBatch(uint32_t arity, uint32_t capacity = 1024);

    uint32_t arity() const noexcept { return arity_; }
    uint32_t size() const noexcept { return rows_; }
    uint32_t capacity() const noexcept { return capacity_; }
    bool empty() const noexcept { return rows_ == 0; }
    bool full() const noexcept { return rows_ >= capacity_; }

    std::span<const lw::AnyVal> row(uint32_t r) const noexcept {
        return {cells_.data() + size_t(r) * arity_, arity_};
    }
    const lw::AnyVal& at(uint32_t r, uint32_t c) const noexcept { return cells_[size_t(r) * arity_ + c]; }

    // A new row of nulls, to fill; a programming error when the batch is full.
    std::span<lw::AnyVal> append();

    // The batch's arena, for values a cursor makes (made on first use).
    lw::Arena& arena();

    // No rows, a fresh arena.
    void clear() noexcept;

private:
    uint32_t arity_;
    uint32_t capacity_;
    uint32_t rows_{};
    std::vector<lw::AnyVal> cells_;
    lw::WritCtr arena_;
};

// A stream of row batches.
class Cursor {
public:
    virtual ~Cursor() = default;

    // Clears `out` and fills it with the next rows; false when there are no
    // more (out is empty then). `out` is of the relation's arity.
    virtual bool next(RowBatch& out) = 0;
};

class Relation {
public:
    virtual ~Relation() = default;

    virtual const Schema& schema() const noexcept = 0;
    virtual std::span<const AccessPattern> patterns() const noexcept = 0;

    // A cursor of the rows that match the bindings. The bindings' eq columns are
    // the pattern's, a range only on its range column (a programming error
    // otherwise: check_bindings).
    virtual std::unique_ptr<Cursor> open(uint32_t pattern, const Bindings& b) const = 0;

    // A short name for messages.
    virtual std::string name() const { return "relation"; }

    // The first pattern with nothing bound, and no range.
    std::optional<uint32_t> scan_pattern() const noexcept;

    // Panics when `b` does not fit pattern `p`.
    void check_bindings(uint32_t p, const Bindings& b) const;
};

using RelationPtr = std::shared_ptr<const Relation>;

// Rows owned: every cell deep-copied into one document.
class RowSet {
public:
    explicit RowSet(uint32_t arity);

    uint32_t arity() const noexcept { return arity_; }
    size_t size() const noexcept { return arity_ ? cells_.size() / arity_ : 0; }
    std::span<const lw::AnyVal> row(size_t r) const noexcept { return {cells_.data() + r * arity_, arity_}; }

    // Copies the row's values into the set's document.
    void add(std::span<const lw::AnyVal> row);

private:
    uint32_t arity_;
    lw::WritCtr doc_;
    std::vector<lw::AnyVal> cells_;
};

// Every row of a cursor.
RowSet collect(Cursor& cursor, uint32_t arity);

// Every row of a pattern, opened with the bindings.
RowSet collect(const Relation& r, uint32_t pattern, const Bindings& b = {});

}
