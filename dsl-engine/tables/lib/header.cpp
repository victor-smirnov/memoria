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

#include <memoria/tables/header.hpp>
#include <memoria/tables/detail/writ_util.hpp>

#include <logos/writ/object_array.hpp>
#include <logos/writ/object_map.hpp>
#include <logos/writ/row.hpp>
#include <logos/writ/type_codes.hpp>
#include <logos/writ/view.hpp>

#include <algorithm>

namespace memoria::tables {

namespace tc = lw::tc;

// ---------------------------------------------------------------------------
// RowType

std::vector<const ColumnDef*> RowType::live_columns() const
{
    std::vector<const ColumnDef*> r;
    for (const auto& c: columns_) {
        if (c.live) {
            r.push_back(&c);
        }
    }
    return r;
}

const ColumnDef* RowType::find(uint32_t id) const noexcept
{
    auto it = std::lower_bound(columns_.begin(), columns_.end(), id,
                               [](const ColumnDef& c, uint32_t i) { return c.id < i; });
    return it != columns_.end() && it->id == id ? &*it : nullptr;
}

const ColumnDef* RowType::find(std::string_view name) const noexcept
{
    for (const auto& c: columns_) {
        if (c.live && c.name == name) {
            return &c;
        }
    }
    return nullptr;
}

Expected<uint32_t> RowType::add_column(std::string_view name, ColType type, bool nullable, lw::AnyVal default_value)
{
    if (find(name)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "row type '{}' already has a column '{}'", name_, name);
    }
    if (next_id_ >= uint32_t(lw::Row::MAX_SPAN)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "row type '{}' has no column ids left", name_);
    }
    if (!holds(type, default_value)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the default {} of column '{}' is not a {}",
                          value_text(default_value), name, type.to_string());
    }
    ColumnDef c;
    c.id = next_id_++;
    c.name = std::string(name);
    c.type = std::move(type);
    c.nullable = nullable;
    LOGOS_TRY(c.default_doc, detail::own_value(default_value));
    columns_.push_back(std::move(c));
    return columns_.back().id;
}

Expected<void> RowType::drop_column(std::string_view name)
{
    for (auto& c: columns_) {
        if (c.live && c.name == name) {
            c.live = false;
            return {};
        }
    }
    return make_error(ErrorCode::NOT_FOUND, "row type '{}' has no column '{}'", name_, name);
}

Expected<uint32_t> RowType::change_type(std::string_view name, ColType type)
{
    const ColumnDef* old = find(name);
    if (!old) {
        return make_error(ErrorCode::NOT_FOUND, "row type '{}' has no column '{}'", name_, name);
    }
    const bool nullable = old->nullable;
    lw::WritCtr def = old->default_doc;
    const lw::AnyVal dv = def ? def.root() : lw::AnyVal{};
    const bool keep_default = holds(type, dv);
    LOGOS_TRY_VOID(drop_column(name));
    return add_column(name, std::move(type), nullable, keep_default ? dv : lw::AnyVal{});
}

// ---------------------------------------------------------------------------
// The codec

class HeaderCodec {
public:
    explicit HeaderCodec(lw::WritCtr& doc): doc_(doc), ar_(doc.arena()) {}

    Expected<lw::AnyVal> type(const ColType& t)
    {
        LOGOS_TRY(auto* a, lw::ObjectArray::create(ar_, 3));
        switch (t.kind()) {
            case TypeKind::scalar: {
                LOGOS_TRY_VOID(push_str(a, "scalar"));
                LOGOS_TRY(auto h, lw::box_in<uint64_t>(ar_, t.datatype().type_hash, tc::U64));
                LOGOS_TRY_VOID(a->push_back(h, ar_));
                break;
            }
            case TypeKind::array: {
                LOGOS_TRY_VOID(push_str(a, "array"));
                LOGOS_TRY(auto e, type(t.element()));
                LOGOS_TRY_VOID(a->push_back(e, ar_));
                break;
            }
            case TypeKind::map: {
                LOGOS_TRY_VOID(push_str(a, "map"));
                LOGOS_TRY(auto k, type(t.key()));
                LOGOS_TRY_VOID(a->push_back(k, ar_));
                LOGOS_TRY(auto v, type(t.value()));
                LOGOS_TRY_VOID(a->push_back(v, ar_));
                break;
            }
            case TypeKind::row:
            case TypeKind::relation: {
                LOGOS_TRY_VOID(push_str(a, t.kind() == TypeKind::row ? "row" : "relation"));
                LOGOS_TRY_VOID(a->push_back(detail::small_int(t.row_type()), ar_));
                break;
            }
            case TypeKind::any: {
                LOGOS_TRY_VOID(push_str(a, "any"));
                break;
            }
        }
        return detail::ref_to(a);
    }

    Expected<lw::AnyVal> row_type(const RowType& rt)
    {
        LOGOS_TRY(auto* m, lw::ObjectMap::create(ar_, 4));
        LOGOS_TRY(auto name, lw::make_str_in(ar_, rt.name()));
        LOGOS_TRY_VOID(m->put("name", name, ar_));
        LOGOS_TRY_VOID(m->put("next_id", detail::small_int(rt.next_id()), ar_));
        LOGOS_TRY(auto* cols, lw::ObjectArray::create(ar_, rt.columns().size() + 1));
        for (const auto& c: rt.columns()) {
            LOGOS_TRY(auto* cm, lw::ObjectMap::create(ar_, 8));
            LOGOS_TRY_VOID(cm->put("id", detail::small_int(c.id), ar_));
            LOGOS_TRY(auto cn, lw::make_str_in(ar_, c.name));
            LOGOS_TRY_VOID(cm->put("name", cn, ar_));
            LOGOS_TRY(auto ct, type(c.type));
            LOGOS_TRY_VOID(cm->put("type", ct, ar_));
            LOGOS_TRY_VOID(cm->put("nullable", detail::boolean(c.nullable), ar_));
            LOGOS_TRY_VOID(cm->put("live", detail::boolean(c.live), ar_));
            if (c.has_default()) {
                LOGOS_TRY(auto dv, detail::copy_into(doc_, c.default_value()));
                LOGOS_TRY_VOID(cm->put("default", dv, ar_));
            }
            LOGOS_TRY_VOID(cols->push_back(detail::ref_to(cm), ar_));
        }
        LOGOS_TRY_VOID(m->put("columns", detail::ref_to(cols), ar_));
        return detail::ref_to(m);
    }

    Expected<lw::AnyVal> ids(const std::vector<uint32_t>& ids)
    {
        LOGOS_TRY(auto* a, lw::ObjectArray::create(ar_, ids.size() + 1));
        for (auto id: ids) {
            LOGOS_TRY_VOID(a->push_back(detail::small_int(id), ar_));
        }
        return detail::ref_to(a);
    }

    Expected<void> header(const TableHeader& h)
    {
        LOGOS_TRY(auto* m, lw::ObjectMap::create(ar_, 16));
        LOGOS_TRY(auto schema, lw::make_str_in(ar_, TableHeaderSchema));
        LOGOS_TRY_VOID(m->put("schema", schema, ar_));
        LOGOS_TRY_VOID(m->put("version", detail::small_int(h.version), ar_));
        LOGOS_TRY(auto row, row_type(h.row()));
        LOGOS_TRY_VOID(m->put("row", row, ar_));

        LOGOS_TRY(auto* types, lw::ObjectArray::create(ar_, h.types().size() + 1));
        for (const auto& t: h.types()) {
            LOGOS_TRY(auto tv, row_type(t));
            LOGOS_TRY_VOID(types->push_back(tv, ar_));
        }
        LOGOS_TRY_VOID(m->put("types", detail::ref_to(types), ar_));

        LOGOS_TRY(auto pk, ids(h.primary_key));
        LOGOS_TRY_VOID(m->put("primary_key", pk, ar_));

        LOGOS_TRY(auto* uks, lw::ObjectArray::create(ar_, h.unique_keys.size() + 1));
        for (const auto& k: h.unique_keys) {
            LOGOS_TRY(auto kv, ids(k));
            LOGOS_TRY_VOID(uks->push_back(kv, ar_));
        }
        LOGOS_TRY_VOID(m->put("unique_keys", detail::ref_to(uks), ar_));

        LOGOS_TRY(auto* ords, lw::ObjectArray::create(ar_, h.orders.size() + 1));
        for (const auto& o: h.orders) {
            LOGOS_TRY(auto* ov, lw::ObjectArray::create(ar_, o.size() + 1));
            for (const auto& k: o) {
                LOGOS_TRY(auto* kv, lw::ObjectArray::create(ar_, 2));
                LOGOS_TRY_VOID(kv->push_back(detail::small_int(k.id), ar_));
                LOGOS_TRY_VOID(kv->push_back(detail::boolean(k.desc), ar_));
                LOGOS_TRY_VOID(ov->push_back(detail::ref_to(kv), ar_));
            }
            LOGOS_TRY_VOID(ords->push_back(detail::ref_to(ov), ar_));
        }
        LOGOS_TRY_VOID(m->put("orders", detail::ref_to(ords), ar_));

        LOGOS_TRY(auto rc, lw::box_in<uint64_t>(ar_, h.row_count, tc::U64));
        LOGOS_TRY_VOID(m->put("row_count", rc, ar_));

        doc_.set_root(detail::ref_to(m));
        return {};
    }

    // ---- decoding

    static Expected<ColType> read_type(lw::AnyVal v, size_t row_types, int depth = 0)
    {
        const auto* a = detail::array_of(v);
        if (!a || a->size() == 0 || depth > 64) {
            return make_error(ErrorCode::CORRUPT_DATA, "a column type is not a type: {}", value_text(v));
        }
        const auto kind = detail::str_of(a->get(0));
        auto arg = [&](uint64_t i) -> Expected<ColType> {
            if (i >= a->size()) {
                return make_error(ErrorCode::CORRUPT_DATA, "type {} misses an argument", value_text(v));
            }
            return read_type(a->get(i), row_types, depth + 1);
        };
        if (kind == "scalar" && a->size() == 2) {
            auto h = detail::u64_of(a->get(1));
            const DatatypeDescr* dt = h ? find_datatype(*h) : nullptr;
            if (!dt) {
                return make_error(ErrorCode::CORRUPT_DATA, "type {} names no datatype of the catalog", value_text(v));
            }
            return ColType::scalar(*dt);
        }
        if (kind == "array" && a->size() == 2) {
            LOGOS_TRY(auto e, arg(1));
            return ColType::array(std::move(e));
        }
        if (kind == "map" && a->size() == 3) {
            LOGOS_TRY(auto k, arg(1));
            LOGOS_TRY(auto e, arg(2));
            return ColType::map(std::move(k), std::move(e));
        }
        if ((kind == "row" || kind == "relation") && a->size() == 2) {
            auto r = detail::u64_of(a->get(1));
            if (!r || *r >= row_types) {
                return make_error(ErrorCode::CORRUPT_DATA, "type {} refers to no row type", value_text(v));
            }
            return kind == "row" ? ColType::row(uint32_t(*r)) : ColType::relation(uint32_t(*r));
        }
        if (kind == "any" && a->size() == 1) {
            return ColType::any();
        }
        return make_error(ErrorCode::CORRUPT_DATA, "a column type is not a type: {}", value_text(v));
    }

    static Expected<RowType> read_row_type(lw::AnyVal v, size_t row_types)
    {
        const auto* m = detail::map_of(v);
        if (!m) {
            return make_error(ErrorCode::CORRUPT_DATA, "a row type is not a map: {}", value_text(v));
        }
        auto name = detail::str_of(m->get("name"));
        auto next_id = detail::u64_of(m->get("next_id"));
        const auto* cols = detail::array_of(m->get("columns"));
        if (!name || !next_id || !cols) {
            return make_error(ErrorCode::CORRUPT_DATA, "a row type misses its name, next_id or columns");
        }
        RowType rt{std::string(*name)};
        rt.next_id_ = uint32_t(*next_id);
        for (uint64_t i = 0; i < cols->size(); i++) {
            const auto* cm = detail::map_of(cols->get(i));
            if (!cm) {
                return make_error(ErrorCode::CORRUPT_DATA, "column {} of row type '{}' is not a map", i, *name);
            }
            auto id = detail::u64_of(cm->get("id"));
            auto cname = detail::str_of(cm->get("name"));
            auto nullable = detail::bool_of(cm->get("nullable"));
            auto live = detail::bool_of(cm->get("live"));
            if (!id || !cname || !nullable || !live) {
                return make_error(ErrorCode::CORRUPT_DATA, "column {} of row type '{}' misses a field", i, *name);
            }
            if (*id >= *next_id || (!rt.columns_.empty() && *id <= rt.columns_.back().id)) {
                return make_error(ErrorCode::CORRUPT_DATA, "column '{}' of row type '{}' has id {} out of order",
                                  *cname, *name, *id);
            }
            if (*live && rt.find(*cname)) {
                return make_error(ErrorCode::CORRUPT_DATA, "row type '{}' has two live columns '{}'", *name, *cname);
            }
            ColumnDef c;
            c.id = uint32_t(*id);
            c.name = std::string(*cname);
            MEMORIA_TRY_CONTEXT(c.type, read_type(cm->get("type"), row_types), "column '{}'", *cname);
            c.nullable = *nullable;
            c.live = *live;
            const lw::AnyVal dv = cm->get("default");
            if (!dv.is_null()) {
                if (!holds(c.type, dv)) {
                    return make_error(ErrorCode::CORRUPT_DATA, "the default of column '{}' is not a {}",
                                      *cname, c.type.to_string());
                }
                LOGOS_TRY(c.default_doc, detail::own_value(dv));
            }
            rt.columns_.push_back(std::move(c));
        }
        return rt;
    }

    static Expected<std::vector<uint32_t>> read_ids(lw::AnyVal v, const RowType& rt)
    {
        const auto* a = detail::array_of(v);
        if (!a) {
            return make_error(ErrorCode::CORRUPT_DATA, "a list of column ids is not an array");
        }
        std::vector<uint32_t> r;
        for (uint64_t i = 0; i < a->size(); i++) {
            auto id = detail::u64_of(a->get(i));
            if (!id || !rt.find(uint32_t(*id))) {
                return make_error(ErrorCode::CORRUPT_DATA, "{} is not a column id of '{}'",
                                  value_text(a->get(i)), rt.name());
            }
            r.push_back(uint32_t(*id));
        }
        return r;
    }

    static Expected<TableHeader> read(const lw::WritCtr& doc)
    {
        const auto* m = detail::map_of(doc.root());
        if (!m || detail::str_of(m->get("schema")) != TableHeaderSchema) {
            return make_error(ErrorCode::CORRUPT_DATA, "the document is not a table header ({})", TableHeaderSchema);
        }
        const auto* types = detail::array_of(m->get("types"));
        auto version = detail::u64_of(m->get("version"));
        auto row_count = detail::u64_of(m->get("row_count"));
        if (!types || !version || !row_count) {
            return make_error(ErrorCode::CORRUPT_DATA, "the table header misses its types, version or row_count");
        }
        const size_t nt = types->size();
        MEMORIA_TRY_CONTEXT(auto row, read_row_type(m->get("row"), nt), "the table's row type");
        TableHeader h;
        h.row_ = std::move(row);
        for (uint64_t i = 0; i < nt; i++) {
            MEMORIA_TRY_CONTEXT(auto t, read_row_type(types->get(i), nt), "row type {}", i);
            h.types_.push_back(std::move(t));
        }
        h.version = uint32_t(*version);
        h.row_count = *row_count;
        MEMORIA_TRY_CONTEXT(h.primary_key, read_ids(m->get("primary_key"), h.row_), "the primary key");
        const auto* uks = detail::array_of(m->get("unique_keys"));
        const auto* ords = detail::array_of(m->get("orders"));
        if (!uks || !ords) {
            return make_error(ErrorCode::CORRUPT_DATA, "the table header misses its unique_keys or orders");
        }
        for (uint64_t i = 0; i < uks->size(); i++) {
            MEMORIA_TRY_CONTEXT(auto k, read_ids(uks->get(i), h.row_), "unique key {}", i);
            h.unique_keys.push_back(std::move(k));
        }
        for (uint64_t i = 0; i < ords->size(); i++) {
            const auto* o = detail::array_of(ords->get(i));
            if (!o) {
                return make_error(ErrorCode::CORRUPT_DATA, "order {} is not an array", i);
            }
            std::vector<SortKeyId> order;
            for (uint64_t j = 0; j < o->size(); j++) {
                const auto* k = detail::array_of(o->get(j));
                auto id = k && k->size() == 2 ? detail::u64_of(k->get(0)) : std::nullopt;
                auto desc = k && k->size() == 2 ? detail::bool_of(k->get(1)) : std::nullopt;
                if (!id || !desc || !h.row_.find(uint32_t(*id))) {
                    return make_error(ErrorCode::CORRUPT_DATA, "key {} of order {} is not [column id, desc]", j, i);
                }
                order.push_back(SortKeyId{uint32_t(*id), *desc});
            }
            h.orders.push_back(std::move(order));
        }
        return h;
    }

private:
    Expected<void> push_str(lw::ObjectArray* a, std::string_view s)
    {
        LOGOS_TRY(auto v, lw::make_str_in(ar_, s));
        return a->push_back(v, ar_);
    }

    lw::WritCtr& doc_;
    lw::Arena& ar_;
};

Expected<lw::WritCtr> encode(const TableHeader& header)
{
    LOGOS_TRY(auto doc, lw::WritCtr::make());
    HeaderCodec codec(doc);
    LOGOS_TRY_VOID(codec.header(header));
    return doc;
}

Expected<TableHeader> decode(const lw::WritCtr& doc)
{
    return HeaderCodec::read(doc);
}

}
