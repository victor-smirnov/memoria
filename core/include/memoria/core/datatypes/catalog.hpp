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

// The datatype catalog: one descriptor for each Memoria datatype, saying what
// it is in Writ terms. Writ semantics are canonical (equality, order, hash):
// a datatype's values are Writ values of one form, and they compare as Writ
// compares them. Memoria-only types (UUID, the temporal types, UID256, UID64)
// are Writ user datatypes, registered at core init (register_writ_datatypes).
//
// A container declares its key or value datatype; values of other types are
// refused or converted on entry (dt_convert), and values compare only within
// the declared type (dt_compare): no order across Writ classes.

#include <memoria/core/error.hpp>
#include <memoria/core/datatypes/core.hpp>
#include <memoria/core/datatypes/traits.hpp>
#include <memoria/core/tools/uuid.hpp>
#include <memoria/core/tools/uid_256.hpp>
#include <memoria/core/tools/uid_64.hpp>

#include <logos/writ/any_val.hpp>
#include <logos/writ/arena.hpp>
#include <logos/writ/user_datatype.hpp>
#include <logos/writ/view.hpp>

#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace memoria {

// What a datatype's values can do.
enum class DTCap: uint32_t {
    EQUALITY = 1,
    HASHABLE = 2,
    // A total order: the type can key a container.
    ORDERED  = 4,
};

constexpr uint32_t operator|(DTCap a, DTCap b) noexcept { return uint32_t(a) | uint32_t(b); }
constexpr uint32_t operator|(uint32_t a, DTCap b) noexcept { return a | uint32_t(b); }

// The Writ form of a datatype's values.
enum class WritForm: uint8_t {
    BOOL,
    // An integer in [int_min, int_max] (signed) or [0, uint_max] (unsigned).
    INT,
    // A float of `size` bytes (4 or 8).
    FLOAT,
    STRING,
    DECIMAL,
    // A Writ user datatype of code `writ_code`, `size` bytes.
    USER,
    // A Writ document: any Writ value.
    DOCUMENT,
    // A Writ array of ordered values (WritTuple): a composite key.
    TUPLE,
    // Bytes: a Writ ArrayU8, ordered bytewise, then by length (Writ does not
    // order typed arrays: dt_compare does).
    BYTES,
};

struct DatatypeDescr {
    // TypeHash<DT>::Value.
    uint64_t type_hash;
    const char* name;
    WritForm form;
    // The Writ code of a value made of this type: an integer's or a float's
    // boxed code (I64, U64, F32, F64), STRING, DECIMAL, a user datatype's code;
    // 0 for none.
    uint64_t writ_code;
    // A fixed size in bytes; 0 for variable.
    uint32_t size;
    uint32_t caps;
    // INT: the range.
    bool is_signed{};
    int64_t int_min{};
    uint64_t int_max{};

    bool has(DTCap cap) const noexcept { return caps & uint32_t(cap); }
};

// The catalog, ordered by type hash.
std::span<const DatatypeDescr> datatypes() noexcept;

// The descriptor of a type hash or a name, or nullptr. An alias (UID256 for
// Uid256, UID64 for Uid64) finds the type it is an alias of.
const DatatypeDescr* find_datatype(uint64_t type_hash) noexcept;
const DatatypeDescr* find_datatype(std::string_view name) noexcept;

template <typename DT>
const DatatypeDescr& datatype_of()
{
    const DatatypeDescr* dt = find_datatype(TypeHash<DT>::Value);
    if (MMA_UNLIKELY(!dt)) {
        panic("datatype {} is not in the catalog", TypeHash<DT>::Value);
    }
    return *dt;
}

// Whether `v` is a value of `dt` as it is: of its Writ form and, for an
// integer, in its range.
bool dt_holds(const DatatypeDescr& dt, logos::writ::AnyVal v) noexcept;

// `v` as a value of `dt`, made in `arena` when it is not one already. Strict:
// integers in range convert between widths; an integer converts to a float
// only when the float holds it exactly, and a double to a float likewise; a
// float never converts to an integer; a bool only from a bool, a string only
// from a string, a user datatype only from itself. Errors are
// ErrorCode::INVALID_ARGUMENT.
Expected<logos::writ::AnyVal> dt_convert(const DatatypeDescr& dt, logos::writ::Arena& arena, logos::writ::AnyVal v);

// The Writ order of two values of an ORDERED `dt`: -1, 0 or 1; nullopt when
// either is not a value of `dt` (dt_holds) or `dt` is not ORDERED.
std::optional<int> dt_compare(const DatatypeDescr& dt, logos::writ::AnyVal a, logos::writ::AnyVal b) noexcept;

// ── Dense forms: a type's values as 64-bit words (docs/sql-tables-design.md, T4) ──
//
// A value of a type with a dense form is a run of 64-bit words, 8-aligned, with
// no tag: the type is known from where the words are (a container's metadata, a
// row's header). Dense forms by the type's Writ form:
//
//   BOOL               one word, 0 or 1
//   INT                one word: the value as int64 (signed types) or uint64
//   FLOAT              one word: a Real's float bits in the low half, a Double's bits
//   USER               the user datatype's bytes (sizes of whole words: 8, 16, 32)
//   STRING, BYTES      the body of a Writ string (ArenaString): the varint of the
//                      length, then the bytes; zero bytes to the word's end
//
// DECIMAL (until Writ's decimal is 128 bits, C11), DOCUMENT and TUPLE have none.
//
// The laws (datatype_ops_test): from_writ then to_writ gives the value back;
// compare is dt_compare of the Writ values; equal is compare == 0; equal values
// hash equal; words is what from_writ wrote; a form's pad bytes are zero.
struct DatatypeOps {
    // The words of the value at `p`.
    size_t   (*words)(const uint64_t* p) noexcept;
    // -1, 0 or 1: the type's order (dt_compare's).
    int      (*compare)(const uint64_t* a, const uint64_t* b) noexcept;
    bool     (*equal)(const uint64_t* a, const uint64_t* b) noexcept;
    uint64_t (*hash)(const uint64_t* p) noexcept;
    // The value as a Writ value made in `arena` (a copy; docs/sql-tables-design.md L2).
    Expected<logos::writ::AnyVal> (*to_writ)(logos::writ::Arena& arena, const uint64_t* p);
    // A Writ value of the type (dt_holds; dt_convert first for others): its dense
    // form appended to `out`. INVALID_ARGUMENT for a value not of the type.
    Expected<void> (*from_writ)(logos::writ::AnyVal v, std::vector<uint64_t>& out);
};

// The dense form's operations of a type, or nullptr for a type without one.
const DatatypeOps* datatype_ops(uint64_t type_hash) noexcept;

inline const DatatypeOps* datatype_ops(const DatatypeDescr& dt) noexcept {
    return datatype_ops(dt.type_hash);
}

// The Writ user datatype codes of Memoria types: USER_DATATYPE_CODE_BASE + the
// type hash.
template <typename DT>
inline constexpr uint64_t WritUserCode = logos::writ::USER_DATATYPE_CODE_BASE + TypeHash<DT>::Value;


// ── Static bridges: a container datatype's view to and from Writ ────────────

namespace detail {

Expected<logos::writ::AnyVal> dt_user_value(logos::writ::Arena& arena, uint64_t code, const void* bytes);
const uint8_t* dt_user_bytes(logos::writ::AnyVal v, uint64_t code) noexcept;
Expected<logos::writ::AnyVal> dt_make_int(logos::writ::Arena& arena, int64_t v);
Expected<logos::writ::AnyVal> dt_make_uint(logos::writ::Arena& arena, uint64_t v);
Expected<logos::writ::AnyVal> dt_make_f32(logos::writ::Arena& arena, float v);
Expected<logos::writ::AnyVal> dt_make_f64(logos::writ::Arena& arena, double v);
Expected<logos::writ::AnyVal> dt_make_str(logos::writ::Arena& arena, std::string_view v);

// An Interval's span in microseconds, a month as 30 days (PostgreSQL's
// interval_cmp_value): Interval values order and are equal by it. `bytes`:
// {int64 us; int32 days; int32 months}.
inline __int128 dt_interval_span(const uint8_t* bytes) noexcept
{
    int64_t us;
    int32_t days, months;
    std::memcpy(&us, bytes, 8);
    std::memcpy(&days, bytes + 8, 4);
    std::memcpy(&months, bytes + 12, 4);
    return (__int128(months) * 30 + days) * __int128(86'400'000'000) + us;
}

// The user datatype bytes of a Memoria type: temporal types as int64, in
// Arrow's and Parquet's units (date32, time64[us], timestamp[us]): a Date is
// days from 1970-01-01, a Time (TimeWithTZ) microseconds from midnight, a
// Timestamp microseconds from 1970-01-01 00:00:00 (TimestampWithTZ: of UTC).
// Dates before 1970 are negative.
template <typename DT> struct DTUserRepr;
template <> struct DTUserRepr<Timestamp>       { using Type = int64_t; };
template <> struct DTUserRepr<TimestampWithTZ> { using Type = int64_t; };
template <> struct DTUserRepr<Date>            { using Type = int64_t; };
template <> struct DTUserRepr<Time>            { using Type = int64_t; };
template <> struct DTUserRepr<TimeWithTZ>      { using Type = int64_t; };
template <> struct DTUserRepr<UUID>            { using Type = UUID; };
template <> struct DTUserRepr<Uid256>          { using Type = UID256; };
template <> struct DTUserRepr<UID256>          { using Type = UID256; };
template <> struct DTUserRepr<Uid64>           { using Type = UID64; };
template <> struct DTUserRepr<UID64>           { using Type = UID64; };

template <typename DT>
concept UserReprDT = requires { typename DTUserRepr<DT>::Type; };

// The type whose user datatype code an alias uses.
template <typename DT> struct DTCanonical: std::type_identity<DT> {};
template <> struct DTCanonical<UID256>: std::type_identity<Uid256> {};
template <> struct DTCanonical<UID64>: std::type_identity<Uid64> {};

}

// A view of `DT` as a Writ value made in `arena`.
template <typename DT>
Expected<logos::writ::AnyVal> to_writ(logos::writ::Arena& arena, const DTTViewType<DT>& view)
{
    using V = DTTViewType<DT>;
    if constexpr (std::is_same_v<DT, Boolean>) {
        return logos::writ::AnyVal::pod_bool(view, uint8_t(logos::writ::tc::WA_BOOL));
    }
    else if constexpr (std::is_same_v<DT, Real>) {
        return detail::dt_make_f32(arena, view);
    }
    else if constexpr (std::is_same_v<DT, Double>) {
        return detail::dt_make_f64(arena, view);
    }
    else if constexpr (std::is_same_v<DT, Varchar>) {
        return detail::dt_make_str(arena, std::string_view(view.data(), view.size()));
    }
    else if constexpr (detail::UserReprDT<DT>) {
        typename detail::DTUserRepr<DT>::Type repr = view;
        return detail::dt_user_value(arena, WritUserCode<typename detail::DTCanonical<DT>::type>, &repr);
    }
    else if constexpr (std::is_integral_v<V> && std::is_signed_v<V>) {
        return detail::dt_make_int(arena, view);
    }
    else if constexpr (std::is_integral_v<V>) {
        return detail::dt_make_uint(arena, view);
    }
    else {
        static_assert(sizeof(DT) == 0, "the datatype has no Writ form");
    }
}

// The view of `DT` that a Writ value of `DT` holds, or nullopt when `v` is
// not one (dt_holds). Varchar's view points into `v`'s document.
template <typename DT>
std::optional<DTTViewType<DT>> from_writ(logos::writ::AnyVal v)
{
    using V = DTTViewType<DT>;
    if constexpr (detail::UserReprDT<DT>) {
        const uint8_t* bytes = detail::dt_user_bytes(v, WritUserCode<typename detail::DTCanonical<DT>::type>);
        if (!bytes) {
            return std::nullopt;
        }
        typename detail::DTUserRepr<DT>::Type repr;
        std::memcpy(&repr, bytes, sizeof(repr));
        return static_cast<V>(repr);
    }
    else {
        const DatatypeDescr& dt = datatype_of<DT>();
        if (!dt_holds(dt, v)) {
            return std::nullopt;
        }

        logos::writ::Object obj(v, nullptr);
        if constexpr (std::is_same_v<DT, Boolean>) {
            return *obj.as_bool();
        }
        else if constexpr (std::is_floating_point_v<V>) {
            return static_cast<V>(*obj.as_f64());
        }
        else if constexpr (std::is_same_v<DT, Varchar>) {
            auto s = *obj.as_str();
            return V(s.data(), s.size());
        }
        else if constexpr (std::is_integral_v<V> && std::is_signed_v<V>) {
            return static_cast<V>(*obj.as_i64());
        }
        else if constexpr (std::is_integral_v<V>) {
            return static_cast<V>(*obj.as_u64());
        }
        else {
            static_assert(sizeof(DT) == 0, "the datatype has no Writ form");
        }
    }
}

}
