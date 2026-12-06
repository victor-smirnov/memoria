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

// A row read with its row type (RowView), and a row written against it
// (RowBuilder); docs/sql-engine-design.md, 3.6 and 3.8.

#include <memoria/tables/header.hpp>

#include <logos/writ/row.hpp>

#include <string_view>
#include <vector>

namespace memoria::tables {

// A Row with its row type. Borrowed: the row's document and the row type outlive
// the view.
class RowView {
public:
    RowView(const RowType& type, const lw::Row* row) noexcept: type_(&type), row_(row) {}

    // The row of a document whose root is a Row; nullptr otherwise.
    static const lw::Row* row_of(const lw::WritCtr& doc) noexcept;
    // Of a root: an image's read in place (writ_image_root).
    static const lw::Row* row_of(lw::AnyVal root) noexcept;

    const lw::Row* row() const noexcept { return row_; }
    const RowType& type() const noexcept { return *type_; }

    // The row has a slot for the column (a present null too).
    bool is_present(uint32_t id) const noexcept { return row_->contains(id); }

    // The column's value: absent, its default (null when it has none).
    lw::AnyVal get(uint32_t id) const noexcept;

    // The live column of the name; a programming error if there is none.
    lw::AnyVal get(std::string_view name) const;

    // Every present column holds its type, every live non-nullable column without
    // a default is present and not null. An error names the column.
    Expected<void> check(const TableHeader* header = nullptr) const;

private:
    const RowType* type_;
    const lw::Row* row_;
};

// Writes a row of a row type. set() checks a value against its column (known and
// live, of the type, nullability) and keeps it until build(), which copies the
// values into the target document; the values' documents live until then.
class RowBuilder {
public:
    explicit RowBuilder(const RowType& type, const TableHeader* header = nullptr):
        type_(&type), header_(header) {}

    Expected<void> set(uint32_t id, lw::AnyVal v);
    Expected<void> set(std::string_view name, lw::AnyVal v);

    // The row, in `doc`'s arena (not its root). Errors: a live non-nullable column
    // without a default is not set. The builder is empty after a build.
    Expected<lw::Row*> build(lw::WritCtr& doc);

    // A new document whose root is the row.
    Expected<lw::WritCtr> build_doc();

    void clear() noexcept { values_.clear(); }

private:
    const RowType* type_;
    const TableHeader* header_;
    // (id, value) in the order set; a later set of an id replaces it.
    std::vector<std::pair<uint32_t, lw::AnyVal>> values_;
};

}
