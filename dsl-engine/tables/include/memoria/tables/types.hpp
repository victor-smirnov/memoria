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

// The values and the column types of the table model (docs/sql-engine-design.md,
// sections 3.1, 3.6 and 3.8).
//
// A cell is a logos::writ::AnyVal: a scalar of up to 56 bits inline, or a
// self-relative reference into an arena that the cell's holder keeps (a batch, a
// row document). Values compare as Writ compares them (writ_equal, writ_order), an
// ordered scalar datatype by the catalog's dt_compare; a null equals a null and
// orders first (Datalog's reading; SQL's three-valued comparisons are the
// binder's).

#include <memoria/core/datatypes/catalog.hpp>

#include <logos/writ/any_val.hpp>

#include <bit>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

namespace memoria::tables {

namespace lw = logos::writ;

class TableHeader;

enum class TypeKind: uint8_t {
    scalar,     // a datatype of the catalog
    array,      // array<T>: a Writ array
    map,        // map<K, V>: a Writ map (string keys)
    row,        // row<R>: a nested Row, R a row type of the header
    relation,   // relation<R>: a collection of rows of R
    any,        // an untyped Writ value (jsonb)
};

// The type of a column: a scalar datatype, or a constructor over types.
class ColType {
public:
    ColType() = default;   // any

    static ColType scalar(const DatatypeDescr& dt) { ColType t(TypeKind::scalar); t.dt_ = &dt; return t; }

    template <typename DT>
    static ColType of() { return scalar(datatype_of<DT>()); }

    static ColType array(ColType element) {
        ColType t(TypeKind::array);
        t.args_.push_back(std::move(element));
        return t;
    }
    static ColType map(ColType key, ColType value) {
        ColType t(TypeKind::map);
        t.args_.push_back(std::move(key));
        t.args_.push_back(std::move(value));
        return t;
    }
    static ColType row(uint32_t row_type) { ColType t(TypeKind::row); t.row_ = row_type; return t; }
    static ColType relation(uint32_t row_type) { ColType t(TypeKind::relation); t.row_ = row_type; return t; }
    static ColType any() { return ColType(TypeKind::any); }

    TypeKind kind() const noexcept { return kind_; }
    bool is_scalar() const noexcept { return kind_ == TypeKind::scalar; }

    // Of a scalar.
    const DatatypeDescr& datatype() const noexcept { return *dt_; }
    // Of an array; of a map, the key and the value.
    const ColType& element() const noexcept { return args_[0]; }
    const ColType& key() const noexcept { return args_[0]; }
    const ColType& value() const noexcept { return args_[1]; }
    // Of a row or a relation: the index of its row type in the header.
    uint32_t row_type() const noexcept { return row_; }

    // Values of the type are ordered: an ordered scalar.
    bool is_ordered() const noexcept { return is_scalar() && dt_->has(DTCap::ORDERED); }

    // "BigInt", "array<Varchar>", "row<3>".
    std::string to_string() const;

    friend bool operator==(const ColType& a, const ColType& b) noexcept;

private:
    explicit ColType(TypeKind k) noexcept: kind_(k) {}

    TypeKind kind_{TypeKind::any};
    const DatatypeDescr* dt_{};
    uint32_t row_{};
    std::vector<ColType> args_;
};

// Whether `v` is a value of `type`: dt_holds for a scalar, an array of holding
// elements, a Row whose columns hold (`header` gives the row types; without one, a
// row or a relation holds any Row). A null holds every type: nullability is the
// column's, checked where the column is.
bool holds(const ColType& type, lw::AnyVal v, const TableHeader* header = nullptr) noexcept;

// Writ's equality; a null equals a null.
bool value_equal(lw::AnyVal a, lw::AnyVal b) noexcept;

// -1, 0 or 1: a null first, an ordered scalar by dt_compare, else by writ_order;
// nullopt for values with no order between them (maps, values of no type).
std::optional<int> value_order(const ColType& type, lw::AnyVal a, lw::AnyVal b) noexcept;

// Writ's hash; equal values hash equal.
uint64_t value_hash(lw::AnyVal v) noexcept;

// The text of a value, for messages: Writ's stringify, "null".
std::string value_text(lw::AnyVal v);

// A set of column positions (a relation has at most 64 columns).
class ColumnSet {
public:
    static constexpr uint32_t max_columns = 64;

    constexpr ColumnSet() noexcept = default;
    constexpr ColumnSet(std::initializer_list<uint32_t> cols) noexcept {
        for (auto c: cols) {
            insert(c);
        }
    }
    static constexpr ColumnSet from_bits(uint64_t bits) noexcept { ColumnSet s; s.bits_ = bits; return s; }

    constexpr void insert(uint32_t c) noexcept { bits_ |= uint64_t{1} << c; }
    constexpr bool contains(uint32_t c) const noexcept { return c < max_columns && ((bits_ >> c) & 1); }
    constexpr bool empty() const noexcept { return bits_ == 0; }
    constexpr uint32_t size() const noexcept { return static_cast<uint32_t>(std::popcount(bits_)); }
    constexpr bool subset_of(ColumnSet o) const noexcept { return (bits_ & ~o.bits_) == 0; }
    constexpr uint64_t bits() const noexcept { return bits_; }

    std::vector<uint32_t> indices() const {
        std::vector<uint32_t> r;
        for (auto b = bits_; b; b &= b - 1) {
            r.push_back(static_cast<uint32_t>(std::countr_zero(b)));
        }
        return r;
    }

    friend constexpr bool operator==(ColumnSet, ColumnSet) noexcept = default;

private:
    uint64_t bits_{};
};

}
