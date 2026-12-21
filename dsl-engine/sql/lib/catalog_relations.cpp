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

// pg_catalog's and information_schema's relations (docs/sql-tables-design.md,
// T7, T-c4): external relations whose rows are the catalog's as it is when
// they are opened. PostgreSQL's names, columns and types, a subset of them:
// what drivers read (docs/sql-pg-compat-design.md, P5). One role (OID 10, a
// superuser), no ACLs, no comments.

#include "varbit_types.hpp"
#include "engine.hpp"
#include <memoria/sql/enum.hpp>
#include <memoria/sql/range.hpp>
#include <memoria/sql/collation.hpp>
#include "settings.hpp"
#include "ts_objects.hpp"
#include "temporal_cells.hpp"
#include <memoria/sql/parser.hpp>

#include <unordered_map>
#include <unordered_set>
#include <memoria/sql/array.hpp>

#include <memoria/tables/relation.hpp>
#include <memoria/core/datatypes/catalog.hpp>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <variant>

namespace memoria::sql {

namespace {

namespace lw = logos::writ;

using Cell = std::variant<std::monostate, int64_t, std::string, bool, double>;
using CRow = std::vector<Cell>;
using CRows = std::vector<CRow>;

// The session a statement reading the catalog runs in (pg_settings): set by
// run_external around a relation's open().
thread_local const Session* tls_session = nullptr;
thread_local Storage* tls_storage = nullptr;

// The columns' types: PostgreSQL's; i2vec and oidvec its int2vector and
// oidvector (docs/sql-pg-dump-design.md, 2), their cells int2[] and oid[].
// PB5: f8, xid, interval, f4v (real[]) for the statistics views.
enum class CT: uint8_t { i8, i4, i2, f4, text, boolean, oid, name, chr, regproc, i2v, oidv, textv, tstz, regtypev, regtype, aclv, f8, xid, interval, f4v,
                       i2vec, oidvec };

struct Col {
    const char* name;
    CT type;
    Cell pad{};   // a row shorter than the columns: this column's value (NULL)
};

tables::ColType col_type(CT t)
{
    switch (t) {
        case CT::i8: case CT::oid: case CT::xid: return tables::ColType::of<BigInt>();
        case CT::i4: return tables::ColType::of<Integer>();
        case CT::i2: return tables::ColType::of<SmallInt>();
        case CT::f4: case CT::f8: return tables::ColType::of<Double>();
        case CT::boolean: return tables::ColType::of<Boolean>();
        case CT::tstz: return tables::ColType::of<TimestampWithTZ>();
        default: break;
    }
    return tables::ColType::of<Varchar>();
}

SqlType sql_type(CT t)
{
    switch (t) {
        case CT::i8: return SqlType{TypeId::int8};
        case CT::i4: return SqlType{TypeId::int4};
        case CT::i2: return SqlType{TypeId::int2};
        case CT::f4: return SqlType{TypeId::float4};
        case CT::f8: return SqlType{TypeId::float8};
        case CT::xid: return SqlType{TypeId::xid};
        case CT::interval: return SqlType{TypeId::interval};
        case CT::f4v: return SqlType::array_of(SqlType{TypeId::float4});
        case CT::boolean: return SqlType{TypeId::boolean};
        case CT::oid: return SqlType{TypeId::oid};
        case CT::name: return SqlType{TypeId::name};
        case CT::regproc: return SqlType{TypeId::regproc};
        case CT::regtype: return SqlType{TypeId::regtype};
        case CT::i2v: return SqlType::array_of(SqlType{TypeId::int2});
        case CT::oidv: return SqlType::array_of(SqlType{TypeId::oid});
        case CT::i2vec: return SqlType::vector_of(TypeId::int2);
        case CT::oidvec: return SqlType::vector_of(TypeId::oid);
        case CT::textv: return SqlType::array_of(SqlType{TypeId::text});
        case CT::tstz: return SqlType{TypeId::timestamptz};
        case CT::regtypev: return SqlType::array_of(SqlType{TypeId::regtype});
        case CT::aclv: return SqlType::array_of(SqlType{TypeId::aclitem});
        case CT::chr: return SqlType{TypeId::char_};   // G9: PostgreSQL's "char" columns
        case CT::text: break;
    }
    return SqlType{TypeId::text};
}

lw::AnyVal made(Expected<lw::AnyVal> v)
{
    if (!v) {
        std::abort();   // the batch's arena: out of memory
    }
    return *v;
}

class CatalogCursor final: public tables::Cursor {
    std::vector<CRow> rows_;
    size_t at_{};
    std::vector<CT> types_;

public:
    CatalogCursor(std::vector<CRow> rows, std::vector<CT> types): rows_(std::move(rows)), types_(std::move(types)) {}

    bool next(tables::RowBatch& out) override
    {
        out.clear();
        while (at_ < rows_.size() && !out.full()) {
            const auto& r = rows_[at_++];
            auto cells = out.append();
            for (size_t c = 0; c < r.size(); c++) {
                const Cell& v = r[c];
                if (auto i = std::get_if<int64_t>(&v)) {
                    cells[c] = types_[c] == CT::tstz ? made(temporal_cell(out.arena(), TypeId::timestamptz, *i))
                                                     : made(memoria::detail::dt_make_int(out.arena(), *i));
                }
                else if (auto s = std::get_if<std::string>(&v)) {
                    if (types_[c] == CT::i2vec || types_[c] == CT::oidvec) {
                        const auto vec = array_as_vector(*s);
                        cells[c] = made(memoria::detail::dt_make_str(out.arena(), vec ? *vec : *s));
                    }
                    else cells[c] = made(memoria::detail::dt_make_str(out.arena(), *s));
                }
                else if (auto b = std::get_if<bool>(&v)) cells[c] = lw::AnyVal::pod_bool(*b, uint8_t(lw::tc::WA_BOOL));
                else if (auto d = std::get_if<double>(&v)) cells[c] = made(memoria::detail::dt_make_f64(out.arena(), *d));
                else cells[c] = lw::AnyVal{};
            }
        }
        return !out.empty();
    }
};

class CatalogRelation final: public tables::Relation {
    std::string name_;
    tables::Schema schema_;
    std::vector<tables::AccessPattern> patterns_;
    std::function<std::vector<CRow>()> rows_;
    std::vector<CT> types_;

public:
    CatalogRelation(std::string name, std::initializer_list<Col> cols, std::function<std::vector<CRow>()> rows):
        name_(std::move(name)), rows_(std::move(rows))
    {
        for (const auto& c: cols) {
            schema_.columns.push_back(tables::Column{c.name, col_type(c.type), true});
            types_.push_back(c.type);
        }
        tables::AccessPattern scan;
        scan.cost = 100;
        scan.rows = 100;
        patterns_.push_back(scan);
    }

    const tables::Schema& schema() const noexcept override { return schema_; }
    std::span<const tables::AccessPattern> patterns() const noexcept override { return patterns_; }

    std::unique_ptr<tables::Cursor> open(uint32_t pattern, const tables::Bindings& b) const override
    {
        check_bindings(pattern, b);
        return std::make_unique<CatalogCursor>(rows_(), types_);
    }

    std::string name() const override { return name_; }
};

// The one role: PostgreSQL's bootstrap superuser's OID.
constexpr int64_t RoleOid = 10;

Cell reg(uint32_t oid, std::string_view name)
{
    return oid ? make_reg(oid, name) : make_reg(0, "-");
}

// G7: an object's owner's OID (10: the bootstrap superuser's).
int64_t owner_oid(Storage& st, uint64_t rid)
{
    const uint64_t o = st.owner_of(rid);
    return int64_t(st.role_oid(o));
}

// G7b: a role's name in an ACL (0 the bootstrap superuser's; the public
// schema's owner when it has none, pg_database_owner).
std::string acl_role(Storage& st, uint64_t rid, bool db_owner = false)
{
    if (!rid) {
        if (db_owner) return "pg_database_owner";
        std::string l = tls_session ? tls_session->login_user() : std::string("memoria");
        return st.bootstrap_name(l);
    }
    auto r = st.role_by_rid(rid);
    return r ? r->name : std::to_string(rid);
}

Cell acl_cell(Storage& st, const std::vector<AclItem>& items, bool db_owner = false)
{
    ArrayBuilder b(TypeId::aclitem);
    std::vector<std::string> texts;
    texts.reserve(items.size());
    for (const auto& a: items) texts.push_back(aclitem_text(a, [&](uint64_t r) { return acl_role(st, r, db_owner); }));
    for (const auto& t: texts) b.push(Value::of_text(TypeId::aclitem, t));
    return std::move(b).finish();
}

// An object's ACL as its catalog's column shows it: none (its defaults) NULL;
// the public schema's PostgreSQL's ({pg_database_owner=UC/..., =U/...}).
Cell obj_acl_cell(Storage& st, uint64_t rid)
{
    auto a = st.acl_of(rid);
    const bool pub = !st.owner_of(rid) && st.schema_oid("public") == std::optional<uint64_t>(rid);
    if (a && a->obj) return acl_cell(st, *a->obj, pub);
    if (pub) return acl_cell(st, {{0, 0, priv::usage | priv::create, 0}, {AclPublic, 0, priv::usage, 0}}, true);
    return Cell{};
}

Cell col_acl_cell(Storage& st, uint64_t rid, int16_t attnum)
{
    auto a = st.acl_of(rid);
    if (!a) return Cell{};
    auto it = a->cols.find(attnum);
    if (it == a->cols.end()) return Cell{};
    return acl_cell(st, it->second);
}

Cell int_array(TypeId elem, const std::vector<int64_t>& xs)
{
    ArrayBuilder b(elem);
    for (int64_t x: xs) b.push(Value::of_int(elem, x));
    return std::move(b).finish();
}

// A type's OID as pg_proc gives it: a table's row type's, void's, record's.
int64_t fn_type_oid(Storage& st, SqlType t, uint64_t rowtype, bool is_void = false)
{
    if (is_void) return 2278;
    if (rowtype) return int64_t(st.key_pg_oid(rowtype, 't'));
    if (t.id == TypeId::record) return 2249;
    return int64_t(pg_type_oid(t));
}

// F7: a polymorphic pseudo-type's OID (pg_type's).
int64_t poly_oid(char pc)
{
    switch (pc) {
        case 'e': return 2283;
        case 'a': return 2277;
        case 'n': return 2776;
        case 'c': return 5077;
        case 'A': return 5078;
        case 'N': return 5079;
        case '*': return 2276;
        case 'r': return 3831;   // G14
        case 'm': return 4537;
        case 'R': return 5080;
        case 'M': return 4538;
        default: return 0;
    }
}

// docs/sql-functions-design.md: a user function's pg_proc row.
std::vector<Cell> pg_proc_row(Storage& st, const Function& f, Cell schema)
{
    std::vector<int64_t> in, all;
    int64_t variadic = 0;
    bool modes = false, names = false;
    int ndef = 0;
    ArrayBuilder mb(TypeId::text), nb(TypeId::text);
    for (const auto& a: f.args) {
        const int64_t t = a.poly ? poly_oid(a.poly) : fn_type_oid(st, a.type, a.rowtype);
        all.push_back(t);
        if (a.mode == 'v') {
            // provariadic: the element type (anyarray's anyelement, "any"'s itself).
            variadic = a.poly == 'a' ? 2283 : a.poly == 'A' ? 5077 : a.poly == '*' ? 2276 : int64_t(pg_type_oid(a.type.element()));
        }
        const bool input = a.mode != 't' && (a.mode != 'o' || f.kind == 'p');
        if (input) in.push_back(t);
        modes |= a.mode != 'i';
        names |= !a.name.empty();
        ndef += !a.def_sql.empty();
        const char m[2] = {a.mode, 0};
        mb.push(Value::of_text(TypeId::text, m));
        nb.push(Value::of_text(TypeId::text, a.name));
    }
    const int64_t lang = f.language == "sql" ? 14 : f.language == "c" ? 13 : f.language == "internal" ? 12 : 13617;
    return {int64_t(st.pg_oid(f.oid)), f.name, std::move(schema), owner_oid(st, f.oid), lang, f.cost, f.rows, variadic,
            std::string(1, f.kind), f.definer, f.leakproof, f.strict, f.setof, std::string(1, f.volatility), std::string(1, f.parallel),
            int64_t(in.size()), int64_t(ndef),
            f.trigger ? int64_t(2279) : f.ret_poly ? poly_oid(f.ret_poly) : fn_type_oid(st, f.ret, f.ret_rowtype, f.ret_void), int_array(TypeId::oid, in),
            modes ? int_array(TypeId::oid, all) : Cell{}, modes ? Cell(std::move(mb).finish()) : Cell{},
            names ? Cell(std::move(nb).finish()) : Cell{}, f.body_kind == 'r' || f.body_kind == 'a' ? std::string() : f.body,
            obj_acl_cell(st, f.oid), [&] {
                // H-R5: proconfig, the SET clauses as name=value.
                if (f.config.empty()) return Cell{};
                ArrayBuilder cb(TypeId::text);
                for (const auto& [n, v]: f.config) cb.push(Value::of_text(TypeId::text, n + "=" + v));
                return Cell(std::move(cb).finish());
            }(),
            // prosupport, proargdefaults, protrftypes, probin, prosqlbody (an
            // SQL-standard body's: PostgreSQL's node tree, its text here).
            reg(0, ""), Cell{}, Cell{}, Cell{},
            f.body_kind == 'r' || f.body_kind == 'a' ? Cell{function_sqlbody(f)} : Cell{}};
}

std::string schema_text(const Storage::Contents& c, uint64_t oid)
{
    for (const auto& [n, o]: c.schemas) {
        if (o == oid) return n;
    }
    return {};
}

// information_schema's data_type of a column's type: the type's name without
// its modifiers.
std::string data_type(SqlType t)
{
    switch (t.id) {
        case TypeId::unknown: return "text";
        case TypeId::numeric: return "numeric";
        case TypeId::varchar: return "character varying";
        case TypeId::bpchar: return "character";
        case TypeId::time: return "time without time zone";
        case TypeId::timestamp: return "timestamp without time zone";
        case TypeId::timestamptz: return "timestamp with time zone";
        case TypeId::interval: return "interval";
        case TypeId::array: return "ARRAY";
        default: return type_name(t);
    }
}

Cell char_length(SqlType t)
{
    if ((t.id == TypeId::varchar || t.id == TypeId::bpchar) && t.mod >= 0) return int64_t(t.mod);
    return {};
}

// PostgreSQL's numeric_precision (bits for binary types) and numeric_scale.
std::pair<Cell, Cell> precision(SqlType t)
{
    switch (t.id) {
        case TypeId::int2: return {int64_t(16), int64_t(0)};
        case TypeId::int4: return {int64_t(32), int64_t(0)};
        case TypeId::int8: return {int64_t(64), int64_t(0)};
        case TypeId::float4: return {int64_t(24), Cell{}};
        case TypeId::float8: return {int64_t(53), Cell{}};
        case TypeId::numeric:
            // PostgreSQL's _pg_numeric_scale: (typmod - 4) & 65535, a negative
            // scale's 11 bits unsigned (numeric(6,-2): 2046).
            if (t.mod >= 0) return {int64_t(numeric_mod_precision(t.mod)), int64_t(t.mod & 0xFFFF)};
            return {};
        default: return {};
    }
}

// PostgreSQL's typmod (atttypmod, format_type's second argument): a length
// counts its 4-byte header; -1 none.
int64_t typmod(SqlType t)
{
    return pg_typmod(t);
}

// pg_type's facts of a scalar type.
struct TypeFacts {
    TypeId t;
    std::string_view name;      // typname
    char category;
    bool preferred;
    bool byval;
    char align;
    char storage;
    char kind;                  // typtype: b base, p pseudo
};

constexpr TypeFacts Types[] = {
    {TypeId::boolean, "bool", 'B', true, true, 'c', 'p', 'b'},
    {TypeId::bytea, "bytea", 'U', false, false, 'i', 'x', 'b'},
    {TypeId::json, "json", 'U', false, false, 'i', 'x', 'b'},
    {TypeId::jsonb, "jsonb", 'U', false, false, 'i', 'x', 'b'},
    {TypeId::jsonpath, "jsonpath", 'U', false, false, 'i', 'x', 'b'},
    {TypeId::name, "name", 'S', false, false, 'c', 'p', 'b'},
    {TypeId::int8, "int8", 'N', false, true, 'd', 'p', 'b'},
    {TypeId::int2, "int2", 'N', false, true, 's', 'p', 'b'},
    {TypeId::int4, "int4", 'N', false, true, 'i', 'p', 'b'},
    {TypeId::regproc, "regproc", 'N', false, true, 'i', 'p', 'b'},
    {TypeId::text, "text", 'S', true, false, 'i', 'x', 'b'},
    {TypeId::oid, "oid", 'N', true, true, 'i', 'p', 'b'},
    {TypeId::xid, "xid", 'U', false, true, 'i', 'p', 'b'},   // PB5
    {TypeId::float4, "float4", 'N', false, true, 'i', 'p', 'b'},
    {TypeId::float8, "float8", 'N', true, true, 'd', 'p', 'b'},
    {TypeId::unknown, "unknown", 'X', false, false, 'c', 'p', 'p'},
    {TypeId::bpchar, "bpchar", 'S', false, false, 'i', 'x', 'b'},
    {TypeId::varchar, "varchar", 'S', false, false, 'i', 'x', 'b'},
    {TypeId::date, "date", 'D', false, true, 'i', 'p', 'b'},
    {TypeId::time, "time", 'D', false, true, 'd', 'p', 'b'},
    {TypeId::timestamp, "timestamp", 'D', false, true, 'd', 'p', 'b'},
    {TypeId::timestamptz, "timestamptz", 'D', true, true, 'd', 'p', 'b'},
    {TypeId::interval, "interval", 'T', true, false, 'd', 'p', 'b'},
    {TypeId::numeric, "numeric", 'N', false, false, 'i', 'm', 'b'},
    {TypeId::record, "record", 'P', false, false, 'd', 'x', 'p'},
    {TypeId::regclass, "regclass", 'N', false, true, 'i', 'p', 'b'},
    {TypeId::regtype, "regtype", 'N', false, true, 'i', 'p', 'b'},
    {TypeId::regnamespace, "regnamespace", 'N', false, true, 'i', 'p', 'b'},
    {TypeId::regconfig, "regconfig", 'N', false, true, 'i', 'p', 'b'},
    {TypeId::regdictionary, "regdictionary", 'N', false, true, 'i', 'p', 'b'},
    {TypeId::regprocedure, "regprocedure", 'N', false, true, 'i', 'p', 'b'},
    {TypeId::uuid, "uuid", 'U', false, false, 'c', 'p', 'b'},
    {TypeId::tsvector, "tsvector", 'U', false, false, 'i', 'x', 'b'},
    {TypeId::tsquery, "tsquery", 'U', false, false, 'i', 'p', 'b'},
    {TypeId::aclitem, "aclitem", 'U', false, false, 'd', 'p', 'b'},
    {TypeId::char_, "char", 'Z', false, false, 'c', 'p', 'b'},
    {TypeId::bit, "bit", 'V', false, false, 'i', 'x', 'b'},
    {TypeId::varbit, "varbit", 'V', true, false, 'i', 'x', 'b'},
};

const TypeFacts* facts_of(TypeId t)
{
    for (const auto& f: Types) {
        if (f.t == t) return &f;
    }
    return nullptr;
}

int64_t collation_of(TypeId t)
{
    if (t == TypeId::text || t == TypeId::varchar || t == TypeId::bpchar) return 100;   // default
    if (t == TypeId::name) return 950;                                                    // C
    return 0;
}

// G15: a column's or a domain's collation (its type's when it has none of its own).
int64_t collation_of(SqlType t)
{
    const TypeId b = t.id == TypeId::array ? t.elem : t.id;
    if (!is_string(b)) return 0;
    if (t.coll && t.coll != CollIndeterminate) return int64_t(collation_desc(t.coll).oid);
    return collation_of(b);
}

bool byval_of(SqlType t)
{
    const auto* f = t.id == TypeId::array ? nullptr : facts_of(t.id);
    return f && f->byval;
}

// A table's columns, a view's, an index's: pg_attribute's rows of it.
// A table's: its columns' attnums, and its natts: the numbers of none are
// its dropped columns', PostgreSQL's rows of attisdropped (Q-R19).
void attribute_rows(CRows& r, int64_t rel, const std::vector<std::string>& names, const std::vector<SqlType>& types,
                    const std::vector<bool>& not_null, const std::vector<bool>& has_def,
                    const std::vector<int64_t>& attnums = {}, int64_t natts = 0, const std::vector<char>& identity = {},
                    const std::vector<int64_t>& type_oids = {}, const std::vector<char>& generated = {})
{
    for (int64_t n = 1; n <= natts; n++) {
        if (std::ranges::find(attnums, n) != attnums.end()) continue;
        r.push_back({rel, std::format("........pg.dropped.{}........", n), int64_t(0), int64_t(-1),
                     n, int64_t(-1), int64_t(-1), int64_t(0), false,
                     std::string(1, 'i'), std::string(1, 'p'), std::string(), false,
                     false, false, std::string(), std::string(), true, true, int64_t(0),
                     int64_t(0), Cell{}, Cell{}, Cell{}});
    }
    for (size_t i = 0; i < names.size(); i++) {
        const SqlType t = types[i];
        const auto* f = facts_of(t.id == TypeId::array ? t.elem : t.id);
        const char align = t.id == TypeId::array ? (f && f->align == 'd' ? 'd' : 'i') : (f ? f->align : 'i');
        const char storage = t.id == TypeId::array ? 'x' : t.id == TypeId::enum_ ? 'p' : (f ? f->storage : 'x');   // an enum's: pg_type's 'p'
        const int64_t type_oid = i < type_oids.size() && type_oids[i] ? type_oids[i] : int64_t(pg_type_oid(t));   // a domain's (G3b)
        r.push_back({rel, names[i], type_oid, int64_t(t.id == TypeId::array ? -1 : pg_type_len(t.id)),
                     i < attnums.size() ? attnums[i] : int64_t(i + 1), int64_t(-1), typmod(t), int64_t(t.id == TypeId::array ? 1 : 0), byval_of(t),
                     std::string(1, align), std::string(1, storage), std::string(), bool(i < not_null.size() && not_null[i]),
                     bool(i < has_def.size() && has_def[i]), false,
                     i < identity.size() && identity[i] ? std::string(1, identity[i]) : std::string(),
                     i < generated.size() && generated[i] ? std::string(1, generated[i]) : std::string(), false, true, int64_t(0),
                     collation_of(t), Cell{}, Cell{}, Cell{}});
    }
}

// A view's columns: its query bound now (names and types).
struct ViewCols {
    std::vector<std::string> names;
    std::vector<SqlType> types;
};

std::optional<ViewCols> view_cols(Storage& st, const View& v)
{
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    b.rls_off = true;   // G16: its columns, not its rows
    auto p = b.bind_query(*v.query);
    if (!p) return std::nullopt;
    ViewCols r{(*p)->names, (*p)->types};
    for (size_t i = 0; i < v.cols.size() && i < r.names.size(); i++) r.names[i] = v.cols[i];
    return r;
}

// A view's query as its SQL has it: the text after its AS.
std::string definition_text(const std::string& s);

// PostgreSQL's pg_get_viewdef ends with a semicolon (pg_dump cuts it off).
std::string with_semicolon(std::string d)
{
    while (!d.empty() && std::isspace(uint8_t(d.back()))) d.pop_back();
    if (d.empty() || d.back() != ';') d += ';';
    return d;
}

std::string view_definition(const View& v)
{
    return with_semicolon(definition_text(v.sql));
}

// G11: a materialized view's: its query, without WITH [NO] DATA.
std::string matview_definition(const Table& t)
{
    std::string d = definition_text(t.mv_sql);
    auto lower_at = [&](size_t i) { return char(std::tolower(uint8_t(d[i]))); };
    auto word_before = [&](size_t e, std::string_view w) -> size_t {   // where `w` begins, ending at e; npos: not there
        while (e && std::isspace(uint8_t(d[e - 1]))) e--;
        if (e < w.size()) return std::string::npos;
        for (size_t k = 0; k < w.size(); k++) {
            if (lower_at(e - w.size() + k) != w[k]) return std::string::npos;
        }
        const size_t at = e - w.size();
        if (at && !std::isspace(uint8_t(d[at - 1])) && d[at - 1] != ')') return std::string::npos;
        return at;
    };
    if (size_t data = word_before(d.size(), "data"); data != std::string::npos) {
        size_t with = word_before(data, "with");
        if (with == std::string::npos) {
            const size_t no = word_before(data, "no");
            if (no != std::string::npos) with = word_before(no, "with");
        }
        if (with != std::string::npos) d.resize(with);
    }
    return with_semicolon(std::move(d));
}

std::string definition_text(const std::string& s)
{
    for (size_t i = 0; i + 2 <= s.size(); i++) {
        const bool before = i == 0 || std::isspace(uint8_t(s[i - 1])) || s[i - 1] == ')';
        const bool after = i + 2 == s.size() || std::isspace(uint8_t(s[i + 2])) || s[i + 2] == '(';
        if (before && after && (s[i] == 'a' || s[i] == 'A') && (s[i + 1] == 's' || s[i + 1] == 'S')) {
            size_t b = i + 2;
            while (b < s.size() && std::isspace(uint8_t(s[b]))) b++;
            return s.substr(b);
        }
    }
    return s;
}

// An expression as SQL's text (pg_attrdef.adbin, pg_constraint.conbin; what
// pg_get_expr and pg_get_constraintdef show): PostgreSQL's parentheses
// around an operator's operands, the rest as written.
// An integer constant's type, PostgreSQL's: integer while it fits int4, bigint
// while int8, numeric past it.
std::string integer_literal_type(std::string_view digits)
{
    const auto n = digits.find_first_not_of('0');
    const std::string_view d = n == std::string_view::npos ? std::string_view("0") : digits.substr(n);
    auto le = [&](std::string_view max) { return d.size() < max.size() || (d.size() == max.size() && d <= max); };
    if (le("2147483647")) return "integer";
    if (le("9223372036854775807")) return "bigint";
    return "numeric";
}

std::string expr_sql(const ast::Expr& e);

namespace {
// H-R7: ruleutils' PRETTYFLAG_PAREN (a unique index's Key DETAIL,
// pg_get_indexdef_columns(..., true)): an operator's own parentheses dropped,
// an argument's kept where isSimpleNode says.
thread_local bool pretty_paren = false;

bool bool_op(const ast::Expr& e)
{
    return (e.kind == ast::EK::binary && (e.op == "and" || e.op == "or")) || (e.kind == ast::EK::unary && e.op == "not");
}

int arith_prio(const ast::Expr& e)   // 1 + -, 2 * / %, 0 another
{
    if (e.kind != ast::EK::binary) return 0;
    if (e.op == "+" || e.op == "-") return 1;
    if (e.op == "*" || e.op == "/" || e.op == "%") return 2;
    return 0;
}

// isSimpleNode(c, parent): no parentheses needed around `c` as `parent`'s argument.
bool simple_under(const ast::Expr& c, const ast::Expr& parent, bool left)
{
    using ast::EK;
    switch (c.kind) {
        case EK::column: case EK::literal: case EK::param: case EK::func: case EK::case_: case EK::row: case EK::array:
        case EK::subscript: case EK::cast:
            return true;
        default: break;
    }
    if (bool_op(c)) {
        if (!bool_op(parent)) return false;
        const bool parent_and_or = parent.kind == EK::binary;
        if (c.op == "not" || c.op == "and") return parent_and_or;
        return parent_and_or && parent.op == "or";   // OR under OR
    }
    if (c.kind == EK::binary) {
        if (parent.kind == EK::binary && !bool_op(parent)) {
            const int cp = arith_prio(c), pp = arith_prio(parent);
            if (!cp || !pp) return false;
            if (cp > pp) return true;
            if (cp < pp) return false;
            return left;   // (a - b) - c, not a - (b - c)
        }
    }
    // An operator, IS, a NOT IN: under AND / OR / NOT (lower precedence) simple.
    return bool_op(parent);
}

std::string paren_arg(const ast::Expr& c, const ast::Expr& parent, bool left)
{
    std::string x = expr_sql(c);
    return simple_under(c, parent, left) ? x : "(" + x + ")";
}
}

// H-R7: an expression's pretty text (ruleutils' PRETTYFLAG_PAREN).
std::string expr_sql_paren_pretty(const ast::Expr& e)
{
    const bool was = std::exchange(pretty_paren, true);
    std::string r = expr_sql(e);
    pretty_paren = was;
    return r;
}

std::string expr_sql(const ast::Expr& e)
{
    using ast::EK;
    auto list = [](const std::vector<ast::ExprP>& xs, size_t from = 0) {
        std::string r;
        for (size_t i = from; i < xs.size(); i++) r += (i > from ? ", " : "") + (xs[i] ? expr_sql(*xs[i]) : "NULL");
        return r;
    };
    auto type_text = [](const ast::TypeName& t) {
        std::string r = t.name;
        if (t.m1 >= 0) r += std::format("({}{})", t.m1, t.m2 != ast::NoMod ? std::format(",{}", t.m2) : "");
        return r;
    };
    switch (e.kind) {
        case EK::default_: return "DEFAULT";
        case EK::literal:
            switch (e.lit) {
                case ast::Lit::null: return "NULL";
                case ast::Lit::string: {
                    std::string r = "'";
                    for (char c: e.text) r += c == '\'' ? std::string("''") : std::string(1, c);
                    return r + "'";
                }
                case ast::Lit::boolean: return e.text == "t" || e.text == "true" || e.text == "TRUE" ? "true" : "false";
                case ast::Lit::bitstr: {
                    // PB3: ruleutils' '0101'::"bit".
                    auto image = varbit::input(e.text, false, -1);
                    return "'" + (image ? varbit::output(*image) : e.text) + "'::\"bit\"";
                }
                case ast::Lit::integer:
                case ast::Lit::decimal: {
                    // PostgreSQL's: a negative constant, or one past int4 that is
                    // bigint, shown as text of its type.
                    const bool neg = e.text.starts_with('-');
                    const std::string digits = neg ? e.text.substr(1) : e.text;
                    const std::string type = e.lit == ast::Lit::decimal ? std::string("numeric") : integer_literal_type(digits);
                    return neg || type == "bigint" ? "'" + e.text + "'::" + type : e.text;
                }
                default: return e.text;
            }
        case EK::column:
            if (e.star) return sql_ident(e.text) + ".*";
            return e.qual.empty() ? sql_ident(e.text) : sql_ident(e.qual) + "." + sql_ident(e.text);
        case EK::param: return std::format("${}", e.param + 1);
        case EK::unary:
            if (pretty_paren && e.op == "not") return "NOT " + paren_arg(*e.args[0], e, true);
            if (e.op == "not") return "(NOT " + expr_sql(*e.args[0]) + ")";
            if (e.op == "-" && e.args[0]->kind == EK::literal && (e.args[0]->lit == ast::Lit::integer || e.args[0]->lit == ast::Lit::decimal)) {
                // PostgreSQL's: a negative constant, as its type's text.
                const auto& a = *e.args[0];
                return "'-" + a.text + "'::" + (a.lit == ast::Lit::decimal ? std::string("numeric") : integer_literal_type(a.text));
            }
            return "(" + e.op + expr_sql(*e.args[0]) + ")";
        case EK::binary: {
            std::string op = e.op;
            if (op == "and" || op == "or") op = op == "and" ? "AND" : "OR";
            if (pretty_paren) return paren_arg(*e.args[0], e, true) + " " + op + " " + paren_arg(*e.args[1], e, false);
            return "(" + expr_sql(*e.args[0]) + " " + op + " " + expr_sql(*e.args[1]) + ")";
        }
        case EK::func:
            if (e.star) return e.op + "(*)";
            // SQL's niladic functions as PostgreSQL shows them (Q-R19:
            // "current_timestamp()", a syntax error).
            if (e.args.empty() && (e.op == "current_date" || e.op == "current_timestamp" || e.op == "localtimestamp"
                                   || e.op == "localtime" || e.op == "current_catalog" || e.op == "current_user"
                                   || e.op == "session_user" || e.op == "current_role" || e.op == "user")) {
                std::string w = e.op == "current_role" ? std::string("CURRENT_USER") : e.op;
                for (auto& c: w) c = char(std::toupper(uint8_t(c)));
                return w;
            }
            if (e.op == "coalesce" || e.op == "nullif" || e.op == "greatest" || e.op == "least") {
                // H-R4: ruleutils' own nodes (CoalesceExpr, NullIfExpr, MinMaxExpr): upper case.
                std::string w = e.op;
                for (auto& c: w) c = char(std::toupper(uint8_t(c)));
                return w + "(" + list(e.args) + ")";
            }
            return e.op + "(" + std::string(e.distinct ? "DISTINCT " : "") + list(e.args) + ")";
        case EK::cast:
            // ruleutils' get_coercion_expr: a constant's as it is, another's in parentheses.
            if (e.args[0]->kind == EK::literal) return expr_sql(*e.args[0]) + "::" + type_text(e.type);
            if (pretty_paren && (e.args[0]->kind == EK::column || e.args[0]->kind == EK::func || e.args[0]->kind == EK::param)) {
                return expr_sql(*e.args[0]) + "::" + type_text(e.type);
            }
            return "(" + expr_sql(*e.args[0]) + ")::" + type_text(e.type);
        case EK::is: {
            if (pretty_paren) {
                std::string r = paren_arg(*e.args[0], e, true) + " IS " + (e.negated ? "NOT " : "");
                if (e.op == "distinct") return r + "DISTINCT FROM " + paren_arg(*e.args[1], e, false);
                std::string w = e.op;
                for (auto& c: w) c = char(std::toupper(uint8_t(c)));
                return r + w;
            }
            std::string r = "(" + expr_sql(*e.args[0]) + " IS " + (e.negated ? "NOT " : "");
            if (e.op == "distinct") return r + "DISTINCT FROM " + expr_sql(*e.args[1]) + ")";
            std::string w = e.op;
            for (auto& c: w) c = char(std::toupper(uint8_t(c)));
            return r + w + ")";
        }
        case EK::between:
            return "((" + expr_sql(*e.args[0]) + (e.negated ? ") NOT BETWEEN " : ") BETWEEN ") + expr_sql(*e.args[1]) + " AND "
                   + expr_sql(*e.args[2]) + ")";
        case EK::in_list: return "(" + expr_sql(*e.args[0]) + (e.negated ? " NOT IN (" : " IN (") + list(e.args, 1) + "))";
        case EK::like: {
            std::string op = e.op == "ilike" ? "ILIKE" : "LIKE";
            return "(" + expr_sql(*e.args[0]) + (e.negated ? " NOT " : " ") + op + " " + expr_sql(*e.args[1]) + ")";
        }
        case EK::case_: {
            std::string r = "CASE";
            if (e.args[0]) r += " " + expr_sql(*e.args[0]);
            for (size_t i = 1; i + 1 < e.args.size(); i += 2) {
                r += " WHEN " + expr_sql(*e.args[i]) + " THEN " + expr_sql(*e.args[i + 1]);
            }
            if (e.else_) r += " ELSE " + expr_sql(*e.else_);
            return r + " END";
        }
        case EK::row: return "ROW(" + list(e.args) + ")";
        case EK::array: return "ARRAY[" + list(e.args) + "]";
        case EK::subscript:
            return expr_sql(*e.args[0]) + "[" + (e.args[1] ? expr_sql(*e.args[1]) : "")
                   + (e.star ? ":" + (e.args.size() > 2 && e.args[2] ? expr_sql(*e.args[2]) : "") : "") + "]";
        case EK::field: return "(" + expr_sql(*e.args[0]) + ")." + sql_ident(e.text);
        case EK::collate: return expr_sql(*e.args[0]) + " COLLATE " + sql_ident(e.text);
        case EK::any_array:
            return "(" + expr_sql(*e.args[0]) + " " + e.op + " " + (e.text == "all" ? "ALL" : "ANY") + " (" + expr_sql(*e.args[1]) + "))";
        default: return "(...)";   // a subquery: not in a default or a CHECK
    }
}

// An index: CREATE INDEX's, and a unique key's (PostgreSQL makes one an index
// of the key's name).
struct IndexRow {
    uint32_t oid{};
    uint64_t schema{};          // the engine's
    uint64_t table_rid{};
    std::string schema_name, table, name;
    bool unique{}, primary{}, constraint{};   // constraint: a key's (not a CREATE UNIQUE INDEX's)
    std::vector<std::string> cols;
    std::vector<int64_t> attnums;
    bool gin{};                 // docs/sql-gin-design.md, G2
    std::string opclass;
    bool gist{};                // built as GIN, shown as gist (R2, FTS4)
    std::string gin_suffix;     // Index::gin_key_suffix
    int64_t opclass_oid{};      // gin's (pg_opclass's), else 0
    std::vector<std::string> opclasses;   // H-R7: a btree key's, as written
    bool nulls_not_distinct{};            // H-R7
    std::vector<std::pair<std::string, std::string>> reloptions;   // H-R7: pg_class's
    // G10: each key as pg_get_indexdef shows it (a column's name, `lower(s)`,
    // `(a + 1)`), its type, its options (1 DESC, 2 NULLS FIRST); the
    // expressions' text (indexprs), the predicate's (indpred), WITH's.
    std::vector<std::string> keys;
    std::vector<SqlType> types;
    std::vector<int16_t> options;
    std::string exprs, pred, with;
    std::vector<std::string> key_text;   // an expression's alone (pg_get_indexdef's of one column)
    // P1c2a: a partitioned table's (relkind I), the PostgreSQL OID of the
    // index it is a partition of (0: none), indisvalid, an index attached to it.
    bool parted{};
    uint32_t parent{};
    bool valid = true;
    bool children{};
    // P1c2b: a key's: its parent's constraint (conparentid), made for it
    // (connoinherit false).
    uint32_t parent_con{};
    bool made_inh{};
    // PB4: its INCLUDE columns (after the keys in pg_index.indkey and
    // pg_attribute, not in indclass, indoption, indcollation).
    std::vector<std::string> inc_cols;
    std::vector<int64_t> inc_attnums;
    std::vector<SqlType> inc_types;
};

// G10: a storage parameter as PostgreSQL's flatten_reloptions writes it: the
// value bare when it is a plain identifier, else a literal.
std::string reloption_text(const std::pair<std::string, std::string>& o)
{
    const auto& v = o.second;
    if (!v.empty() && sql_ident(v) == v && !(v[0] >= '0' && v[0] <= '9')) return o.first + "=" + v;
    std::string q;
    for (char ch: v) {
        q += ch;
        if (ch == '\'') q += ch;
    }
    return o.first + "='" + q + "'";
}

// G10: the comments (COMMENT ON) as pg_description's and pg_shdescription's
// rows: the object's OID, its catalog's, a column's attnum.
struct DescRow {
    int64_t objoid{}, classoid{}, subid{};
    std::string text;
    bool shared{};
};

std::vector<DescRow> description_rows(Storage& st, const Storage::Contents& c)
{
    std::vector<DescRow> r;
    // FTS3: the built-in text search objects' (initdb's descriptions).
    for (const auto& p: tsearch::parsers()) r.push_back(DescRow{p.oid, 3601, 0, p.comment, false});
    for (const auto& t: tsearch::templates()) r.push_back(DescRow{t.oid, 3764, 0, t.comment, false});
    for (const auto& d: tsearch::dicts()) r.push_back(DescRow{d.oid, 3600, 0, d.comment, false});
    for (const auto& cf: tsearch::configs()) r.push_back(DescRow{cf.oid, 3602, 0, cf.comment, false});
    // plpgsql's (initdb's); another extension's is its object's (CREATE EXTENSION's).
    if (const auto* b = builtin_extension("plpgsql")) r.push_back(DescRow{PlpgsqlExtOid, 3079, 0, std::string(b->comment), false});
    const auto all = st.comments();
    if (all.empty()) return r;
    // An object's catalog by its RID.
    std::unordered_map<uint64_t, int64_t> class_of;
    std::unordered_map<uint64_t, std::shared_ptr<const Table>> tables;
    for (const auto& t: c.tables) {
        class_of[t->oid] = 1259;
        tables[t->oid] = t;
        for (const auto& f: t->fkeys) class_of[f.oid] = 2606;
        for (const auto& tr: t->triggers) class_of[tr.oid] = 2620;
        for (const auto& pol: t->policies) class_of[pol.oid] = 3256;   // G16: pg_policy
    }
    for (const auto* v: c.views) class_of[v->oid] = 1259;
    for (const auto* ix: c.indexes) class_of[ix->oid] = 1259;
    for (const auto& q: c.sequences) class_of[q->oid] = 1259;
    for (const auto& [n, o]: c.schemas) class_of[o] = 2615;
    for (const auto& f: c.functions) class_of[f->oid] = 1255;
    for (const auto& u: c.types) class_of[u->oid] = 1247;
    for (const auto& uc: st.user_collations()) class_of[uc->oid] = 3456;   // G15: pg_collation
    for (const auto& x: st.extensions()) class_of[x->oid] = 3079;
    // FTS3: pg_ts_parser, pg_ts_template, pg_ts_dict, pg_ts_config.
    for (const auto& [k, cls]: {std::pair{'p', 3601}, {'t', 3764}, {'d', 3600}, {'c', 3602}}) {
        for (const auto& o: st.ts_objects(k)) class_of[o->rid] = cls;
    }
    for (const auto& ro: st.roles()) class_of[ro->oid] = -1260;
    class_of[1] = -1262;   // the database's object
    for (const auto& [rid, cm]: all) {
        auto k = class_of.find(rid);
        if (k == class_of.end()) continue;
        const bool shared = k->second < 0;
        for (const auto& [key, text]: *cm) {
            DescRow d;
            d.text = text;
            d.shared = shared;
            d.classoid = shared ? -k->second : k->second;
            d.objoid = rid == 1 ? int64_t(st.database_oid()) : d.classoid == 1260 ? int64_t(st.role_oid(rid)) : int64_t(st.pg_oid(rid));
            if (key.first == 'c') {
                d.subid = std::stoll(key.second);
                if (auto t = tables.find(rid); t != tables.end() && column_at(*t->second, int16_t(d.subid)) < 0) continue;   // dropped
            }
            else if (key.first == 'k') {
                auto t = tables.find(rid);
                if (t == tables.end()) continue;   // a domain's: not in pg_constraint here
                d.objoid = int64_t(st.key_pg_oid(rid, 'c', key.second));
                d.classoid = 2606;
            }
            r.push_back(std::move(d));
        }
    }
    return r;
}

// The default btree operator classes of the engine's types (PostgreSQL's
// pg_opclass.dat: OID, name, family, input type); pg_range.rngsubopc's
// (docs/sql-pg-dump-design.md: pg_dump joins it).
struct BtreeOpclass {
    int64_t oid;
    const char* name;
    int64_t family;
    int64_t type;
};
constexpr BtreeOpclass BtreeOpclasses[] = {
    {10003, "bool_ops", 424, 16},       {10006, "bytea_ops", 428, 17},      {10007, "char_ops", 429, 18},
    {10028, "name_ops", 1994, 19},      {3124, "int8_ops", 1976, 20},       {1979, "int2_ops", 1976, 21},
    {1978, "int4_ops", 1976, 23},       {3126, "text_ops", 1994, 25},       {1981, "oid_ops", 1989, 26},
    {10032, "oidvector_ops", 1991, 30}, {10012, "float4_ops", 1970, 700},   {3123, "float8_ops", 1970, 701},
    {10004, "bpchar_ops", 426, 1042},   {3122, "date_ops", 434, 1082},      {10038, "time_ops", 1996, 1083},
    {3128, "timestamp_ops", 434, 1114}, {3127, "timestamptz_ops", 434, 1184}, {10022, "interval_ops", 1982, 1186},
    {10002, "bit_ops", 423, 1560},      {10043, "varbit_ops", 2002, 1562},  {3125, "numeric_ops", 1988, 1700},
    {10034, "record_ops", 2994, 2249},  {10000, "array_ops", 397, 2277},    {10065, "uuid_ops", 2968, 2950},
    {10069, "enum_ops", 3522, 3500},    {10071, "tsvector_ops", 3626, 3614}, {10074, "tsquery_ops", 3683, 3615},
    {10088, "jsonb_ops", 4033, 3802},   {10076, "range_ops", 3901, 3831},   {10080, "multirange_ops", 4199, 4537},
};

// A type's default btree operator class (0: none).
int64_t btree_opclass_of(SqlType t)
{
    uint32_t o = t.is_vector() ? pg_type_oid(t)
               : t.id == TypeId::array ? 2277 : t.id == TypeId::enum_ ? 3500 : t.id == TypeId::range ? 3831
               : t.id == TypeId::multirange ? 4537 : t.id == TypeId::record ? 2249 : pg_type_oid(t);
    if (o == 1043) o = 25;   // varchar: text's (binary coercible)
    for (const auto& c: BtreeOpclasses) {
        if (c.type == int64_t(o)) return c.oid;
    }
    return 0;
}

// PostgreSQL 19's pg_opclass OIDs of the gin opclasses (Q-R25).
constexpr int64_t ArrayOpsOid = 10066, JsonbOpsOid = 10092, JsonbPathOpsOid = 10093;
constexpr int64_t GistTsvectorOpsOid = 10074, GinTsvectorOpsOid = 10075, GistTsqueryOpsOid = 10077;   // FTS4

std::vector<IndexRow> index_rows(Storage& st, const Storage::Contents& c)
{
    std::vector<IndexRow> r;
    for (const auto& t: c.tables) {
        const auto schema = schema_text(c, t->schema);
        for (const auto& u: t->uniques) {
            const auto* ix = st.index(rel_key(t->schema, u.name));
            // A key of no index object (a clustered table's: T-f; a table's
            // UNIQUE): its OID given for the session (P4).
            IndexRow row{ix ? st.pg_oid(ix->oid) : st.key_pg_oid(t->oid, 'i', u.name), t->schema, t->oid, schema, t->name, u.name,
                         true, u.primary, ix == nullptr, {}, {}};
            row.parted = bool(t->part_spec);   // P1c2a, P1c2b
            if (ix) {
                row.parent = ix->parent ? st.pg_oid(ix->parent) : 0;
                row.valid = ix->valid;
                row.options = ix->options;   // CREATE UNIQUE INDEX's DESC, NULLS FIRST
            }
            else {
                row.valid = !u.invalid;
                row.made_inh = u.made_inh;
                if (!u.parent.empty() && t->part_parent) {
                    row.parent = st.key_pg_oid(t->part_parent, 'i', u.parent);
                    row.parent_con = st.key_pg_oid(t->part_parent, 'c', u.parent);
                }
            }
            for (int col: u.cols) {
                row.cols.push_back(t->cols[size_t(col)].name);
                row.attnums.push_back(attnum_of(*t, size_t(col)));
            }
            for (int col: u.include) {   // PB4
                row.inc_cols.push_back(t->cols[size_t(col)].name);
                row.inc_attnums.push_back(attnum_of(*t, size_t(col)));
                row.inc_types.push_back(t->cols[size_t(col)].type);
            }
            r.push_back(std::move(row));
        }
    }
    for (const auto* ix: c.indexes) {
        if (ix->unique && !ix->derived()) continue;   // among the table's keys (a derived one is not, G10)
        auto t = st.table(ix->table);
        if (!t) continue;
        IndexRow row{st.pg_oid(ix->oid), ix->schema, t->oid, schema_text(c, ix->schema), t->name, ix->name, ix->unique, false, false, {}, {},
                     ix->gin, ix->opclass, ix->gist, ix->gin_key_suffix()};
        row.parted = bool(t->part_spec);   // P1c2a
        row.parent = ix->parent ? st.pg_oid(ix->parent) : 0;
        row.valid = ix->valid;
        if (ix->opclass == "gin_trgm_ops" || ix->opclass == "gist_trgm_ops") {
            // pg_trgm's class qualified by its schema while the session's search
            // path does not see it (PostgreSQL's OpclassIsVisible; a dump's
            // search_path '' restores it).
            if (auto x = st.extension("pg_trgm"); x && row.gin_suffix.starts_with(" " + ix->opclass)) {
                const auto sn = schema_text(c, x->schema);
                if (!std::ranges::contains(st.search_path(), sn)) row.gin_suffix.insert(1, sql_ident(sn) + ".");
            }
        }
        TextPool bp;
        std::vector<SqlType> pts;
        Binder binder(st, bp, pts);
        for (size_t k = 0; k < ix->cols.size(); k++) {
            const int col = ix->cols[k];
            const ast::Expr* e = k < ix->exprs.size() ? ix->exprs[k].get() : nullptr;
            if (!e) {
                row.cols.push_back(t->cols[size_t(col)].name);
                row.attnums.push_back(attnum_of(*t, size_t(col)));
                row.keys.push_back(sql_ident(t->cols[size_t(col)].name));
                row.types.push_back(t->cols[size_t(col)].type);
                continue;
            }
            if (e->kind == ast::EK::collate) {
                // G15: a key under a collation: PostgreSQL's column (or expression) and indcollation.
                const ast::Expr& in = *e->args[0];
                const bool column = in.kind == ast::EK::column && in.qual.empty() && t->find(in.text) >= 0;
                const auto xi = expr_sql(in);
                const auto coll = " COLLATE " + (collation_named(e->text, &st) ? collation_shown(*collation_named(e->text, &st)) : sql_ident(e->text));
                if (column) {
                    const auto c = size_t(t->find(in.text));
                    row.cols.push_back(t->cols[c].name);
                    row.attnums.push_back(attnum_of(*t, c));
                    row.keys.push_back(sql_ident(t->cols[c].name) + coll);
                    row.types.push_back(t->cols[c].type);
                    continue;
                }
                row.cols.push_back(in.kind == ast::EK::func ? in.op : "expr");
                row.attnums.push_back(0);
                row.keys.push_back((in.kind == ast::EK::func ? xi : "(" + xi + ")") + coll);
                row.key_text.resize(k);
                row.key_text.push_back(xi);
                row.exprs += (row.exprs.empty() ? "" : ", ") + xi;
                auto b = binder.bind_index_part(*e, *t, false, false);
                row.types.push_back(b ? (*b)->type : SqlType{TypeId::text});
                continue;
            }
            // PostgreSQL's: attnum 0; the column named by FigureIndexColname.
            row.cols.push_back(e->kind == ast::EK::func ? e->op : "expr");
            row.attnums.push_back(0);
            const auto x = expr_sql(*e);
            row.keys.push_back(e->kind == ast::EK::func ? x : "(" + x + ")");
            row.key_text.resize(k);
            row.key_text.push_back(x);
            row.exprs += (row.exprs.empty() ? "" : ", ") + x;
            auto b = binder.bind_index_part(*e, *t, false, false);
            row.types.push_back(b ? (*b)->type : SqlType{TypeId::text});
        }
        for (int col: ix->include) {   // PB4
            row.inc_cols.push_back(t->cols[size_t(col)].name);
            row.inc_attnums.push_back(attnum_of(*t, size_t(col)));
            row.inc_types.push_back(t->cols[size_t(col)].type);
        }
        row.options = ix->options;
        row.options.resize(ix->cols.size());
        row.opclasses = ix->opclasses;
        row.nulls_not_distinct = ix->nulls_not_distinct;
        if (ix->where) row.pred = expr_sql(*ix->where);
        for (size_t i = 0; i < ix->reloptions.size(); i++) row.with += (i ? ", " : "") + reloption_text(ix->reloptions[i]);
        row.reloptions = ix->reloptions;
        if (ix->gin && !ix->cols.empty()) {
            const std::string_view oc = ix->opclass;
            const TypeId ct = t->cols[size_t(ix->cols[0])].type.id;
            row.opclass_oid = oc == "jsonb_path_ops" ? JsonbPathOpsOid
                              : oc == "jsonb_ops"    ? JsonbOpsOid
                              : oc == "array_ops"    ? ArrayOpsOid
                              : ct == TypeId::tsvector ? (ix->gist ? GistTsvectorOpsOid : GinTsvectorOpsOid)
                              : ct == TypeId::tsquery ? GistTsqueryOpsOid
                              : ct == TypeId::array ? ArrayOpsOid : JsonbOpsOid;
        }
        r.push_back(std::move(row));
    }
    // P1c2a: an index an index is attached to.
    std::unordered_set<uint32_t> parents;
    for (const auto& x: r) {
        if (x.parent) parents.insert(x.parent);
    }
    for (auto& x: r) x.children = parents.contains(x.oid);
    return r;
}

std::string index_def(const IndexRow& ix)
{
    std::string r = std::format("CREATE {}INDEX {} ON {}{}.{} USING {} (", ix.unique ? "UNIQUE " : "", sql_ident(ix.name),
                                ix.parted ? "ONLY " : "", sql_ident(ix.schema_name), sql_ident(ix.table),
                                !ix.gin ? "btree" : ix.gist ? "gist" : "gin");   // R2, FTS4: gist built as gin
    for (size_t i = 0; i < ix.cols.size(); i++) {
        r += (i ? ", " : "") + (i < ix.keys.size() ? ix.keys[i] : sql_ident(ix.cols[i]));
        if (i < ix.opclasses.size() && !ix.opclasses[i].empty()) r += " " + ix.opclasses[i];   // H-R7
        const int16_t o = i < ix.options.size() ? ix.options[i] : 0;
        if (o & 1) r += " DESC";
        if ((o & 1) && !(o & 2)) r += " NULLS LAST";
        if (!(o & 1) && (o & 2)) r += " NULLS FIRST";
    }
    r += ix.gin_suffix;
    r += ")";
    r += include_sql(ix.inc_cols);   // PB4
    if (ix.nulls_not_distinct) r += " NULLS NOT DISTINCT";   // H-R7
    if (!ix.with.empty()) r += " WITH (" + ix.with + ")";
    if (!ix.pred.empty()) r += " WHERE " + ix.pred;
    return r;
}

bool has_indexes(const Table& t, const Storage::Contents& c)
{
    if (!t.uniques.empty()) return true;
    for (const auto* ix: c.indexes) {
        if (ix->table == rel_key(t.schema, t.name)) return true;
    }
    return false;
}

// The constraints: the keys (not CREATE UNIQUE INDEX's) and the CHECKs.
struct ConstraintRow {
    uint32_t oid{};
    uint64_t schema{};
    std::string schema_name, table, name;
    uint32_t table_oid{};
    char type{};                  // p, u, c, n (NOT NULL: PostgreSQL 18's constraint of a column)
    uint32_t index{};             // a key's index
    std::vector<int64_t> attnums;
    std::vector<std::string> cols;
    std::string check;            // a CHECK's expression
    bool validated{true};         // G2: a CHECK added NOT VALID, not yet validated: false
    uint32_t type_oid{};          // H-R3: a domain's (contypid): its NOT NULL ('n') and checks
    // FK1: a foreign key's ('f'): the parent, its key's columns, the unique
    // constraint's name and its index, the options, the definition.
    struct Fk {
        uint32_t parent_oid{};
        std::string parent_schema, parent;
        std::vector<int64_t> parent_attnums;
        std::vector<std::string> parent_cols;
        std::string unique_name;
        bool unique_constraint{true};   // K-R3: false for a CREATE UNIQUE INDEX's key
        char upd{'a'}, del{'a'}, match{'s'};
        bool deferrable{}, deferred{}, validated{true}, enforced{true};
        std::string def;
    };
    std::optional<Fk> fk;
    bool local{true};             // P1c1: conislocal, coninhcount (a partition's inherited ones)
    int64_t inhcount{};
    uint32_t parent_oid{};        // P1c2b: a key's conparentid, connoinherit
    bool noinherit{};
    std::vector<std::string> include;   // PB4: a key's INCLUDE columns
};

bool reads_column(const ast::Expr& e, std::string_view col);

// A column's default as PostgreSQL's pg_get_expr gives it: a string constant
// is the column's type's ('x'::character varying), the rest expr_sql's.
std::string default_sql(const ast::Expr& e, SqlType type)
{
    if (e.kind == ast::EK::literal && e.lit == ast::Lit::string) {
        SqlType t = type;
        t = unmodified(t);
        // PB3: bit without its length is "bit" (format_type's: bare bit is bit(1)).
        return expr_sql(e) + "::" + (t.id == TypeId::bpchar ? std::string("bpchar") : t.id == TypeId::bit ? std::string("\"bit\"") : type_name(t));
    }
    return expr_sql(e);
}

std::vector<ConstraintRow> constraint_rows(Storage& st, const Storage::Contents& c)
{
    std::vector<ConstraintRow> r;
    const auto indexes = index_rows(st, c);
    for (const auto& ix: indexes) {
        if (!ix.constraint) continue;
        auto t = st.table(rel_key(ix.schema, ix.table));
        r.push_back(ConstraintRow{st.key_pg_oid(ix.table_rid, 'c', ix.name), ix.schema, ix.schema_name, ix.table, ix.name,
                                  st.pg_oid(ix.table_rid), ix.primary ? 'p' : 'u', ix.oid, ix.attnums, ix.cols, {}});
        r.back().include = ix.inc_cols;   // PB4
        // P1c2b: index_constraint_create's: attached to its parent's (conislocal
        // false, coninhcount 1); connoinherit unless made for its parent's.
        r.back().local = !ix.parent_con;
        r.back().inhcount = ix.parent_con ? 1 : 0;
        r.back().parent_oid = ix.parent_con;
        r.back().noinherit = !ix.made_inh;
    }
    for (const auto& t: c.tables) {
        for (const auto& k: t->checks) {
            // conkey: the columns it reads, in the table's order.
            std::vector<int64_t> attnums;
            std::vector<std::string> cols;
            for (size_t i = 0; i < t->cols.size(); i++) {
                if (k.expr && reads_column(*k.expr, t->cols[i].name)) {
                    attnums.push_back(attnum_of(*t, i));
                    cols.push_back(t->cols[i].name);
                }
            }
            r.push_back(ConstraintRow{st.key_pg_oid(t->oid, 'c', k.name), t->schema, schema_text(c, t->schema), t->name, k.name,
                                      st.pg_oid(t->oid), 'c', 0, attnums, cols, k.expr ? expr_sql(*k.expr) : std::string(),
                                      k.validated});
            // P1c1: a partition's inherited ones (conislocal, coninhcount).
            r.back().local = k.local;
            r.back().inhcount = k.inherited;
        }
        // P1c1: a partition's NOT NULLs: its parent's inherited, its own local.
        std::shared_ptr<const Table> parent;
        if (t->partition()) {
            for (const auto& x: c.tables) {
                if (x->oid == t->part_parent) parent = x;
            }
        }
        auto nn_own = [&](size_t i) {
            if (!t->part_stmt) return true;
            return std::ranges::any_of(t->part_stmt->columns, [&](const ast::ColumnDef& cd) { return cd.not_null && cd.name == t->cols[i].name; });
        };
        // A column NOT NULL, or of the primary key: PostgreSQL's constraint
        // <table>_<column>_not_null.
        std::vector<bool> nn(t->cols.size());
        for (size_t i = 0; i < t->cols.size(); i++) nn[i] = t->cols[i].not_null;
        for (const auto& u: t->uniques) {
            if (!u.primary) continue;
            for (int col: u.cols) nn[size_t(col)] = true;
        }
        for (size_t i = 0; i < t->cols.size(); i++) {
            if (!nn[i]) continue;
            const auto name = t->cols[i].nn_name.empty() ? std::format("{}_{}_not_null", t->name, t->cols[i].name) : t->cols[i].nn_name;
            r.push_back(ConstraintRow{st.key_pg_oid(t->oid, 'n', name), t->schema, schema_text(c, t->schema), t->name, name,
                                      st.pg_oid(t->oid), 'n', 0, {int64_t(attnum_of(*t, i))}, {t->cols[i].name}, {}});
            if (parent) {
                const int pc = parent->find(t->cols[i].name);   // (E4: by name)
                const bool above = pc >= 0 && parent->cols[size_t(pc)].not_null;
                r.back().local = !above || (nn_own(i) && !t->cols[i].nn_merged);   // (P1c2b: ATTACH's merged: not local)
                r.back().inhcount = above ? 1 : 0;
            }
        }
    }
    // FK1: the foreign keys; conindid the referenced key's index.
    const size_t keys = r.size();
    for (const auto& t: c.tables) {
        for (const auto& f: t->fkeys) {
            auto parent = f.parent == t->oid ? t : st.table_of_rid(f.parent);
            if (!parent) continue;
            ConstraintRow k{st.pg_oid(f.oid), t->schema, schema_text(c, t->schema), t->name, f.name, st.pg_oid(t->oid), 'f', 0, {}, {}, {}};
            ConstraintRow::Fk x;
            for (int16_t a: f.cols) {
                const int i = column_at(*t, a);
                k.attnums.push_back(a);
                k.cols.push_back(i >= 0 ? t->cols[size_t(i)].name : std::string());
            }
            x.parent_oid = st.pg_oid(parent->oid);
            x.parent_schema = schema_text(c, parent->schema);
            x.parent = parent->name;
            for (int16_t a: f.parent_cols) {
                const int i = column_at(*parent, a);
                x.parent_attnums.push_back(a);
                x.parent_cols.push_back(i >= 0 ? parent->cols[size_t(i)].name : std::string());
            }
            if (auto tg = fk_target(st, *t, f)) {
                x.unique_name = tg->key->name;
                x.unique_constraint = false;
                for (size_t j = 0; j < keys; j++) {
                    if (r[j].table_oid == x.parent_oid && r[j].name == x.unique_name && (r[j].type == 'p' || r[j].type == 'u')) {
                        k.index = r[j].index;
                        x.unique_constraint = true;
                    }
                }
                // A unique index that is no constraint: conindid its own (K-R3).
                if (!x.unique_constraint) {
                    for (const auto& ix: indexes) {
                        if (ix.table_rid == parent->oid && ix.name == x.unique_name) k.index = ix.oid;
                    }
                }
            }
            x.upd = f.on_update;
            x.del = f.on_delete;
            x.match = f.match;
            x.deferrable = f.deferrable;
            x.deferred = f.deferred;
            x.validated = f.validated;
            x.enforced = f.enforced;
            x.def = fk_definition(st, *t, f, true);
            k.fk = std::move(x);
            // P1c4a: a partition's clone of its parent's (conparentid, conislocal, coninhcount).
            if (!f.parent_fk.empty() && t->partition()) {
                if (auto up = st.table_of_rid(t->part_parent)) {
                    auto pf = std::ranges::find(up->fkeys, f.parent_fk, &ForeignKey::name);
                    if (pf != up->fkeys.end()) {
                        k.local = false;
                        k.inhcount = 1;
                        k.parent_oid = st.pg_oid(pf->oid);
                    }
                }
            }
            const ConstraintRow top = k;
            r.push_back(std::move(k));
            // P1c4b: its constraints for the referenced table's partitions
            // (confrelid the partition, conparentid its parent's, conindid its key's index).
            auto part_oid = [&](uint64_t rid) -> uint32_t { return st.key_pg_oid(f.oid, 'r', std::to_string(rid)); };
            for (const auto& [rid, name]: f.ref_parts) {
                auto part = st.table_of_rid(rid);
                if (!part) continue;
                ConstraintRow cr = top;
                cr.oid = part_oid(rid);
                cr.name = name;
                cr.local = false;
                cr.inhcount = 1;
                cr.parent_oid = part->part_parent == f.parent ? st.pg_oid(f.oid) : part_oid(part->part_parent);
                cr.fk->parent_oid = st.pg_oid(part->oid);
                cr.fk->parent_schema = schema_text(c, part->schema);
                cr.fk->parent = part->name;
                cr.index = 0;
                for (const auto& u: part->uniques) {
                    if (u.name.empty() || u.cols.size() != f.parent_cols.size()) continue;
                    bool same = true;
                    for (int16_t a: f.parent_cols) {
                        const int i = column_at(*part, a);
                        same = same && i >= 0 && std::ranges::find(u.cols, i) != u.cols.end();
                    }
                    if (!same) continue;
                    for (const auto& ix: indexes) {
                        if (ix.table_rid == part->oid && ix.name == u.name) cr.index = ix.oid;
                    }
                    for (size_t j = 0; j < keys && !cr.index; j++) {
                        if (r[j].table_oid == st.pg_oid(part->oid) && r[j].name == u.name) cr.index = r[j].index;
                    }
                    if (cr.index) break;
                }
                ForeignKey g = f;
                g.parent = rid;
                cr.fk->def = fk_definition(st, *t, g, true);
                r.push_back(std::move(cr));
            }
        }
    }
    // H-R3: the domains' constraints (contypid): NOT NULL (PostgreSQL 17's
    // <domain>_not_null), the checks.
    for (const auto& u: st.user_types()) {
        if (u->kind != 'd') continue;
        const uint32_t toid = st.pg_oid(u->oid);
        if (u->not_null) {
            ConstraintRow k{st.key_pg_oid(u->oid, 'n', u->name + "_not_null"), u->schema, schema_text(c, u->schema), {}, u->name + "_not_null",
                            0, 'n', 0, {}, {}, {}};
            k.type_oid = toid;
            r.push_back(std::move(k));
        }
        for (const auto& x: u->checks) {
            // VALUE as PostgreSQL's deparse writes it (CoerceToDomainValue): the
            // bare name `value` outside quotes upper-cased.
            std::string text = x.expr ? expr_sql(*x.expr) : std::string();
            for (size_t i = 0; i < text.size();) {
                if (text[i] == '\'' || text[i] == '"') {
                    const char q = text[i];
                    for (i++; i < text.size(); i++) {
                        if (text[i] == q) {
                            if (i + 1 < text.size() && text[i + 1] == q) { i++; continue; }
                            break;
                        }
                    }
                    i++;
                    continue;
                }
                auto word = [&](size_t j) { return j < text.size() && (std::isalnum(uint8_t(text[j])) || text[j] == '_' || text[j] == '$'); };
                if (word(i)) {
                    size_t j = i;
                    while (word(j)) j++;
                    if (j - i == 5 && text.compare(i, 5, "value") == 0 && (i == 0 || text[i - 1] != '.') && (j >= text.size() || text[j] != '.')) {
                        text.replace(i, 5, "VALUE");
                    }
                    i = j;
                    continue;
                }
                i++;
            }
            ConstraintRow k{st.key_pg_oid(u->oid, 'c', x.name), u->schema, schema_text(c, u->schema), {}, x.name, 0, 'c', 0, {}, {},
                            std::move(text), x.validated};
            k.type_oid = toid;
            r.push_back(std::move(k));
        }
    }
    return r;
}

bool reads_column(const ast::Expr& e, std::string_view col)
{
    if (e.kind == ast::EK::column && e.text == col) return true;
    for (const auto& a: e.args) {
        if (a && reads_column(*a, col)) return true;
    }
    return e.else_ && reads_column(*e.else_, col);
}

std::string constraint_def(const ConstraintRow& k)
{
    if (k.type == 'c') return "CHECK (" + k.check + ")";
    if (k.fk) return k.fk->def;
    if (k.type == 'n') return k.cols.empty() ? std::string("NOT NULL") : "NOT NULL " + sql_ident(k.cols[0]);
    std::string r = k.type == 'p' ? "PRIMARY KEY (" : "UNIQUE (";
    for (size_t i = 0; i < k.cols.size(); i++) r += (i ? ", " : "") + sql_ident(k.cols[i]);
    return r + ")" + include_sql(k.include);   // PB4
}

// A table's or a view's row type (pg_class.reltype): its OID given for the
// session, as the keys' (P4).
int64_t row_type(Storage& st, uint64_t rid)
{
    return int64_t(st.key_pg_oid(rid, 't'));
}

}

std::string database_name(const Storage& st)
{
    // The server's name for it; else the file's name without its extension;
    // "memory" in memory.
    if (!st.name().empty()) return st.name();
    if (st.path().empty()) return "memory";
    return std::filesystem::path(st.path()).stem().string();
}

std::pair<const Session*, Storage*> session_scope_state() noexcept
{
    return {tls_session, tls_storage};
}

namespace {
thread_local bool tl_ctype_utf8 = false;   // L1: the running statement's database's (Storage::begin_statement)
}

uint16_t default_ctype_collation() noexcept
{
    return tl_ctype_utf8 ? CollCUtf8 : CollDefault;
}

void set_default_ctype_utf8(bool on) noexcept
{
    tl_ctype_utf8 = on;
}

void set_session_scope_state(const Session* s, Storage* st) noexcept
{
    tls_session = s;
    tls_storage = st;
}

SessionScope::SessionScope(const Session* s, Storage* st) noexcept: saved_(tls_session), saved_st_(tls_storage)
{
    tls_session = s;
    if (st) tls_storage = st;
}

SessionScope::~SessionScope()
{
    tls_session = saved_;
    tls_storage = saved_st_;
}

// The grammar's keywords (grammars/sql.peg's KW_ tokens), 'U' the ones that are
// names too (its kw_name), 'R' the others; bare column labels too: its bare_kw.
// Regenerated from the grammar when a keyword is added; the test "pg_get_keywords"
// checks each one's category against the parser.
const std::vector<SqlKeyword>& sql_keywords()
{
    static const std::vector<SqlKeyword> words{
        {"absolute", 'U', true},
        {"add", 'U'},
        {"all", 'R'},
        {"alter", 'U'},
        {"analyse", 'R'},
        {"analyze", 'R'},
        {"and", 'R'},
        {"any", 'U'},
        {"array", 'R'},
        {"as", 'R'},
        {"asc", 'R'},
        {"asensitive", 'U', true},
        {"backward", 'U', true},
        {"begin", 'U'},
        {"between", 'R'},
        {"binary", 'U', true},
        {"both", 'R'},
        {"by", 'U'},
        {"cascade", 'U'},
        {"case", 'R'},
        {"cast", 'R'},
        {"character", 'U'},
        {"characteristics", 'U'},
        {"check", 'R'},
        {"checkpoint", 'U'},
        {"close", 'U', true},
        {"collate", 'R'},
        {"column", 'R'},
        {"commit", 'U'},
        {"committed", 'U'},
        {"conflict", 'U'},
        {"constraint", 'R'},
        {"create", 'R'},
        {"cross", 'R'},
        {"current", 'U'},
        {"cursor", 'U', true},
        {"date", 'U'},
        {"deallocate", 'U'},
        {"declare", 'U', true},
        {"default", 'R'},
        {"deferrable", 'U'},
        {"delete", 'U'},
        {"desc", 'R'},
        {"distinct", 'R'},
        {"do", 'R'},
        {"double", 'U'},
        {"drop", 'R'},
        {"else", 'R'},
        {"end", 'R'},
        {"escape", 'U'},
        {"except", 'R'},
        {"execute", 'U'},
        {"exists", 'R'},
        {"explain", 'R'},
        {"extract", 'U'},
        {"false", 'R'},
        {"fetch", 'R'},
        {"filter", 'U'},
        {"first", 'U'},
        {"following", 'U'},
        {"for", 'R'},
        {"foreign", 'R'},
        {"forward", 'U', true},
        {"from", 'R'},
        {"full", 'R'},
        {"group", 'R'},
        {"groups", 'U'},
        {"having", 'R'},
        {"hold", 'U', true},
        {"if", 'U'},
        {"ilike", 'R'},
        {"in", 'R'},
        {"index", 'U'},
        {"inner", 'R'},
        {"insensitive", 'U', true},
        {"insert", 'U'},
        {"intersect", 'R'},
        {"interval", 'U'},
        {"into", 'R'},
        {"is", 'R'},
        {"isnull", 'R'},
        {"isolation", 'U'},
        {"join", 'R'},
        {"key", 'U'},
        {"last", 'U'},
        {"lateral", 'R'},
        {"leading", 'R'},
        {"left", 'R'},
        {"level", 'U'},
        {"like", 'R'},
        {"limit", 'R'},
        {"locked", 'U'},
        {"materialized", 'U'},
        {"move", 'U', true},
        {"natural", 'R'},
        {"next", 'U'},
        {"no", 'U', true},
        {"not", 'R'},
        {"nothing", 'U'},
        {"notnull", 'R'},
        {"nowait", 'U'},
        {"null", 'R'},
        {"nulls", 'U'},
        {"of", 'U'},
        {"offset", 'R'},
        {"on", 'R'},
        {"only", 'R'},
        {"operator", 'U'},
        {"or", 'R'},
        {"order", 'R'},
        {"outer", 'R'},
        {"over", 'U'},
        {"partition", 'U'},
        {"preceding", 'U'},
        {"precision", 'U'},
        {"prepare", 'U'},
        {"primary", 'R'},
        {"prior", 'U', true},
        {"range", 'U'},
        {"read", 'U'},
        {"recursive", 'U'},
        {"references", 'R'},
        {"reindex", 'U'},
        {"relative", 'U', true},
        {"release", 'U'},
        {"rename", 'U'},
        {"repeatable", 'U'},
        {"replace", 'U'},
        {"reset", 'U'},
        {"restrict", 'U'},
        {"returning", 'R'},
        {"right", 'R'},
        {"rollback", 'U'},
        {"row", 'U'},
        {"rows", 'U'},
        {"savepoint", 'U'},
        {"schema", 'U'},
        {"scroll", 'U', true},
        {"select", 'R'},
        {"serializable", 'U'},
        {"session", 'U'},
        {"set", 'U'},
        {"share", 'U'},
        {"show", 'U'},
        {"skip", 'U'},
        {"some", 'U'},
        {"start", 'U'},
        {"symmetric", 'R'},
        {"table", 'R'},
        {"temp", 'U'},
        {"temporary", 'U'},
        {"then", 'R'},
        {"time", 'U'},
        {"timestamp", 'U'},
        {"to", 'U'},
        {"trailing", 'R'},
        {"transaction", 'U'},
        {"trim", 'U'},
        {"true", 'R'},
        {"truncate", 'U'},
        {"unbounded", 'U'},
        {"uncommitted", 'U'},
        {"union", 'R'},
        {"unique", 'R'},
        {"update", 'U'},
        {"using", 'R'},
        {"vacuum", 'U'},
        {"values", 'U'},
        {"varying", 'U'},
        {"verbose", 'R'},
        {"view", 'U'},
        {"when", 'R'},
        {"where", 'R'},
        {"with", 'R'},
        {"without", 'U'},
        {"work", 'U'},
        {"write", 'U'},
        {"zone", 'U'},
    };
    return words;
}

uint64_t external_oid(std::string_view name, size_t place)
{
    static constexpr std::pair<std::string_view, uint64_t> System[] = {
        {"pg_type", 1247},       {"pg_enum", 3501},      {"pg_attribute", 1249}, {"pg_proc", 1255},       {"pg_class", 1259},
        {"pg_database", 1262},   {"pg_tablespace", 1213}, {"pg_am", 2601},        {"pg_attrdef", 2604},    {"pg_constraint", 2606},
        {"pg_description", 2609}, {"pg_shdescription", 2396}, {"pg_index", 2610},    {"pg_namespace", 2615},  {"pg_settings", 12030},
        {"pg_roles", 12001},     {"pg_tables", 12056},   {"pg_views", 12052},     {"pg_indexes", 12073},
        {"pg_sequence", 2224},   {"pg_depend", 2608},    {"pg_range", 3541},      {"pg_user", 12005},     {"pg_cursors", 12082},   {"pg_stat_activity", 12136}, {"pg_stat_database", 12142},   {"pg_prepared_statements", 12086},
        {"pg_collation", 3456},  {"pg_extension", 3079}, {"pg_conversion", 2607}, {"pg_cast", 2605},
        {"pg_operator", 2617},   {"pg_event_trigger", 3466}, {"pg_foreign_data_wrapper", 2328},
        {"pg_foreign_server", 1417}, {"pg_policy", 3256}, {"pg_opclass", 2616}, {"pg_opfamily", 2753},
        {"pg_statistic_ext", 3381}, {"pg_rewrite", 2618}, {"pg_trigger", 2620}, {"pg_inherits", 2611}, {"pg_partitioned_table", 3350},
        {"pg_publication", 6104}, {"pg_publication_rel", 6106}, {"pg_publication_namespace", 6237},
        {"pg_authid", 1260}, {"pg_auth_members", 1261}, {"pg_default_acl", 826}, {"pg_db_role_setting", 2964},
        {"pg_ts_dict", 3600}, {"pg_ts_parser", 3601}, {"pg_ts_config", 3602}, {"pg_ts_config_map", 3603}, {"pg_ts_template", 3764},
        {"pg_language", 2612}, {"pg_init_privs", 3394}, {"pg_transform", 3576}, {"pg_subscription", 6100},
        {"pg_largeobject_metadata", 2995}, {"pg_amop", 2602}, {"pg_amproc", 2603}, {"pg_seclabels", 12320}, {"pg_foreign_table", 3118},
        {"pg_seclabel", 3596}, {"pg_shseclabel", 3592}, {"pg_parameter_acl", 6243},
    };
    for (const auto& [n, o]: System) {
        if (n == name) return o;
    }
    return 10000 + place;   // below FirstNormalObjectId: the system's range
}

std::optional<std::string> view_definition_of(Storage& st, uint64_t oid)
{
    const auto c = st.contents();
    for (const auto* v: c.views) {
        if (st.pg_oid(v->oid) == oid) return view_definition(*v);
    }
    for (const auto& t: c.tables) {   // G11
        if (t->matview() && st.pg_oid(t->oid) == oid) return matview_definition(*t);
    }
    return std::nullopt;
}

namespace {

// The catalog's lookups of one version of it: a function of a catalog
// relation called a row at a time (oid::regclass, pg_table_is_visible,
// pg_get_constraintdef) finds its object by a hash, the lists built once
// (Q-R19: built at each call, 2000 tables' pg_class 1.7 s, a regclass
// constant's filter 8 s).
struct CatalogCache {
    uint64_t version{};
    std::vector<RelationRef> refs;
    std::unordered_map<uint64_t, size_t> by_oid;
    std::unordered_map<std::string, size_t> by_key;
    std::optional<std::vector<ConstraintRow>> constraints;
    std::unordered_map<uint64_t, size_t> constraint_by_oid;
    std::optional<std::vector<IndexRow>> indexes;
    std::unordered_map<uint64_t, size_t> index_by_oid;
};

CatalogCache& catalog_cache(Storage& st)
{
    auto& slot = st.catalog_cache();
    auto* c = static_cast<CatalogCache*>(slot.get());
    if (c && c->version == st.version()) return *c;
    auto fresh = std::make_shared<CatalogCache>();
    fresh->version = st.version();
    const auto contents = st.contents();
    auto& r = fresh->refs;
    for (const auto& t: contents.tables) r.push_back({st.pg_oid(t->oid), t->schema, t->name, 'r'});
    for (const auto* v: contents.views) r.push_back({st.pg_oid(v->oid), v->schema, v->name, 'v'});
    for (const auto& q: contents.sequences) r.push_back({st.pg_oid(q->oid), q->schema, q->name, 'S'});
    for (const auto& ix: index_rows(st, contents)) r.push_back({ix.oid, ix.schema, ix.name, 'i'});
    for (size_t i = 0; i < contents.externals.size(); i++) {
        r.push_back({external_oid(contents.externals[i].second->name, i), contents.externals[i].first,
                     contents.externals[i].second->name, 'v'});
    }
    for (size_t i = 0; i < r.size(); i++) {
        fresh->by_oid.emplace(r[i].oid, i);
        fresh->by_key.emplace(rel_key(r[i].schema, r[i].name), i);
    }
    slot = fresh;
    return *fresh;
}

}

std::optional<std::string> index_definition(Storage& st, uint64_t oid, int column)
{
    auto& cache = catalog_cache(st);
    if (!cache.indexes) {
        const auto c = st.contents();
        cache.indexes = index_rows(st, c);
        for (size_t i = 0; i < cache.indexes->size(); i++) cache.index_by_oid.emplace((*cache.indexes)[i].oid, i);
    }
    auto it = cache.index_by_oid.find(oid);
    if (it == cache.index_by_oid.end()) return std::nullopt;
    const auto& ix = (*cache.indexes)[it->second];
    if (column > 0) {
        if (size_t(column) > ix.cols.size() && size_t(column) <= ix.cols.size() + ix.inc_cols.size()) {   // PB4
            return sql_ident(ix.inc_cols[size_t(column) - ix.cols.size() - 1]);
        }
        if (size_t(column) > ix.cols.size()) return std::string{};
        if (size_t(column) <= ix.key_text.size() && !ix.key_text[size_t(column - 1)].empty()) return ix.key_text[size_t(column - 1)];
        if (size_t(column) <= ix.keys.size()) return ix.keys[size_t(column - 1)];
        return sql_ident(ix.cols[size_t(column - 1)]);
    }
    return index_def(ix);
}

std::optional<std::string> constraint_definition(Storage& st, uint64_t oid)
{
    auto& cache = catalog_cache(st);
    if (!cache.constraints) {
        const auto c = st.contents();
        cache.constraints = constraint_rows(st, c);
        for (size_t i = 0; i < cache.constraints->size(); i++) cache.constraint_by_oid.emplace((*cache.constraints)[i].oid, i);
    }
    auto it = cache.constraint_by_oid.find(oid);
    if (it == cache.constraint_by_oid.end()) return std::nullopt;
    return constraint_def((*cache.constraints)[it->second]);
}

const std::vector<RelationRef>& relation_refs(Storage& st)
{
    return catalog_cache(st).refs;
}

const RelationRef* relation_ref(Storage& st, uint64_t oid)
{
    auto& c = catalog_cache(st);
    auto it = c.by_oid.find(oid);
    return it == c.by_oid.end() ? nullptr : &c.refs[it->second];
}

const RelationRef* relation_ref_by_key(Storage& st, std::string_view key)
{
    auto& c = catalog_cache(st);
    auto it = c.by_key.find(std::string(key));
    return it == c.by_key.end() ? nullptr : &c.refs[it->second];
}

Expected<std::shared_ptr<External>> sequence_relation(std::shared_ptr<const Sequence> q)
{
    // The reading statement's storage: its session's state of the sequence.
    auto rel = std::make_shared<CatalogRelation>(q->name,
        std::initializer_list<Col>{{"last_value", CT::i8}, {"log_cnt", CT::i8}, {"is_called", CT::boolean}},
        [q] {
            CRows r;
            if (!tls_storage) return r;
            if (auto v = tls_storage->sequence_value(*q)) r.push_back({v->last, int64_t(0), v->called});
            return r;
        });
    LOGOS_TRY(auto e, make_external(q->name, std::move(rel)));
    e->types = {SqlType{TypeId::int8}, SqlType{TypeId::int8}, SqlType{TypeId::boolean}};
    return e;
}

Expected<void> attach_catalog_relations(Storage& st)
{
    Storage* sp = &st;
    auto add = [&](uint64_t schema, std::string name, std::initializer_list<Col> cols,
                   std::function<CRows(Storage&, const Storage::Contents&)> fn) -> Expected<void> {
        // The reading statement's session's storage (another session's
        // catalog is not this one's); the one attached to outside a statement.
        // A row shorter than the columns: the rest NULL (columns PostgreSQL
        // has that the engine never sets, appended to a relation).
        std::vector<Cell> pads;
        for (const auto& col: cols) pads.push_back(col.pad);
        auto rel = std::make_shared<CatalogRelation>(name, cols, [sp, fn = std::move(fn), pads = std::move(pads)] {
            Storage& cur = tls_storage ? *tls_storage : *sp;
            const auto c = cur.contents();
            auto r = fn(cur, c);
            for (auto& row: r) {
                for (size_t i = row.size(); i < pads.size(); i++) row.push_back(pads[i]);
            }
            return r;
        });
        LOGOS_TRY(auto e, make_external(std::move(name), std::move(rel)));
        // PostgreSQL's types, not the table model's.
        e->types.clear();
        for (const auto& col: cols) e->types.push_back(sql_type(col.type));
        return st.attach(std::move(e), schema);
    };
    auto pg = [](Storage& st, uint64_t rid) { return int64_t(st.pg_oid(rid)); };

    // ---- pg_catalog

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_namespace",
                       {{"oid", CT::oid}, {"nspname", CT::name}, {"nspowner", CT::oid}, {"nspacl", CT::aclv}},
                       [pg](Storage& st, const Storage::Contents& c) {
        CRows r;
        // public is the database owner's, as PostgreSQL's (the role pg_database_owner).
        for (const auto& [n, o]: c.schemas) {
            const int64_t owner = st.owner_of(o) ? owner_oid(st, o) : n == "public" ? int64_t(6171) : RoleOid;
            r.push_back({pg(st, o), n, owner, obj_acl_cell(st, o)});
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_class",
                       {{"oid", CT::oid}, {"relname", CT::name}, {"relnamespace", CT::oid}, {"reltype", CT::oid},
                        {"reloftype", CT::oid}, {"relowner", CT::oid}, {"relam", CT::oid}, {"relfilenode", CT::oid},
                        {"reltablespace", CT::oid}, {"relpages", CT::i4}, {"reltuples", CT::f4}, {"relallvisible", CT::i4},
                        {"reltoastrelid", CT::oid}, {"relhasindex", CT::boolean}, {"relisshared", CT::boolean},
                        {"relpersistence", CT::chr}, {"relkind", CT::chr}, {"relnatts", CT::i2}, {"relchecks", CT::i2},
                        {"relhasrules", CT::boolean}, {"relhastriggers", CT::boolean}, {"relhassubclass", CT::boolean},
                        {"relrowsecurity", CT::boolean}, {"relforcerowsecurity", CT::boolean}, {"relispopulated", CT::boolean},
                        {"relreplident", CT::chr}, {"relispartition", CT::boolean}, {"relrewrite", CT::oid},
                        {"relacl", CT::aclv}, {"reloptions", CT::textv}, {"relpartbound", CT::text},
                        {"relfrozenxid", CT::xid, Cell{int64_t(0)}}, {"relminmxid", CT::xid, Cell{int64_t(0)}},
                        {"relallfrozen", CT::i4, Cell{int64_t(0)}}},
                       [pg](Storage& st, const Storage::Contents& c) {
        CRows r;
        auto row = [&](int64_t oid, const std::string& name, uint64_t schema, int64_t am, char kind, size_t natts,
                       size_t checks, bool has_index, int64_t type, bool has_triggers = false, uint64_t owner_rid = 0,
                       bool populated = true, bool rls = false, bool rls_force = false, Cell reloptions = {}, bool unlogged = false,
                       bool subclass = false, bool partition = false, Cell bound = {}) {
            // PostgreSQL's statistics of a relation never analyzed: a table's
            // -1 rows and 0 pages, an index's 0 rows and 1 page (its metapage).
            const bool ix = kind == 'i';   // (a partitioned index, I, has no pages: 0, -1 as a partitioned table's)
            r.push_back({oid, name, pg(st, schema), type, int64_t(0), owner_rid ? owner_oid(st, owner_rid) : RoleOid, am, int64_t(0), int64_t(0), int64_t(ix ? 1 : 0),
                         ix ? 0.0 : -1.0, int64_t(0), int64_t(0), has_index, false,
                         std::string(Storage::is_temp_schema(st.schema_name(schema)) ? "t" : unlogged ? "u" : "p"), std::string(1, kind),
                         int64_t(natts), int64_t(checks), false, has_triggers, subclass, rls, rls_force, populated, std::string("d"), partition,
                         int64_t(0), kind == 'i' || kind == 'I' || kind == 'c' || !owner_rid ? Cell{} : obj_acl_cell(st, owner_rid), std::move(reloptions),
                         std::move(bound)});
        };
        // H-R5, H-R7: a relation's options as written (name=value).
        auto options_cell = [](const std::vector<std::pair<std::string, std::string>>& os) -> Cell {
            if (os.empty()) return {};
            ArrayBuilder ob(TypeId::text);
            for (const auto& o: os) ob.push(Value::of_text(TypeId::text, o.first + "=" + o.second));
            return Cell(std::move(ob).finish());
        };
        for (const auto& t: c.tables) {
            bool subclass = false;
            Cell bound;
            if (t->part_spec || t->partition()) {   // P1b
                auto tree = partition_tree(st, t->oid);
                if (tree && *tree) {
                    const auto& tr = **tree;
                    if (auto nit = tr.nodes.find(t->oid); nit != tr.nodes.end()) subclass = !nit->second->children.empty();
                    if (auto it = tr.parent.find(t->oid); it != tr.parent.end()) {
                        bound = Cell{partition_bound_text(it->second.first->children[it->second.second], *it->second.first)};
                    }
                }
            }
            row(pg(st, t->oid), t->name, t->schema, t->part_spec ? 0 : 2, t->matview() ? 'm' : t->part_spec ? 'p' : 'r',
                std::max<size_t>(size_t(t->natts), t->cols.size()), t->checks.size(),
                has_indexes(*t, c), row_type(st, t->oid), !t->triggers.empty(), t->oid, t->populated, t->rls, t->rls_force,
                options_cell(t->reloptions), t->unlogged, subclass, t->partition(), std::move(bound));
        }
        for (const auto* v: c.views) {
            auto cols = view_cols(st, *v);
            Cell opts = options_cell(v->options);
            row(pg(st, v->oid), v->name, v->schema, 0, 'v', cols ? cols->names.size() : 0, 0, false, row_type(st, v->oid), !v->triggers.empty(), v->oid,
                true, false, false, std::move(opts));
        }
        for (const auto& ix: index_rows(st, c)) {
            row(int64_t(ix.oid), ix.name, ix.schema, ix.gist ? 783 : ix.gin ? 2742 : 403, ix.parted ? 'I' : 'i', ix.cols.size() + ix.inc_cols.size(), 0, false, 0, false,
                ix.table_rid, true, false, false, options_cell(ix.reloptions), false, ix.children, ix.parent != 0);
        }
        for (const auto& q: c.sequences) row(pg(st, q->oid), q->name, q->schema, 0, 'S', 3, 0, false, 0, false, q->oid);
        for (const auto& u: c.types) {   // a composite type's relation (G3c)
            if (u->kind == 'c') row(int64_t(st.key_pg_oid(u->oid, 't')), u->name, u->schema, 0, 'c', u->attrs.size(), 0, false, pg(st, u->oid), false, u->oid);
        }
        for (size_t i = 0; i < c.externals.size(); i++) {
            const auto& [schema, e] = c.externals[i];
            row(int64_t(external_oid(e->name, i)), e->name, schema, 0, 'v', e->cols.size(), 0, false, 0);
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_attribute",
                       {{"attrelid", CT::oid}, {"attname", CT::name}, {"atttypid", CT::oid}, {"attlen", CT::i2},
                        {"attnum", CT::i2}, {"attcacheoff", CT::i4}, {"atttypmod", CT::i4}, {"attndims", CT::i2},
                        {"attbyval", CT::boolean}, {"attalign", CT::chr}, {"attstorage", CT::chr}, {"attcompression", CT::chr},
                        {"attnotnull", CT::boolean}, {"atthasdef", CT::boolean}, {"atthasmissing", CT::boolean},
                        {"attidentity", CT::chr}, {"attgenerated", CT::chr}, {"attisdropped", CT::boolean},
                        {"attislocal", CT::boolean}, {"attinhcount", CT::i2}, {"attcollation", CT::oid},
                        {"attstattarget", CT::i2}, {"attacl", CT::aclv}, {"attoptions", CT::textv},
                        {"attfdwoptions", CT::textv}, {"attmissingval", CT::text}},
                       [pg](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& t: c.tables) {
            const uint64_t rel_oid = t->oid;
            std::vector<std::string> names;
            std::vector<SqlType> types;
            std::vector<bool> nn, def;
            std::vector<int64_t> nums;
            std::vector<char> ident;
            std::vector<int64_t> type_oids;
            std::vector<char> gen;
            for (size_t i = 0; i < t->cols.size(); i++) {
                const auto& col = t->cols[i];
                names.push_back(col.name);
                types.push_back(col.type);
                nn.push_back(col.not_null);
                gen.push_back(col.generated ? col.gen_kind : 0);
                // An identity's is internal (SQ3); a domain's the domain's (G3b); a generated column's its expression (G4).
                def.push_back((bool(col.default_) && !col.identity && !col.domain_default) || col.generated);
                nums.push_back(attnum_of(*t, i));
                ident.push_back(col.identity);
                type_oids.push_back(col.domain ? pg(st, col.domain) : col.domain_elem ? int64_t(st.key_pg_oid(col.domain_elem, 'a')) : 0);
            }
            const size_t first = r.size();
            attribute_rows(r, pg(st, rel_oid), names, types, nn, def, nums, std::max<int64_t>(t->natts, int64_t(t->cols.size())), ident,
                           type_oids, gen);
            if (st.acl_of(rel_oid)) {   // G7b: the columns' privileges
                for (size_t k = first; k < r.size(); k++) {
                    if (auto* n = std::get_if<int64_t>(&r[k][4]); n && *n > 0) r[k][22] = col_acl_cell(st, rel_oid, int16_t(*n));
                }
            }
            if (t->partition()) {   // P1c1: a partition's columns are inherited
                for (size_t k = first; k < r.size(); k++) {
                    if (auto* n = std::get_if<int64_t>(&r[k][4]); n && *n > 0) {
                        r[k][18] = false;
                        r[k][19] = int64_t(1);
                    }
                }
            }
        }
        for (const auto* v: c.views) {
            if (auto cols = view_cols(st, *v)) attribute_rows(r, pg(st, v->oid), cols->names, cols->types, {}, {});
        }
        for (const auto& ix: index_rows(st, c)) {
            auto t = st.table(rel_key(ix.schema, ix.table));
            if (!t) continue;
            std::vector<SqlType> types = ix.types;
            if (types.empty()) {
                for (auto n: ix.attnums) {
                    const int col = column_at(*t, int16_t(n));
                    types.push_back(col >= 0 ? t->cols[size_t(col)].type : SqlType{TypeId::text});
                }
            }
            std::vector<std::string> names = ix.cols;   // PB4: then its INCLUDE columns
            names.insert(names.end(), ix.inc_cols.begin(), ix.inc_cols.end());
            types.resize(ix.cols.size(), SqlType{TypeId::text});
            types.insert(types.end(), ix.inc_types.begin(), ix.inc_types.end());
            attribute_rows(r, int64_t(ix.oid), names, types, {}, {});
        }
        for (size_t i = 0; i < c.externals.size(); i++) {
            const auto& e = c.externals[i].second;
            attribute_rows(r, int64_t(external_oid(e->name, i)), e->cols, e->types, {}, {});
        }
        for (const auto& q: c.sequences) {
            attribute_rows(r, pg(st, q->oid), {"last_value", "log_cnt", "is_called"},
                           {SqlType{TypeId::int8}, SqlType{TypeId::int8}, SqlType{TypeId::boolean}}, {true, true, true}, {});
        }
        for (const auto& u: c.types) {   // a composite type's attributes (G3c)
            if (u->kind != 'c') continue;
            std::vector<std::string> names;
            std::vector<SqlType> types;
            std::vector<int64_t> type_oids;
            for (size_t i = 0; i < u->attrs.size(); i++) {
                names.push_back(u->attrs[i].name);
                types.push_back(u->attrs[i].type);
                type_oids.push_back(u->attr_domains[i] ? pg(st, u->attr_domains[i]) : 0);
            }
            attribute_rows(r, int64_t(st.key_pg_oid(u->oid, 't')), names, types, {}, {}, {}, 0, {}, type_oids);
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_type",
                       {{"oid", CT::oid}, {"typname", CT::name}, {"typnamespace", CT::oid}, {"typowner", CT::oid},
                        {"typlen", CT::i2}, {"typbyval", CT::boolean}, {"typtype", CT::chr}, {"typcategory", CT::chr},
                        {"typispreferred", CT::boolean}, {"typisdefined", CT::boolean}, {"typdelim", CT::chr},
                        {"typrelid", CT::oid}, {"typelem", CT::oid}, {"typarray", CT::oid}, {"typinput", CT::regproc},
                        {"typalign", CT::chr}, {"typstorage", CT::chr}, {"typnotnull", CT::boolean}, {"typbasetype", CT::oid},
                        {"typtypmod", CT::i4}, {"typndims", CT::i4}, {"typcollation", CT::oid}, {"typdefault", CT::text},
                        {"typacl", CT::aclv},
                        {"typoutput", CT::regproc, reg(0, "")}, {"typreceive", CT::regproc, reg(0, "")},
                        {"typsend", CT::regproc, reg(0, "")}, {"typmodin", CT::regproc, reg(0, "")},
                        {"typmodout", CT::regproc, reg(0, "")}, {"typanalyze", CT::regproc, reg(0, "")},
                        {"typsubscript", CT::regproc, reg(0, "")}, {"typdefaultbin", CT::text}},
                       [pg](Storage& st, const Storage::Contents& c) {
        CRows r;
        // A table's and a view's row type, and its array (PostgreSQL makes both).
        auto composite = [&](uint64_t rid, const std::string& name, uint64_t schema) {
            const int64_t t = row_type(st, rid), a = int64_t(st.key_pg_oid(rid, 'a'));
            r.push_back({t, name, pg(st, schema), owner_oid(st, rid), int64_t(-1), false, std::string("c"), std::string("C"), false, true,
                         std::string(","), pg(st, rid), int64_t(0), a, reg(2290, "record_in"), std::string("d"), std::string("x"),
                         false, int64_t(0), int64_t(-1), int64_t(0), int64_t(0), Cell{}, Cell{}});
            r.push_back({a, "_" + name, pg(st, schema), owner_oid(st, rid), int64_t(-1), false, std::string("b"), std::string("A"), false, true,
                         std::string(","), int64_t(0), t, int64_t(0), reg(750, "array_in"), std::string("d"), std::string("x"),
                         false, int64_t(0), int64_t(-1), int64_t(0), int64_t(0), Cell{}, Cell{}});
        };
        for (const auto& t: c.tables) composite(t->oid, t->name, t->schema);
        for (const auto* v: c.views) composite(v->oid, v->name, v->schema);
        // G3: the user types and their arrays.
        for (const auto& u: c.types) {
            if (u->kind == 'c') {
                // A composite (G3c): its relation of kind 'c' (its row type's
                // key 't' the relation's OID, as a table's is its row type's).
                const int64_t t = pg(st, u->oid), a = int64_t(st.key_pg_oid(u->oid, 'a'));
                r.push_back({t, u->name, pg(st, u->schema), owner_oid(st, u->oid), int64_t(-1), false, std::string("c"), std::string("C"), false, true,
                             std::string(","), int64_t(st.key_pg_oid(u->oid, 't')), int64_t(0), a, reg(2290, "record_in"), std::string("d"),
                             std::string("x"), false, int64_t(0), int64_t(-1), int64_t(0), int64_t(0), Cell{}, obj_acl_cell(st, u->oid)});
                r.push_back({a, "_" + u->name, pg(st, u->schema), owner_oid(st, u->oid), int64_t(-1), false, std::string("b"), std::string("A"), false,
                             true, std::string(","), int64_t(0), t, int64_t(0), reg(750, "array_in"), std::string("d"), std::string("x"),
                             false, int64_t(0), int64_t(-1), int64_t(0), int64_t(0), Cell{}, Cell{}});
                continue;
            }
            if (u->kind == 'd') {
                // A domain (G3b): its base's facts.
                const int64_t oid = pg(st, u->oid), a = int64_t(st.key_pg_oid(u->oid, 'a'));
                const SqlType b = u->base;
                const auto* f = facts_of(b.id == TypeId::array ? b.elem : b.id);
                const std::string cat = b.id == TypeId::array ? "A" : b.id == TypeId::enum_ ? "E" : f ? std::string(1, f->category) : "U";
                r.push_back({oid, u->name, pg(st, u->schema), owner_oid(st, u->oid), int64_t(b.id == TypeId::array ? -1 : pg_type_len(b.id)),
                             byval_of(b), std::string("d"), cat, false, true, std::string(","), int64_t(0), int64_t(0), a,
                             reg(2597, "domain_in"), std::string(1, f ? f->align : 'i'), std::string(1, f ? f->storage : 'x'),
                             u->not_null, u->parent ? pg(st, u->parent) : int64_t(pg_type_oid(b)), u->parent ? int64_t(-1) : typmod(b),
                             int64_t(b.id == TypeId::array ? 1 : 0),
                             collation_of(b),
                             u->default_ ? Cell{expr_sql(*u->default_)} : Cell{}, obj_acl_cell(st, u->oid)});
                r.push_back({a, "_" + u->name, pg(st, u->schema), owner_oid(st, u->oid), int64_t(-1), false, std::string("b"), std::string("A"), false,
                             true, std::string(","), int64_t(0), oid, int64_t(0), reg(750, "array_in"), std::string("i"), std::string("x"),
                             false, int64_t(0), int64_t(-1), int64_t(0), int64_t(0), Cell{}, Cell{}});
                continue;
            }
            if (u->kind == 'r') {
                // G14: a range, its multirange, the arrays of both.
                const auto& d = range_desc(u->mod);
                const auto* f = facts_of(u->base.id == TypeId::array ? TypeId::array : u->base.id);
                const std::string align(1, f && f->align == 'd' ? 'd' : 'i');
                auto add = [&](uint32_t oid, const std::string& name, uint64_t schema, char kind, uint32_t array, PgProc in) {
                    // A multirange has no privileges of its own (its range's are checked).
                    r.push_back({int64_t(oid), name, pg(st, schema), owner_oid(st, u->oid), int64_t(-1), false, std::string(1, kind),
                                 std::string("R"), false, true, std::string(","), int64_t(0), int64_t(0), int64_t(array),
                                 reg(in.oid, in.name), align, std::string("x"), false, int64_t(0), int64_t(-1), int64_t(0),
                                 int64_t(0), Cell{}, kind == 'r' ? obj_acl_cell(st, u->oid) : Cell{}});
                    r.push_back({int64_t(array), "_" + name, pg(st, schema), owner_oid(st, u->oid), int64_t(-1), false, std::string("b"),
                                 std::string("A"), false, true, std::string(","), int64_t(0), int64_t(oid), int64_t(0),
                                 reg(750, "array_in"), align, std::string("x"), false, int64_t(0), int64_t(-1), int64_t(0),
                                 int64_t(0), Cell{}, Cell{}});
                };
                add(d.oid, u->name, u->schema, 'r', d.array_oid, PgProc{3834, "range_in"});
                add(d.mr_oid, u->mr_name, u->mr_schema, 'm', d.mr_array_oid, PgProc{4231, "multirange_in"});
                continue;
            }
            const auto& d = enum_desc(u->mod);
            r.push_back({int64_t(d.oid), u->name, pg(st, u->schema), owner_oid(st, u->oid), int64_t(4), true, std::string("e"), std::string("E"),
                         false, true, std::string(","), int64_t(0), int64_t(0), int64_t(d.array_oid), reg(3504, "enum_in"),
                         std::string("i"), std::string("p"), false, int64_t(0), int64_t(-1), int64_t(0), int64_t(0), Cell{}, obj_acl_cell(st, u->oid)});
            r.push_back({int64_t(d.array_oid), "_" + u->name, pg(st, u->schema), owner_oid(st, u->oid), int64_t(-1), false, std::string("b"),
                         std::string("A"), false, true, std::string(","), int64_t(0), int64_t(d.oid), int64_t(0), reg(750, "array_in"),
                         std::string("i"), std::string("x"), false, int64_t(0), int64_t(-1), int64_t(0), int64_t(0), Cell{}, Cell{}});
        }
        // F7: the pseudo-types that are not values (void, trigger, the polymorphic ones).
        for (const auto& p: pseudo_types()) {
            r.push_back({int64_t(p.oid), std::string(p.name), int64_t(11), RoleOid, int64_t(p.oid == 2275 ? -2 : 4), true,
                         std::string("p"), std::string("P"),
                         false, true, std::string(","), int64_t(0), int64_t(0), int64_t(0), reg(0, ""), std::string("i"),
                         std::string("p"), false, int64_t(0), int64_t(-1), int64_t(0), int64_t(0), Cell{}, Cell{}});
        }
        for (const auto& f: Types) {
            const SqlType t{f.t};
            const auto in = pg_type_input(t);
            r.push_back({int64_t(pg_type_oid(t)), std::string(f.name), int64_t(11), RoleOid, int64_t(pg_type_len(f.t)), f.byval,
                         std::string(1, f.kind), std::string(1, f.category), f.preferred, true, std::string(","), int64_t(0),
                         int64_t(0), int64_t(pg_array_oid(f.t)), reg(in.oid, in.name), std::string(1, f.align),
                         std::string(1, f.storage), false, int64_t(0), int64_t(-1), int64_t(0), collation_of(f.t), Cell{}, Cell{}});
            if (const uint32_t a = pg_array_oid(f.t)) {
                r.push_back({int64_t(a), "_" + std::string(f.name), int64_t(11), RoleOid, int64_t(-1), false, std::string("b"),
                             std::string("A"), false, true, std::string(","), int64_t(0), int64_t(pg_type_oid(t)), int64_t(0),
                             reg(750, "array_in"), std::string(f.align == 'd' ? "d" : "i"), std::string("x"), false, int64_t(0),
                             int64_t(-1), int64_t(0), collation_of(f.t), Cell{}, Cell{}});
            }
        }
        // int2vector, oidvector (docs/sql-pg-dump-design.md, 2): their element's arrays, from 0.
        for (const auto& [oid, name, elem, in, in_name]: {std::tuple{22, "int2vector", 21, 40, "int2vectorin"},
                                                          std::tuple{30, "oidvector", 26, 54, "oidvectorin"}}) {
            r.push_back({int64_t(oid), std::string(name), int64_t(11), RoleOid, int64_t(-1), false, std::string("b"),
                         std::string("A"), false, true, std::string(","), int64_t(0), int64_t(elem), int64_t(0),
                         reg(uint32_t(in), in_name), std::string("i"), std::string("p"), false, int64_t(0), int64_t(-1), int64_t(0),
                         int64_t(0), Cell{}, Cell{}});
        }
        // G14: the built-in ranges, their multiranges and the arrays of both.
        for (int32_t i = 0; i < BuiltinRanges; i++) {
            const auto& d = range_desc(i);
            const std::string align(1, d.subtype.id == TypeId::int4 || d.subtype.id == TypeId::date || d.subtype.id == TypeId::numeric ? 'i' : 'd');
            auto add = [&](uint32_t oid, const std::string& name, char kind, uint32_t array, PgProc in) {
                r.push_back({int64_t(oid), name, int64_t(11), RoleOid, int64_t(-1), false, std::string(1, kind), std::string("R"), false,
                             true, std::string(","), int64_t(0), int64_t(0), int64_t(array), reg(in.oid, in.name), align,
                             std::string("x"), false, int64_t(0), int64_t(-1), int64_t(0), int64_t(0), Cell{}, Cell{}});
                r.push_back({int64_t(array), "_" + name, int64_t(11), RoleOid, int64_t(-1), false, std::string("b"), std::string("A"),
                             false, true, std::string(","), int64_t(0), int64_t(oid), int64_t(0), reg(750, "array_in"), align,
                             std::string("x"), false, int64_t(0), int64_t(-1), int64_t(0), int64_t(0), Cell{}, Cell{}});
            };
            add(d.oid, d.name, 'r', d.array_oid, PgProc{3834, "range_in"});
            add(d.mr_oid, d.mr_name, 'm', d.mr_array_oid, PgProc{4231, "multirange_in"});
        }
        return r;
    }));

    // G3: an enum's labels (enumsortorder: the order key in steps, PostgreSQL's
    // 1, 2, ... of a new type and the middles of ADD VALUE).
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_enum",
                       {{"oid", CT::oid}, {"enumtypid", CT::oid}, {"enumsortorder", CT::f4}, {"enumlabel", CT::name}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& u: c.types) {
            if (u->kind != 'e') continue;   // a composite's mod is its record shape's
            const auto& d = enum_desc(u->mod);
            for (const auto& l: d.labels) {
                r.push_back({int64_t(st.key_pg_oid(u->oid, 'e', l.label)), int64_t(d.oid),
                             double(l.key) / double(EnumKeyStep) + 1.0, l.label});
            }
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_proc",
                       {{"oid", CT::oid}, {"proname", CT::name}, {"pronamespace", CT::oid}, {"proowner", CT::oid},
                        {"prolang", CT::oid}, {"procost", CT::f4}, {"prorows", CT::f4}, {"provariadic", CT::oid},
                        {"prokind", CT::chr}, {"prosecdef", CT::boolean}, {"proleakproof", CT::boolean},
                        {"proisstrict", CT::boolean}, {"proretset", CT::boolean}, {"provolatile", CT::chr},
                        {"proparallel", CT::chr}, {"pronargs", CT::i2}, {"pronargdefaults", CT::i2}, {"prorettype", CT::oid},
                        {"proargtypes", CT::oidvec}, {"proallargtypes", CT::oidv}, {"proargmodes", CT::textv},
                        {"proargnames", CT::textv}, {"prosrc", CT::text}, {"proacl", CT::aclv}, {"proconfig", CT::textv},
                        {"prosupport", CT::regproc, reg(0, "")}, {"proargdefaults", CT::text}, {"protrftypes", CT::oidv},
                        {"probin", CT::text}, {"prosqlbody", CT::text}},
                       [pg](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& p: pg_procs()) {
            uint32_t ret = 0;
            for (const auto& f: Types) {
                if (pg_type_input(SqlType{f.t}).oid == p.oid) ret = pg_type_oid(SqlType{f.t});
            }
            if (p.oid == 750) ret = 2277;   // array_in: anyarray
            if (p.oid == 3834) ret = 3831;  // range_in: anyrange (G14)
            if (p.oid == 4231) ret = 4537;  // multirange_in: anymultirange
            r.push_back({int64_t(p.oid), std::string(p.name), int64_t(11), RoleOid, int64_t(12), 1.0, 0.0, int64_t(0),
                         std::string("f"), false, false, true, false, std::string("s"), std::string("s"), int64_t(1),
                         int64_t(0), int64_t(ret), int_array(TypeId::oid, {2275}), Cell{}, Cell{}, Cell{}, std::string(p.name), Cell{}, Cell{}});
        }
        // User functions (docs/sql-functions-design.md).
        for (const auto& f: c.functions) {
            r.push_back(pg_proc_row(st, *f, pg(st, f->schema)));
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_index",
                       {{"indexrelid", CT::oid}, {"indrelid", CT::oid}, {"indnatts", CT::i2}, {"indnkeyatts", CT::i2},
                        {"indisunique", CT::boolean}, {"indnullsnotdistinct", CT::boolean}, {"indisprimary", CT::boolean},
                        {"indisexclusion", CT::boolean}, {"indimmediate", CT::boolean}, {"indisclustered", CT::boolean},
                        {"indisvalid", CT::boolean}, {"indcheckxmin", CT::boolean}, {"indisready", CT::boolean},
                        {"indislive", CT::boolean}, {"indisreplident", CT::boolean}, {"indkey", CT::i2vec},
                        {"indcollation", CT::oidvec}, {"indclass", CT::oidvec}, {"indoption", CT::i2vec}, {"indexprs", CT::text},
                        {"indpred", CT::text}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& ix: index_rows(st, c)) {
            const int64_t n = int64_t(ix.attnums.size());
            std::vector<int64_t> all = ix.attnums;   // PB4: indkey's INCLUDE columns after the keys
            all.insert(all.end(), ix.inc_attnums.begin(), ix.inc_attnums.end());
            r.push_back({int64_t(ix.oid), int64_t(st.pg_oid(ix.table_rid)), int64_t(all.size()), n, ix.unique, ix.nulls_not_distinct, ix.primary,
                         false, true, false, ix.valid, false, true, true, false, int_array(TypeId::int2, all),
                         int_array(TypeId::oid, std::vector<int64_t>(ix.attnums.size(), 0)),
                         int_array(TypeId::oid, std::vector<int64_t>(ix.attnums.size(), ix.opclass_oid)),
                         int_array(TypeId::int2, ix.options.empty() ? std::vector<int64_t>(ix.attnums.size(), 0)
                                                                    : std::vector<int64_t>(ix.options.begin(), ix.options.end())),
                         ix.exprs.empty() ? Cell{} : Cell{ix.exprs}, ix.pred.empty() ? Cell{} : Cell{ix.pred}});
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_constraint",
                       {{"oid", CT::oid}, {"conname", CT::name}, {"connamespace", CT::oid}, {"contype", CT::chr},
                        {"condeferrable", CT::boolean}, {"condeferred", CT::boolean}, {"conenforced", CT::boolean},
                        {"convalidated", CT::boolean}, {"conrelid", CT::oid}, {"contypid", CT::oid}, {"conindid", CT::oid}, {"conparentid", CT::oid},
                        {"confrelid", CT::oid}, {"confupdtype", CT::chr}, {"confdeltype", CT::chr},
                        {"confmatchtype", CT::chr}, {"conislocal", CT::boolean}, {"coninhcount", CT::i2},
                        {"connoinherit", CT::boolean}, {"conkey", CT::i2v}, {"confkey", CT::i2v}, {"conbin", CT::text},
                        {"conperiod", CT::boolean, Cell{false}}, {"conpfeqop", CT::oidv}, {"conppeqop", CT::oidv},
                        {"conffeqop", CT::oidv}, {"confdelsetcols", CT::i2v}, {"conexclop", CT::oidv}},
                       [pg](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& k: constraint_rows(st, c)) {
            if (k.fk) {
                const auto& f = *k.fk;
                r.push_back({int64_t(k.oid), k.name, pg(st, k.schema), std::string(1, k.type), f.deferrable, f.deferred, f.enforced, f.validated,
                             int64_t(k.table_oid), int64_t(0), int64_t(k.index), int64_t(k.parent_oid), int64_t(f.parent_oid), std::string(1, f.upd),
                             std::string(1, f.del), std::string(1, f.match), k.local, k.inhcount, true,
                             int_array(TypeId::int2, k.attnums), int_array(TypeId::int2, f.parent_attnums), Cell{}});
                continue;
            }
            r.push_back({int64_t(k.oid), k.name, pg(st, k.schema), std::string(1, k.type), false, false, true, k.validated,
                         int64_t(k.table_oid), int64_t(k.type_oid), int64_t(k.index), int64_t(k.parent_oid), int64_t(0), std::string(" "),
                         std::string(" "), std::string(" "), k.local, k.inhcount, (k.type == 'c' && !k.type_oid) || k.noinherit,
                         k.attnums.empty() ? Cell{} : int_array(TypeId::int2, k.attnums), Cell{},
                         k.type == 'c' ? Cell{k.check} : Cell{}});
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_attrdef",
                       {{"oid", CT::oid}, {"adrelid", CT::oid}, {"adnum", CT::i2}, {"adbin", CT::text}},
                       [pg](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& t: c.tables) {
            const uint64_t rel_oid = t->oid;
            for (size_t i = 0; i < t->cols.size(); i++) {
                const auto& col = t->cols[i];
                if (col.generated) {   // G4: its expression
                    r.push_back({int64_t(st.key_pg_oid(rel_oid, 'd', col.name)), pg(st, rel_oid), int64_t(attnum_of(*t, i)),
                                 default_sql(*col.generated, col.type)});
                    continue;
                }
                if (!col.default_ || col.identity || col.domain_default) continue;
                r.push_back({int64_t(st.key_pg_oid(rel_oid, 'd', col.name)), pg(st, rel_oid), int64_t(attnum_of(*t, i)), default_sql(*col.default_, col.type)});
            }
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_am",
                       {{"oid", CT::oid}, {"amname", CT::name}, {"amhandler", CT::regproc}, {"amtype", CT::chr}},
                       [](Storage&, const Storage::Contents&) {
        return CRows{{int64_t(2), std::string("heap"), reg(3, "heap_tableam_handler"), std::string("t")},
                     {int64_t(403), std::string("btree"), reg(330, "bthandler"), std::string("i")},
                     {int64_t(405), std::string("hash"), reg(331, "hashhandler"), std::string("i")},
                     {int64_t(783), std::string("gist"), reg(332, "gisthandler"), std::string("i")},   // R2, FTS4: built as GIN
                     {int64_t(2742), std::string("gin"), reg(333, "ginhandler"), std::string("i")}};
    }));

    // The collations the engine has: bytes' order (COLLATE accepts these, docs/sql-testing-plan.md F3).
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_collation",
                       {{"oid", CT::oid}, {"collname", CT::name}, {"collnamespace", CT::oid}, {"collowner", CT::oid},
                        {"collprovider", CT::chr}, {"collisdeterministic", CT::boolean}, {"collencoding", CT::i4},
                        {"collcollate", CT::text}, {"collctype", CT::text}, {"colllocale", CT::text}, {"collicurules", CT::text},
                        {"collversion", CT::text}},
                       [](Storage& st, const Storage::Contents&) {
        // G15: the built-ins and an ICU locale's each (PostgreSQL's initdb's),
        // then the user ones (CREATE COLLATION's).
        CRows r;
        auto opt = [](const std::string& x) { return x.empty() ? Cell{} : Cell{x}; };
        for (const auto& c: builtin_collation_rows()) {
            r.push_back(CRow{Cell{int64_t(c.oid)}, Cell{c.name}, Cell{int64_t(st.pg_oid(PgCatalogOid))}, Cell{RoleOid},
                             Cell{std::string(1, c.provider)}, Cell{true}, Cell{int64_t(c.encoding)}, opt(c.collcollate),
                             opt(c.collcollate), opt(c.locale), Cell{}, opt(c.version)});
        }
        for (const auto& uc: st.user_collations()) {
            const auto& d = collation_desc(uc->id);
            const bool libc = d.provider == 'c';
            r.push_back(CRow{Cell{int64_t(st.pg_oid(uc->oid))}, Cell{uc->name}, Cell{int64_t(st.pg_oid(uc->schema))}, Cell{owner_oid(st, uc->oid)},
                             Cell{std::string(1, d.provider)}, Cell{d.deterministic}, Cell{int64_t(d.provider == 'i' ? -1 : 6)},
                             libc ? opt(d.locale) : Cell{}, libc ? opt(d.locale) : Cell{}, libc ? Cell{} : opt(d.locale), opt(d.rules),
                             opt(d.version)});
        }
        return r;
    }));

    // FTS2 (docs/sql-fts-extensions-design.md): text search's objects, the
    // built-ins (lib/ts_objects.hpp), pg_catalog's and the bootstrap superuser's.
    auto fn_reg = [](std::string_view f) { return reg(tsearch::function_oid(f), f); };
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_ts_parser",
                       {{"oid", CT::oid}, {"prsname", CT::name}, {"prsnamespace", CT::oid}, {"prsstart", CT::regproc},
                        {"prstoken", CT::regproc}, {"prsend", CT::regproc}, {"prsheadline", CT::regproc}, {"prslextype", CT::regproc}},
                       [fn_reg](Storage& st, const Storage::Contents&) {
        // FTS3: the built-ins, then the database's (by RID: their creation's order).
        CRows r;
        auto row = [&](const tsearch::Parser& p, uint64_t schema) {
            r.push_back(CRow{Cell{int64_t(p.oid)}, Cell{p.name}, Cell{int64_t(st.pg_oid(schema))}, fn_reg(p.start), fn_reg(p.token),
                             fn_reg(p.end), p.headline.empty() ? reg(0, "-") : fn_reg(p.headline), fn_reg(p.lextype)});
        };
        for (const auto& p: tsearch::parsers()) row(p, PgCatalogOid);
        for (const auto& o: st.ts_objects('p')) row(static_cast<const tsearch::Parser&>(*o), o->schema);
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_ts_template",
                       {{"oid", CT::oid}, {"tmplname", CT::name}, {"tmplnamespace", CT::oid}, {"tmplinit", CT::regproc},
                        {"tmpllexize", CT::regproc}},
                       [fn_reg](Storage& st, const Storage::Contents&) {
        CRows r;
        auto row = [&](const tsearch::Template& t, uint64_t schema) {
            r.push_back(CRow{Cell{int64_t(t.oid)}, Cell{t.name}, Cell{int64_t(st.pg_oid(schema))}, t.init.empty() ? reg(0, "-") : fn_reg(t.init),
                             fn_reg(t.lexize)});
        };
        for (const auto& t: tsearch::templates()) row(t, PgCatalogOid);
        for (const auto& o: st.ts_objects('t')) row(static_cast<const tsearch::Template&>(*o), o->schema);
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_ts_dict",
                       {{"oid", CT::oid}, {"dictname", CT::name}, {"dictnamespace", CT::oid}, {"dictowner", CT::oid},
                        {"dicttemplate", CT::oid}, {"dictinitoption", CT::text}},
                       [](Storage& st, const Storage::Contents&) {
        CRows r;
        auto row = [&](const tsearch::Dict& d, uint64_t schema, Cell owner) {
            r.push_back(CRow{Cell{int64_t(d.oid)}, Cell{d.name}, Cell{int64_t(st.pg_oid(schema))}, std::move(owner),
                             Cell{int64_t(d.tmpl)}, d.options.empty() ? Cell{} : Cell{tsearch::options_text(d.options)}});
        };
        for (const auto& d: tsearch::dicts()) row(d, PgCatalogOid, Cell{RoleOid});
        for (const auto& o: st.ts_objects('d')) row(static_cast<const tsearch::Dict&>(*o), o->schema, Cell{owner_oid(st, o->rid)});
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_ts_config",
                       {{"oid", CT::oid}, {"cfgname", CT::name}, {"cfgnamespace", CT::oid}, {"cfgowner", CT::oid}, {"cfgparser", CT::oid}},
                       [](Storage& st, const Storage::Contents&) {
        CRows r;
        for (const auto& c: tsearch::configs()) {
            r.push_back(CRow{Cell{int64_t(c.oid)}, Cell{c.name}, Cell{int64_t(st.pg_oid(PgCatalogOid))}, Cell{RoleOid},
                             Cell{int64_t(c.parser)}});
        }
        for (const auto& o: st.ts_objects('c')) {
            const auto& c = static_cast<const tsearch::Config&>(*o);
            r.push_back(CRow{Cell{int64_t(c.oid)}, Cell{c.name}, Cell{int64_t(st.pg_oid(c.schema))}, Cell{owner_oid(st, c.rid)},
                             Cell{int64_t(c.parser)}});
        }
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_ts_config_map",
                       {{"mapcfg", CT::oid}, {"maptokentype", CT::i4}, {"mapseqno", CT::i4}, {"mapdict", CT::oid}},
                       [](Storage& st, const Storage::Contents&) {
        CRows r;
        auto rows = [&](const tsearch::Config& c) {
            for (const auto& m: c.map) {
                for (size_t i = 0; i < m.dicts.size(); i++) {
                    r.push_back(CRow{Cell{int64_t(c.oid)}, Cell{int64_t(m.token)}, Cell{int64_t(i + 1)}, Cell{int64_t(m.dicts[i])}});
                }
            }
        };
        for (const auto& c: tsearch::configs()) rows(c);
        for (const auto& o: st.ts_objects('c')) rows(static_cast<const tsearch::Config&>(*o));
        return r;
    }));

    // Relations of objects the engine has none of (psql's \dx, \dc, \dC, \do,
    // \dy, \des, \dew read them): PostgreSQL's columns, no rows.
    auto none = [](Storage&, const Storage::Contents&) { return CRows{}; };
    // pg_dump's relations (docs/sql-pg-dump-design.md): the languages
    // initdb makes (plpgsql's OID pg_proc's prolang gives); no initial
    // privileges, transforms, subscriptions, large objects, security labels,
    // operator families' members.
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_language",
                       {{"oid", CT::oid}, {"lanname", CT::name}, {"lanowner", CT::oid}, {"lanispl", CT::boolean},
                        {"lanpltrusted", CT::boolean}, {"lanplcallfoid", CT::oid}, {"laninline", CT::oid},
                        {"lanvalidator", CT::oid}, {"lanacl", CT::aclv}},
                       [](Storage&, const Storage::Contents&) {
        CRows r;
        r.push_back(CRow{Cell{int64_t(12)}, Cell{std::string("internal")}, Cell{RoleOid}, Cell{false}, Cell{false},
                         Cell{int64_t(0)}, Cell{int64_t(0)}, Cell{int64_t(2246)}, Cell{}});
        r.push_back(CRow{Cell{int64_t(13)}, Cell{std::string("c")}, Cell{RoleOid}, Cell{false}, Cell{false},
                         Cell{int64_t(0)}, Cell{int64_t(0)}, Cell{int64_t(2247)}, Cell{}});
        r.push_back(CRow{Cell{int64_t(14)}, Cell{std::string("sql")}, Cell{RoleOid}, Cell{false}, Cell{true},
                         Cell{int64_t(0)}, Cell{int64_t(0)}, Cell{int64_t(2248)}, Cell{}});
        r.push_back(CRow{Cell{int64_t(13617)}, Cell{std::string("plpgsql")}, Cell{RoleOid}, Cell{true}, Cell{true},
                         Cell{int64_t(13614)}, Cell{int64_t(13615)}, Cell{int64_t(13616)}, Cell{}});
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_init_privs",
                       {{"objoid", CT::oid}, {"classoid", CT::oid}, {"objsubid", CT::i4}, {"privtype", CT::chr},
                        {"initprivs", CT::aclv}}, none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_transform",
                       {{"oid", CT::oid}, {"trftype", CT::oid}, {"trflang", CT::oid}, {"trffromsql", CT::regproc},
                        {"trftosql", CT::regproc}}, none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_subscription",
                       {{"oid", CT::oid}, {"subdbid", CT::oid}, {"subskiplsn", CT::text}, {"subname", CT::name},
                        {"subowner", CT::oid}, {"subenabled", CT::boolean}, {"subbinary", CT::boolean}, {"substream", CT::chr},
                        {"subtwophasestate", CT::chr}, {"subdisableonerr", CT::boolean}, {"subpasswordrequired", CT::boolean},
                        {"subrunasowner", CT::boolean}, {"subfailover", CT::boolean}, {"subconninfo", CT::text},
                        {"subslotname", CT::name}, {"subsynccommit", CT::text}, {"subpublications", CT::textv},
                        {"suborigin", CT::text}}, none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_foreign_table",
                       {{"ftrelid", CT::oid}, {"ftserver", CT::oid}, {"ftoptions", CT::textv}}, none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_largeobject_metadata",
                       {{"oid", CT::oid}, {"lomowner", CT::oid}, {"lomacl", CT::aclv}}, none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_seclabels",
                       {{"objoid", CT::oid}, {"classoid", CT::oid}, {"objsubid", CT::i4}, {"objtype", CT::text},
                        {"objnamespace", CT::oid}, {"objname", CT::text}, {"provider", CT::text}, {"label", CT::text}}, none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_seclabel",
                       {{"objoid", CT::oid}, {"classoid", CT::oid}, {"objsubid", CT::i4}, {"provider", CT::text},
                        {"label", CT::text}}, none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_shseclabel",
                       {{"objoid", CT::oid}, {"classoid", CT::oid}, {"provider", CT::text}, {"label", CT::text}}, none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_parameter_acl",
                       {{"oid", CT::oid}, {"parname", CT::text}, {"paracl", CT::aclv}}, none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_amop",
                       {{"oid", CT::oid}, {"amopfamily", CT::oid}, {"amoplefttype", CT::oid}, {"amoprighttype", CT::oid},
                        {"amopstrategy", CT::i2}, {"amoppurpose", CT::chr}, {"amopopr", CT::oid}, {"amopmethod", CT::oid},
                        {"amopsortfamily", CT::oid}}, none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_amproc",
                       {{"oid", CT::oid}, {"amprocfamily", CT::oid}, {"amproclefttype", CT::oid}, {"amprocrighttype", CT::oid},
                        {"amprocnum", CT::i2}, {"amproc", CT::regproc}}, none));
    // E1 (docs/sql-fts-extensions-design.md): plpgsql's, as initdb makes it,
    // then the extensions turned on.
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_extension",
                       {{"oid", CT::oid}, {"extname", CT::name}, {"extowner", CT::oid}, {"extnamespace", CT::oid},
                        {"extrelocatable", CT::boolean}, {"extversion", CT::text}, {"extconfig", CT::oidv}, {"extcondition", CT::textv}},
                       [](Storage& st, const Storage::Contents&) {
        CRows r;
        r.push_back(CRow{Cell{int64_t(PlpgsqlExtOid)}, Cell{std::string("plpgsql")}, Cell{RoleOid}, Cell{int64_t(st.pg_oid(PgCatalogOid))},
                         Cell{false}, Cell{std::string("1.0")}, Cell{}, Cell{}});
        for (const auto& x: st.extensions()) {
            const auto* b = builtin_extension(x->name);
            r.push_back(CRow{Cell{int64_t(st.pg_oid(x->oid))}, Cell{x->name}, Cell{owner_oid(st, x->oid)}, Cell{int64_t(st.pg_oid(x->schema))},
                             Cell{b ? b->relocatable : true}, Cell{x->version}, Cell{}, Cell{}});
        }
        return r;
    }));
    // E1: the built-in extensions (PostgreSQL's views over the control files).
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_available_extensions",
                       {{"name", CT::name}, {"default_version", CT::text}, {"installed_version", CT::text}, {"comment", CT::text}},
                       [](Storage& st, const Storage::Contents&) {
        CRows r;
        for (const auto& b: builtin_extensions()) {
            Cell inst{};
            if (b.name == "plpgsql") inst = Cell{std::string("1.0")};
            else if (auto x = st.extension(b.name)) inst = Cell{x->version};
            r.push_back(CRow{Cell{std::string(b.name)}, Cell{std::string(b.default_version)}, inst, Cell{std::string(b.comment)}});
        }
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_available_extension_versions",
                       {{"name", CT::name}, {"version", CT::text}, {"installed", CT::boolean}, {"superuser", CT::boolean},
                        {"trusted", CT::boolean}, {"relocatable", CT::boolean}, {"schema", CT::name}, {"requires", CT::textv},
                        {"comment", CT::text}},
                       [](Storage& st, const Storage::Contents&) {
        CRows r;
        for (const auto& b: builtin_extensions()) {
            std::string inst = b.name == "plpgsql" ? std::string("1.0") : std::string();
            if (auto x = st.extension(b.name)) inst = x->version;
            for (auto v: b.versions) {
                r.push_back(CRow{Cell{std::string(b.name)}, Cell{std::string(v)}, Cell{inst == v}, Cell{b.superuser}, Cell{b.trusted},
                                 Cell{b.relocatable}, b.name == "plpgsql" ? Cell{std::string("pg_catalog")} : Cell{}, Cell{},
                                 Cell{std::string(b.comment)}});
            }
        }
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_conversion",
                       {{"oid", CT::oid}, {"conname", CT::name}, {"connamespace", CT::oid}, {"conowner", CT::oid},
                        {"conforencoding", CT::i4}, {"contoencoding", CT::i4}, {"conproc", CT::regproc}, {"condefault", CT::boolean}},
                       none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_cast",
                       {{"oid", CT::oid}, {"castsource", CT::oid}, {"casttarget", CT::oid}, {"castfunc", CT::oid},
                        {"castcontext", CT::chr}, {"castmethod", CT::chr}},
                       none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_operator",
                       {{"oid", CT::oid}, {"oprname", CT::name}, {"oprnamespace", CT::oid}, {"oprowner", CT::oid},
                        {"oprkind", CT::chr}, {"oprcanmerge", CT::boolean}, {"oprcanhash", CT::boolean}, {"oprleft", CT::oid},
                        {"oprright", CT::oid}, {"oprresult", CT::oid}, {"oprcom", CT::oid}, {"oprnegate", CT::oid},
                        {"oprcode", CT::regproc}, {"oprrest", CT::regproc}, {"oprjoin", CT::regproc}},
                       none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_event_trigger",
                       {{"oid", CT::oid}, {"evtname", CT::name}, {"evtevent", CT::name}, {"evtowner", CT::oid},
                        {"evtfoid", CT::oid}, {"evtenabled", CT::chr}, {"evttags", CT::textv}},
                       none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_foreign_data_wrapper",
                       {{"oid", CT::oid}, {"fdwname", CT::name}, {"fdwowner", CT::oid}, {"fdwhandler", CT::oid},
                        {"fdwvalidator", CT::oid}, {"fdwacl", CT::aclv}, {"fdwoptions", CT::textv}},
                       none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_policy",
                       {{"oid", CT::oid}, {"polname", CT::name}, {"polrelid", CT::oid}, {"polcmd", CT::chr},
                        {"polpermissive", CT::boolean}, {"polroles", CT::oidv}, {"polqual", CT::text}, {"polwithcheck", CT::text}},
                       [pg](Storage& st, const Storage::Contents& c) {
        // G16: the tables' policies (polroles: 0 PUBLIC; their expressions as written).
        CRows r;
        for (const auto& t: c.tables) {
            for (const auto& pol: t->policies) {
                std::vector<int64_t> roles;
                for (uint64_t x: pol.roles) roles.push_back(x == 0 ? 0 : x == UINT64_MAX ? RoleOid : int64_t(st.role_oid(x)));
                r.push_back({pg(st, pol.oid), pol.name, pg(st, t->oid), std::string(1, pol.cmd), pol.permissive, int_array(TypeId::oid, roles),
                             pol.using_.empty() ? Cell{} : Cell{pol.using_}, pol.check.empty() ? Cell{} : Cell{pol.check}});
            }
        }
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_opclass",
                       {{"oid", CT::oid}, {"opcmethod", CT::oid}, {"opcname", CT::name}, {"opcnamespace", CT::oid},
                        {"opcowner", CT::oid}, {"opcfamily", CT::oid}, {"opcintype", CT::oid}, {"opcdefault", CT::boolean},
                        {"opckeytype", CT::oid}},
                       [](Storage&, const Storage::Contents&) {
        // GIN's operator classes (docs/sql-gin-design.md, G2), PostgreSQL's OIDs;
        // then btree's defaults.
        CRows r{{JsonbOpsOid, int64_t(2742), std::string("jsonb_ops"), int64_t(11), int64_t(10), int64_t(4036), int64_t(3802), true, int64_t(25)},
                     {JsonbPathOpsOid, int64_t(2742), std::string("jsonb_path_ops"), int64_t(11), int64_t(10), int64_t(4037), int64_t(3802), false, int64_t(23)},
                     {ArrayOpsOid, int64_t(2742), std::string("array_ops"), int64_t(11), int64_t(10), int64_t(2745), int64_t(2277), true, int64_t(2283)},
                     // FTS4: text search's (gist's built as GIN).
                     {GistTsvectorOpsOid, int64_t(783), std::string("tsvector_ops"), int64_t(11), int64_t(10), int64_t(3655), int64_t(3614), true, int64_t(3642)},
                     {GinTsvectorOpsOid, int64_t(2742), std::string("tsvector_ops"), int64_t(11), int64_t(10), int64_t(3659), int64_t(3614), true, int64_t(25)},
                     {GistTsqueryOpsOid, int64_t(783), std::string("tsquery_ops"), int64_t(11), int64_t(10), int64_t(3702), int64_t(3615), true, int64_t(20)}};
        for (const auto& c: BtreeOpclasses) {
            r.push_back({c.oid, int64_t(403), std::string(c.name), int64_t(11), int64_t(10), c.family, c.type, true, int64_t(0)});
        }
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_opfamily",
                       {{"oid", CT::oid}, {"opfmethod", CT::oid}, {"opfname", CT::name}, {"opfnamespace", CT::oid},
                        {"opfowner", CT::oid}},
                       none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_statistic_ext",
                       {{"oid", CT::oid}, {"stxrelid", CT::oid}, {"stxname", CT::name}, {"stxnamespace", CT::oid},
                        {"stxowner", CT::oid}, {"stxstattarget", CT::i2}, {"stxkeys", CT::i2vec}, {"stxkind", CT::textv},
                        {"stxexprs", CT::text}},
                       none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_rewrite",
                       {{"oid", CT::oid}, {"rulename", CT::name}, {"ev_class", CT::oid}, {"ev_type", CT::chr},
                        {"ev_enabled", CT::chr}, {"is_instead", CT::boolean}, {"ev_qual", CT::text}, {"ev_action", CT::text}},
                       none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_trigger",
                       {{"oid", CT::oid}, {"tgrelid", CT::oid}, {"tgparentid", CT::oid}, {"tgname", CT::name},
                        {"tgfoid", CT::oid}, {"tgtype", CT::i2}, {"tgenabled", CT::chr}, {"tgisinternal", CT::boolean},
                        {"tgconstrrelid", CT::oid}, {"tgconstrindid", CT::oid}, {"tgconstraint", CT::oid},
                        {"tgdeferrable", CT::boolean}, {"tginitdeferred", CT::boolean}, {"tgnargs", CT::i2}, {"tgattr", CT::i2vec},
                        {"tgargs", CT::text}, {"tgqual", CT::text}, {"tgoldtable", CT::name}, {"tgnewtable", CT::name}},
                       [pg](Storage& st, const Storage::Contents& c) {
        // F5: the tables' triggers (tgtype: TRIGGER_TYPE_ROW 1, BEFORE 2,
        // INSERT 4, DELETE 8, UPDATE 16, TRUNCATE 32; tgargs each ended by \000).
        CRows r;
        std::unordered_map<uint64_t, const Table*> by_oid;   // P1c3: a clone's parent table
        for (const auto& t: c.tables) by_oid.emplace(t->oid, t.get());
        auto of = [&](uint64_t rel, const std::vector<Trigger>& list) {
            const Table* parent = nullptr;
            if (auto it = by_oid.find(rel); it != by_oid.end() && it->second->partition()) {
                if (auto pt = by_oid.find(it->second->part_parent); pt != by_oid.end()) parent = pt->second;
            }
            for (const auto& tr: list) {
                int64_t parent_oid = 0;
                if (!tr.parent.empty() && parent) {
                    auto f = std::ranges::find(parent->triggers, tr.parent, &Trigger::name);
                    if (f != parent->triggers.end()) parent_oid = pg(st, f->oid);
                }
                // (TRIGGER_TYPE_INSTEAD 64.)
                int64_t type = (tr.row ? 1 : 0) | (tr.timing == 'b' ? 2 : 0) | (tr.timing == 'i' ? 64 : 0);
                if (tr.events & ast::TrigInsert) type |= 4;
                if (tr.events & ast::TrigDelete) type |= 8;
                if (tr.events & ast::TrigUpdate) type |= 16;
                if (tr.events & ast::TrigTruncate) type |= 32;
                std::vector<int64_t> attr(tr.update_cols.begin(), tr.update_cols.end());
                std::string args;
                for (const auto& a: tr.args) args += a + "\\000";
                r.push_back({pg(st, tr.oid), pg(st, rel), parent_oid, tr.name,
                             tr.builtin ? int64_t(tr.builtin == 1 ? 3752 : 3753) : pg(st, tr.fn), type, std::string(1, tr.enabled), false,
                             int64_t(0), int64_t(0), int64_t(0), false, false, int64_t(tr.args.size()), int_array(TypeId::int2, attr),
                             std::move(args), tr.when.empty() ? Cell{} : Cell{tr.when}, Cell{}, Cell{}});
            }
        };
        for (const auto& t: c.tables) of(t->oid, t->triggers);
        for (const auto* v: c.views) of(v->oid, v->triggers);
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_inherits",
                       {{"inhrelid", CT::oid}, {"inhparent", CT::oid}, {"inhseqno", CT::i4}, {"inhdetachpending", CT::boolean}},
                       [](Storage& st, const Storage::Contents& c) {
        // P1b: a partition's parent.
        std::vector<const Table*> ps;
        for (const auto& t: c.tables) {
            if (t->partition()) ps.push_back(t.get());
        }
        std::ranges::sort(ps, {}, [&](const Table* v) { return st.pg_oid(v->oid); });   // made's order
        CRows r;
        for (const auto* v: ps) r.push_back({int64_t(st.pg_oid(v->oid)), int64_t(st.pg_oid(v->part_parent)), int64_t(1), false});
        // P1c2a: an attached index's.
        for (const auto& ix: index_rows(st, c)) {
            if (ix.parent) r.push_back({int64_t(ix.oid), int64_t(ix.parent), int64_t(1), false});
        }
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_partitioned_table",
                       {{"partrelid", CT::oid}, {"partstrat", CT::chr}, {"partnatts", CT::i2}, {"partdefid", CT::oid},
                        {"partattrs", CT::i2vec}, {"partclass", CT::oidvec}, {"partcollation", CT::oidvec}, {"partexprs", CT::text}},
                       [](Storage& st, const Storage::Contents& c) {
        // P1b: a partitioned relation's key (its expressions' texts, a key of
        // one its attnum 0).
        CRows r;
        auto add_of = [&](uint64_t oid) {
            auto tree = partition_tree(st, oid);
            if (!tree || !*tree) return;
            auto nit = (*tree)->nodes.find(oid);
            if (nit == (*tree)->nodes.end()) return;
            const PartNode& n = *nit->second;
            auto root = st.table((*tree)->root->key);
            std::vector<int64_t> attrs, classes, colls;
            std::string exprs;
            for (const auto& k: n.keys) {
                attrs.push_back(k.col >= 0 && root ? attnum_of(*root, size_t(k.col)) : 0);
                classes.push_back(0);
                colls.push_back(0);
                if (k.expr) exprs += (exprs.empty() ? "" : ", ") + expr_sql_text(*k.expr);
            }
            r.push_back({int64_t(st.pg_oid(oid)), std::string(1, n.strategy), int64_t(n.keys.size()),
                         int64_t(n.def >= 0 ? st.pg_oid(n.children[size_t(n.def)].oid) : 0), int_array(TypeId::int2, attrs),
                         int_array(TypeId::oid, classes), int_array(TypeId::oid, colls), exprs.empty() ? Cell{} : Cell{exprs}});
        };
        std::vector<uint64_t> os;
        for (const auto& t: c.tables) {
            if (t->part_spec) os.push_back(t->oid);
        }
        std::ranges::sort(os, {}, [&](uint64_t o) { return st.pg_oid(o); });
        for (uint64_t o: os) add_of(o);
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_publication",
                       {{"oid", CT::oid}, {"pubname", CT::name}, {"pubowner", CT::oid}, {"puballtables", CT::boolean},
                        {"puballsequences", CT::boolean}, {"pubinsert", CT::boolean}, {"pubupdate", CT::boolean},
                        {"pubdelete", CT::boolean}, {"pubtruncate", CT::boolean}, {"pubviaroot", CT::boolean},
                        {"pubgencols", CT::chr}},
                       none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_publication_rel",
                       {{"oid", CT::oid}, {"prpubid", CT::oid}, {"prrelid", CT::oid}, {"prqual", CT::text}, {"prattrs", CT::i2v}},
                       none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_publication_namespace",
                       {{"oid", CT::oid}, {"pnpubid", CT::oid}, {"pnnspid", CT::oid}},
                       none));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_foreign_server",
                       {{"oid", CT::oid}, {"srvname", CT::name}, {"srvowner", CT::oid}, {"srvfdw", CT::oid},
                        {"srvtype", CT::text}, {"srvversion", CT::text}, {"srvacl", CT::aclv}, {"srvoptions", CT::textv}},
                       none));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_description",
                       {{"objoid", CT::oid}, {"classoid", CT::oid}, {"objsubid", CT::i4}, {"description", CT::text}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& d: description_rows(st, c)) {
            if (!d.shared) r.push_back({d.objoid, d.classoid, d.subid, d.text});
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_shdescription",
                       {{"objoid", CT::oid}, {"classoid", CT::oid}, {"description", CT::text}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& d: description_rows(st, c)) {
            if (d.shared) r.push_back({d.objoid, d.classoid, d.text});
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_range",
                       {{"rngtypid", CT::oid}, {"rngsubtype", CT::oid}, {"rngmultitypid", CT::oid}, {"rngcollation", CT::oid},
                        {"rngsubopc", CT::oid}, {"rngcanonical", CT::regproc}, {"rngsubdiff", CT::regproc}},
                       [](Storage&, const Storage::Contents& c) {
        // G14: the built-in ranges (pg_range.dat's), then the user's.
        struct R {
            int32_t id;
            uint32_t opc;
            PgProc canonical, subdiff;
        };
        static const R rs[] = {
            {Int4Range, 1978, {3914, "int4range_canonical"}, {3922, "int4range_subdiff"}},
            {NumRange, 3125, {0, ""}, {3924, "numrange_subdiff"}},
            {TsRange, 3128, {0, ""}, {3929, "tsrange_subdiff"}},
            {TstzRange, 3127, {0, ""}, {3930, "tstzrange_subdiff"}},
            {DateRange, 3122, {3915, "daterange_canonical"}, {3925, "daterange_subdiff"}},
            {Int8Range, 3124, {3928, "int8range_canonical"}, {3923, "int8range_subdiff"}},
        };
        CRows r;
        for (const auto& x: rs) {
            const auto& d = range_desc(x.id);
            r.push_back({int64_t(d.oid), int64_t(pg_type_oid(d.subtype)), int64_t(d.mr_oid), int64_t(0), int64_t(x.opc),
                         reg(x.canonical.oid, x.canonical.name), reg(x.subdiff.oid, x.subdiff.name)});
        }
        for (const auto& u: c.types) {
            if (u->kind != 'r') continue;
            const auto& d = range_desc(u->mod);
            // Its subtype's default btree class and collation (pg_dump writes
            // neither then).
            r.push_back({int64_t(d.oid), int64_t(pg_type_oid(u->base)), int64_t(d.mr_oid), collation_of(u->base),
                         btree_opclass_of(u->base), reg(0, ""), reg(0, "")});
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_database",
                       {{"oid", CT::oid}, {"datname", CT::name}, {"datdba", CT::oid}, {"encoding", CT::i4},
                        {"datlocprovider", CT::chr}, {"datistemplate", CT::boolean}, {"datallowconn", CT::boolean},
                        {"datconnlimit", CT::i4}, {"dattablespace", CT::oid}, {"datcollate", CT::text},
                        {"datctype", CT::text}, {"datlocale", CT::text}, {"daticurules", CT::text},
                        {"datcollversion", CT::text}, {"datacl", CT::aclv},
                        {"dathasloginevt", CT::boolean, Cell{false}}, {"datfrozenxid", CT::xid, Cell{int64_t(0)}},
                        {"datminmxid", CT::xid, Cell{int64_t(0)}}},
                       [](Storage& st, const Storage::Contents&) {
        // A server's databases (docs/msqld-databases-design.md, D5); else this one.
        // CL5: their owners, limits and ACLs (the cluster's).
        // L1: a C.UTF-8 database's the builtin provider's.
        auto row = [&st](uint32_t oid, std::string name, bool utf8) {
            auto a = st.db_attrs(oid);
            const bool tmpl = a && a->istemplate, allow = !a || a->allowconn;
            const std::string lc = utf8 ? "C.UTF-8" : "C";
            return CRow{int64_t(oid), std::move(name), owner_oid(st, db_rid(oid)), int64_t(6), std::string(utf8 ? "b" : "c"), tmpl, allow,
                        int64_t(a ? a->connlimit : -1), int64_t(1663), lc, lc, utf8 ? Cell{lc} : Cell{}, Cell{},
                        utf8 ? Cell{std::string("1")} : Cell{}, obj_acl_cell(st, db_rid(oid))};
        };
        CRows r;
        if (tls_session) {
            for (auto& d: tls_session->databases(false)) r.push_back(row(d.oid, std::move(d.name), d.utf8));
        }
        if (r.empty()) r.push_back(row(st.database_oid(), database_name(st), st.ctype_utf8()));
        return r;
    }));

    // PostgreSQL's two tablespaces (A-R9: psql's \l+ joins pg_database to it).
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_tablespace",
                       {{"oid", CT::oid}, {"spcname", CT::name}, {"spcowner", CT::oid}, {"spcacl", CT::textv}, {"spcoptions", CT::textv}},
                       [](Storage&, const Storage::Contents&) {
        return CRows{{int64_t(1663), std::string("pg_default"), RoleOid, Cell{}, Cell{}},
                     {int64_t(1664), std::string("pg_global"), RoleOid, Cell{}, Cell{}}};
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_settings",
                       {{"name", CT::text}, {"setting", CT::text}, {"unit", CT::text}, {"category", CT::text},
                        {"short_desc", CT::text}, {"context", CT::text}, {"vartype", CT::text}, {"source", CT::text},
                        {"boot_val", CT::text}, {"reset_val", CT::text}, {"pending_restart", CT::boolean},
                        {"extra_desc", CT::text}, {"min_val", CT::text}, {"max_val", CT::text}, {"enumvals", CT::textv},
                        {"sourcefile", CT::text}, {"sourceline", CT::i4}},
                       [](Storage&, const Storage::Contents&) {
        CRows r;
        for (const auto& p: params()) {
            std::string v(p.value);
            if (tls_session) {
                if (auto s = tls_session->show(p.name)) v = std::move(*s);
            }
            const bool fixed = p.kind == ParamDef::Kind::fixed;
            auto [setting, unit] = setting_in_base_unit(p, v);   // PB5
            r.push_back({std::string(p.name), std::move(setting), unit.empty() ? Cell{} : Cell{std::move(unit)}, std::string(fixed ? "Preset Options" : "Client Connection Defaults"),
                         Cell{}, std::string(fixed ? "internal" : p.sighup ? "sighup" : "user"), std::string(p.kind == ParamDef::Kind::one_of ? "enum" : p.kind == ParamDef::Kind::boolean ? "bool" : "string"),
                         std::string(fixed ? "default" : "session"), std::string(p.value), std::string(p.value), false});
        }
        // PostgreSQL's limits drivers ask for.
        for (auto [n, v]: {std::pair<const char*, const char*>{"max_index_keys", "32"}, {"max_identifier_length", "63"},
                           {"block_size", "8192"}, {"max_function_args", "100"}}) {
            r.push_back({std::string(n), std::string(v), Cell{}, std::string("Preset Options"), Cell{}, std::string("internal"),
                         std::string("integer"), std::string("default"), std::string(v), std::string(v), false});
        }
        return r;
    }));

    // The session's SQL cursors (docs/sql-session-messages-design.md, S3).
    // The engine's live sessions (docs/sql-system-catalog-design.md, SC3).
    // client_addr: NULL (text; no inet type); backend_xid and backend_xmin NULL xids (PB5).
    // A server's domains (docs/msqld-parallelism-design.md, P3.4): their
    // cores, memory node, threads and cache (the read contexts' second level).
    LOGOS_TRY_VOID(add(PgCatalogOid, "msql_domains",
                       {{"domain", CT::i4}, {"cores", CT::text}, {"node", CT::i4}, {"threads", CT::i4},
                        {"cache_bound", CT::i8}, {"cache_bytes", CT::i8}, {"cache_blocks", CT::i8},
                        {"cache_hits", CT::i8}, {"cache_misses", CT::i8}},
                       [](Storage&, const Storage::Contents&) {
        CRows r;
        if (!tls_session) return r;
        for (const auto& d: tls_session->domains()) {
            const auto st = tls_session->domain_cache_stats(d.cache_key);
            auto n = [&](auto v) -> Cell { return st ? Cell{int64_t(v)} : Cell{}; };
            r.push_back({int64_t(d.domain), d.cores, int64_t(d.node), int64_t(d.threads),
                         n(st ? st->bound : 0), n(st ? st->resident_bytes : 0), n(st ? st->blocks : 0),
                         n(st ? st->hits : 0), n(st ? st->misses : 0)});
        }
        return r;
    }));
    // A store of branches' branches (docs/sql-branches-design.md, BR2):
    // each one's head (a point's ID, its sequence) and where it was made.
    // head_time: NULL until the points have times (BR3). None: a store
    // without branches.
    LOGOS_TRY_VOID(add(PgCatalogOid, "memoria_branches",
                       {{"name", CT::text}, {"head", CT::text}, {"head_sequence", CT::i8}, {"head_time", CT::tstz},
                        {"made_from", CT::text}, {"made_at", CT::text}},
                       [](Storage& st, const Storage::Contents&) {
        CRows r;
        // Read on the database's thread (a server runs a statement that
        // names memoria_ there); elsewhere none.
        auto rows = st.branches();
        if (!rows) return r;
        for (auto& b: *rows) {
            auto opt = [](std::string& v) -> Cell { return v.empty() ? Cell{} : Cell{std::move(v)}; };
            r.push_back({std::move(b.name), opt(b.head), int64_t(b.sequence), b.time ? Cell{b.time} : Cell{},
                         opt(b.made_from), opt(b.made_at)});
        }
        return r;
    }));
    // The history's points (BR3): memoria_log what the session reads and
    // its ancestors, memoria_points all of the store's; newest first.
    for (const bool ancestry: {true, false}) {
        LOGOS_TRY_VOID(add(PgCatalogOid, ancestry ? "memoria_log" : "memoria_points",
                           // G-R3: points as numbers (as text, '9' > '16').
                           {{"point", CT::i8}, {"parent", CT::i8}, {"branch", CT::text}, {"committed_at", CT::tstz}},
                           [ancestry](Storage& st, const Storage::Contents&) {
            CRows r;
            auto rows = st.points(ancestry);
            if (!rows) return r;
            for (auto& p: *rows) {
                r.push_back({int64_t(p.sequence), p.parent.empty() ? Cell{} : Cell{int64_t(std::stoull(p.parent))}, std::move(p.branch),
                             p.time ? Cell{p.time} : Cell{}});
            }
            return r;
        }));
    }
    // A server's cache budget divided among its databases (docs/msqld-cache-budget-design.md).
    LOGOS_TRY_VOID(add(PgCatalogOid, "msql_caches",
                       {{"datname", CT::name}, {"share", CT::i8}, {"writer_bound", CT::i8}, {"domain_bound", CT::i8},
                        {"reader_bound", CT::i8}, {"device_reads", CT::i8}, {"resident", CT::i8}},
                       [](Storage&, const Storage::Contents&) {
        CRows r;
        if (!tls_session) return r;
        for (const auto& c: tls_session->caches()) {
            r.push_back({c.name, int64_t(c.share), int64_t(c.writer), int64_t(c.domain), int64_t(c.reader), int64_t(c.device_reads), int64_t(c.resident)});
        }
        return r;
    }));
    // A server's threads (P5): sessions, busy fraction, admission.
    LOGOS_TRY_VOID(add(PgCatalogOid, "msql_workers",
                       {{"cpu", CT::i4}, {"domain", CT::i4}, {"home", CT::boolean}, {"sessions", CT::i4},
                        {"busy", CT::f4}, {"running", CT::i4}, {"queued", CT::i4}, {"moves", CT::i8}},
                       [](Storage&, const Storage::Contents&) {
        CRows r;
        if (!tls_session) return r;
        for (const auto& w: tls_session->workers()) {
            r.push_back({int64_t(w.cpu), int64_t(w.domain), w.home, int64_t(w.sessions), w.busy,
                         int64_t(w.running), int64_t(w.queued), w.moves});
        }
        return r;
    }));
    // Its databases' statistics (A-R15): each database's sessions; the
    // counters PostgreSQL's cumulative statistics keep are not kept here: NULL.
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_stat_database",
                       {{"datid", CT::oid}, {"datname", CT::name}, {"numbackends", CT::i4}, {"xact_commit", CT::i8},
                        {"xact_rollback", CT::i8}, {"blks_read", CT::i8}, {"blks_hit", CT::i8}, {"tup_returned", CT::i8},
                        {"tup_fetched", CT::i8}, {"tup_inserted", CT::i8}, {"tup_updated", CT::i8}, {"tup_deleted", CT::i8},
                        {"conflicts", CT::i8}, {"temp_files", CT::i8}, {"temp_bytes", CT::i8}, {"deadlocks", CT::i8},
                        {"sessions", CT::i8}, {"stats_reset", CT::tstz}},
                       [](Storage& st, const Storage::Contents&) {
        CRows r;
        auto row = [](Cell oid, Cell name, int64_t n) {
            return CRow{std::move(oid), std::move(name), n, Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{},
                        Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{}};
        };
        // PostgreSQL's row of the shared objects (datid 0).
        r.push_back(row(int64_t(0), Cell{}, 0));
        std::vector<Session::DatabaseActivity> dbs;
        if (tls_session) dbs = tls_session->databases(true);
        if (dbs.empty()) dbs.push_back({database_name(st), st.database_oid(), tls_session ? tls_session->activity() : decltype(dbs[0].sessions){}});
        for (const auto& d: dbs) {
            if (d.branch) continue;   // its sessions counted with its database's below
            int64_t n = int64_t(d.sessions.size());
            for (const auto& b: dbs) {
                if (b.branch && b.oid == d.oid) n += int64_t(b.sessions.size());
            }
            r.push_back(row(int64_t(d.oid), d.name, n));
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_stat_activity",
                       {{"datid", CT::oid}, {"datname", CT::name}, {"pid", CT::i4}, {"leader_pid", CT::i4},
                        {"usesysid", CT::oid}, {"usename", CT::name}, {"application_name", CT::text},
                        {"client_addr", CT::text}, {"client_hostname", CT::text}, {"client_port", CT::i4},
                        {"backend_start", CT::tstz}, {"xact_start", CT::tstz}, {"query_start", CT::tstz},
                        {"state_change", CT::tstz}, {"wait_event_type", CT::text}, {"wait_event", CT::text},
                        {"state", CT::text}, {"backend_xid", CT::xid}, {"backend_xmin", CT::xid},
                        {"query_id", CT::i8}, {"query", CT::text}, {"backend_type", CT::text}},
                       [](Storage& st, const Storage::Contents&) {
        CRows r;
        if (!tls_session) return r;
        auto time = [](int64_t t) -> Cell { return t ? Cell{t} : Cell{}; };
        // Every database's sessions (a server's, D5), else this one's.
        auto dbs = tls_session->databases(true);
        if (dbs.empty()) dbs.push_back({database_name(st), st.database_oid(), tls_session->activity()});
        for (const auto& d: dbs)
        for (const auto& s: d.sessions) {
            std::lock_guard lk(s->mutex);   // its session may be another thread's (P3.2)
            const char* state = s->state == SessionEntry::State::active ? "active"
                              : s->state == SessionEntry::State::idle_in_transaction ? "idle in transaction"
                              : s->state == SessionEntry::State::idle_in_transaction_aborted ? "idle in transaction (aborted)"
                              : "idle";
            const int64_t usesysid = tls_session->role_oid_of(s->user);
            // CL7: another role's session without pg_read_all_stats: its
            // identity alone (pg_stat_get_activity's).
            if (!tls_session->stats_visible(s->user)) {
                r.push_back({int64_t(d.oid), d.name, int64_t(s->pid), Cell{}, usesysid, s->user, s->application,
                             Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{},
                             std::string("<insufficient privilege>"), std::string("client backend")});
                continue;
            }
            r.push_back({int64_t(d.oid), d.name, int64_t(s->pid), Cell{}, usesysid, s->user, s->application,
                         Cell{}, Cell{}, Cell{}, time(s->backend_start), time(s->xact_start), time(s->query_start),
                         time(s->state_change), s->wait_event_type.empty() ? Cell{} : Cell{s->wait_event_type},
                         s->wait_event.empty() ? Cell{} : Cell{s->wait_event}, std::string(state), Cell{}, Cell{}, Cell{}, s->query,
                         std::string("client backend")});
        }
        return r;
    }));

    // PB5 (docs/sql-pgboss-design.md): the cumulative statistics views of
    // PostgreSQL 19's columns. A table's (r, m, p) and an index's row; the
    // counters the engine keeps: n_live_tup a table's rows (a partitioned
    // one's 0, as PostgreSQL's: its leaves have them), the others 0, the times
    // NULL (no scans counted, no vacuum run). The sys_ views: the catalog's
    // relations are not tables here (none); the user_ views: the rest.
    auto sys_schema = [](std::string_view n) { return n == "pg_catalog" || n == "information_schema" || n.starts_with("pg_toast"); };
    for (int which = 0; which < 3; which++) {   // all, user, sys
        static constexpr const char* names[] = {"pg_stat_all_tables", "pg_stat_user_tables", "pg_stat_sys_tables"};
        LOGOS_TRY_VOID(add(PgCatalogOid, names[which],
                           {{"relid", CT::oid}, {"schemaname", CT::name}, {"relname", CT::name}, {"seq_scan", CT::i8},
                            {"last_seq_scan", CT::tstz}, {"seq_tup_read", CT::i8}, {"idx_scan", CT::i8}, {"last_idx_scan", CT::tstz},
                            {"idx_tup_fetch", CT::i8}, {"n_tup_ins", CT::i8}, {"n_tup_upd", CT::i8}, {"n_tup_del", CT::i8},
                            {"n_tup_hot_upd", CT::i8}, {"n_tup_newpage_upd", CT::i8}, {"n_live_tup", CT::i8}, {"n_dead_tup", CT::i8},
                            {"n_mod_since_analyze", CT::i8}, {"n_ins_since_vacuum", CT::i8}, {"last_vacuum", CT::tstz},
                            {"last_autovacuum", CT::tstz}, {"last_analyze", CT::tstz}, {"last_autoanalyze", CT::tstz},
                            {"vacuum_count", CT::i8}, {"autovacuum_count", CT::i8}, {"analyze_count", CT::i8},
                            {"autoanalyze_count", CT::i8}, {"total_vacuum_time", CT::f8}, {"total_autovacuum_time", CT::f8},
                            {"total_analyze_time", CT::f8}, {"total_autoanalyze_time", CT::f8}, {"stats_reset", CT::tstz}},
                           [which, sys_schema](Storage& st, const Storage::Contents& c) {
            CRows r;
            if (which == 2) return r;
            for (const auto& t: c.tables) {
                const auto schema = schema_text(c, t->schema);
                if (which == 1 && sys_schema(schema)) continue;
                int64_t live = 0;
                if (!t->part_spec) {
                    auto n = st.row_count(*t);
                    live = n ? *n : 0;
                }
                const int64_t z = 0;
                r.push_back({int64_t(st.pg_oid(t->oid)), schema, t->name, z, Cell{}, z, z, Cell{}, z, z, z, z, z, z, live, z, z, z,
                             Cell{}, Cell{}, Cell{}, Cell{}, z, z, z, z, 0.0, 0.0, 0.0, 0.0, Cell{}});
            }
            return r;
        }));
    }
    for (int which = 0; which < 3; which++) {
        static constexpr const char* names[] = {"pg_stat_all_indexes", "pg_stat_user_indexes", "pg_stat_sys_indexes"};
        LOGOS_TRY_VOID(add(PgCatalogOid, names[which],
                           {{"relid", CT::oid}, {"indexrelid", CT::oid}, {"schemaname", CT::name}, {"relname", CT::name},
                            {"indexrelname", CT::name}, {"idx_scan", CT::i8}, {"last_idx_scan", CT::tstz}, {"idx_tup_read", CT::i8},
                            {"idx_tup_fetch", CT::i8}, {"stats_reset", CT::tstz}},
                           [which, sys_schema](Storage& st, const Storage::Contents& c) {
            CRows r;
            if (which == 2) return r;
            for (const auto& ix: index_rows(st, c)) {
                if (which == 1 && sys_schema(ix.schema_name)) continue;
                const int64_t z = 0;
                r.push_back({int64_t(st.pg_oid(ix.table_rid)), int64_t(ix.oid), ix.schema_name, ix.table, ix.name, z, Cell{}, z, z, Cell{}});
            }
            return r;
        }));
    }
    // Empty: ANALYZE collects nothing, no index is built beside a statement, no
    // replication, PREPARE TRANSACTION is refused.
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_stats",
                       {{"schemaname", CT::name}, {"tablename", CT::name}, {"tableid", CT::oid}, {"attname", CT::name}, {"attnum", CT::i2},
                        {"inherited", CT::boolean}, {"null_frac", CT::f4}, {"avg_width", CT::i4}, {"n_distinct", CT::f4},
                        {"most_common_vals", CT::text}, {"most_common_freqs", CT::f4v}, {"histogram_bounds", CT::text},
                        {"correlation", CT::f4}, {"most_common_elems", CT::text}, {"most_common_elem_freqs", CT::f4v},
                        {"elem_count_histogram", CT::f4v}, {"range_length_histogram", CT::text}, {"range_empty_frac", CT::f4},
                        {"range_bounds_histogram", CT::text}},
                       [](Storage&, const Storage::Contents&) { return CRows{}; }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_stat_progress_create_index",
                       {{"pid", CT::i4}, {"datid", CT::oid}, {"datname", CT::name}, {"relid", CT::oid}, {"index_relid", CT::oid},
                        {"command", CT::text}, {"phase", CT::text}, {"lockers_total", CT::i8}, {"lockers_done", CT::i8},
                        {"current_locker_pid", CT::i8}, {"blocks_total", CT::i8}, {"blocks_done", CT::i8}, {"tuples_total", CT::i8},
                        {"tuples_done", CT::i8}, {"partitions_total", CT::i8}, {"partitions_done", CT::i8}},
                       [](Storage&, const Storage::Contents&) { return CRows{}; }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_stat_replication",
                       {{"pid", CT::i4}, {"usesysid", CT::oid}, {"usename", CT::name}, {"application_name", CT::text},
                        {"client_addr", CT::text}, {"client_hostname", CT::text}, {"client_port", CT::i4}, {"backend_start", CT::tstz},
                        {"backend_xmin", CT::xid}, {"state", CT::text}, {"sent_lsn", CT::text}, {"write_lsn", CT::text},
                        {"flush_lsn", CT::text}, {"replay_lsn", CT::text}, {"write_lag", CT::interval}, {"flush_lag", CT::interval},
                        {"replay_lag", CT::interval}, {"sync_priority", CT::i4}, {"sync_state", CT::text}, {"reply_time", CT::tstz}},
                       [](Storage&, const Storage::Contents&) { return CRows{}; }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_replication_slots",
                       {{"slot_name", CT::name}, {"plugin", CT::name}, {"slot_type", CT::text}, {"datoid", CT::oid}, {"database", CT::name},
                        {"temporary", CT::boolean}, {"active", CT::boolean}, {"active_pid", CT::i4}, {"xmin", CT::xid},
                        {"catalog_xmin", CT::xid}, {"restart_lsn", CT::text}, {"confirmed_flush_lsn", CT::text},
                        {"wal_status", CT::text}, {"safe_wal_size", CT::i8}, {"two_phase", CT::boolean}, {"two_phase_at", CT::text},
                        {"inactive_since", CT::tstz}, {"conflicting", CT::boolean}, {"invalidation_reason", CT::text},
                        {"failover", CT::boolean}, {"synced", CT::boolean}, {"slotsync_skip_reason", CT::text}},
                       [](Storage&, const Storage::Contents&) { return CRows{}; }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_prepared_xacts",
                       {{"transaction", CT::xid}, {"gid", CT::text}, {"prepared", CT::tstz}, {"owner", CT::name}, {"database", CT::name}},
                       [](Storage&, const Storage::Contents&) { return CRows{}; }));

    // CL6: the server's pg_hba.conf as it is now (docs/msqld-cluster-design.md,
    // C5); a superuser's (the binder's check, PostgreSQL's REVOKE ALL FROM PUBLIC).
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_hba_file_rules",
                       {{"rule_number", CT::i4}, {"file_name", CT::text}, {"line_number", CT::i4}, {"type", CT::text},
                        {"database", CT::textv}, {"user_name", CT::textv}, {"address", CT::text}, {"netmask", CT::text},
                        {"auth_method", CT::text}, {"options", CT::textv}, {"error", CT::text}},
                       [](Storage&, const Storage::Contents&) {
        CRows r;
        if (!tls_session) return r;
        auto rows = tls_session->hba_file_rules();
        if (!rows) return r;
        auto texts = [](const std::vector<std::string>& xs) -> Cell {
            if (xs.empty()) return Cell{};
            ArrayBuilder b(TypeId::text);
            for (const auto& x: xs) b.push(Value::of_text(TypeId::text, x));
            return std::move(b).finish();
        };
        auto opt = [](const std::string& s) -> Cell { return s.empty() ? Cell{} : Cell{s}; };
        for (const auto& h: *rows) {
            r.push_back({h.rule_number ? Cell{int64_t(*h.rule_number)} : Cell{}, h.file, int64_t(h.line), opt(h.type),
                         texts(h.databases), texts(h.users), opt(h.address), opt(h.netmask), opt(h.method), texts(h.options),
                         opt(h.error)});
        }
        return r;
    }));

    // G13: the database's advisory locks (PostgreSQL's pg_locks; the engine takes no others).
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_locks",
                       {{"locktype", CT::text}, {"database", CT::oid}, {"relation", CT::oid}, {"page", CT::i4},
                        {"tuple", CT::i2}, {"virtualxid", CT::text}, {"transactionid", CT::text}, {"classid", CT::oid},
                        {"objid", CT::oid}, {"objsubid", CT::i2}, {"virtualtransaction", CT::text}, {"pid", CT::i4},
                        {"mode", CT::text}, {"granted", CT::boolean}, {"fastpath", CT::boolean}, {"waitstart", CT::tstz}},
                       [](Storage& st, const Storage::Contents&) {
        CRows r;
        if (!tls_session) return r;
        const int64_t db = st.database_oid();
        for (const auto& [k, l]: tls_session->advisory_locks()) {
            auto row = [&](int32_t pid, bool excl, bool granted, Cell since) -> CRow {
                return {std::string("advisory"), db, Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, int64_t(k.f2), int64_t(k.f3), int64_t(k.f4),
                        std::format("{}/1", pid), int64_t(pid), std::string(excl ? "ExclusiveLock" : "ShareLock"), granted, false, since};
            };
            for (const auto& h: l.holds) r.push_back(row(h.pid, h.excl, true, Cell{}));
            for (const auto& w: l.waits) r.push_back(row(w.pid, w.excl, false, Cell{w.since}));
        }
        // CC2 (docs/msqld-concurrency-design.md): the branch's writer, as
        // PostgreSQL's transaction locks: the holder's transaction
        // ExclusiveLock, its waiters' ShareLock on it. The transaction's
        // number is its holder's pid (no transaction IDs here): a query
        // joining waiters to holders by transactionid finds them.
        const auto writers = tls_session->writer_locks();
        if (!writers.empty() && writers.front().granted) {
            const std::string xid = std::to_string(writers.front().pid);
            for (const auto& w: writers) {
                r.push_back({std::string("transactionid"), Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, xid, Cell{}, Cell{}, Cell{},
                             std::format("{}/1", w.pid), int64_t(w.pid), std::string(w.granted ? "ExclusiveLock" : "ShareLock"),
                             w.granted, false, w.granted ? Cell{} : Cell{w.since}});
            }
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_cursors",
                       {{"name", CT::text}, {"statement", CT::text}, {"is_holdable", CT::boolean}, {"is_binary", CT::boolean},
                        {"is_scrollable", CT::boolean}, {"creation_time", CT::tstz}},
                       [](Storage&, const Storage::Contents&) {
        CRows r;
        const Cursors* cs = tls_session ? tls_session->cursors() : nullptr;
        if (!cs) return r;
        for (const auto& [name, c]: cs->by_name) {
            r.push_back({c->name, c->statement, c->hold, c->binary, c->scroll, c->created});
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_prepared_statements",
                       {{"name", CT::text}, {"statement", CT::text}, {"prepare_time", CT::tstz},
                        {"parameter_types", CT::regtypev}, {"result_types", CT::regtypev}, {"from_sql", CT::boolean},
                        {"generic_plans", CT::i8}, {"custom_plans", CT::i8}},
                       [](Storage&, const Storage::Contents&) {
        CRows r;
        if (!tls_session) return r;
        auto types = [](const std::vector<SqlType>& ts) -> Cell {
            ArrayBuilder b(TypeId::regtype);
            for (const auto& t: ts) {
                const auto bytes = make_reg(pg_type_oid(t), type_name(t));
                b.push(Value::of_text(TypeId::regtype, bytes));
            }
            return std::move(b).finish();
        };
        for (const auto& p: tls_session->prepared()) {
            // PostgreSQL's: a statement with no result columns has NULL result_types.
            r.push_back({p.name, p.statement, Cell{}, types(p.params), p.results.empty() ? Cell{} : types(p.results), p.from_sql,
                         int64_t(0), int64_t(0)});
        }
        return r;
    }));

    auto user = [] {
        std::string u = "memoria";
        if (tls_session) {
            if (auto s = tls_session->show("session_authorization")) u = std::move(*s);
        }
        return u;
    };
    // G7: the bootstrap superuser's name (R1: the starting user's, unless a
    // role has it); an object's owner's name.
    auto boot = [](Storage& st) {
        std::string l = tls_session ? tls_session->login_user() : std::string("memoria");
        return st.bootstrap_name(l);
    };
    auto owner_name = [boot](Storage& st, uint64_t rid) {
        const uint64_t o = st.owner_of(rid);
        if (!o) return boot(st);
        auto r = st.role_by_rid(o);
        return r ? r->name : std::string();
    };
    auto config = [](const Role& r) -> Cell {
        if (r.config.empty()) return Cell{};
        ArrayBuilder b(TypeId::text);
        for (const auto& c: r.config) b.push(Value::of_text(TypeId::text, c));
        return std::move(b).finish();
    };
    // pg_authid's rows: the bootstrap superuser's attributes (PostgreSQL's), the roles'.
    auto authid = [boot, config](Storage& st, bool secret) {
        CRows r{{RoleOid, boot(st), true, true, true, true, true, true, int64_t(-1), secret ? Cell{} : Cell{std::string("********")}, Cell{}, true, Cell{}}};
        for (const auto& x: st.roles()) {
            Cell pw = !secret ? Cell{std::string("********")} : x->password ? Cell{*x->password} : Cell{};
            r.push_back({int64_t(st.role_oid(x->oid)), x->name, x->super, x->inherit, x->createrole, x->createdb, x->login,
                         x->replication, int64_t(x->connlimit), std::move(pw), x->valid_until ? Cell{*x->valid_until} : Cell{}, x->bypassrls,
                         config(*x)});
        }
        return r;
    };
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_roles",
                       {{"oid", CT::oid}, {"rolname", CT::name}, {"rolsuper", CT::boolean}, {"rolinherit", CT::boolean},
                        {"rolcreaterole", CT::boolean}, {"rolcreatedb", CT::boolean}, {"rolcanlogin", CT::boolean},
                        {"rolreplication", CT::boolean}, {"rolconnlimit", CT::i4}, {"rolpassword", CT::text},
                        {"rolvaliduntil", CT::tstz}, {"rolbypassrls", CT::boolean}, {"rolconfig", CT::textv}},
                       [authid](Storage& st, const Storage::Contents&) { return authid(st, false); }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_authid",
                       {{"oid", CT::oid}, {"rolname", CT::name}, {"rolsuper", CT::boolean}, {"rolinherit", CT::boolean},
                        {"rolcreaterole", CT::boolean}, {"rolcreatedb", CT::boolean}, {"rolcanlogin", CT::boolean},
                        {"rolreplication", CT::boolean}, {"rolconnlimit", CT::i4}, {"rolpassword", CT::text},
                        {"rolvaliduntil", CT::tstz}, {"rolbypassrls", CT::boolean}, {"rolconfig", CT::textv}},
                       [authid](Storage& st, const Storage::Contents&) {
        auto r = authid(st, true);
        for (auto& row: r) row.pop_back();   // pg_authid has no rolconfig (pg_db_role_setting's)
        return r;
    }));
    // CL5: pg_db_role_setting: ALTER ROLE ... SET's (database 0), ALTER
    // DATABASE SET's (role 0), ALTER ROLE ... IN DATABASE SET's.
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_db_role_setting",
                       {{"setdatabase", CT::oid}, {"setrole", CT::oid}, {"setconfig", CT::textv}},
                       [](Storage& st, const Storage::Contents&) {
        auto arr = [](const std::vector<std::string>& v) -> Cell {
            ArrayBuilder b(TypeId::text);
            for (const auto& c: v) b.push(Value::of_text(TypeId::text, c));
            return std::move(b).finish();
        };
        auto role_oid = [&st](uint64_t rid) { return int64_t(st.role_oid(rid)); };
        CRows r;
        for (const auto& x: st.roles()) {
            if (!x->config.empty()) r.push_back({int64_t(0), role_oid(x->oid), arr(x->config)});
        }
        for (const auto& a: st.all_db_attrs()) {
            if (!a->config.empty()) r.push_back({int64_t(a->datoid), int64_t(0), arr(a->config)});
            for (const auto& [rid, cfg]: a->role_config) r.push_back({int64_t(a->datoid), role_oid(rid), arr(cfg)});
        }
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_user",
                       {{"usename", CT::name}, {"usesysid", CT::oid}, {"usecreatedb", CT::boolean}, {"usesuper", CT::boolean},
                        {"userepl", CT::boolean}, {"usebypassrls", CT::boolean}, {"passwd", CT::text}, {"valuntil", CT::tstz},
                        {"useconfig", CT::textv}},
                       [boot, config](Storage& st, const Storage::Contents&) {
        CRows r{{boot(st), RoleOid, true, true, false, true, std::string("********"), Cell{}, Cell{}}};
        for (const auto& x: st.roles()) {
            if (!x->login) continue;
            r.push_back({x->name, int64_t(st.role_oid(x->oid)), x->createdb, x->super, x->replication, x->bypassrls,
                         std::string("********"), x->valid_until ? Cell{*x->valid_until} : Cell{}, config(*x)});
        }
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_auth_members",
                       {{"oid", CT::oid}, {"roleid", CT::oid}, {"member", CT::oid}, {"grantor", CT::oid},
                        {"admin_option", CT::boolean}, {"inherit_option", CT::boolean}, {"set_option", CT::boolean}},
                       [](Storage& st, const Storage::Contents&) {
        CRows r;
        auto oid = [&](uint64_t rid) { return int64_t(st.role_oid(rid)); };
        for (const auto& x: st.roles()) {
            for (const auto& m: x->members) {
                r.push_back({int64_t(m.pg_oid), oid(x->oid), oid(m.member), oid(m.grantor), m.admin, m.inherit, m.set});
            }
        }
        return r;
    }));

    // G7b: pg_default_acl; information_schema's grants (PostgreSQL's views:
    // the ACLs' items, the defaults of an object without one; the rows whose
    // grantor or grantee the current user has the privileges of).
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_default_acl",
                       {{"oid", CT::oid}, {"defaclrole", CT::oid}, {"defaclnamespace", CT::oid}, {"defaclobjtype", CT::chr},
                        {"defaclacl", CT::aclv}},
                       [pg](Storage& st, const Storage::Contents&) {
        CRows r;
        for (const auto& d: st.default_acls()) {
            r.push_back({int64_t(d.pg_oid), int64_t(st.role_oid(d.role)), d.schema ? pg(st, d.schema) : int64_t(0),
                         std::string(1, d.kind), acl_cell(st, d.items)});
        }
        return r;
    }));
    auto visible = [](Storage& st, uint64_t grantor, uint64_t grantee, bool enabled_only) {
        if (!tls_session) return true;
        auto has = [&](uint64_t rid) {
            auto ok = tls_session->has_role("", acl_role(st, rid), 'u');
            return ok && *ok;
        };
        if (grantee == AclPublic) return !enabled_only;
        return has(grantor) || has(grantee);
    };
    // is_grantable: the item's grant option, or the grantee has the owner's privileges.
    auto grant_rows = [visible](Storage& st, const std::vector<AclItem>& acl, uint32_t mask, bool enabled_only, auto&& emit,
                                uint64_t owner) {
        for (const auto& a: acl) {
            if (!visible(st, a.grantor, a.grantee, enabled_only)) continue;
            bool owners = false;
            if (a.grantee != AclPublic) {
                if (a.grantee == owner) owners = true;
                else if (tls_session) {
                    auto h = tls_session->has_role(acl_role(st, a.grantee), acl_role(st, owner), 'u');
                    owners = h && *h;
                }
            }
            for (uint32_t b = 1; b && b <= priv::maintain; b <<= 1) {
                if (!(a.privs & b & mask)) continue;
                emit(acl_role(st, a.grantor), a.grantee == AclPublic ? std::string("PUBLIC") : acl_role(st, a.grantee),
                     std::string(priv_word(b)), std::string((a.grants & b) || owners ? "YES" : "NO"));
            }
        }
    };
    auto eff = [](Storage& st, uint64_t rid, char kind) {
        auto a = st.acl_of(rid);
        return a && a->obj ? *a->obj : acl_default(kind, st.owner_of(rid));
    };
    constexpr uint32_t TablePrivs = priv::insert | priv::select | priv::update | priv::delete_ | priv::truncate | priv::references
                                  | priv::trigger;
    for (const bool enabled_only: {false, true}) {
        LOGOS_TRY_VOID(add(InformationSchemaOid, enabled_only ? "role_table_grants" : "table_privileges",
                           {{"grantor", CT::name}, {"grantee", CT::name}, {"table_catalog", CT::name}, {"table_schema", CT::name},
                            {"table_name", CT::name}, {"privilege_type", CT::text}, {"is_grantable", CT::text},
                            {"with_hierarchy", CT::text}},
                           [grant_rows, eff, enabled_only](Storage& st, const Storage::Contents& c) {
            CRows r;
            auto rel = [&](uint64_t rid, uint64_t schema, const std::string& name) {
                grant_rows(st, eff(st, rid, 'r'), TablePrivs, enabled_only, [&](std::string g, std::string e, std::string p, std::string y) {
                    const std::string h = p == "SELECT" ? "YES" : "NO";
                    r.push_back({std::move(g), std::move(e), database_name(st), schema_text(c, schema), name, std::move(p), std::move(y), h});
                }, st.owner_of(rid));
            };
            for (const auto& t: c.tables) {
                if (!t->matview()) rel(t->oid, t->schema, t->name);   // G11: PostgreSQL's leaves them out
            }
            for (const auto* v: c.views) rel(v->oid, v->schema, v->name);
            return r;
        }));
    }
    LOGOS_TRY_VOID(add(InformationSchemaOid, "column_privileges",
                       {{"grantor", CT::name}, {"grantee", CT::name}, {"table_catalog", CT::name}, {"table_schema", CT::name},
                        {"table_name", CT::name}, {"column_name", CT::name}, {"privilege_type", CT::text}, {"is_grantable", CT::text}},
                       [grant_rows, eff](Storage& st, const Storage::Contents& c) {
        CRows r;
        constexpr uint32_t ColPrivs = priv::insert | priv::select | priv::update | priv::references;
        for (const auto& t: c.tables) {
            if (t->matview()) continue;   // G11
            const auto table_acl = eff(st, t->oid, 'r');
            auto a = st.acl_of(t->oid);
            for (size_t i = 0; i < t->cols.size(); i++) {
                // The table's privileges and the column's own, each once.
                std::vector<AclItem> acl = table_acl;
                if (a) {
                    if (auto it = a->cols.find(attnum_of(*t, i)); it != a->cols.end()) {
                        for (const auto& x: it->second) acl_add(acl, x.grantee, x.grantor, x.privs, false);
                        for (auto& y: acl) {
                            for (const auto& x: it->second) {
                                if (y.grantee == x.grantee && y.grantor == x.grantor) y.grants |= x.grants;
                            }
                        }
                    }
                }
                grant_rows(st, acl, ColPrivs, false, [&](std::string g, std::string e, std::string p, std::string y) {
                    r.push_back({std::move(g), std::move(e), database_name(st), schema_text(c, t->schema), t->name, t->cols[i].name,
                                 std::move(p), std::move(y)});
                }, st.owner_of(t->oid));
            }
        }
        return r;
    }));
    LOGOS_TRY_VOID(add(InformationSchemaOid, "routine_privileges",
                       {{"grantor", CT::name}, {"grantee", CT::name}, {"specific_catalog", CT::name}, {"specific_schema", CT::name},
                        {"specific_name", CT::name}, {"routine_catalog", CT::name}, {"routine_schema", CT::name},
                        {"routine_name", CT::name}, {"privilege_type", CT::text}, {"is_grantable", CT::text}},
                       [grant_rows, eff](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& f: c.functions) {
            grant_rows(st, eff(st, f->oid, 'f'), priv::execute, false, [&](std::string g, std::string e, std::string p, std::string y) {
                const auto sch = st.schema_name(f->schema);
                r.push_back({std::move(g), std::move(e), database_name(st), sch, std::format("{}_{}", f->name, st.pg_oid(f->oid)),
                             database_name(st), sch, f->name, std::move(p), std::move(y)});
            }, st.owner_of(f->oid));
        }
        return r;
    }));
    LOGOS_TRY_VOID(add(InformationSchemaOid, "usage_privileges",
                       {{"grantor", CT::name}, {"grantee", CT::name}, {"object_catalog", CT::name}, {"object_schema", CT::name},
                        {"object_name", CT::name}, {"object_type", CT::text}, {"privilege_type", CT::text}, {"is_grantable", CT::text}},
                       [grant_rows, eff](Storage& st, const Storage::Contents& c) {
        CRows r;
        auto one = [&](uint64_t rid, char kind, uint64_t schema, const std::string& name, const char* type) {
            grant_rows(st, eff(st, rid, kind), priv::usage, false, [&](std::string g, std::string e, std::string p, std::string y) {
                r.push_back({std::move(g), std::move(e), database_name(st), st.schema_name(schema), name, std::string(type), std::move(p),
                             std::move(y)});
            }, st.owner_of(rid));
        };
        for (const auto& u: c.types) {
            if (u->kind == 'd') one(u->oid, 'T', u->schema, u->name, "DOMAIN");
        }
        for (const auto& q: c.sequences) one(q->oid, 's', q->schema, q->name, "SEQUENCE");
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_tables",
                       {{"schemaname", CT::name}, {"tablename", CT::name}, {"tableowner", CT::name}, {"tablespace", CT::name},
                        {"hasindexes", CT::boolean}, {"hasrules", CT::boolean}, {"hastriggers", CT::boolean},
                        {"rowsecurity", CT::boolean}},
                       [owner_name](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& t: c.tables) {
            if (t->matview()) continue;   // G11: pg_matviews'
            r.push_back({schema_text(c, t->schema), t->name, owner_name(st, t->oid), Cell{}, has_indexes(*t, c), false, !t->triggers.empty(), t->rls});
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_policies",
                       {{"schemaname", CT::name}, {"tablename", CT::name}, {"policyname", CT::name}, {"permissive", CT::text},
                        {"roles", CT::textv}, {"cmd", CT::text}, {"qual", CT::text}, {"with_check", CT::text}},
                       [boot](Storage& st, const Storage::Contents& c) {
        // G16: pg_policies (PostgreSQL's view over pg_policy).
        CRows r;
        for (const auto& t: c.tables) {
            for (const auto& pol: t->policies) {
                ArrayBuilder b(TypeId::text);
                std::vector<std::string> names;
                for (uint64_t x: pol.roles) {
                    if (x == 0) names.push_back("public");
                    else if (x == UINT64_MAX) names.push_back(boot(st));
                    else if (auto role = st.role_by_rid(x)) names.push_back(role->name);
                }
                std::ranges::sort(names);
                for (const auto& n: names) b.push(Value::of_text(TypeId::text, n));
                const char* cmd = pol.cmd == 'r' ? "SELECT" : pol.cmd == 'a' ? "INSERT" : pol.cmd == 'w' ? "UPDATE" : pol.cmd == 'd' ? "DELETE" : "ALL";
                r.push_back({schema_text(c, t->schema), t->name, pol.name, std::string(pol.permissive ? "PERMISSIVE" : "RESTRICTIVE"),
                             Cell(std::move(b).finish()), std::string(cmd), pol.using_.empty() ? Cell{} : Cell{pol.using_},
                             pol.check.empty() ? Cell{} : Cell{pol.check}});
            }
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_matviews",
                       {{"schemaname", CT::name}, {"matviewname", CT::name}, {"matviewowner", CT::name}, {"tablespace", CT::name},
                        {"hasindexes", CT::boolean}, {"ispopulated", CT::boolean}, {"definition", CT::text}},
                       [owner_name](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& t: c.tables) {
            if (!t->matview()) continue;
            r.push_back({schema_text(c, t->schema), t->name, owner_name(st, t->oid), Cell{}, has_indexes(*t, c), t->populated,
                         matview_definition(*t)});
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_views",
                       {{"schemaname", CT::name}, {"viewname", CT::name}, {"viewowner", CT::name}, {"definition", CT::text}},
                       [owner_name](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto* v: c.views) {
            r.push_back({schema_text(c, v->schema), v->name, owner_name(st, v->oid), view_definition(*v)});
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_indexes",
                       {{"schemaname", CT::name}, {"tablename", CT::name}, {"indexname", CT::name},
                        {"tablespace", CT::name}, {"indexdef", CT::text}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& ix: index_rows(st, c)) r.push_back({ix.schema_name, ix.table, ix.name, Cell{}, index_def(ix)});
        return r;
    }));

    // ---- information_schema

    LOGOS_TRY_VOID(add(InformationSchemaOid, "schemata",
                       {{"catalog_name", CT::name}, {"schema_name", CT::name}, {"schema_owner", CT::name},
                        {"default_character_set_catalog", CT::name}, {"default_character_set_schema", CT::name},
                        {"default_character_set_name", CT::name}, {"sql_path", CT::text}},
                       [owner_name](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& [n, o]: c.schemas) r.push_back({database_name(st), n, owner_name(st, o), Cell{}, Cell{}, Cell{}, Cell{}});
        return r;
    }));

    LOGOS_TRY_VOID(add(InformationSchemaOid, "tables",
                       {{"table_catalog", CT::name}, {"table_schema", CT::name}, {"table_name", CT::name},
                        {"table_type", CT::text}, {"self_referencing_column_name", CT::name}, {"reference_generation", CT::text},
                        {"user_defined_type_catalog", CT::name}, {"user_defined_type_schema", CT::name},
                        {"user_defined_type_name", CT::name}, {"is_insertable_into", CT::text}, {"is_typed", CT::text},
                        {"commit_action", CT::text}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        const auto db = database_name(st);
        auto row = [&](std::string schema, const std::string& name, const char* type, bool insertable) {
            r.push_back({db, std::move(schema), name, std::string(type), Cell{}, Cell{}, Cell{}, Cell{}, Cell{},
                         std::string(insertable ? "YES" : "NO"), std::string("NO"), Cell{}});
        };
        for (const auto& t: c.tables) {
            if (!t->matview()) row(schema_text(c, t->schema), t->name, "BASE TABLE", true);   // G11: not a matview
        }
        // P1a: a view's INSERT by pg_relation_is_updatable.
        for (const auto* v: c.views) {
            row(schema_text(c, v->schema), v->name, "VIEW", relation_updatable_events(st, rel_key(v->schema, v->name), false, nullptr) & 8);
        }
        for (const auto& [schema, e]: c.externals) row(schema_text(c, schema), e->name, "VIEW", false);
        return r;
    }));

    LOGOS_TRY_VOID(add(InformationSchemaOid, "columns",
                       // PostgreSQL's columns, in its order (Q-R19: an ORM's
                       // query read numeric_precision_radix, is_identity, ...).
                       {{"table_catalog", CT::name}, {"table_schema", CT::name}, {"table_name", CT::name},
                        {"column_name", CT::name}, {"ordinal_position", CT::i4}, {"column_default", CT::text},
                        {"is_nullable", CT::text}, {"data_type", CT::text}, {"character_maximum_length", CT::i4},
                        {"character_octet_length", CT::i4}, {"numeric_precision", CT::i4},
                        {"numeric_precision_radix", CT::i4}, {"numeric_scale", CT::i4}, {"datetime_precision", CT::i4},
                        {"interval_type", CT::text}, {"interval_precision", CT::i4}, {"character_set_catalog", CT::name},
                        {"character_set_schema", CT::name}, {"character_set_name", CT::name}, {"collation_catalog", CT::name},
                        {"collation_schema", CT::name}, {"collation_name", CT::name}, {"domain_catalog", CT::name},
                        {"domain_schema", CT::name}, {"domain_name", CT::name}, {"udt_catalog", CT::name},
                        {"udt_schema", CT::name}, {"udt_name", CT::name}, {"scope_catalog", CT::name},
                        {"scope_schema", CT::name}, {"scope_name", CT::name}, {"maximum_cardinality", CT::i4},
                        {"dtd_identifier", CT::name}, {"is_self_referencing", CT::text}, {"is_identity", CT::text},
                        {"identity_generation", CT::text}, {"identity_start", CT::text}, {"identity_increment", CT::text},
                        {"identity_maximum", CT::text}, {"identity_minimum", CT::text}, {"identity_cycle", CT::text},
                        {"is_generated", CT::text}, {"generation_expression", CT::text}, {"is_updatable", CT::text}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        const auto db = database_name(st);
        auto add_col = [&](const std::string& schema, const std::string& rel, const std::string& name, int64_t pos, SqlType type,
                           bool not_null, Cell def, bool updatable, char identity = 0, const Sequence* q = nullptr,
                           const UserType* dom = nullptr, Cell generation = Cell{}) {
            auto [prec, scale] = precision(type);
            const auto* f = facts_of(type.id == TypeId::array ? type.elem : type.id);
            std::string udt = f ? std::string(f->name) : type_name(type);
            if (type.id == TypeId::array) udt = "_" + udt;
            // PostgreSQL's: a character type's octets at most 4 a character
            // (UTF-8), 1 GB unbounded; the radix 2 of the binary numbers,
            // 10 of numeric; a time's fraction digits, 6 by default.
            Cell octets, radix, dt_prec;
            if (type.id == TypeId::varchar || type.id == TypeId::bpchar || type.id == TypeId::text) {
                octets = type.mod >= 0 && type.id != TypeId::text ? Cell{int64_t(type.mod) * 4} : Cell{int64_t(1073741824)};
            }
            if (prec.index() != 0 || type.id == TypeId::numeric) radix = int64_t(type.id == TypeId::numeric ? 10 : 2);
            if (type.id == TypeId::date) dt_prec = int64_t(0);
            else if ((is_datetime(type.id) || type.id == TypeId::interval) && type.id != TypeId::date) {
                dt_prec = int64_t(type.mod >= 0 ? type.mod : 6);
            }
            r.push_back({db, schema, rel, name, pos, std::move(def), std::string(not_null ? "NO" : "YES"),
                         dom && dom->parent ? std::string("USER-DEFINED") : data_type(type), char_length(type), octets, prec, radix, scale,
                         dt_prec, Cell{}, Cell{},
                         Cell{}, Cell{}, Cell{}, Cell{}, Cell{}, Cell{},
                         dom ? Cell{db} : Cell{}, dom ? Cell{schema_text(c, dom->schema)} : Cell{}, dom ? Cell{dom->name} : Cell{},
                         db, std::string("pg_catalog"), udt,
                         Cell{}, Cell{}, Cell{}, Cell{}, std::to_string(pos), std::string("NO"), std::string(identity ? "YES" : "NO"),
                         identity ? Cell{std::string(identity == 'a' ? "ALWAYS" : "BY DEFAULT")} : Cell{},
                         q ? Cell{std::to_string(q->start)} : Cell{}, q ? Cell{std::to_string(q->increment)} : Cell{},
                         q ? Cell{std::to_string(q->max)} : Cell{}, q ? Cell{std::to_string(q->min)} : Cell{},
                         std::string(q && q->cycle ? "YES" : "NO"), std::string(generation.index() ? "ALWAYS" : "NEVER"), generation,
                         std::string(updatable ? "YES" : "NO")});
        };
        for (const auto& t: c.tables) {
            if (t->matview()) continue;   // G11: PostgreSQL's leaves them out
            const auto schema = schema_text(c, t->schema);
            for (size_t i = 0; i < t->cols.size(); i++) {
                const auto& col = t->cols[i];
                // An identity column (SQ3): no default shown, its sequence's options.
                const Sequence* q = nullptr;
                if (col.identity) {
                    for (const auto& s: c.sequences) {
                        if (s->identity && s->owner == t->oid && s->owner_col == attnum_of(*t, i)) q = s.get();
                    }
                }
                const auto dom = col.domain ? st.user_type_by_rid(col.domain) : nullptr;
                add_col(schema, t->name, col.name, attnum_of(*t, i), col.type, col.not_null,
                        col.default_ && !col.identity && !col.domain_default ? Cell{default_sql(*col.default_, col.type)} : Cell{}, true,
                        col.identity, q, dom.get(),
                        col.generated ? Cell{default_sql(*col.generated, col.type)} : Cell{});
            }
        }
        for (const auto* v: c.views) {
            if (auto cols = view_cols(st, *v)) {
                const auto schema = schema_text(c, v->schema);
                for (size_t i = 0; i < cols->names.size(); i++) {
                    // P1a: pg_column_is_updatable.
                    const std::vector<int> one{int(i)};
                    const int ev = relation_updatable_events(st, rel_key(v->schema, v->name), false, &one);
                    add_col(schema, v->name, cols->names[i], int64_t(i + 1), cols->types[i], false, Cell{}, (ev & 12) == 12);
                }
            }
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(InformationSchemaOid, "views",
                       {{"table_catalog", CT::name}, {"table_schema", CT::name}, {"table_name", CT::name},
                        {"view_definition", CT::text}, {"check_option", CT::text}, {"is_updatable", CT::text},
                        {"is_insertable_into", CT::text}, {"is_trigger_updatable", CT::text}, {"is_trigger_deletable", CT::text},
                        {"is_trigger_insertable_into", CT::text}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        auto yes = [](bool b) { return std::string(b ? "YES" : "NO"); };
        for (const auto* v: c.views) {
            // P1a: PostgreSQL's view: WITH CHECK OPTION, pg_relation_is_updatable, the INSTEAD OF row triggers.
            std::string check = "NONE";
            for (const auto& [n, val]: v->options) {
                if (n == "check_option") check = val == "local" ? "LOCAL" : "CASCADED";
            }
            const int ev = relation_updatable_events(st, rel_key(v->schema, v->name), false, nullptr);
            bool tu = false, td = false, ti = false;
            for (const auto& tr: v->triggers) {
                if (tr.timing != 'i') continue;
                tu = tu || (tr.events & ast::TrigUpdate);
                td = td || (tr.events & ast::TrigDelete);
                ti = ti || (tr.events & ast::TrigInsert);
            }
            r.push_back({database_name(st), schema_text(c, v->schema), v->name, view_definition(*v), check, yes((ev & 20) == 20),
                         yes(ev & 8), yes(tu), yes(td), yes(ti)});
        }
        return r;
    }));

    // Q-R19: views an ORM's introspection reads. A CHECK's clause as
    // PostgreSQL's (its NOT NULL constraints "col IS NOT NULL").
    LOGOS_TRY_VOID(add(InformationSchemaOid, "check_constraints",
                       {{"constraint_catalog", CT::name}, {"constraint_schema", CT::name}, {"constraint_name", CT::name},
                        {"check_clause", CT::text}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        const auto db = database_name(st);
        for (const auto& k: constraint_rows(st, c)) {
            if (k.type == 'c') r.push_back({db, k.schema_name, k.name, "(" + k.check + ")"});
            else if (k.type == 'n' && !k.cols.empty()) r.push_back({db, k.schema_name, k.name, sql_ident(k.cols[0]) + " IS NOT NULL"});
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(InformationSchemaOid, "constraint_column_usage",
                       {{"table_catalog", CT::name}, {"table_schema", CT::name}, {"table_name", CT::name},
                        {"column_name", CT::name}, {"constraint_catalog", CT::name}, {"constraint_schema", CT::name},
                        {"constraint_name", CT::name}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        const auto db = database_name(st);
        for (const auto& k: constraint_rows(st, c)) {
            // A foreign key's: the referenced columns (PostgreSQL's view).
            if (k.fk) {
                for (const auto& col: k.fk->parent_cols) r.push_back({db, k.fk->parent_schema, k.fk->parent, col, db, k.schema_name, k.name});
                continue;
            }
            for (const auto& col: k.cols) r.push_back({db, k.schema_name, k.table, col, db, k.schema_name, k.name});
        }
        return r;
    }));

    // FK1: the foreign keys, their unique keys and rules.
    LOGOS_TRY_VOID(add(InformationSchemaOid, "referential_constraints",
                       {{"constraint_catalog", CT::name}, {"constraint_schema", CT::name}, {"constraint_name", CT::name},
                        {"unique_constraint_catalog", CT::name}, {"unique_constraint_schema", CT::name},
                        {"unique_constraint_name", CT::name}, {"match_option", CT::text}, {"update_rule", CT::text},
                        {"delete_rule", CT::text}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        const auto db = database_name(st);
        auto rule = [](char a) {
            switch (a) {
                case 'r': return "RESTRICT";
                case 'c': return "CASCADE";
                case 'n': return "SET NULL";
                case 'd': return "SET DEFAULT";
                default: return "NO ACTION";
            }
        };
        for (const auto& k: constraint_rows(st, c)) {
            if (!k.fk) continue;
            // A unique index that is no constraint: no unique constraint (the view's LEFT JOIN, K-R3).
            const bool u = k.fk->unique_constraint;
            r.push_back({db, k.schema_name, k.name, u ? Cell(db) : Cell(), u ? Cell(k.fk->parent_schema) : Cell(), u ? Cell(k.fk->unique_name) : Cell(),
                         std::string(k.fk->match == 'f' ? "FULL" : "NONE"), std::string(rule(k.fk->upd)), std::string(rule(k.fk->del))});
        }
        return r;
    }));

    // Sequences (docs/sql-sequences-design.md, SQ1).
    LOGOS_TRY_VOID(add(InformationSchemaOid, "sequences",
                       {{"sequence_catalog", CT::name}, {"sequence_schema", CT::name}, {"sequence_name", CT::name},
                        {"data_type", CT::text}, {"numeric_precision", CT::i4}, {"numeric_precision_radix", CT::i4},
                        {"numeric_scale", CT::i4}, {"start_value", CT::text}, {"minimum_value", CT::text},
                        {"maximum_value", CT::text}, {"increment", CT::text}, {"cycle_option", CT::text}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        const auto db = database_name(st);
        for (const auto& q: c.sequences) {
            const int64_t bits = q->type == TypeId::int2 ? 16 : q->type == TypeId::int4 ? 32 : 64;
            r.push_back({db, schema_text(c, q->schema), q->name, std::string(sequence_type_name(q->type)), bits, int64_t(2),
                         int64_t(0), std::to_string(q->start), std::to_string(q->min), std::to_string(q->max),
                         std::to_string(q->increment), std::string(q->cycle ? "YES" : "NO")});
        }
        return r;
    }));
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_sequence",
                       {{"seqrelid", CT::oid}, {"seqtypid", CT::oid}, {"seqstart", CT::i8}, {"seqincrement", CT::i8},
                        {"seqmax", CT::i8}, {"seqmin", CT::i8}, {"seqcache", CT::i8}, {"seqcycle", CT::boolean}},
                       [pg](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& q: c.sequences) {
            r.push_back({pg(st, q->oid), int64_t(pg_type_oid(SqlType{q->type})), q->start, q->increment, q->max, q->min,
                         q->cache, q->cycle});
        }
        return r;
    }));
    // The dependencies psql and ORMs read (SQ2): a sequence's OWNED BY (its
    // column, 'a'; an identity column's 'i'), a default's on the sequence it is nextval of ('n').
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_depend",
                       {{"classid", CT::oid}, {"objid", CT::oid}, {"objsubid", CT::i4}, {"refclassid", CT::oid},
                        {"refobjid", CT::oid}, {"refobjsubid", CT::i4}, {"deptype", CT::chr}},
                       [pg](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& q: c.sequences) {
            if (q->owner) {
                r.push_back({int64_t(1259), pg(st, q->oid), int64_t(0), int64_t(1259), pg(st, q->owner),
                             int64_t(q->owner_col), std::string(q->identity ? "i" : "a")});   // an identity's internal (SQ3)
            }
            for (const auto& [toid, attnum]: q->defaults) {
                auto t = st.table_of_rid(toid);
                if (!t) continue;
                for (size_t i = 0; i < t->cols.size(); i++) {
                    if (attnum_of(*t, i) != attnum) continue;
                    r.push_back({int64_t(2604), int64_t(st.key_pg_oid(t->oid, 'd', t->cols[i].name)), int64_t(0),
                                 int64_t(1259), pg(st, q->oid), int64_t(0), std::string("n")});
                }
            }
        }
        return r;
    }));
    // The view: last_value NULL before the first nextval (or when another
    // session's temporary sequence), PostgreSQL's.
    LOGOS_TRY_VOID(add(PgCatalogOid, "pg_sequences",
                       {{"schemaname", CT::name}, {"sequencename", CT::name}, {"sequenceowner", CT::name},
                        {"data_type", CT::regtype}, {"start_value", CT::i8}, {"min_value", CT::i8}, {"max_value", CT::i8},
                        {"increment_by", CT::i8}, {"cycle", CT::boolean}, {"cache_size", CT::i8}, {"last_value", CT::i8}},
                       [owner_name](Storage& st, const Storage::Contents& c) {
        CRows r;
        for (const auto& q: c.sequences) {
            Cell last{};
            if (auto v = st.sequence_value(*q); v && v->called) last = v->last;
            const SqlType t{q->type};
            r.push_back({schema_text(c, q->schema), q->name, owner_name(st, q->oid), make_reg(pg_type_oid(t), type_name(t)),
                         q->start, q->min, q->max, q->increment, q->cycle, q->cache, last});
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(InformationSchemaOid, "table_constraints",
                       {{"constraint_catalog", CT::name}, {"constraint_schema", CT::name}, {"constraint_name", CT::name},
                        {"table_catalog", CT::name}, {"table_schema", CT::name}, {"table_name", CT::name},
                        {"constraint_type", CT::text}, {"is_deferrable", CT::text}, {"initially_deferred", CT::text},
                        {"enforced", CT::text}, {"nulls_distinct", CT::text}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        const auto db = database_name(st);
        for (const auto& k: constraint_rows(st, c)) {
            if (k.type_oid) continue;   // a domain's (H-R3): the view's tables' only
            // A NOT NULL constraint is a CHECK here, PostgreSQL's.
            const char* type = k.type == 'p' ? "PRIMARY KEY" : k.type == 'u' ? "UNIQUE" : k.type == 'f' ? "FOREIGN KEY" : "CHECK";
            const bool deferrable = k.fk && k.fk->deferrable, deferred = k.fk && k.fk->deferred;
            r.push_back({db, k.schema_name, k.name, db, k.schema_name, k.table, std::string(type), std::string(deferrable ? "YES" : "NO"),
                         std::string(deferred ? "YES" : "NO"), std::string(k.fk && !k.fk->enforced ? "NO" : "YES"),
                         k.type == 'p' || k.type == 'u' ? Cell{std::string("YES")} : Cell{}});
        }
        return r;
    }));

    LOGOS_TRY_VOID(add(InformationSchemaOid, "key_column_usage",
                       {{"constraint_catalog", CT::name}, {"constraint_schema", CT::name}, {"constraint_name", CT::name},
                        {"table_catalog", CT::name}, {"table_schema", CT::name}, {"table_name", CT::name},
                        {"column_name", CT::name}, {"ordinal_position", CT::i4}, {"position_in_unique_constraint", CT::i4}},
                       [](Storage& st, const Storage::Contents& c) {
        CRows r;
        const auto db = database_name(st);
        for (const auto& k: constraint_rows(st, c)) {
            if (k.type == 'c' || k.type == 'n') continue;   // PostgreSQL's: the keys' columns
            for (size_t i = 0; i < k.cols.size(); i++) {
                // A foreign key's: its column's referenced column's position in the unique key.
                Cell pos;
                if (k.fk) {
                    for (const auto& u: constraint_rows(st, c)) {
                        if (u.table_oid != k.fk->parent_oid || u.name != k.fk->unique_name) continue;
                        for (size_t j = 0; j < u.cols.size(); j++) {
                            if (u.cols[j] == k.fk->parent_cols[i]) pos = int64_t(j + 1);
                        }
                    }
                }
                r.push_back({db, k.schema_name, k.name, db, k.schema_name, k.table, k.cols[i], int64_t(i + 1), pos});
            }
        }
        return r;
    }));
    return {};
}

// An expression as SQL that parses back to it (pg_get_expr's text; CREATE
// TABLE ... LIKE writes a source's defaults and checks with it, F79).
std::string expr_text(const ast::Expr& e)
{
    return expr_sql(e);
}

// F5: pg_get_triggerdef's (ruleutils.c's pg_get_triggerdef_worker): the
// events INSERT, DELETE, UPDATE [OF cols], TRUNCATE; the table qualified (pretty:
// when the search path does not find it), WHEN deparsed (pretty: its outer
// parentheses dropped), the function by its name (qualified out of public),
// its arguments as literals.
std::string trigger_def(const Storage& st, const Table& t, const Trigger& tr, bool pretty)
{
    std::string r = "CREATE TRIGGER " + sql_ident(tr.name) + (tr.timing == 'b' ? " BEFORE" : tr.timing == 'a' ? " AFTER" : " INSTEAD OF");
    bool first = true;
    auto ev = [&](std::string_view w) {
        r += first ? " " : " OR ";
        r += w;
        first = false;
    };
    if (tr.events & ast::TrigInsert) ev("INSERT");
    if (tr.events & ast::TrigDelete) ev("DELETE");
    if (tr.events & ast::TrigUpdate) {
        ev("UPDATE");
        for (size_t i = 0; i < tr.update_cols.size(); i++) {
            const int c = column_at(t, tr.update_cols[i]);
            r += (i ? ", " : " OF ") + (c >= 0 ? sql_ident(t.cols[size_t(c)].name) : std::string("?"));
        }
    }
    if (tr.events & ast::TrigTruncate) ev("TRUNCATE");
    const bool visible = st.resolve("", t.name) == rel_key(t.schema, t.name);
    r += " ON " + (pretty && visible ? std::string() : sql_ident(st.schema_name(t.schema)) + ".") + sql_ident(t.name);
    r += tr.row ? " FOR EACH ROW" : " FOR EACH STATEMENT";
    if (!tr.when.empty()) {
        std::string w = tr.when;
        if (auto stmts = parse_sql("SELECT " + tr.when); stmts && stmts->size() == 1 && (*stmts)[0]->query
            && (*stmts)[0]->query->items.size() == 1 && (*stmts)[0]->query->items[0].expr) {
            w = expr_sql(*(*stmts)[0]->query->items[0].expr);
            if (pretty && w.size() >= 2 && w.front() == '(' && w.back() == ')') {
                // The outer pair only when it encloses the whole.
                int depth = 0;
                bool whole = true;
                for (size_t i = 0; i < w.size() && whole; i++) {
                    if (w[i] == '(') depth++;
                    else if (w[i] == ')') depth--;
                    if (depth == 0 && i + 1 < w.size()) whole = false;
                }
                if (whole) w = w.substr(1, w.size() - 2);
            }
        }
        r += " WHEN (" + w + ")";
    }
    r += " EXECUTE FUNCTION ";
    if (tr.builtin) r += tr.builtin == 1 ? "tsvector_update_trigger" : "tsvector_update_trigger_column";
    else if (auto f = st.function(tr.fn)) {
        const auto sch = st.schema_name(f->schema);
        if (sch != "public" && sch != "pg_catalog") r += sql_ident(sch) + ".";
        r += sql_ident(f->name);
    }
    r += "(";
    for (size_t i = 0; i < tr.args.size(); i++) {
        r += i ? ", '" : "'";
        for (char c: tr.args[i]) {
            if (c == '\'') r += '\'';
            r += c;
        }
        r += "'";
    }
    return r + ")";
}

// G10: an expression's text as pg_get_expr's (storage.cpp's index SQL).
std::string expr_sql_text(const ast::Expr& e)
{
    return expr_sql(e);
}

// H-R7: pg_get_indexdef_columns(..., pretty)'s (storage.cpp's Key DETAIL).
std::string expr_sql_pretty(const ast::Expr& e)
{
    return expr_sql_paren_pretty(e);
}

// G10: a view's columns' names (COMMENT ON COLUMN's).
std::optional<std::vector<std::string>> view_column_names(Storage& st, const View& v)
{
    auto c = view_cols(st, v);
    if (!c) return std::nullopt;
    return c->names;
}

// G10: obj_description, col_description, shobj_description: the comment of
// the object (PostgreSQL's OID) in the catalog (`classoid`; 0: any), its
// column `subid`; none: NULL.
std::optional<std::string> description_of(Storage& st, int64_t objoid, int64_t classoid, int64_t subid, bool shared)
{
    const auto c = st.contents();
    for (const auto& d: description_rows(st, c)) {
        if (d.shared == shared && d.objoid == objoid && d.subid == subid && (!classoid || d.classoid == classoid)) return d.text;
    }
    return std::nullopt;
}

std::vector<uint32_t> fn_signature_oids(Storage& st, const Function& f)
{
    std::vector<uint32_t> r;
    for (const auto& a: f.args) {
        if (a.mode == 'o' || a.mode == 't') continue;
        r.push_back(a.poly ? uint32_t(poly_oid(a.poly)) : a.domain ? st.pg_oid(a.domain) : uint32_t(fn_type_oid(st, a.type, a.rowtype)));
    }
    return r;
}

}
