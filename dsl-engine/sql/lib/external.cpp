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

// External relations (docs/sql-engine-design.md 6.5, R3): a relation of the
// table model read as a table, opened by an access pattern with bindings.

#include "engine.hpp"
#include "temporal_cells.hpp"

#include <memoria/sql/array.hpp>

#include <memoria/tables/relation.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/datatypes/catalog.hpp>

#include <logos/writ/typed_array.hpp>

#include <format>

namespace memoria::sql {

namespace {

namespace lw = logos::writ;

// The SQL type of a column of the table model; nullopt: not readable.
std::optional<SqlType> sql_type_of(const tables::ColType& t)
{
    if (t.kind() == tables::TypeKind::any) {
        return SqlType{TypeId::text};   // bytes as their hex text (\x...)
    }
    if (!t.is_scalar()) {
        return std::nullopt;
    }
    const auto* dt = &t.datatype();
    if (dt == &datatype_of<BigInt>()) return SqlType{TypeId::int8};
    if (dt == &datatype_of<Integer>()) return SqlType{TypeId::int4};
    if (dt == &datatype_of<SmallInt>()) return SqlType{TypeId::int2};
    if (dt == &datatype_of<Boolean>()) return SqlType{TypeId::boolean};
    if (auto t = temporal_type_of(*dt)) return SqlType{*t};   // C18
    if (dt == &datatype_of<Double>()) return SqlType{TypeId::float8};
    if (dt == &datatype_of<Varchar>()) return SqlType{TypeId::text};
    return std::nullopt;
}

// A cell as a value of the column's type; strings are views into the batch.
Value value_of(lw::AnyVal a, SqlType t, TextPool& pool)
{
    lw::Object o(a, nullptr);
    if (o.is_null()) {
        return Value::null_of(t.id);
    }
    switch (t.id) {
        case TypeId::int2: case TypeId::int4: case TypeId::int8: case TypeId::oid: case TypeId::xid:
            if (auto i = o.as_i64()) return Value::of_int(t.id, *i);
            break;
        case TypeId::boolean:
            if (auto b = o.as_bool()) return Value::of_bool(*b);
            break;
        case TypeId::date: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz:
            if (auto v = temporal_value(a, t.id)) return Value::of_int(t.id, *v);
            break;
        case TypeId::float4:
        case TypeId::float8:
            if (auto d = o.as_f64()) return Value::of_float(t.id, *d);
            if (auto i = o.as_i64()) return Value::of_float(t.id, double(*i));
            break;
        default:
            // The catalog's name, arrays and reg types: their bytes, of their type.
            if (auto s = o.as_str()) {
                const bool own = t.id == TypeId::name || t.id == TypeId::array || is_reg(t.id);
                return Value::of_text(own ? t.id : TypeId::text, *s);
            }
            if (lw::is_ref_of(a, lw::tc::ARRAY_U8)) {
                const auto* arr = reinterpret_cast<const lw::ArrayU8*>(a.resolve());
                static constexpr char hex[] = "0123456789abcdef";
                std::string r = "\\x";
                for (uint64_t i = 0; i < arr->size(); i++) {
                    const uint8_t x = arr->get(i);
                    r.push_back(hex[x >> 4]);
                    r.push_back(hex[x & 15]);
                }
                return Value::of_text(TypeId::text, pool.keep(std::move(r)));
            }
            break;
    }
    return Value::null_of(t.id);
}

// A binding's value as a cell of the column's type.
Expected<lw::AnyVal> cell_of(const Value& v, SqlType t, lw::Arena& arena)
{
    if (v.null) {
        return lw::AnyVal{};
    }
    switch (t.id) {
        case TypeId::int2: case TypeId::int4: case TypeId::int8: case TypeId::oid: case TypeId::xid: return ::memoria::detail::dt_make_int(arena, v.i);
        case TypeId::boolean: return lw::AnyVal::pod_bool(v.b, uint8_t(lw::tc::WA_BOOL));
        case TypeId::date: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz:
            return temporal_cell(arena, t.id, v.i);
        case TypeId::float8: return ::memoria::detail::dt_make_f64(arena, v.f);
        default: return ::memoria::detail::dt_make_str(arena, v.s);
    }
}

}

Expected<std::shared_ptr<External>> make_external(std::string name, std::shared_ptr<const tables::Relation> rel)
{
    auto e = std::make_shared<External>();
    e->name = std::move(name);
    const auto& schema = rel->schema();
    for (const auto& c: schema.columns) {
        auto t = sql_type_of(c.type);
        if (!t) {
            return sql_error("0A000", std::format("column \"{}\" of relation \"{}\" is of type {}, which SQL does not read",
                                                  c.name, e->name, c.type.to_string()));
        }
        e->types.push_back(*t);
        e->cols.push_back(c.name);
    }
    if (rel->patterns().empty()) {
        return sql_error("0A000", std::format("relation \"{}\" has no access pattern", e->name));
    }
    e->rel = std::move(rel);
    return e;
}

// The external relation of `p` opened with its bindings evaluated on `row`, each
// of its rows given to sink.
int32_t scan_pattern_of(const External& e)
{
    int32_t best = -1;
    const auto ps = e.rel->patterns();
    for (size_t i = 0; i < ps.size(); i++) {
        if (ps[i].eq.empty() && (best < 0 || ps[i].cost < ps[size_t(best)].cost)) best = int32_t(i);
    }
    return best;
}

Expected<bool> run_external(const Plan& p, RowRef row, Ctx& ctx, const std::function<Expected<bool> (RowRef)>& sink)
{
    const External& e = *p.ext;
    if (p.pattern < 0) {
        std::string need;
        for (const auto& ap: e.rel->patterns()) {
            std::string cols;
            for (auto c: ap.eq.indices()) cols += (cols.empty() ? "" : ", ") + e.cols[c];
            need += (need.empty() ? "" : "; or ") + cols;
        }
        return sql_error("0A000", std::format("relation \"{}\" is read with its columns {} equal to values known before it "
                                              "(constants, parameters or the columns of what it is joined to)", e.name, need));
    }
    LOGOS_TRY(auto doc, lw::WritCtr::make(256));
    tables::Bindings b;
    for (size_t i = 0; i < p.bind_cols.size(); i++) {
        LOGOS_TRY(auto v, eval(*p.exprs[i], row, ctx));
        const uint32_t c = p.bind_cols[i];
        LOGOS_TRY(auto a, cell_of(v, e.types[c], doc.arena()));
        b.eq(c, a);
    }
    SessionScope scope(ctx.session, ctx.st);
    LOGOS_TRY(auto cursor, catch_as_error([&]{ return e.rel->open(uint32_t(p.pattern), b); }));
    const uint32_t arity = uint32_t(e.types.size());
    tables::RowBatch batch(arity, 256);
    Row out(arity);
    for (;;) {
        LOGOS_TRY(bool more, catch_as_error([&]{ return cursor->next(batch); }));
        if (!more) break;
        for (uint32_t r = 0; r < batch.size(); r++) {
            // A row's strings released after its sink (docs/sql-work-mem.md, W1).
            const size_t mark = ctx.pool.mark();
            for (uint32_t c = 0; c < arity; c++) {
                out[c] = value_of(batch.at(r, c), e.types[c], ctx.pool);
                // An array's bytes from the relation are checked before
                // ArrayView reads them without bounds (M-R18).
                if (out[c].type == TypeId::array && !out[c].null && !valid_array(out[c].s)) {
                    return make_error(ErrorCode::CORRUPT_DATA, "column {} of an external relation is not an array's bytes", c);
                }
            }
            LOGOS_TRY(bool m, sink(out));
            if (ctx.release_rows) ctx.pool.release(mark);
            if (!m) return false;
        }
    }
    return true;
}

}
