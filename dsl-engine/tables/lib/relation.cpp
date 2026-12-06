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

#include <memoria/tables/relation.hpp>
#include <memoria/tables/detail/writ_util.hpp>

namespace memoria::tables {

std::optional<uint32_t> Schema::column_index(std::string_view name) const noexcept
{
    for (uint32_t i = 0; i < columns.size(); i++) {
        if (columns[i].name == name) {
            return i;
        }
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Bindings

Bindings& Bindings::eq(uint32_t column, lw::AnyVal v)
{
    if (eq_cols_.contains(column)) {
        panic("column {} is bound twice", column);
    }
    eq_cols_.insert(column);
    eqs_.emplace_back(column, v);
    return *this;
}

lw::AnyVal Bindings::eq_value(uint32_t column) const
{
    for (const auto& [c, v]: eqs_) {
        if (c == column) {
            return v;
        }
    }
    panic("column {} is not bound", column);
}

bool Bindings::accepts(const Schema& schema, std::optional<uint32_t> range, std::span<const lw::AnyVal> row) const
{
    for (const auto& [c, v]: eqs_) {
        if (!value_equal(row[c], v)) {
            return false;
        }
    }
    if (!has_range()) {
        return true;
    }
    if (!range) {
        panic("bounds without a range column");
    }
    const lw::AnyVal& cell = row[*range];
    if (cell.is_null()) {
        return false;
    }
    const ColType& type = schema.columns[*range].type;
    if (lo_) {
        auto o = value_order(type, cell, lo_->value);
        if (!o || *o < 0 || (*o == 0 && !lo_->inclusive)) {
            return false;
        }
    }
    if (hi_) {
        auto o = value_order(type, cell, hi_->value);
        if (!o || *o > 0 || (*o == 0 && !hi_->inclusive)) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// RowBatch

RowBatch::RowBatch(uint32_t arity, uint32_t capacity): arity_(arity), capacity_(capacity ? capacity : 1)
{
    cells_.reserve(size_t(arity_) * capacity_);
}

std::span<lw::AnyVal> RowBatch::append()
{
    if (full()) {
        panic("a batch of {} rows is full", capacity_);
    }
    const size_t at = cells_.size();
    cells_.resize(at + arity_);
    rows_++;
    return {cells_.data() + at, arity_};
}

lw::Arena& RowBatch::arena()
{
    if (!arena_) {
        auto doc = lw::WritCtr::make(4096);
        if (!doc) {
            panic("a batch's arena: {}", doc.error());
        }
        arena_ = std::move(*doc);
    }
    return arena_.arena();
}

void RowBatch::clear() noexcept
{
    rows_ = 0;
    cells_.clear();
    arena_ = lw::WritCtr{};
}

// ---------------------------------------------------------------------------
// Relation

std::optional<uint32_t> Relation::scan_pattern() const noexcept
{
    const auto ps = patterns();
    for (uint32_t i = 0; i < ps.size(); i++) {
        if (ps[i].eq.empty() && !ps[i].range) {
            return i;
        }
    }
    return std::nullopt;
}

void Relation::check_bindings(uint32_t p, const Bindings& b) const
{
    const auto ps = patterns();
    if (p >= ps.size()) {
        panic("{} has no access pattern {}", name(), p);
    }
    if (b.eq_columns() != ps[p].eq) {
        panic("{}: pattern {} binds columns {:#x}, the bindings bind {:#x}",
              name(), p, ps[p].eq.bits(), b.eq_columns().bits());
    }
    if (b.has_range() && !ps[p].range) {
        panic("{}: pattern {} has no range", name(), p);
    }
}

// ---------------------------------------------------------------------------
// RowSet

RowSet::RowSet(uint32_t arity): arity_(arity) {}

void RowSet::add(std::span<const lw::AnyVal> row)
{
    if (row.size() != arity_) {
        panic("a row of {} cells in a set of arity {}", row.size(), arity_);
    }
    if (!doc_) {
        auto doc = lw::WritCtr::make(4096);
        if (!doc) {
            panic("a row set's document: {}", doc.error());
        }
        doc_ = std::move(*doc);
    }
    for (const auto& v: row) {
        auto c = detail::copy_into(doc_, v);
        if (!c) {
            panic("a row set: {}", c.error());
        }
        cells_.push_back(*c);
    }
}

RowSet collect(Cursor& cursor, uint32_t arity)
{
    RowSet set(arity);
    RowBatch batch(arity);
    while (cursor.next(batch)) {
        for (uint32_t r = 0; r < batch.size(); r++) {
            set.add(batch.row(r));
        }
    }
    return set;
}

RowSet collect(const Relation& r, uint32_t pattern, const Bindings& b)
{
    auto cursor = r.open(pattern, b);
    return collect(*cursor, r.schema().arity());
}

}
