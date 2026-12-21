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

// A table's header (docs/sql-engine-design.md, 3.6 and 3.8): the row types, the
// keys, the orders and the source's facts. A row is a Writ document whose root is
// a Row (logos/writ/row.hpp); the header says what its columns are.
//
// Column ids are monotone and never reused: a dropped column stays, dead; a change
// of a column's type gives it a new id. A row written before a column existed has
// no presence bit for it and reads as the column's default, so a schema change
// rewrites no row.
//
// The header's document is a string-keyed Writ map (encode, decode):
//   { schema: "memoria.table.v1", version: 1,
//     row: <row type>, types: [<row type>...],
//     primary_key: [id...], unique_keys: [[id...]...],
//     orders: [[[id, desc]...]...], row_count: n }
//   <row type> = { name: s, next_id: n, columns: [{id, name, type, nullable, live,
//                  default?}...] }
//   <type>     = ["scalar", type_hash] | ["array", T] | ["map", K, V] | ["row", r]
//              | ["relation", r] | ["any"]

#include <memoria/tables/types.hpp>

#include <memoria/core/error.hpp>

#include <logos/writ/document.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::tables {

inline constexpr std::string_view TableHeaderSchema = "memoria.table.v1";

// A column of a row type.
struct ColumnDef {
    uint32_t id{};
    std::string name;
    ColType type;
    bool nullable{true};
    bool live{true};
    // The value of the column in a row that does not have it: the root of its
    // own document; no document, null.
    lw::WritCtr default_doc;

    lw::AnyVal default_value() const noexcept { return default_doc ? default_doc.root() : lw::AnyVal{}; }
    bool has_default() const noexcept { return default_doc && !default_doc.root().is_null(); }
};

// A row type: a table's, or a named composite type of the header.
class RowType {
public:
    RowType() = default;
    explicit RowType(std::string name): name_(std::move(name)) {}

    const std::string& name() const noexcept { return name_; }

    // Every column, dead ones too, in id order.
    const std::vector<ColumnDef>& columns() const noexcept { return columns_; }
    uint32_t next_id() const noexcept { return next_id_; }

    // The live columns, in id order: a relation's columns.
    std::vector<const ColumnDef*> live_columns() const;

    const ColumnDef* find(uint32_t id) const noexcept;
    // The live column of the name.
    const ColumnDef* find(std::string_view name) const noexcept;

    // A new column; its id. Errors: a live column of the name exists; a default
    // the type does not hold. The default is copied.
    Expected<uint32_t> add_column(std::string_view name, ColType type, bool nullable = true,
                                  lw::AnyVal default_value = {});

    // The column becomes dead; rows keep its values, unread.
    Expected<void> drop_column(std::string_view name);

    // The column gets a new id of the new type; the old one becomes dead. The
    // default is kept if the new type holds it.
    Expected<uint32_t> change_type(std::string_view name, ColType type);

private:
    friend class HeaderCodec;

    std::string name_;
    std::vector<ColumnDef> columns_;
    uint32_t next_id_{};
};

struct SortKeyId {
    uint32_t id{};
    bool desc{};
    friend bool operator==(const SortKeyId&, const SortKeyId&) = default;
};

class TableHeader {
public:
    TableHeader() = default;
    explicit TableHeader(std::string name): row_(std::move(name)) {}

    // The table's row type.
    RowType& row() noexcept { return row_; }
    const RowType& row() const noexcept { return row_; }

    // The named row types, which row<R> and relation<R> index.
    const std::vector<RowType>& types() const noexcept { return types_; }
    RowType& type(uint32_t r) noexcept { return types_[r]; }
    const RowType& type(uint32_t r) const noexcept { return types_[r]; }
    uint32_t add_type(RowType t) { types_.push_back(std::move(t)); return static_cast<uint32_t>(types_.size() - 1); }

    // Column ids of the table's row type.
    std::vector<uint32_t> primary_key;
    std::vector<std::vector<uint32_t>> unique_keys;
    std::vector<std::vector<SortKeyId>> orders;

    uint64_t row_count{};
    uint32_t version{1};

private:
    friend class HeaderCodec;

    RowType row_;
    std::vector<RowType> types_;
};

// The header as a Writ document, and back. decode() checks what it reads:
// the schema tag, the shapes, the datatypes (by the catalog), the references to
// row types and column ids; an error is CORRUPT_DATA with what was wrong.
Expected<lw::WritCtr> encode(const TableHeader& header);
Expected<TableHeader> decode(const lw::WritCtr& doc);

}
