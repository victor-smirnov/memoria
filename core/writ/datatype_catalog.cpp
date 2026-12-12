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

// The datatype catalog (datatypes/catalog.hpp).

#include <cstring>
#include <memoria/core/datatypes/catalog.hpp>
#include <memoria/core/tools/writ_datatypes.hpp>
#include <memoria/core/datatypes/writ_doc_dt.hpp>
#include <memoria/core/datatypes/writ_key_dt.hpp>
#include <memoria/core/tools/writ_keys.hpp>

#include <logos/writ/semantics.hpp>
#include <logos/writ/type_codes.hpp>
#include <logos/writ/typed_array.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace memoria {

namespace {

namespace tc = logos::writ::tc;
using logos::writ::AnyVal;
using logos::writ::Object;

constexpr uint32_t ORDERED_CAPS = DTCap::EQUALITY | DTCap::HASHABLE | DTCap::ORDERED;
constexpr uint32_t EQUALITY_CAPS = DTCap::EQUALITY | DTCap::HASHABLE;

template <typename DT, typename T>
constexpr DatatypeDescr int_dt(const char* name)
{
    DatatypeDescr dt{TypeHash<DT>::Value, name, WritForm::INT,
        std::is_signed_v<T> ? tc::I64 : tc::U64, sizeof(T), ORDERED_CAPS};
    dt.is_signed = std::is_signed_v<T>;
    dt.int_min = std::is_signed_v<T> ? int64_t(std::numeric_limits<T>::min()) : 0;
    dt.int_max = uint64_t(std::numeric_limits<T>::max());
    return dt;
}

template <typename DT>
constexpr DatatypeDescr user_dt(const char* name, uint32_t size)
{
    return DatatypeDescr{TypeHash<DT>::Value, name, WritForm::USER, WritUserCode<DT>, size, ORDERED_CAPS};
}

// By type hash.
constexpr DatatypeDescr CATALOG[] = {
    int_dt<TinyInt, int8_t>("TinyInt"),
    int_dt<UTinyInt, uint8_t>("UTinyInt"),
    int_dt<SmallInt, int16_t>("SmallInt"),
    int_dt<Integer, int32_t>("Integer"),
    int_dt<USmallInt, uint16_t>("USmallInt"),
    int_dt<UInteger, uint32_t>("UInteger"),
    int_dt<BigInt, int64_t>("BigInt"),
    int_dt<UBigInt, uint64_t>("UBigInt"),
    {TypeHash<Varchar>::Value, "Varchar", WritForm::STRING, tc::STRING, 0, ORDERED_CAPS},
    {TypeHash<Real>::Value, "Real", WritForm::FLOAT, tc::F32, 4, ORDERED_CAPS},
    {TypeHash<Double>::Value, "Double", WritForm::FLOAT, tc::F64, 8, ORDERED_CAPS},
    user_dt<Timestamp>("Timestamp", 8),
    user_dt<TimestampWithTZ>("TimestampWithTZ", 8),
    user_dt<Date>("Date", 8),
    user_dt<Time>("Time", 8),
    user_dt<TimeWithTZ>("TimeWithTZ", 8),
    {TypeHash<Boolean>::Value, "Boolean", WritForm::BOOL, 0, 1, ORDERED_CAPS},
    {TypeHash<Decimal>::Value, "Decimal", WritForm::DECIMAL, tc::DECIMAL, 0, ORDERED_CAPS},
    user_dt<Uid256>("Uid256", 32),
    user_dt<Uid64>("Uid64", 8),
    {TypeHash<WritDoc>::Value, "WritDoc", WritForm::DOCUMENT, 0, 0, EQUALITY_CAPS},
    {TypeHash<WritTuple>::Value, "WritTuple", WritForm::TUPLE, tc::ARRAY, 0, ORDERED_CAPS},
    {TypeHash<Binary>::Value, "Binary", WritForm::BYTES, tc::ARRAY_U8, 0, ORDERED_CAPS},
    user_dt<Interval>("Interval", 16),
    user_dt<UUID>("UUID", 16),
};

constexpr bool sorted_by_hash()
{
    for (size_t c = 1; c < std::size(CATALOG); c++) {
        if (CATALOG[c - 1].type_hash >= CATALOG[c].type_hash) {
            return false;
        }
    }
    return true;
}

static_assert(sorted_by_hash(), "the catalog is ordered by type hash");

struct Alias {
    uint64_t type_hash;
    const char* name;
    uint64_t of;
};

constexpr Alias ALIASES[] = {
    {TypeHash<UID256>::Value, "UID256", TypeHash<Uid256>::Value},
    {TypeHash<UID64>::Value, "UID64", TypeHash<Uid64>::Value},
};

// A value's Writ kind, for messages.
const char* kind_name(AnyVal v) noexcept
{
    Object obj(v, nullptr);
    if (obj.is_null()) return "null";
    if (obj.is_bool()) return "bool";
    if (obj.is_int()) return "integer";
    if (obj.is_float()) return "float";
    if (obj.is_string()) return "string";
    if (logos::writ::is_ref_of(v, tc::DECIMAL)) return "decimal";
    if (logos::writ::is_ref_of(v, tc::ARRAY_U8)) return "byte array";
    if (obj.is_array()) return "array";
    if (obj.is_map() || obj.is_tiny_map()) return "map";
    if (v.is_ref() && logos::writ::kind_code(v) >= logos::writ::USER_DATATYPE_CODE_BASE) return "user datatype value";
    return "value";
}

bool holds_int(const DatatypeDescr& dt, const Object& obj) noexcept
{
    if (!obj.is_int()) {
        return false;
    }

    if (dt.is_signed) {
        auto i = obj.as_i64();
        return i && *i >= dt.int_min && *i <= int64_t(dt.int_max);
    }

    auto u = obj.as_u64();
    return u && *u <= dt.int_max;
}

// A double that a float holds exactly.
bool float_holds(double d) noexcept {
    return std::isnan(d) || double(float(d)) == d;
}

bool holds_float(const DatatypeDescr& dt, AnyVal v) noexcept
{
    if (logos::writ::is_ref_of(v, tc::F32)) {
        return true;
    }
    if (!logos::writ::is_ref_of(v, tc::F64)) {
        return false;
    }
    if (dt.size == 8) {
        return true;
    }

    double d;
    std::memcpy(&d, v.resolve(), 8);
    return float_holds(d);
}

// An integer's exact value as a double, or nullopt.
std::optional<double> exact_double(const Object& obj) noexcept
{
    if (auto i = obj.as_i64()) {
        double d = double(*i);
        if (d >= 9223372036854775808.0 || int64_t(d) != *i) {
            return std::nullopt;
        }
        return d;
    }
    if (auto u = obj.as_u64()) {
        double d = double(*u);
        if (d >= 18446744073709551616.0 || uint64_t(d) != *u) {
            return std::nullopt;
        }
        return d;
    }
    return std::nullopt;
}

Expected<AnyVal> make_float(const DatatypeDescr& dt, logos::writ::Arena& arena, double d)
{
    if (dt.size == 4) {
        return detail::dt_make_f32(arena, float(d));
    }
    return detail::dt_make_f64(arena, d);
}

Unexpected not_a(const DatatypeDescr& dt, AnyVal v, std::string_view why = {})
{
    if (why.empty()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a {} is not a {}", kind_name(v), dt.name);
    }
    return make_error(ErrorCode::INVALID_ARGUMENT, "a {} is not a {}: {}", kind_name(v), dt.name, why);
}

}


std::span<const DatatypeDescr> datatypes() noexcept {
    return CATALOG;
}

const DatatypeDescr* find_datatype(uint64_t type_hash) noexcept
{
    for (const Alias& alias: ALIASES) {
        if (alias.type_hash == type_hash) {
            type_hash = alias.of;
        }
    }

    auto ii = std::lower_bound(std::begin(CATALOG), std::end(CATALOG), type_hash,
        [](const DatatypeDescr& dt, uint64_t hash) { return dt.type_hash < hash; });
    if (ii != std::end(CATALOG) && ii->type_hash == type_hash) {
        return &*ii;
    }
    return nullptr;
}

const DatatypeDescr* find_datatype(std::string_view name) noexcept
{
    for (const Alias& alias: ALIASES) {
        if (alias.name == name) {
            return find_datatype(alias.of);
        }
    }
    for (const DatatypeDescr& dt: CATALOG) {
        if (dt.name == name) {
            return &dt;
        }
    }
    return nullptr;
}


bool dt_holds(const DatatypeDescr& dt, AnyVal v) noexcept
{
    Object obj(v, nullptr);
    switch (dt.form) {
        case WritForm::BOOL:     return obj.is_bool();
        case WritForm::INT:      return holds_int(dt, obj);
        case WritForm::FLOAT:    return holds_float(dt, v);
        case WritForm::STRING:   return obj.is_string();
        case WritForm::DECIMAL:  return logos::writ::is_ref_of(v, tc::DECIMAL);
        case WritForm::USER:     return detail::dt_user_bytes(v, dt.writ_code) != nullptr;
        case WritForm::DOCUMENT: return true;
        case WritForm::TUPLE:
            // An array whose elements Writ orders (no maps at any depth).
            return logos::writ::is_ref_of(v, tc::ARRAY) && writ_tuple_order(v, v).has_value();
        case WritForm::BYTES:    return logos::writ::is_ref_of(v, tc::ARRAY_U8);
    }
    return false;
}


Expected<AnyVal> dt_convert(const DatatypeDescr& dt, logos::writ::Arena& arena, AnyVal v)
{
    Object obj(v, nullptr);

    switch (dt.form) {
        case WritForm::INT:
            if (holds_int(dt, obj)) {
                return v;
            }
            if (obj.is_int()) {
                return not_a(dt, v, "out of range");
            }
            if (obj.is_float()) {
                return not_a(dt, v, "a float does not convert to an integer");
            }
            return not_a(dt, v);

        case WritForm::FLOAT:
            if (holds_float(dt, v)) {
                // In the type's own width.
                if (!logos::writ::is_ref_of(v, dt.writ_code)) {
                    return make_float(dt, arena, *obj.as_f64());
                }
                return v;
            }
            if (obj.is_float()) {
                return not_a(dt, v, "a float does not hold it exactly");
            }
            if (obj.is_int()) {
                auto d = exact_double(obj);
                if (d && (dt.size == 8 || float_holds(*d))) {
                    return make_float(dt, arena, *d);
                }
                return not_a(dt, v, "the float does not hold the integer exactly");
            }
            return not_a(dt, v);

        case WritForm::DOCUMENT:
            return v;

        default:
            if (dt_holds(dt, v)) {
                return v;
            }
            return not_a(dt, v);
    }
}


std::optional<int> dt_compare(const DatatypeDescr& dt, AnyVal a, AnyVal b) noexcept
{
    if (!dt.has(DTCap::ORDERED) || !dt_holds(dt, a) || !dt_holds(dt, b)) {
        return std::nullopt;
    }
    if (dt.form == WritForm::BYTES) {
        // Writ does not order typed arrays: bytewise, then by length.
        const auto* x = reinterpret_cast<const logos::writ::TypedArray<uint8_t>*>(a.resolve());
        const auto* y = reinterpret_cast<const logos::writ::TypedArray<uint8_t>*>(b.resolve());
        const size_t n = std::min(x->size(), y->size());
        const int r = n ? std::memcmp(x->data(), y->data(), n) : 0;
        if (r != 0) return r < 0 ? -1 : 1;
        return x->size() == y->size() ? 0 : (x->size() < y->size() ? -1 : 1);
    }
    return logos::writ::writ_order(a, b);
}


namespace detail {

Expected<AnyVal> dt_user_value(logos::writ::Arena& arena, uint64_t code, const void* bytes) {
    return logos::writ::new_user_value(arena, code, bytes);
}

const uint8_t* dt_user_bytes(AnyVal v, uint64_t code) noexcept
{
    if (!v.is_ref() || logos::writ::kind_code(v) != code) {
        return nullptr;
    }

    const uint8_t* bytes = v.resolve();
    const logos::writ::UserDatatype* udt = logos::writ::find_user_datatype(code);
    if (udt && writ_udt::run_check(*udt, bytes, udt->size)) {
        return nullptr;
    }
    return bytes;
}

Expected<AnyVal> dt_make_int(logos::writ::Arena& arena, int64_t v) {
    return logos::writ::make_i64_in(arena, v);
}

Expected<AnyVal> dt_make_uint(logos::writ::Arena& arena, uint64_t v)
{
    if (v <= uint64_t(std::numeric_limits<int64_t>::max())) {
        return logos::writ::make_i64_in(arena, int64_t(v));
    }
    return logos::writ::box_in<uint64_t>(arena, v, tc::U64);
}

// A boxed f32 8-aligned: every object a Ref reaches is (a document's image
// check refuses a ref of less, "misaligned ref"); Writ's box_in<float>
// aligns it to 4 (Q-R18: a document of a Real written, never read back).
Expected<AnyVal> dt_make_f32(logos::writ::Arena& arena, float v) {
    LOGOS_TRY(void* mem, arena.allocate(sizeof(float), 8, logos::writ::TypeTag(tc::F32)));
    std::memcpy(mem, &v, sizeof(float));
    AnyVal r;
    r.set_ref(mem);
    return r;
}

Expected<AnyVal> dt_make_f64(logos::writ::Arena& arena, double v) {
    return logos::writ::box_in<double>(arena, v, tc::F64);
}

Expected<AnyVal> dt_make_str(logos::writ::Arena& arena, std::string_view v) {
    return logos::writ::make_str_in(arena, v);
}

}

}
