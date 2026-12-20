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

// SQL's types of stage Q3 (docs/sql-engine-design.md, 6.1), PostgreSQL's.

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace memoria::sql {

enum class TypeId: uint8_t {
    unknown,   // an untyped literal ('...' or NULL) the binder has not resolved
    boolean,
    int2,
    int4,
    int8,
    float4,
    float8,
    numeric,
    text,
    varchar,
    bpchar,
    ubigint,   // an unsigned 64-bit integer: Datalog's `unsigned` (5.5), not SQL's
    // R5 (6.5): memoria/sql/datetime.hpp
    date,          // i: days from 2000-01-01
    time,          // i: microseconds from midnight
    timestamp,     // i: microseconds from 2000-01-01 00:00:00
    timestamptz,   // i: as timestamp, in UTC
    interval,      // iv: months, days, microseconds
    bytea,         // s: the bytes
    // docs/sql-pg-compat-design.md
    array,         // s: memoria/sql/array.hpp's bytes; SqlType::elem the element's type
    record,        // s: a record's fields (P2)
    oid,           // i: an unsigned 32-bit object identifier (P4)
    name,          // s: an identifier, at most 63 bytes (P4)
    // P4: an oid shown as the object's name. s: the OID's 4 bytes
    // (little-endian), then the name (empty: unknown, shown as the number);
    // made where a statement runs (the catalog's lookup), compared as the OID.
    regclass,
    regproc,
    regtype,
    regnamespace,
    // docs/sql-json-design.md
    json,          // s: the text as given (R1)
    jsonb,         // s: a Writ document's image (R2)
    jsonpath,      // s: a Writ document's image (J3.1, lib/jsonpath.hpp)
    // docs/sql-pg-gaps-design.md, G3a: s: the label's order key and the label
    // (memoria/sql/enum.hpp); SqlType::mod the type's description.
    enum_,
    uuid,          // s: the 16 bytes (G5)
    aclitem,       // s: its text, grantee=privileges/grantor (G7b; made where a statement runs)
    char_,         // s: "char", PostgreSQL's one byte (G9): empty for \0, else the byte
    // G14: s: memoria/sql/range.hpp's bytes; SqlType::mod the range type's description.
    range,
    multirange,
    // G17: as regproc, shown as the function's name and argument types. Last:
    // an array's, a record's and a range's bytes keep TypeId's numbers.
    regprocedure,
    // docs/sql-fts-extensions-design.md, FTS1: s: PostgreSQL's image without
    // its varlena header (lib/pg_tsearch.hpp).
    tsvector,
    tsquery,
    // FTS2: reg types (as regclass) of a text search configuration and a
    // dictionary (lib/ts_objects.hpp).
    regconfig,
    regdictionary,
    // docs/sql-pgboss-design.md, PB3: s: PostgreSQL's VarBit without its
    // varlena header (lib/pg_varbit.hpp); SqlType::mod the length (-1 none).
    bit,
    varbit,
    // PB5 (docs/sql-pgboss-design.md): i: a transaction number, unsigned 32 bits
    // (msqld numbers no transactions: the catalog's are NULL).
    xid,
    // A new one last: array.cpp's valid_array checks an element's TypeId by xid.
};

// The reg types (P4, G17): one bit of a mask (compare's and hash's default
// branch), as cheap as the range check of the first four it was.
inline constexpr uint64_t RegTypes = (uint64_t(1) << uint8_t(TypeId::regclass)) | (uint64_t(1) << uint8_t(TypeId::regproc))
                                   | (uint64_t(1) << uint8_t(TypeId::regtype)) | (uint64_t(1) << uint8_t(TypeId::regnamespace))
                                   | (uint64_t(1) << uint8_t(TypeId::regprocedure)) | (uint64_t(1) << uint8_t(TypeId::regconfig))
                                   | (uint64_t(1) << uint8_t(TypeId::regdictionary));
static_assert(uint8_t(TypeId::regdictionary) < 64, "is_reg's mask holds every TypeId");
constexpr bool is_reg(TypeId t) noexcept
{
    return (RegTypes >> (uint8_t(t) & 63)) & 1;
}

// An array's mod naming PostgreSQL's int2vector or oidvector (docs/sql-pg-dump-design.md, 2):
// an int2[] or oid[] of lower bound 0, its text the elements apart by spaces.
inline constexpr int32_t VectorMod = -2;

struct SqlType {
    TypeId id{TypeId::unknown};
    // An array's element type (unknown otherwise). Before `mod`: the type
    // stays 8 bytes, a register (sql_bench's scans and groups pay for 12).
    TypeId elem{TypeId::unknown};
    // G15: a collatable value's collation (memoria/sql/collation.hpp's id; 0 the
    // default's), in the two bytes of padding. Not the type's identity: `==`
    // does not compare it (PostgreSQL's exprType and exprCollation are apart).
    uint16_t coll{};
    // varchar(n), char(n): n; numeric(p, s): p << 16 | s; -1 none. An
    // array's: its elements'.
    int32_t mod{-1};

    constexpr SqlType() noexcept = default;
    constexpr SqlType(TypeId t, int32_t m = -1, TypeId e = TypeId::unknown) noexcept: id(t), elem(e), mod(m) {}

    static constexpr SqlType array_of(SqlType e) noexcept
    {
        SqlType a{TypeId::array, e.mod, e.id};
        a.coll = e.coll;
        return a;
    }
    // int2vector (of int2), oidvector (of oid).
    static constexpr SqlType vector_of(TypeId e) noexcept { return SqlType{TypeId::array, VectorMod, e}; }
    constexpr bool is_vector() const noexcept { return id == TypeId::array && mod == VectorMod; }
    constexpr SqlType element() const noexcept
    {
        SqlType t{elem, mod == VectorMod ? -1 : mod};
        t.coll = coll;
        return t;
    }

    constexpr bool operator==(const SqlType& o) const noexcept { return id == o.id && elem == o.elem && mod == o.mod; }
};
static_assert(sizeof(SqlType) == 8);

// The type without its modifier (varchar(n)'s n, numeric(p, s)'s): a
// record's shape and an enum's description (G3a) are its identity, kept.
constexpr SqlType unmodified(SqlType t) noexcept
{
    const TypeId b = t.id == TypeId::array ? t.elem : t.id;
    if (b == TypeId::enum_ || b == TypeId::record || b == TypeId::range || b == TypeId::multirange || t.is_vector()) return t;
    SqlType r{t.id, -1, t.elem};
    r.coll = t.coll;
    return r;
}

// FTS1: tsvector or tsquery (one comparison: their ids are adjacent).
constexpr bool is_tsearch(TypeId t) noexcept { return uint8_t(uint8_t(t) - uint8_t(TypeId::tsvector)) <= 1; }
// PB3: bit or bit varying.
constexpr bool is_bitstring(TypeId t) noexcept { return uint8_t(uint8_t(t) - uint8_t(TypeId::bit)) <= 1; }
static_assert(uint8_t(TypeId::varbit) == uint8_t(TypeId::bit) + 1);
static_assert(uint8_t(TypeId::tsquery) == uint8_t(TypeId::tsvector) + 1);

constexpr bool is_integer(TypeId t) noexcept { return t == TypeId::int2 || t == TypeId::int4 || t == TypeId::int8; }
constexpr bool is_float(TypeId t) noexcept { return t == TypeId::float4 || t == TypeId::float8; }
constexpr bool is_numeric_category(TypeId t) noexcept { return is_integer(t) || is_float(t) || t == TypeId::numeric; }
constexpr bool is_string(TypeId t) noexcept
{
    return t == TypeId::text || t == TypeId::varchar || t == TypeId::bpchar || t == TypeId::name;
}
// G15: a type with a collation (a string's, an array of strings').
constexpr bool collatable(SqlType t) noexcept
{
    return is_string(t.id == TypeId::array ? t.elem : t.id);
}
// A value whose bytes are in Value::s (copied when a value is kept).
constexpr bool has_bytes(TypeId t) noexcept
{
    return is_string(t) || t == TypeId::bytea || t == TypeId::array || t == TypeId::record || t == TypeId::unknown || t == TypeId::json || t == TypeId::jsonb
        || t == TypeId::jsonpath || t == TypeId::tsvector || t == TypeId::tsquery || t == TypeId::enum_ || t == TypeId::uuid || t == TypeId::range || t == TypeId::multirange
        || is_reg(t) || is_bitstring(t);
}
// Dates, times and timestamps: an int64 in Value::i.
constexpr bool is_datetime(TypeId t) noexcept
{
    return t == TypeId::date || t == TypeId::time || t == TypeId::timestamp || t == TypeId::timestamptz;
}

// PostgreSQL's name of the type: "integer", "character varying(10)", ...
// A user type of public's is qualified while public is not on the running
// statement's search path (PostgreSQL's TypeIsVisible; pg_dump's search_path '').
std::string type_name(SqlType t);
// Whether public is on the running statement's search path (true outside one):
// the thread's, set by Storage at a statement's start and at SET search_path.
bool public_on_search_path() noexcept;
void set_public_on_search_path(bool on) noexcept;
// A user type's name as format_type shows it: `name` (qualified outside
// public), public's own qualified while public is not on the search path.
std::string visible_type_name(const std::string& name, bool in_public);
// PostgreSQL's OID of the type (pg_type; docs/msql-design.md M4): 705 (unknown)
// for a type PostgreSQL has not.
uint32_t pg_type_oid(TypeId t) noexcept;
// An array's too.
uint32_t pg_type_oid(SqlType t) noexcept;
// The type's typlen: its size in bytes, -1 variable.
int16_t pg_type_len(TypeId t) noexcept;
// PostgreSQL's typmod (atttypmod, RowDescription's, format_type's second
// argument): a length counts its 4-byte header, a time its precision, an
// array its element's; -1 none.
constexpr int32_t pg_typmod(SqlType t) noexcept
{
    const TypeId b = t.id == TypeId::array ? t.elem : t.id;
    if (t.mod < 0) return -1;
    if (b == TypeId::varchar || b == TypeId::bpchar || b == TypeId::numeric) return t.mod + 4;
    if (is_datetime(b) || b == TypeId::interval || b == TypeId::bit || b == TypeId::varbit) return t.mod;   // PB3: a bit string's its length
    return -1;
}
// A name as SQL text: quoted unless a plain lower-case identifier.
std::string sql_ident(std::string_view name);

// A type named in SQL ("int", "INTEGER", "varchar", "double precision", ...),
// its modifiers given apart (m1 -1, m2 INT32_MIN: none); nullopt when unknown.
// The modifiers' ranges are the binder's (type_named).
std::optional<SqlType> type_of_name(std::string_view name, int32_t m1 = -1, int32_t m2 = INT32_MIN);

// numeric(p, s)'s modifier, as PostgreSQL's typmod without its header: the
// precision above 16 bits, the scale (-1000..1000) in the low 11, signed.
constexpr int32_t numeric_mod(int32_t precision, int32_t scale) noexcept
{
    return (precision << 16) | (scale & 0x7ff);
}
constexpr int32_t numeric_mod_precision(int32_t mod) noexcept { return mod >> 16; }
constexpr int32_t numeric_mod_scale(int32_t mod) noexcept { return ((mod & 0x7ff) ^ 1024) - 1024; }

// A reg type's value: the OID and the name.
uint32_t reg_oid(std::string_view bytes) noexcept;
std::string_view reg_name(std::string_view bytes) noexcept;
std::string make_reg(uint32_t oid, std::string_view name);

// PostgreSQL's functions the catalog names (pg_type.typinput, regproc): the
// types' input functions, PostgreSQL's OIDs and names.
struct PgProc {
    uint32_t oid;
    std::string_view name;
};
std::span<const PgProc> pg_procs() noexcept;
// The type's input function (array_in for an array).
PgProc pg_type_input(SqlType t) noexcept;
// A type of the engine by PostgreSQL's OID (an array's too).
std::optional<SqlType> type_of_oid(uint32_t oid) noexcept;
// PostgreSQL's pseudo-types that are not values here (void, trigger, the
// polymorphic ones, F7): their pg_type rows, names by OID and OIDs by name
// (0 / empty: not one of them).
struct PseudoType {
    uint32_t oid;
    std::string_view name;      // pg_type's typname
    std::string_view shown;     // format_type's
};
std::span<const PseudoType> pseudo_types() noexcept;
std::string_view pseudo_type_name(uint32_t oid) noexcept;
uint32_t pseudo_type_oid(std::string_view name) noexcept;

// The type both sides of an arithmetic or a comparison take (PostgreSQL's
// numeric promotion: int2 < int4 < int8 < numeric < float4 < float8; an
// unknown literal takes the other side's type; strings to text); nullopt when
// the two do not meet.
std::optional<SqlType> common_type(SqlType a, SqlType b);
// The type of a list's values (UNION, VALUES, CASE, COALESCE, IN, ARRAY), `a`
// the earlier: PostgreSQL's select_common_type, the first type kept unless it
// casts implicitly to the next and not back. Differs from common_type (the
// operators') for oid and the reg types: oid with int4 is oid, not int8.
std::optional<SqlType> result_common_type(SqlType a, SqlType b);

// Dates and timestamps meet in the wider: date < timestamp < timestamptz.
std::optional<TypeId> datetime_common(TypeId a, TypeId b);

}
