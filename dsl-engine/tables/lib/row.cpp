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

#include <memoria/tables/row.hpp>
#include <memoria/tables/detail/writ_util.hpp>

#include <algorithm>

namespace memoria::tables {

namespace tc = lw::tc;

// ---------------------------------------------------------------------------
// RowView

const lw::Row* RowView::row_of(const lw::WritCtr& doc) noexcept
{
    return row_of(doc ? doc.root() : lw::AnyVal{});
}

const lw::Row* RowView::row_of(lw::AnyVal root) noexcept
{
    return lw::is_ref_of(root, tc::ROW) ? reinterpret_cast<const lw::Row*>(root.resolve()) : nullptr;
}

lw::AnyVal RowView::get(uint32_t id) const noexcept
{
    if (row_->contains(id)) {
        return row_->get(id);
    }
    const ColumnDef* c = type_->find(id);
    return c ? c->default_value() : lw::AnyVal{};
}

lw::AnyVal RowView::get(std::string_view name) const
{
    const ColumnDef* c = type_->find(name);
    if (!c) {
        panic("row type '{}' has no column '{}'", type_->name(), name);
    }
    return get(c->id);
}

Expected<void> RowView::check(const TableHeader* header) const
{
    const int64_t span = row_->span();
    for (int64_t id = 0; id < span; id++) {
        if (row_->contains(id) && !type_->find(uint32_t(id))) {
            return make_error(ErrorCode::CORRUPT_DATA, "a row of '{}' has column {}, which the type has not",
                              type_->name(), id);
        }
    }
    for (const auto& c: type_->columns()) {
        if (!c.live) {
            continue;
        }
        if (row_->contains(c.id)) {
            const lw::AnyVal v = row_->get(c.id);
            if (v.is_null() && !c.nullable) {
                return make_error(ErrorCode::CORRUPT_DATA, "column '{}' of a row of '{}' is null", c.name, type_->name());
            }
            if (!holds(c.type, v, header)) {
                return make_error(ErrorCode::CORRUPT_DATA, "column '{}' of a row of '{}' holds {}, not a {}",
                                  c.name, type_->name(), value_text(v), c.type.to_string());
            }
        }
        else if (!c.nullable && !c.has_default()) {
            return make_error(ErrorCode::CORRUPT_DATA, "a row of '{}' has no column '{}'", type_->name(), c.name);
        }
    }
    return {};
}

// ---------------------------------------------------------------------------
// RowBuilder

Expected<void> RowBuilder::set(uint32_t id, lw::AnyVal v)
{
    const ColumnDef* c = type_->find(id);
    if (!c) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "row type '{}' has no column {}", type_->name(), id);
    }
    if (!c->live) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "column '{}' of '{}' is dropped", c->name, type_->name());
    }
    if (v.is_null() && !c->nullable) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "column '{}' of '{}' is not nullable", c->name, type_->name());
    }
    if (!holds(c->type, v, header_)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "column '{}' of '{}' is a {}, not {}",
                          c->name, type_->name(), c->type.to_string(), value_text(v));
    }
    for (auto& [i, val]: values_) {
        if (i == id) {
            val = v;
            return {};
        }
    }
    values_.emplace_back(id, v);
    return {};
}

Expected<void> RowBuilder::set(std::string_view name, lw::AnyVal v)
{
    const ColumnDef* c = type_->find(name);
    if (!c) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "row type '{}' has no column '{}'", type_->name(), name);
    }
    return set(c->id, v);
}

Expected<lw::Row*> RowBuilder::build(lw::WritCtr& doc)
{
    for (const auto& c: type_->columns()) {
        if (c.live && !c.nullable && !c.has_default() &&
            std::none_of(values_.begin(), values_.end(), [&](const auto& e) { return e.first == c.id; })) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "column '{}' of '{}' is not set, and has no default",
                              c.name, type_->name());
        }
    }
    std::sort(values_.begin(), values_.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

    const int64_t span = values_.empty() ? 0 : int64_t(values_.back().first) + 1;
    const int64_t m = lw::Row::atoms_for_span(span);
    std::vector<uint64_t> words(size_t(m), 0);
    words[0] = uint64_t(span) << 48;
    for (const auto& [id, v]: values_) {
        words[size_t(lw::Row::atom_of(id))] |= lw::Row::bit_of(id);
    }
    LOGOS_TRY(auto* row, lw::Row::create(doc.arena(), words.data(), m));
    lw::AnyVal* slots = row->slots();
    for (size_t k = 0; k < values_.size(); k++) {
        LOGOS_TRY(auto c, detail::copy_into(doc, values_[k].second));
        slots[k] = c;
    }
    values_.clear();
    return row;
}

Expected<lw::WritCtr> RowBuilder::build_doc()
{
    LOGOS_TRY(auto doc, lw::WritCtr::make(512));
    LOGOS_TRY(auto* row, build(doc));
    doc.set_root(detail::ref_to(row));
    return doc;
}

}
