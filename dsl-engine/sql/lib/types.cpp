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

#include <memoria/sql/types.hpp>
#include <memoria/sql/array.hpp>
#include <memoria/sql/enum.hpp>
#include <memoria/sql/range.hpp>
#include <memoria/sql/record.hpp>
#include <cstring>
#include <array>

#include <algorithm>
#include <cctype>
#include <format>

namespace memoria::sql {

// A name as SQL text: quoted unless a plain lower-case identifier.
std::string sql_ident(std::string_view name)
{
    bool plain = !name.empty() && (std::islower(uint8_t(name[0])) || name[0] == '_');
    for (char c: name) plain = plain && (std::islower(uint8_t(c)) || std::isdigit(uint8_t(c)) || c == '_');
    if (plain) return std::string(name);
    std::string r = "\"";
    for (char c: name) {
        r += c;
        if (c == '"') r += c;
    }
    return r + "\"";
}

namespace {
thread_local bool tl_public_visible = true;
}

bool public_on_search_path() noexcept { return tl_public_visible; }
void set_public_on_search_path(bool on) noexcept { tl_public_visible = on; }

std::string visible_type_name(const std::string& name, bool in_public)
{
    return in_public && !public_on_search_path() ? "public." + name : name;
}

std::string type_name(SqlType t)
{
    switch (t.id) {
        case TypeId::unknown: return "unknown";
        case TypeId::boolean: return "boolean";
        case TypeId::int2:    return "smallint";
        case TypeId::int4:    return "integer";
        case TypeId::int8:    return "bigint";
        case TypeId::float4:  return "real";
        case TypeId::float8:  return "double precision";
        case TypeId::numeric:
            return t.mod < 0 ? "numeric" : std::format("numeric({},{})", numeric_mod_precision(t.mod), numeric_mod_scale(t.mod));
        case TypeId::text:    return "text";
        case TypeId::varchar: return t.mod < 0 ? "character varying" : std::format("character varying({})", t.mod);
        case TypeId::bpchar:  return t.mod < 0 ? "character" : std::format("character({})", t.mod);
        case TypeId::ubigint: return "unsigned";
        case TypeId::date: return "date";
        case TypeId::time: return t.mod < 0 ? "time without time zone" : std::format("time({}) without time zone", t.mod);
        case TypeId::timestamp:
            return t.mod < 0 ? "timestamp without time zone" : std::format("timestamp({}) without time zone", t.mod);
        case TypeId::timestamptz:
            return t.mod < 0 ? "timestamp with time zone" : std::format("timestamp({}) with time zone", t.mod);
        case TypeId::interval: {
            const auto r = iv_range_of(t.mod);
            const int32_t p = iv_precision_of(t.mod);
            if (r == IvRange::none) return p < 0 ? "interval" : std::format("interval({})", p);
            return std::format("interval {}{}", iv_range_name(r), p < 0 ? std::string() : std::format("({})", p));
        }
        case TypeId::bytea: return "bytea";
        case TypeId::array:
            if (t.is_vector()) return t.elem == TypeId::int2 ? "int2vector" : "oidvector";
            return type_name(t.element()) + "[]";
        case TypeId::record: {
            const auto* n = record_shape_name(t.mod);   // G3c: a composite type's
            return n ? visible_type_name(n->name, n->in_public) : std::string("record");
        }
        case TypeId::oid: return "oid";
        case TypeId::xid: return "xid";
        case TypeId::name: return "name";
        case TypeId::regclass: return "regclass";
        case TypeId::regproc: return "regproc";
        case TypeId::regtype: return "regtype";
        case TypeId::regnamespace: return "regnamespace";
        case TypeId::regprocedure: return "regprocedure";
        case TypeId::regconfig: return "regconfig";
        case TypeId::regdictionary: return "regdictionary";
        case TypeId::json: return "json";
        case TypeId::jsonb: return "jsonb";
        case TypeId::jsonpath: return "jsonpath";
        case TypeId::enum_: return t.mod < 0 ? std::string("anyenum") : visible_type_name(enum_desc(t.mod).name, enum_desc(t.mod).in_public);
        case TypeId::uuid: return "uuid";
        case TypeId::tsvector: return "tsvector";
        case TypeId::tsquery: return "tsquery";
        case TypeId::aclitem: return "aclitem";
        case TypeId::char_: return "\"char\"";
        case TypeId::range: return t.mod < 0 ? std::string("anyrange") : visible_type_name(range_desc(t.mod).name, range_desc(t.mod).in_public);
        case TypeId::multirange:
            return t.mod < 0 ? std::string("anymultirange") : visible_type_name(range_desc(t.mod).mr_name, range_desc(t.mod).mr_in_public);
        case TypeId::bit: return t.mod < 0 ? "bit" : std::format("bit({})", t.mod);
        case TypeId::varbit: return t.mod < 0 ? "bit varying" : std::format("bit varying({})", t.mod);
    }
    return "?";
}

std::optional<SqlType> type_of_name(std::string_view name, int32_t m1, int32_t m2)
{
    std::string n;
    bool space = false;
    for (char c: name) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            space = !n.empty();
            continue;
        }
        if (space) {
            n.push_back(' ');
            space = false;
        }
        n.push_back(char(std::tolower(static_cast<unsigned char>(c))));
    }
    if (n == "bool" || n == "boolean") return SqlType{TypeId::boolean};
    if (n == "smallint" || n == "int2") return SqlType{TypeId::int2};
    if (n == "int" || n == "integer" || n == "int4") return SqlType{TypeId::int4};
    if (n == "bigint" || n == "int8") return SqlType{TypeId::int8};
    if (n == "real" || n == "float4") return SqlType{TypeId::float4};
    if (n == "double precision" || n == "float8" || n == "double") return SqlType{TypeId::float8};
    if (n == "float") {
        // float(p): p ≤ 24 is real, as PostgreSQL.
        return SqlType{m1 >= 1 && m1 <= 24 ? TypeId::float4 : TypeId::float8};
    }
    if (n == "numeric" || n == "decimal" || n == "dec") {   // DEC: gram.y's (Q-R34)
        if (m1 < 0) return SqlType{TypeId::numeric};
        return SqlType{TypeId::numeric, numeric_mod(m1, m2 == INT32_MIN ? 0 : m2)};
    }
    if (n == "text") return SqlType{TypeId::text};
    // F6: a cursor's name (PostgreSQL's refcursor, text here).
    if (n == "refcursor") return SqlType{TypeId::text};
    if (n == "date") return SqlType{TypeId::date};
    if (n == "time" || n == "time without time zone") return SqlType{TypeId::time, m1};
    if (n == "timestamp" || n == "timestamp without time zone") return SqlType{TypeId::timestamp, m1};
    if (n == "timestamptz" || n == "timestamp with time zone") return SqlType{TypeId::timestamptz, m1};
    if (n == "interval") return SqlType{TypeId::interval, m1};
    if (n.starts_with("interval ")) {   // its fields (Q-R35)
        if (auto r = iv_range_named(n.substr(9))) return SqlType{TypeId::interval, iv_mod(*r, m1)};
    }
    if (n == "bytea") return SqlType{TypeId::bytea};
    if (n == "oid") return SqlType{TypeId::oid};
    if (n == "xid") return SqlType{TypeId::xid};   // PB5
    if (n == "name") return SqlType{TypeId::name};
    if (n == "int2vector") return SqlType::vector_of(TypeId::int2);   // docs/sql-pg-dump-design.md
    if (n == "oidvector") return SqlType::vector_of(TypeId::oid);
    if (n == "record") return SqlType{TypeId::record};
    if (n == "regclass") return SqlType{TypeId::regclass};
    if (n == "regproc") return SqlType{TypeId::regproc};
    if (n == "regtype") return SqlType{TypeId::regtype};
    if (n == "regnamespace") return SqlType{TypeId::regnamespace};
    if (n == "regprocedure") return SqlType{TypeId::regprocedure};
    if (n == "regconfig") return SqlType{TypeId::regconfig};
    if (n == "regdictionary") return SqlType{TypeId::regdictionary};
    if (n == "json") return SqlType{TypeId::json};
    if (n == "jsonb") return SqlType{TypeId::jsonb};
    if (n == "jsonpath") return SqlType{TypeId::jsonpath};
    if (n == "uuid") return SqlType{TypeId::uuid};
    if (n == "tsvector") return SqlType{TypeId::tsvector};
    if (n == "tsquery") return SqlType{TypeId::tsquery};
    if (n == "aclitem") return SqlType{TypeId::aclitem};
    if (n == "\"char\"") return SqlType{TypeId::char_};
    // PB3: bit without a length bit(1) (as char's); bit varying of any.
    if (n == "bit") return SqlType{TypeId::bit, m1 < 0 ? 1 : m1};
    if (n == "varbit" || n == "bit varying") return SqlType{TypeId::varbit, m1};
    if (auto r = builtin_range_named(n)) return *r;   // G14
    // PostgreSQL's names of array types: _int4, int4[] (the binder's [] too).
    if (n.size() > 2 && n.ends_with("[]")) {
        auto e = type_of_name(std::string_view(n).substr(0, n.size() - 2), m1, m2);
        if (e && e->id != TypeId::array && e->id != TypeId::record) return SqlType::array_of(*e);
        return std::nullopt;
    }
    if (n.size() > 1 && n[0] == '_') {
        auto e = type_of_name(std::string_view(n).substr(1), m1, m2);
        if (e && e->id != TypeId::array && e->id != TypeId::record) return SqlType::array_of(*e);
        return std::nullopt;
    }
    if (n == "varchar" || n == "character varying") return SqlType{TypeId::varchar, m1};
    if (n == "char" || n == "character") return SqlType{TypeId::bpchar, m1 < 0 ? 1 : m1};
    // A bare bpchar is of no length (Q-R13: char(1), 'hello'::bpchar was h).
    if (n == "bpchar") return SqlType{TypeId::bpchar, m1};
    return std::nullopt;
}

namespace {

int rank(TypeId t) noexcept
{
    switch (t) {
        case TypeId::int2: return 1;
        case TypeId::int4: return 2;
        case TypeId::int8: return 3;
        case TypeId::numeric: return 4;
        case TypeId::float4: return 5;
        case TypeId::float8: return 6;
        default: return 0;
    }
}

}

std::optional<SqlType> common_type(SqlType a, SqlType b)
{
    if (a.id == TypeId::unknown && b.id == TypeId::unknown) return SqlType{TypeId::text};
    // G14: a range or multirange type meets itself and an unknown literal only.
    const auto ranged = [](SqlType t) {
        const TypeId x = t.id == TypeId::array ? t.elem : t.id;
        return x == TypeId::range || x == TypeId::multirange;
    };
    if (ranged(a) || ranged(b)) {
        if (a.id == TypeId::unknown) return b;
        if (b.id == TypeId::unknown) return a;
        if (a == b) return a;
        return std::nullopt;
    }
    if (a.id == TypeId::array || b.id == TypeId::array) {
        // Arrays meet when their elements do; an unknown literal takes the
        // array's type.
        if (a.id == TypeId::unknown) return SqlType::array_of(SqlType{b.elem});
        if (b.id == TypeId::unknown) return SqlType::array_of(SqlType{a.elem});
        if (a.id != b.id) return std::nullopt;
        if (a.elem == TypeId::unknown) return SqlType::array_of(SqlType{b.elem == TypeId::unknown ? TypeId::text : b.elem});
        if (b.elem == TypeId::unknown) return SqlType::array_of(SqlType{a.elem});
        auto e = common_type(SqlType{a.elem}, SqlType{b.elem});
        if (!e) return std::nullopt;
        return SqlType::array_of(*e);
    }
    if (a.id == TypeId::unknown) return SqlType{b.id};
    if (b.id == TypeId::unknown) return SqlType{a.id};
    // A reg type meets an oid or another reg type as an oid, an integer as int8.
    if ((is_reg(a.id) || a.id == TypeId::oid) && (is_reg(b.id) || b.id == TypeId::oid)) return SqlType{TypeId::oid};
    if ((is_reg(a.id) && is_integer(b.id)) || (is_reg(b.id) && is_integer(a.id))) return SqlType{TypeId::int8};
    if ((a.id == TypeId::oid && is_integer(b.id)) || (b.id == TypeId::oid && is_integer(a.id))) {
        return SqlType{TypeId::int8};   // as PostgreSQL's oid = int: both int8
    }
    if (a.id == b.id) return SqlType{a.id};
    if (is_bitstring(a.id) && is_bitstring(b.id)) return SqlType{TypeId::varbit};   // PB3: category V, varbit preferred
    if (is_numeric_category(a.id) && is_numeric_category(b.id)) {
        return SqlType{rank(a.id) >= rank(b.id) ? a.id : b.id};
    }
    if (is_string(a.id) && is_string(b.id)) {
        return SqlType{TypeId::text};
    }
    // G9: "char" meets a string as text (its implicit cast).
    if ((a.id == TypeId::char_ && is_string(b.id)) || (b.id == TypeId::char_ && is_string(a.id))) return SqlType{TypeId::text};
    if (auto t = datetime_common(a.id, b.id)) return SqlType{*t};
    return std::nullopt;
}

std::optional<SqlType> result_common_type(SqlType a, SqlType b)
{
    // G3a: an enum with its own type's values only (one type: one OID).
    if (a.id == TypeId::enum_ || b.id == TypeId::enum_) {
        if (a.id == b.id && enum_desc(a.mod).oid == enum_desc(b.mod).oid) return a;
        return std::nullopt;
    }
    const auto oidlike = [](TypeId t) { return t == TypeId::oid || is_reg(t); };
    // pg_cast: int2, int4 and int8 to oid and the reg types implicitly; oid
    // and the reg types to int8 implicitly, to int4 by assignment only; oid
    // and a reg type each to the other implicitly.
    if (oidlike(a.id) && (oidlike(b.id) || is_integer(b.id))) {
        if (oidlike(b.id) && a.id != b.id && a.id != TypeId::oid && b.id != TypeId::oid) return SqlType{TypeId::oid};
        return SqlType{a.id};
    }
    if (is_integer(a.id) && oidlike(b.id)) return SqlType{a.id == TypeId::int8 ? TypeId::int8 : b.id};
    return common_type(a, b);
}

std::optional<TypeId> datetime_common(TypeId a, TypeId b)
{
    // date < timestamp < timestamptz, as PostgreSQL's implicit casts.
    auto rank = [](TypeId t) {
        return t == TypeId::date ? 1 : t == TypeId::timestamp ? 2 : t == TypeId::timestamptz ? 3 : 0;
    };
    if (rank(a) && rank(b)) return rank(a) >= rank(b) ? a : b;
    return std::nullopt;
}

uint32_t pg_type_oid(TypeId t) noexcept
{
    switch (t) {
        case TypeId::boolean: return 16;
        case TypeId::int2: return 21;
        case TypeId::int4: return 23;
        case TypeId::int8: return 20;
        case TypeId::float4: return 700;
        case TypeId::float8: return 701;
        case TypeId::numeric: return 1700;
        case TypeId::text: return 25;
        case TypeId::varchar: return 1043;
        case TypeId::bpchar: return 1042;
        case TypeId::ubigint: return 1700;   // as numeric: PostgreSQL has no unsigned type
        case TypeId::date: return 1082;
        case TypeId::time: return 1083;
        case TypeId::timestamp: return 1114;
        case TypeId::timestamptz: return 1184;
        case TypeId::interval: return 1186;
        case TypeId::bytea: return 17;
        case TypeId::unknown: return 705;
        case TypeId::array: return 2277;   // anyarray: pg_type_oid(SqlType) has the element
        case TypeId::record: return 2249;
        case TypeId::oid: return 26;
        case TypeId::xid: return 28;
        case TypeId::name: return 19;
        case TypeId::regclass: return 2205;
        case TypeId::regproc: return 24;
        case TypeId::regtype: return 2206;
        case TypeId::regnamespace: return 4089;
        case TypeId::regprocedure: return 2202;
        case TypeId::regconfig: return 3734;
        case TypeId::regdictionary: return 3769;
        case TypeId::json: return 114;
        case TypeId::jsonb: return 3802;
        case TypeId::jsonpath: return 4072;
        case TypeId::enum_: return 3500;   // anyenum: pg_type_oid(SqlType) has the type's
        case TypeId::uuid: return 2950;
        case TypeId::tsvector: return 3614;
        case TypeId::tsquery: return 3615;
        case TypeId::aclitem: return 1033;
        case TypeId::char_: return 18;
        case TypeId::range: return 3831;        // anyrange: pg_type_oid(SqlType) has the type's
        case TypeId::multirange: return 4537;   // anymultirange
        case TypeId::bit: return 1560;
        case TypeId::varbit: return 1562;
    }
    return 705;
}

uint32_t pg_type_oid(SqlType t) noexcept
{
    if (t.id == TypeId::array) {
        if (t.is_vector()) return t.elem == TypeId::int2 ? 22 : 30;
        if (t.elem == TypeId::enum_ && t.mod >= 0) return enum_desc(t.mod).array_oid;
        if (t.elem == TypeId::range && t.mod >= 0) return range_desc(t.mod).array_oid;
        if (t.elem == TypeId::multirange && t.mod >= 0) return range_desc(t.mod).mr_array_oid;
        if (t.elem == TypeId::record) {
            if (const auto* n = record_shape_name(t.mod)) return n->array_oid;
        }
        const uint32_t a = pg_array_oid(t.elem);
        return a ? a : 2277;
    }
    if (t.id == TypeId::enum_ && t.mod >= 0) return enum_desc(t.mod).oid;
    if (t.id == TypeId::range && t.mod >= 0) return range_desc(t.mod).oid;
    if (t.id == TypeId::multirange && t.mod >= 0) return range_desc(t.mod).mr_oid;
    if (t.id == TypeId::record) {
        if (const auto* n = record_shape_name(t.mod)) return n->oid;
    }
    return pg_type_oid(t.id);
}

int16_t pg_type_len(TypeId t) noexcept
{
    switch (t) {
        case TypeId::boolean: return 1;
        case TypeId::int2: return 2;
        case TypeId::int4: case TypeId::float4: case TypeId::date: case TypeId::oid: case TypeId::xid:
        case TypeId::regclass: case TypeId::regproc: case TypeId::regtype: case TypeId::regnamespace:
        case TypeId::regprocedure: case TypeId::regconfig: case TypeId::regdictionary: return 4;
        case TypeId::char_: return 1;
        case TypeId::name: return 64;
        case TypeId::int8: case TypeId::float8: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: return 8;
        case TypeId::interval: case TypeId::uuid: case TypeId::aclitem: return 16;
        default: return -1;
    }
}

uint32_t reg_oid(std::string_view bytes) noexcept
{
    uint32_t o = 0;
    if (bytes.size() >= 4) std::memcpy(&o, bytes.data(), 4);
    return o;
}

std::string_view reg_name(std::string_view bytes) noexcept
{
    return bytes.size() >= 4 ? bytes.substr(4) : std::string_view{};
}

std::string make_reg(uint32_t oid, std::string_view name)
{
    std::string r(4, '\0');
    std::memcpy(r.data(), &oid, 4);
    r.append(name);
    return r;
}

namespace {

struct TypeInput {
    TypeId t;
    PgProc proc;
};

// PostgreSQL's OIDs of its input functions (pg_proc).
constexpr TypeInput Inputs[] = {
    {TypeId::boolean, {1242, "boolin"}},    {TypeId::bytea, {1244, "byteain"}},
    {TypeId::name, {34, "namein"}},         {TypeId::int8, {460, "int8in"}},
    {TypeId::int2, {38, "int2in"}},         {TypeId::int4, {42, "int4in"}},
    {TypeId::regproc, {44, "regprocin"}},   {TypeId::text, {46, "textin"}},
    {TypeId::oid, {1798, "oidin"}},         {TypeId::xid, {50, "xidin"}},         {TypeId::float4, {200, "float4in"}},
    {TypeId::float8, {214, "float8in"}},    {TypeId::unknown, {109, "unknownin"}},
    {TypeId::bpchar, {1044, "bpcharin"}},   {TypeId::varchar, {1046, "varcharin"}},
    {TypeId::date, {1084, "date_in"}},      {TypeId::time, {1143, "time_in"}},
    {TypeId::timestamp, {1312, "timestamp_in"}}, {TypeId::timestamptz, {1150, "timestamptz_in"}},
    {TypeId::interval, {1160, "interval_in"}}, {TypeId::numeric, {1701, "numeric_in"}},
    {TypeId::record, {2290, "record_in"}},  {TypeId::regclass, {2218, "regclassin"}},
    {TypeId::regtype, {2220, "regtypein"}}, {TypeId::regnamespace, {4084, "regnamespacein"}},
    {TypeId::regprocedure, {2212, "regprocedurein"}},
    {TypeId::regconfig, {3736, "regconfigin"}}, {TypeId::regdictionary, {3771, "regdictionaryin"}},
    {TypeId::array, {750, "array_in"}},     {TypeId::json, {321, "json_in"}},
    {TypeId::jsonb, {3806, "jsonb_in"}},     {TypeId::jsonpath, {4001, "jsonpath_in"}},
    {TypeId::enum_, {3504, "enum_in"}},      {TypeId::uuid, {2952, "uuid_in"}},
    {TypeId::tsvector, {3610, "tsvectorin"}}, {TypeId::tsquery, {3612, "tsqueryin"}},
    {TypeId::aclitem, {1031, "aclitemin"}},  {TypeId::char_, {1245, "charin"}},
    {TypeId::range, {3834, "range_in"}},     {TypeId::multirange, {4231, "multirange_in"}},
    {TypeId::bit, {1564, "bit_in"}},          {TypeId::varbit, {1579, "varbit_in"}},
};

constexpr auto procs_of_inputs()
{
    std::array<PgProc, std::size(Inputs)> r{};
    for (size_t i = 0; i < std::size(Inputs); i++) r[i] = Inputs[i].proc;
    return r;
}
constexpr auto Procs = procs_of_inputs();

}

std::span<const PgProc> pg_procs() noexcept
{
    return Procs;
}

PgProc pg_type_input(SqlType t) noexcept
{
    for (const auto& i: Inputs) {
        if (i.t == t.id) return i.proc;
    }
    return PgProc{0, ""};
}

std::span<const PseudoType> pseudo_types() noexcept
{
    static constexpr PseudoType ps[] = {
        {2276, "any", "\"any\""}, {2277, "anyarray", "anyarray"}, {2278, "void", "void"}, {2279, "trigger", "trigger"},
        {2283, "anyelement", "anyelement"}, {2776, "anynonarray", "anynonarray"}, {5077, "anycompatible", "anycompatible"},
        {5078, "anycompatiblearray", "anycompatiblearray"}, {5079, "anycompatiblenonarray", "anycompatiblenonarray"},
        {2275, "cstring", "cstring"}, {2281, "internal", "internal"},
        {3831, "anyrange", "anyrange"}, {4537, "anymultirange", "anymultirange"},   // G14
        {5080, "anycompatiblerange", "anycompatiblerange"}, {4538, "anycompatiblemultirange", "anycompatiblemultirange"},
    };
    return ps;
}

std::string_view pseudo_type_name(uint32_t oid) noexcept
{
    for (const auto& p: pseudo_types()) {
        if (p.oid == oid) return p.shown;
    }
    return {};
}

uint32_t pseudo_type_oid(std::string_view name) noexcept
{
    for (const auto& p: pseudo_types()) {
        if (p.name == name || p.shown == name) return p.oid;
    }
    return 0;
}

std::optional<SqlType> type_of_oid(uint32_t oid) noexcept
{
    for (const auto& i: Inputs) {
        if (i.t != TypeId::array && i.t != TypeId::unknown && pg_type_oid(i.t) == oid) return SqlType{i.t};
    }
    if (oid == 705) return SqlType{TypeId::unknown};
    if (oid == 22) return SqlType::vector_of(TypeId::int2);
    if (oid == 30) return SqlType::vector_of(TypeId::oid);
    if (auto e = elem_of_array_oid(oid)) return SqlType::array_of(SqlType{*e});
    // G14: the built-in ranges, multiranges and their arrays.
    for (int32_t r = 0; r < BuiltinRanges; r++) {
        const auto& d = range_desc(r);
        if (d.oid == oid) return SqlType{TypeId::range, r};
        if (d.mr_oid == oid) return SqlType{TypeId::multirange, r};
        if (d.array_oid == oid) return SqlType{TypeId::array, r, TypeId::range};
        if (d.mr_array_oid == oid) return SqlType{TypeId::array, r, TypeId::multirange};
    }
    return std::nullopt;
}

}
