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

#include <memoria/tables/types.hpp>
#include <memoria/core/tools/writ_keys.hpp>
#include <memoria/tables/row.hpp>

#include <logos/writ/object_array.hpp>
#include <logos/writ/object_map.hpp>
#include <logos/writ/semantics.hpp>
#include <logos/writ/stringify.hpp>
#include <logos/writ/type_codes.hpp>
#include <logos/writ/view.hpp>

namespace memoria::tables {

namespace tc = lw::tc;

std::string ColType::to_string() const
{
    switch (kind_) {
        case TypeKind::scalar:   return dt_->name;
        case TypeKind::array:    return "array<" + element().to_string() + ">";
        case TypeKind::map:      return "map<" + key().to_string() + ", " + value().to_string() + ">";
        case TypeKind::row:      return "row<" + std::to_string(row_) + ">";
        case TypeKind::relation: return "relation<" + std::to_string(row_) + ">";
        case TypeKind::any:      return "any";
    }
    return "?";
}

bool operator==(const ColType& a, const ColType& b) noexcept
{
    if (a.kind_ != b.kind_) {
        return false;
    }
    switch (a.kind_) {
        case TypeKind::scalar:   return a.dt_->type_hash == b.dt_->type_hash;
        case TypeKind::row:
        case TypeKind::relation: return a.row_ == b.row_;
        default:                 return a.args_ == b.args_;
    }
}

namespace {

const lw::ObjectArray* array_of(lw::AnyVal v) noexcept {
    return lw::is_ref_of(v, tc::ARRAY) ? reinterpret_cast<const lw::ObjectArray*>(v.resolve()) : nullptr;
}

bool row_holds(uint32_t r, lw::AnyVal v, const TableHeader* header) noexcept
{
    if (!lw::is_ref_of(v, tc::ROW)) {
        return false;
    }
    if (!header || r >= header->types().size()) {
        return header == nullptr;
    }
    const auto* row = reinterpret_cast<const lw::Row*>(v.resolve());
    return RowView(header->type(r), row).check(header).has_value();
}

}

bool holds(const ColType& type, lw::AnyVal v, const TableHeader* header) noexcept
{
    if (v.is_null()) {
        return true;
    }
    switch (type.kind()) {
        case TypeKind::scalar:
            return dt_holds(type.datatype(), v);
        case TypeKind::array: {
            const auto* a = array_of(v);
            if (!a) {
                return false;
            }
            for (uint64_t i = 0; i < a->size(); i++) {
                if (!holds(type.element(), a->get(i), header)) {
                    return false;
                }
            }
            return true;
        }
        case TypeKind::map: {
            if (!lw::is_ref_of(v, tc::MAP)) {
                return false;
            }
            // Writ's maps have string keys.
            if (!(type.key().is_scalar() && type.key().datatype().form == WritForm::STRING)) {
                return false;
            }
            bool ok = true;
            reinterpret_cast<const lw::ObjectMap*>(v.resolve())->for_each(
                [&](std::string_view, const lw::AnyVal& e) { ok = ok && holds(type.value(), e, header); });
            return ok;
        }
        case TypeKind::row:
            return row_holds(type.row_type(), v, header);
        case TypeKind::relation: {
            const auto* a = array_of(v);
            if (!a) {
                return false;
            }
            for (uint64_t i = 0; i < a->size(); i++) {
                const lw::AnyVal e = a->get(i);
                if (e.is_null() || !row_holds(type.row_type(), e, header)) {
                    return false;
                }
            }
            return true;
        }
        case TypeKind::any:
            return lw::writ_check(v);
    }
    return false;
}

bool value_equal(lw::AnyVal a, lw::AnyVal b) noexcept
{
    if (a.is_null() || b.is_null()) {
        return a.is_null() && b.is_null();
    }
    // Equal as ordered: Writ's equality takes an Interval by its bytes (1 mon
    // != 30 days, which the order makes equal) and a NaN as unequal to
    // itself (M-R8: an equality binding and a range over the same value
    // disagreed).
    if (auto order = writ_value_order(a, b)) {
        return *order == 0;
    }
    return lw::writ_equal(a, b);
}

std::optional<int> value_order(const ColType& type, lw::AnyVal a, lw::AnyVal b) noexcept
{
    if (a.is_null() || b.is_null()) {
        return a.is_null() ? (b.is_null() ? 0 : -1) : 1;
    }
    if (type.is_ordered()) {
        if (auto r = dt_compare(type.datatype(), a, b)) {
            return r;
        }
    }
    return lw::writ_order(a, b);
}

uint64_t value_hash(lw::AnyVal v) noexcept
{
    return v.is_null() ? 0 : writ_value_hash(v);    // agrees with value_equal (M-R8)
}

std::string value_text(lw::AnyVal v)
{
    if (v.is_null()) {
        return "null";
    }
    auto s = lw::try_stringify_value(v);
    return s ? *s : "<" + s.error() + ">";
}

}
