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

#include <memoria/sql/binary_codec.hpp>
#include <memoria/sql/range.hpp>
#include "engine.hpp"
#include "tsearch_types.hpp"
#include "varbit_types.hpp"

#include <memoria/sql/types.hpp>
#include <memoria/sql/array.hpp>
#include <memoria/sql/datetime.hpp>
#include <memoria/sql/record.hpp>

#include <bit>
#include <cstring>

namespace memoria::sql {

namespace {

Unexpected bad(std::string message)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{} (SQLSTATE 22P03)", message);
}

std::string be16(int16_t v)
{
    std::string s;
    put_be(s, uint16_t(v), 2);
    return s;
}

std::string be32(int32_t v)
{
    std::string s;
    put_be(s, uint32_t(v), 4);
    return s;
}

std::string be64(int64_t v)
{
    std::string s;
    put_be(s, uint64_t(v), 8);
    return s;
}

int64_t read64(BeReader& r)
{
    return r.i64();
}

constexpr int16_t NumericPos = 0x0000;
constexpr int16_t NumericNeg = 0x4000;
constexpr int16_t NumericNaN = int16_t(0xC000);
constexpr int16_t NumericPInf = int16_t(0xD000);
constexpr int16_t NumericNInf = int16_t(0xF000);

}

// pg_verifymbstr: UTF-8 without NUL; its error,: the invalid sequence's bytes.
Expected<void> verify_utf8(std::string_view s, std::string_view after)
{
    for (size_t i = 0; i < s.size();) {
        // ASCII without NUL, eight bytes at a time (C5).
        if (i + 8 <= s.size()) {
            uint64_t w;
            std::memcpy(&w, s.data() + i, 8);
            if (!(w & 0x8080808080808080ull) && !((w - 0x0101010101010101ull) & ~w & 0x8080808080808080ull)) {
                i += 8;
                continue;
            }
        }
        const auto c = static_cast<unsigned char>(s[i]);
        size_t n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        bool ok = n > 0 && c != 0 && i + n <= s.size();
        for (size_t k = 1; ok && k < n; k++) ok = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        if (ok && n == 2) ok = c >= 0xC2;
        if (ok && n == 3) {
            const auto c1 = static_cast<unsigned char>(s[i + 1]);
            ok = !(c == 0xE0 && c1 < 0xA0) && !(c == 0xED && c1 >= 0xA0);
        }
        if (ok && n == 4) {
            const auto c1 = static_cast<unsigned char>(s[i + 1]);
            ok = c <= 0xF4 && !(c == 0xF0 && c1 < 0x90) && !(c == 0xF4 && c1 >= 0x90);
        }
        if (!ok) {
            const size_t l = std::min(n ? n : size_t(1), s.size() - i + after.size());
            std::string bytes;
            for (size_t k = 0; k < l; k++) {
                const char b = i + k < s.size() ? s[i + k] : after[i + k - s.size()];
                bytes += std::format("{}0x{:02x}", k ? " " : "", static_cast<unsigned char>(b));
            }
            return make_error(ErrorCode::INVALID_ARGUMENT, "invalid byte sequence for encoding \"UTF8\": {} (SQLSTATE 22021)", bytes);
        }
        i += n;
    }
    return {};
}

uint32_t result_oid(SqlType t) noexcept
{
    return t.id == TypeId::unknown ? 25 : pg_type_oid(t);
}

std::optional<std::string> numeric_text_to_binary(std::string_view text)
{
    if (text == "NaN") return be16(0) + be16(0) + be16(NumericNaN) + be16(0);
    if (text == "Infinity") return be16(0) + be16(0) + be16(NumericPInf) + be16(0);
    if (text == "-Infinity") return be16(0) + be16(0) + be16(NumericNInf) + be16(0);
    int16_t sign = NumericPos;
    if (!text.empty() && (text[0] == '-' || text[0] == '+')) {
        if (text[0] == '-') sign = NumericNeg;
        text.remove_prefix(1);
    }
    const auto dot = text.find('.');
    std::string_view ip = text.substr(0, dot);
    std::string_view fp = dot == std::string_view::npos ? std::string_view() : text.substr(dot + 1);
    for (char c: ip) {
        if (c < '0' || c > '9') return std::nullopt;
    }
    for (char c: fp) {
        if (c < '0' || c > '9') return std::nullopt;
    }
    if (ip.empty() && fp.empty()) return std::nullopt;
    const auto dscale = int16_t(fp.size());
    // The integer part padded on the left, the fraction on the right, to
    // groups of four digits.
    std::string i(ip);
    i.insert(0, (4 - i.size() % 4) % 4, '0');
    std::string f(fp);
    f.append((4 - f.size() % 4) % 4, '0');
    std::vector<int16_t> digits;
    for (size_t k = 0; k < i.size(); k += 4) digits.push_back(int16_t(std::stoi(i.substr(k, 4))));
    const int int_groups = int(digits.size());
    for (size_t k = 0; k < f.size(); k += 4) digits.push_back(int16_t(std::stoi(f.substr(k, 4))));
    int weight = int_groups - 1;
    size_t first = 0;
    while (first < digits.size() && digits[first] == 0) {
        first++;
        weight--;
    }
    size_t last = digits.size();
    while (last > first && digits[last - 1] == 0) last--;
    std::string out;
    if (first == last) {
        return be16(0) + be16(0) + be16(NumericPos) + be16(dscale);
    }
    out = be16(int16_t(last - first)) + be16(int16_t(weight)) + be16(sign) + be16(dscale);
    for (size_t k = first; k < last; k++) out += be16(digits[k]);
    return out;
}

Expected<std::string> numeric_binary_to_text(std::string_view bytes)
{
    // numeric_recv's checks, in its order.
    BeReader r(bytes);
    const int16_t n = r.i16();
    const int16_t weight = r.i16();
    const int16_t sign = r.i16();
    const int16_t dscale = r.i16();
    (void)weight;
    if (!r.ok()) return make_error(ErrorCode::INVALID_ARGUMENT, "insufficient data left in message (SQLSTATE 08P01)");
    if (n < 0 || n > 1000 + 2000) return bad("invalid length in external \"numeric\" value");
    if (sign != NumericPos && sign != NumericNeg && sign != NumericNaN && sign != NumericPInf && sign != NumericNInf) {
        return bad("invalid sign in external \"numeric\" value");
    }
    if (dscale < 0 || dscale > 0x3FFF) return bad("invalid scale in external \"numeric\" value");
    std::vector<int16_t> d;
    for (int k = 0; k < n; k++) {
        const int16_t x = r.i16();
        if (!r.ok()) return make_error(ErrorCode::INVALID_ARGUMENT, "insufficient data left in message (SQLSTATE 08P01)");
        if (x < 0 || x > 9999) return bad("invalid digit in external \"numeric\" value");
        d.push_back(x);
    }
    if (!r.done()) return bad("incorrect binary data format");
    if (sign == NumericNaN) return std::string("NaN");
    if (sign == NumericPInf) return std::string("Infinity");
    if (sign == NumericNInf) return std::string("-Infinity");
    // Digit group k has weight `weight - k`: groups of weight >= 0 are the
    // integer part.
    auto group = [&](int w) -> int16_t {
        const int k = weight - w;
        return k >= 0 && k < n ? d[size_t(k)] : int16_t(0);
    };
    std::string ip;
    for (int w = std::max<int>(weight, 0); w >= 0; w--) {
        char buf[8];
        std::snprintf(buf, sizeof buf, "%04d", group(w));
        ip += buf;
    }
    const auto nz = ip.find_first_not_of('0');
    ip = nz == std::string::npos ? "0" : ip.substr(nz);
    std::string fp;
    for (int w = -1; int(fp.size()) < dscale; w--) {
        char buf[8];
        std::snprintf(buf, sizeof buf, "%04d", group(w));
        fp += buf;
    }
    fp.resize(size_t(dscale));
    std::string out;
    const bool zero = ip == "0" && fp.find_first_not_of('0') == std::string::npos;
    if (sign == NumericNeg && !zero) out = "-";
    out += ip;
    if (dscale > 0) out += "." + fp;
    return out;
}

std::optional<std::string> to_binary(const Value& v)
{
    switch (v.type) {
        case TypeId::boolean: return std::string(1, v.b ? '\1' : '\0');
        case TypeId::int2: return be16(int16_t(v.i));
        case TypeId::int4: return be32(int32_t(v.i));
        case TypeId::int8: return be64(v.i);
        case TypeId::float4: return be32(std::bit_cast<int32_t>(float(v.f)));
        case TypeId::float8: return be64(std::bit_cast<int64_t>(v.f));
        case TypeId::text: case TypeId::varchar: case TypeId::bpchar: case TypeId::bytea: case TypeId::unknown:
        case TypeId::uuid:   // uuid_send: the 16 bytes
        case TypeId::aclitem:   // none in PostgreSQL: the text
            return std::string(v.s);
        case TypeId::char_: return v.s.empty() ? std::string(1, '\0') : std::string(v.s);   // char_send: one byte
        case TypeId::date: return be32(int32_t(v.i));
        case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: return be64(v.i);
        case TypeId::interval: return be64(v.iv.us) + be32(v.iv.days) + be32(v.iv.months);
        case TypeId::numeric: case TypeId::ubigint: {
            auto t = format(v);
            return t ? numeric_text_to_binary(*t) : std::nullopt;
        }
        case TypeId::oid: case TypeId::xid: return be32(int32_t(uint32_t(v.i)));
        case TypeId::regclass: case TypeId::regproc: case TypeId::regtype: case TypeId::regnamespace: case TypeId::regprocedure:
        case TypeId::regconfig: case TypeId::regdictionary:
            return be32(int32_t(reg_oid(v.s)));   // regclasssend: the oid
        case TypeId::name: case TypeId::json: return std::string(v.s);
        case TypeId::bit: case TypeId::varbit: return varbit::send(v.s);   // bit_send (PB3)
        case TypeId::tsvector: case TypeId::tsquery: {
            // tsvectorsend, tsquerysend (FTS1)
            auto b = v.type == TypeId::tsvector ? tsearch::vector_send(v.s) : tsearch::query_send(v.s);
            return b ? std::optional<std::string>(std::move(*b)) : std::nullopt;
        }
        case TypeId::jsonb: {
            // jsonb_send: the version (1), then the text.
            auto t = format(v);
            return t ? std::optional<std::string>("\1" + *t) : std::nullopt;
        }
        case TypeId::array: {
            // array_send: ndim (0: empty), has-nulls, the element's OID, each
            // dimension's length and lower bound (G12), the elements.
            auto a = ArrayView::of(v.s);
            if (!a) return std::nullopt;
            bool nulls = false;
            for (Value e: *a) nulls |= e.null;
            const ArrayShape sh = a->shape();
            std::string out = be32(sh.ndim) + be32(nulls ? 1 : 0) + be32(int32_t(pg_type_oid(a->elem())));
            for (int d = 0; d < sh.ndim; d++) out += be32(int32_t(sh.dims[d])) + be32(sh.lbs[d]);
            for (Value e: *a) {
                if (e.null) {
                    out += be32(-1);
                    continue;
                }
                auto b = to_binary(e);
                if (!b) return std::nullopt;
                out += be32(int32_t(b->size())) + *b;
            }
            return out;
        }
        case TypeId::range: {
            // range_send: the flags, then each finite bound's length and bytes (G14).
            const Range r = range_of(v.s);
            std::string out(1, char(uint8_t(v.s.empty() ? RangeEmpty : uint8_t(v.s[0]) & ~RangeDiscrete)));
            if (!r.empty) {
                for (const RangeBound* b: {&r.lo, &r.hi}) {
                    if (b->inf) continue;
                    auto x = to_binary(b->v);
                    if (!x) return std::nullopt;
                    out += be32(int32_t(x->size())) + *x;
                }
            }
            return out;
        }
        case TypeId::multirange: {
            // multirange_send: the count, then each range's length and range_send's bytes.
            const auto rs = multirange_ranges(v.s);
            std::string out = be32(int32_t(rs.size()));
            for (auto r: rs) {
                auto x = to_binary(Value::of_text(TypeId::range, r));
                if (!x) return std::nullopt;
                out += be32(int32_t(x->size())) + *x;
            }
            return out;
        }
        case TypeId::record: {
            // record_send: the count, then each field's OID, length (-1 NULL), bytes.
            const auto fields = record_fields(v.s);
            std::string out = be32(int32_t(fields.size()));
            for (const auto& f: fields) {
                out += be32(int32_t(pg_type_oid(f.type)));
                if (f.null) {
                    out += be32(-1);
                    continue;
                }
                auto b = to_binary(f);
                if (!b) return std::nullopt;
                out += be32(int32_t(b->size())) + *b;
            }
            return out;
        }
    }
    return std::nullopt;
}

size_t binary_fixed_size(uint32_t oid) noexcept
{
    switch (oid) {
        case 16: return 1;
        case 21: return 2;
        case 23: case 700: case 1082: case 26: return 4;
        case 20: case 701: case 1083: case 1114: case 1184: return 8;
        case 1186: return 16;
        default: return 0;
    }
}

namespace {

Unexpected short_data()
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "insufficient data left in message (SQLSTATE 08P01)");
}

// The recv function read less than the value's bytes (exec_bind_message's,
// CopyReadBinaryAttribute's, array_recv's error).
Unexpected trailing(int param)
{
    return param > 0 ? bad(std::format("incorrect binary data format in bind parameter {}", param))
         : param < 0 ? bad(std::format("improper binary format in array element {}", -param))
         : bad("incorrect binary data format");
}

}

Expected<Value> from_binary(uint32_t oid, std::string_view bytes, std::string& keep, int param)
{
    BeReader r(bytes);
    // The fixed-size types' sizes: fewer bytes are pq_getmsgint's error, more
    // the caller's.
    size_t size = 0;
    switch (oid) {
        case 16: size = 1; break;
        case 21: size = 2; break;
        case 23: case 700: case 1082: case 26: size = 4; break;
        case 20: case 701: case 1083: case 1114: case 1184: size = 8; break;
        case 1186: size = 16; break;
        default: break;
    }
    if (size && bytes.size() < size) return short_data();
    if (size && bytes.size() > size) return trailing(param);
    switch (oid) {
        case 16: return Value::of_bool(bytes[0] != 0);
        case 21: return Value::of_int(TypeId::int2, r.i16());
        case 23: return Value::of_int(TypeId::int4, r.i32());
        case 20: return Value::of_int(TypeId::int8, read64(r));
        case 700: return Value::of_float(TypeId::float4, double(std::bit_cast<float>(r.i32())));
        case 701: return Value::of_float(TypeId::float8, std::bit_cast<double>(read64(r)));
        case 25: case 1043: case 1042: case 0: case 705: {
            // textrecv: the client's encoding converted, so checked (Q-R21).
            LOGOS_TRY_VOID(verify_utf8(bytes));
            keep.assign(bytes);
            return Value::of_text(oid == 1043 ? TypeId::varchar : oid == 1042 ? TypeId::bpchar : TypeId::text, keep);
        }
        case 17:
            keep.assign(bytes);
            return Value::of_text(TypeId::bytea, keep);
        case 18:   // char_recv: one byte (\0: empty)
            if (bytes.size() != 1) return make_error(ErrorCode::INVALID_ARGUMENT, "insufficient data left in message (SQLSTATE 08P01)");
            keep.assign(bytes[0] ? bytes : std::string_view());
            return Value::of_text(TypeId::char_, keep);
        case 2950:   // uuid_recv
            if (bytes.size() != 16) return make_error(ErrorCode::INVALID_ARGUMENT, "insufficient data left in message (SQLSTATE 08P01)");
            keep.assign(bytes);
            return Value::of_text(TypeId::uuid, keep);
        case 1082: {
            // PostgreSQL's date_recv and timestamp_recv: the type's range, or infinite.
            const int64_t d = r.i32();
            if (!date_valid(d)) return make_error(ErrorCode::INVALID_ARGUMENT, "date out of range (SQLSTATE 22008)");
            return Value::of_int(TypeId::date, d);
        }
        case 1083: {
            // time_recv: 0 to 24:00:00.
            const int64_t t = read64(r);
            if (t < 0 || t > int64_t(86400) * 1000000) return bad("time out of range");
            return Value::of_int(TypeId::time, t);
        }
        case 1114: case 1184: {
            const int64_t t = read64(r);
            if (!ts_valid(t)) return make_error(ErrorCode::INVALID_ARGUMENT, "timestamp out of range (SQLSTATE 22008)");
            return Value::of_int(oid == 1114 ? TypeId::timestamp : TypeId::timestamptz, t);
        }
        case 1186: {
            Interval iv;
            iv.us = read64(r);
            iv.days = r.i32();
            iv.months = r.i32();
            return Value::of_interval(iv);
        }
        case 1700: {
            LOGOS_TRY(keep, numeric_binary_to_text(bytes));
            return Value::of_text(TypeId::unknown, keep);   // parsed as the parameter's type
        }
        case 26: return Value::of_int(TypeId::oid, int64_t(uint32_t(r.i32())));
        case 28: return Value::of_int(TypeId::xid, int64_t(uint32_t(r.i32())));   // PB5: xidrecv
        case 19: {
            // namerecv: text shorter than NAMEDATALEN.
            LOGOS_TRY_VOID(verify_utf8(bytes));
            if (bytes.size() >= 64) {
                return sql_error_detail("42622", "identifier too long", "Identifier must be less than 64 characters.");
            }
            keep.assign(bytes);
            return Value::of_text(TypeId::name, keep);
        }
        case 114: {
            // json_recv: the text, checked as json's input (the parameter's type).
            LOGOS_TRY_VOID(verify_utf8(bytes));
            keep.assign(bytes);
            return Value::of_text(TypeId::unknown, keep);
        }
        case 1560: case 1562: {
            // bit_recv, varbit_recv (PB3; the parameter's length applied by its cast)
            LOGOS_TRY(keep, varbit::recv(bytes, oid == 1562, -1));
            return Value::of_text(oid == 1560 ? TypeId::bit : TypeId::varbit, keep);
        }
        case 3614: case 3615: {
            // tsvectorrecv, tsqueryrecv (FTS1)
            LOGOS_TRY(keep, oid == 3614 ? tsearch::vector_recv(bytes) : tsearch::query_recv(bytes));
            return Value::of_text(oid == 3614 ? TypeId::tsvector : TypeId::tsquery, keep);
        }
        case 3802: {
            // jsonb_recv: version 1, then the text.
            if (bytes.empty()) return short_data();
            if (bytes[0] != 1) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "unsupported jsonb version number {} (SQLSTATE XX000)", int(uint8_t(bytes[0])));
            }
            LOGOS_TRY_VOID(verify_utf8(bytes.substr(1)));
            keep.assign(bytes.substr(1));
            return Value::of_text(TypeId::unknown, keep);
        }
    }
    // G14: range_recv, multirange_recv (the type's canonical form made).
    auto range_recv = [&](int32_t id, std::string_view b, std::string& out) -> Expected<void> {
        BeReader rr(b);
        const auto& d = range_desc(id);
        const uint8_t f = rr.i8();
        if (!rr.ok()) return short_data();
        Range rg;
        rg.empty = f & RangeEmpty;
        rg.lo.inc = f & RangeLbInc;
        rg.hi.inc = f & RangeUbInc;
        rg.lo.inf = f & RangeLbInf;
        rg.hi.inf = f & RangeUbInf;
        std::string lk, hk;
        TextPool tp;   // the bounds' text parsed: until the range's bytes are made
        for (auto [bound, k]: {std::pair{&rg.lo, &lk}, std::pair{&rg.hi, &hk}}) {
            if (rg.empty || bound->inf) continue;
            const int32_t len = rr.i32();
            if (!rr.ok() || len < 0 || size_t(len) > rr.left()) return short_data();
            LOGOS_TRY(bound->v, from_binary(pg_type_oid(d.subtype), rr.bytes(size_t(len)), *k, param));
            if (bound->v.type == TypeId::unknown) {
                LOGOS_TRY(bound->v, parse_value(bound->v.s, d.subtype, tp));
            }
        }
        if (!rr.done()) return trailing(param);
        LOGOS_TRY(out, make_range(d.subtype.id, d.discrete, rg));
        return {};
    };
    if (auto id = range_of_oid(oid, false)) {
        LOGOS_TRY_VOID(range_recv(*id, bytes, keep));
        return Value::of_text(TypeId::range, keep);
    }
    if (auto id = range_of_oid(oid, true)) {
        const auto& d = range_desc(*id);
        const int32_t n = r.i32();
        if (!r.ok()) return short_data();
        if (n < 0 || size_t(n) > r.left() / 4) return short_data();
        std::vector<std::string> rs(static_cast<size_t>(n));
        for (auto& x: rs) {
            const int32_t len = r.i32();
            if (!r.ok() || len < 0 || size_t(len) > r.left()) return short_data();
            LOGOS_TRY_VOID(range_recv(*id, r.bytes(size_t(len)), x));
        }
        if (!r.done()) return trailing(param);
        keep = make_multirange(d.subtype.id, d.discrete, rs);
        return Value::of_text(TypeId::multirange, keep);
    }
    if (auto elem = elem_of_array_oid(oid)) {
        // array_recv's checks, in its order.
        const int32_t ndim = r.i32();
        const int32_t flags = r.i32();
        const auto elem_oid = uint32_t(r.i32());
        if (!r.ok()) return short_data();
        if (ndim < 0) return bad(std::format("invalid number of dimensions: {}", ndim));
        if (ndim > 6) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "number of array dimensions ({}) exceeds the maximum allowed (6) (SQLSTATE 54000)", ndim);
        }
        if (flags != 0 && flags != 1) return bad("invalid array flags");
        // The element type is the parameter's, as array_recv says (Q-R21: an
        // int4 was cast into an int8[], a text into an int4[]; M-R18: an
        // int4[] of int4[] recursed once a level).
        if (elem_oid != pg_type_oid(SqlType{*elem})) {
            auto name_of = [](uint32_t o) -> std::string {
                if (auto t = type_of_oid(o)) return type_name(*t);
                return "unknown";
            };
            return make_error(ErrorCode::INVALID_ARGUMENT, "binary data has array element type {} ({}) instead of expected {} ({}) (SQLSTATE 42804)",
                              elem_oid, name_of(elem_oid), pg_type_oid(SqlType{*elem}), name_of(pg_type_oid(SqlType{*elem})));
        }
        // G12: each dimension's length and lower bound (array_recv's checks).
        ArrayShape sh;
        sh.ndim = ndim;
        int64_t n = ndim ? 1 : 0;
        for (int d = 0; d < ndim; d++) {
            const int32_t len = r.i32();
            const int32_t lower = r.i32();
            if (!r.ok()) return short_data();
            if (len < 0) return make_error(ErrorCode::INVALID_ARGUMENT, "array size exceeds the maximum allowed (134217727) (SQLSTATE 54000)");
            if (len > 0 && int64_t(lower) + len - 1 > INT32_MAX) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "array upper bound is too large: {} (SQLSTATE 54000)", int64_t(lower) + len - 1);
            }
            sh.dims[d] = uint32_t(len);
            sh.lbs[d] = lower;
            n *= len;
            // ArrayGetNItems' bound.
            if (n > 134217727) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "array size exceeds the maximum allowed (134217727) (SQLSTATE 54000)");
            }
        }
        // At least 4 bytes an element, so a count past the bytes is short data.
        if (size_t(n) > r.left() / 4) return short_data();
        ArrayBuilder b(*elem);
        TextPool pool;
        for (int32_t i = 0; i < n; i++) {
            const int32_t len = r.i32();
            if (!r.ok()) return short_data();
            // ReadArrayBinary's check (22P03, not the protocol's 08P01).
            if (len < -1 || int64_t(len) > int64_t(r.left())) return bad("insufficient data left in message");
            if (len == -1) {
                b.push(Value::null_of(*elem));
                continue;
            }
            const auto eb = r.bytes(size_t(len));
            std::string ekeep;
            LOGOS_TRY(Value x, from_binary(elem_oid, eb, ekeep, -(i + 1)));
            if (x.type != *elem) {
                // numeric's and json's text: the element type's input.
                LOGOS_TRY(x, cast(x, SqlType{*elem}, pool));
            }
            b.push(x);
        }
        if (!r.done()) return trailing(param);
        if (n > 0) b.set_shape(sh);
        keep = std::move(b).finish();
        return Value::of_text(TypeId::array, keep);
    }
    return bad(std::format("binary format of the type of OID {} is not supported", oid));
}

}
