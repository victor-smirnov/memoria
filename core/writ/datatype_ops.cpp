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

// The dense forms of the catalog's types and their operations
// (datatypes/catalog.hpp, DatatypeOps; docs/sql-tables-design.md, T4).

#include <memoria/core/datatypes/catalog.hpp>
#include <memoria/core/tools/writ_datatypes.hpp>

#include <logos/writ/arena_string.hpp>
#include <logos/writ/fnv_hash.hpp>
#include <logos/writ/semantics.hpp>
#include <logos/writ/type_codes.hpp>
#include <logos/writ/typed_array.hpp>
#include <logos/writ/user_datatype.hpp>
#include <logos/writ/varint.hpp>

#include <bit>
#include <cmath>
#include <cstring>

namespace memoria {

namespace {

namespace lw = logos::writ;
namespace tc = logos::writ::tc;
using lw::AnyVal;
using lw::Object;

int sign_of(int r) noexcept { return (r > 0) - (r < 0); }

template <typename T>
int cmp(T x, T y) noexcept { return (y < x) - (x < y); }

// murmur3's finaliser.
uint64_t mix(uint64_t x) noexcept
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

const DatatypeDescr& descr(uint64_t hash) noexcept
{
    const DatatypeDescr* dt = find_datatype(hash);
    if (MMA_UNLIKELY(!dt)) {
        panic("datatype {} is not in the catalog", hash);
    }
    return *dt;
}

Unexpected not_of(const DatatypeDescr& dt)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "the value is not a {}", dt.name);
}

// ── One word: integers and booleans ─────────────────────────────────────────

size_t one_word(const uint64_t*) noexcept { return 1; }
bool words_equal(const uint64_t* a, const uint64_t* b) noexcept { return *a == *b; }
uint64_t word_hash(const uint64_t* p) noexcept { return mix(*p); }

int int_compare(const uint64_t* a, const uint64_t* b) noexcept { return cmp(int64_t(*a), int64_t(*b)); }
int uint_compare(const uint64_t* a, const uint64_t* b) noexcept { return cmp(*a, *b); }

template <uint64_t Hash>
Expected<void> int_from_writ(AnyVal v, std::vector<uint64_t>& out)
{
    const DatatypeDescr& dt = descr(Hash);
    if (!dt_holds(dt, v)) {
        return not_of(dt);
    }
    Object obj(v, nullptr);
    if (dt.is_signed) {
        out.push_back(uint64_t(*obj.as_i64()));
    }
    else {
        auto u = obj.as_u64();
        out.push_back(u ? *u : uint64_t(*obj.as_i64()));
    }
    return {};
}

Expected<AnyVal> int_to_writ(lw::Arena& arena, const uint64_t* p) { return detail::dt_make_int(arena, int64_t(*p)); }
Expected<AnyVal> uint_to_writ(lw::Arena& arena, const uint64_t* p) { return detail::dt_make_uint(arena, *p); }

template <uint64_t Hash>
constexpr DatatypeOps INT_OPS{one_word, int_compare, words_equal, word_hash, int_to_writ, int_from_writ<Hash>};
template <uint64_t Hash>
constexpr DatatypeOps UINT_OPS{one_word, uint_compare, words_equal, word_hash, uint_to_writ, int_from_writ<Hash>};

Expected<AnyVal> bool_to_writ(lw::Arena&, const uint64_t* p) {
    return AnyVal::pod_bool(*p != 0, uint8_t(tc::WA_BOOL));
}

Expected<void> bool_from_writ(AnyVal v, std::vector<uint64_t>& out)
{
    Object obj(v, nullptr);
    if (!obj.is_bool()) {
        return not_of(descr(TypeHash<Boolean>::Value));
    }
    out.push_back(*obj.as_bool() ? 1 : 0);
    return {};
}

constexpr DatatypeOps BOOL_OPS{one_word, uint_compare, words_equal, word_hash, bool_to_writ, bool_from_writ};

// ── Floats: Writ's order, -0 equal to 0, NaN above everything and equal to NaN ──

template <typename T>
T float_of(const uint64_t* p) noexcept
{
    if constexpr (sizeof(T) == 4) {
        return std::bit_cast<float>(uint32_t(*p));
    }
    else {
        return std::bit_cast<double>(*p);
    }
}

template <typename T>
int float_compare(const uint64_t* a, const uint64_t* b) noexcept
{
    const T x = float_of<T>(a), y = float_of<T>(b);
    const bool nx = std::isnan(x), ny = std::isnan(y);
    if (nx || ny) {
        return nx == ny ? 0 : (nx ? 1 : -1);
    }
    return cmp(x, y);
}

template <typename T>
bool float_equal(const uint64_t* a, const uint64_t* b) noexcept { return float_compare<T>(a, b) == 0; }

template <typename T>
uint64_t float_hash(const uint64_t* p) noexcept
{
    const double x = float_of<T>(p);
    if (std::isnan(x)) {
        return mix(0x7ff8000000000000ull);
    }
    return mix(std::bit_cast<uint64_t>(x == 0 ? 0.0 : x));
}

template <typename T>
Expected<AnyVal> float_to_writ(lw::Arena& arena, const uint64_t* p)
{
    if constexpr (sizeof(T) == 4) {
        return detail::dt_make_f32(arena, float_of<T>(p));
    }
    else {
        return detail::dt_make_f64(arena, float_of<T>(p));
    }
}

template <typename T, uint64_t Hash>
Expected<void> float_from_writ(AnyVal v, std::vector<uint64_t>& out)
{
    const DatatypeDescr& dt = descr(Hash);
    if (!dt_holds(dt, v)) {
        return not_of(dt);
    }
    const T x = T(*Object(v, nullptr).as_f64());
    if constexpr (sizeof(T) == 4) {
        out.push_back(std::bit_cast<uint32_t>(x));
    }
    else {
        out.push_back(std::bit_cast<uint64_t>(x));
    }
    return {};
}

template <typename T, uint64_t Hash>
constexpr DatatypeOps FLOAT_OPS{one_word, float_compare<T>, float_equal<T>, float_hash<T>,
                                float_to_writ<T>, float_from_writ<T, Hash>};

// ── User datatypes: their bytes, their registered order ─────────────────────

template <uint64_t Hash>
const lw::UserDatatype& user_datatype() noexcept
{
    static const lw::UserDatatype* udt = [] {
        const lw::UserDatatype* u = lw::find_user_datatype(descr(Hash).writ_code);
        if (!u) {
            panic("the Writ user datatype of {} is not registered", descr(Hash).name);
        }
        return u;
    }();
    return *udt;
}

template <uint64_t Hash>
size_t user_words(const uint64_t*) noexcept { return user_datatype<Hash>().size / 8; }

template <uint64_t Hash>
int user_compare(const uint64_t* a, const uint64_t* b) noexcept
{
    const lw::UserDatatype& u = user_datatype<Hash>();
    const auto* x = reinterpret_cast<const uint8_t*>(a);
    const auto* y = reinterpret_cast<const uint8_t*>(b);
    return sign_of(writ_udt::run_compare(u, x, u.size, y, u.size));
}

template <uint64_t Hash>
bool user_equal(const uint64_t* a, const uint64_t* b) noexcept { return user_compare<Hash>(a, b) == 0; }

template <uint64_t Hash>
uint64_t user_hash(const uint64_t* p) noexcept
{
    if constexpr (Hash == TypeHash<Interval>::Value) {
        // Equal by the span: hashed by it.
        const auto span = static_cast<unsigned __int128>(detail::dt_interval_span(reinterpret_cast<const uint8_t*>(p)));
        return mix(uint64_t(span) ^ mix(uint64_t(span >> 64)));
    }
    else {
        uint64_t h = 0;
        for (size_t c = 0; c < user_words<Hash>(p); c++) {
            h = mix(h ^ p[c]);
        }
        return h;
    }
}

template <uint64_t Hash>
Expected<AnyVal> user_to_writ(lw::Arena& arena, const uint64_t* p) {
    return detail::dt_user_value(arena, descr(Hash).writ_code, p);
}

template <uint64_t Hash>
Expected<void> user_from_writ(AnyVal v, std::vector<uint64_t>& out)
{
    const DatatypeDescr& dt = descr(Hash);
    const uint8_t* bytes = detail::dt_user_bytes(v, dt.writ_code);
    if (!bytes) {
        return not_of(dt);
    }
    const size_t at = out.size();
    out.resize(at + user_datatype<Hash>().size / 8);
    std::memcpy(out.data() + at, bytes, user_datatype<Hash>().size);
    return {};
}

template <uint64_t Hash>
constexpr DatatypeOps USER_OPS{user_words<Hash>, user_compare<Hash>, user_equal<Hash>, user_hash<Hash>,
                               user_to_writ<Hash>, user_from_writ<Hash>};

// ── Strings and bytes: a Writ string's body, the varint of the length, then the bytes ──

std::string_view body_of(const uint64_t* p) noexcept {
    return reinterpret_cast<const lw::ArenaString*>(p)->view();
}

size_t body_words(const uint64_t* p) noexcept {
    return (reinterpret_cast<const lw::ArenaString*>(p)->arena_size() + 7) / 8;
}

int body_compare(const uint64_t* a, const uint64_t* b) noexcept
{
    const std::string_view x = body_of(a), y = body_of(b);
    const size_t n = std::min(x.size(), y.size());
    const int r = n ? std::memcmp(x.data(), y.data(), n) : 0;
    if (r != 0) {
        return r < 0 ? -1 : 1;
    }
    return cmp(x.size(), y.size());
}

bool body_equal(const uint64_t* a, const uint64_t* b) noexcept { return body_of(a) == body_of(b); }
uint64_t body_hash(const uint64_t* p) noexcept { return mix(lw::fnv1a_hash(body_of(p))); }

void append_body(std::string_view bytes, std::vector<uint64_t>& out)
{
    uint8_t len[8];
    const size_t n = lw::varint_encode(bytes.size(), len);
    const size_t at = out.size();
    out.resize(at + (n + bytes.size() + 7) / 8);   // zeroed: the pad bytes are 0
    auto* dst = reinterpret_cast<uint8_t*>(out.data() + at);
    std::memcpy(dst, len, n);
    if (!bytes.empty()) {
        std::memcpy(dst + n, bytes.data(), bytes.size());
    }
}

Expected<AnyVal> string_to_writ(lw::Arena& arena, const uint64_t* p) { return detail::dt_make_str(arena, body_of(p)); }

Expected<void> string_from_writ(AnyVal v, std::vector<uint64_t>& out)
{
    Object obj(v, nullptr);
    if (!obj.is_string()) {
        return not_of(descr(TypeHash<Varchar>::Value));
    }
    append_body(*obj.as_str(), out);
    return {};
}

Expected<AnyVal> bytes_to_writ(lw::Arena& arena, const uint64_t* p)
{
    const std::string_view b = body_of(p);
    LOGOS_TRY(auto* arr, lw::TypedArray<uint8_t>::create_from(arena, reinterpret_cast<const uint8_t*>(b.data()), b.size()));
    AnyVal v;
    v.set_ref(arr);
    return v;
}

Expected<void> bytes_from_writ(AnyVal v, std::vector<uint64_t>& out)
{
    if (!lw::is_ref_of(v, tc::ARRAY_U8)) {
        return not_of(descr(TypeHash<Binary>::Value));
    }
    const auto* arr = reinterpret_cast<const lw::TypedArray<uint8_t>*>(v.resolve());
    append_body({reinterpret_cast<const char*>(arr->data()), arr->size()}, out);
    return {};
}

constexpr DatatypeOps STRING_OPS{body_words, body_compare, body_equal, body_hash, string_to_writ, string_from_writ};
constexpr DatatypeOps BYTES_OPS{body_words, body_compare, body_equal, body_hash, bytes_to_writ, bytes_from_writ};

}

const DatatypeOps* datatype_ops(uint64_t type_hash) noexcept
{
    const DatatypeDescr* dt = find_datatype(type_hash);   // aliases to their types
    if (!dt) {
        return nullptr;
    }
    switch (dt->type_hash) {
        case TypeHash<TinyInt>::Value:   return &INT_OPS<TypeHash<TinyInt>::Value>;
        case TypeHash<SmallInt>::Value:  return &INT_OPS<TypeHash<SmallInt>::Value>;
        case TypeHash<Integer>::Value:   return &INT_OPS<TypeHash<Integer>::Value>;
        case TypeHash<BigInt>::Value:    return &INT_OPS<TypeHash<BigInt>::Value>;
        case TypeHash<UTinyInt>::Value:  return &UINT_OPS<TypeHash<UTinyInt>::Value>;
        case TypeHash<USmallInt>::Value: return &UINT_OPS<TypeHash<USmallInt>::Value>;
        case TypeHash<UInteger>::Value:  return &UINT_OPS<TypeHash<UInteger>::Value>;
        case TypeHash<UBigInt>::Value:   return &UINT_OPS<TypeHash<UBigInt>::Value>;
        case TypeHash<Boolean>::Value:   return &BOOL_OPS;
        case TypeHash<Real>::Value:      return &FLOAT_OPS<float, TypeHash<Real>::Value>;
        case TypeHash<Double>::Value:    return &FLOAT_OPS<double, TypeHash<Double>::Value>;
        case TypeHash<Varchar>::Value:   return &STRING_OPS;
        case TypeHash<Binary>::Value:    return &BYTES_OPS;
        case TypeHash<Timestamp>::Value:       return &USER_OPS<TypeHash<Timestamp>::Value>;
        case TypeHash<TimestampWithTZ>::Value: return &USER_OPS<TypeHash<TimestampWithTZ>::Value>;
        case TypeHash<Date>::Value:            return &USER_OPS<TypeHash<Date>::Value>;
        case TypeHash<Time>::Value:            return &USER_OPS<TypeHash<Time>::Value>;
        case TypeHash<TimeWithTZ>::Value:      return &USER_OPS<TypeHash<TimeWithTZ>::Value>;
        case TypeHash<Uid256>::Value:          return &USER_OPS<TypeHash<Uid256>::Value>;
        case TypeHash<Uid64>::Value:           return &USER_OPS<TypeHash<Uid64>::Value>;
        case TypeHash<UUID>::Value:            return &USER_OPS<TypeHash<UUID>::Value>;
        case TypeHash<Interval>::Value:        return &USER_OPS<TypeHash<Interval>::Value>;
        default: return nullptr;   // Decimal (C11), WritDoc, WritTuple
    }
}

}
