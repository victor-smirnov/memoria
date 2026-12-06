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

#include "binary.hpp"

#include <memoria/pgwire/messages.hpp>
#include <memoria/sql/types.hpp>
#include <memoria/sql/array.hpp>
#include <memoria/sql/datetime.hpp>
#include <memoria/sql/record.hpp>

#include <bit>
#include <cstring>

namespace memoria::msqld {

using sql::TypeId;
using sql::Value;

namespace {

Unexpected bad(std::string message)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{} (SQLSTATE 22P03)", message);
}

std::string be16(int16_t v)
{
    std::string s;
    pgwire::Writer(s).i16(v);
    return s;
}

std::string be32(int32_t v)
{
    std::string s;
    pgwire::Writer(s).i32(v);
    return s;
}

std::string be64(int64_t v)
{
    std::string s;
    pgwire::Writer(s).i32(int32_t(uint64_t(v) >> 32)).i32(int32_t(uint64_t(v) & 0xFFFFFFFF));
    return s;
}

int64_t read64(pgwire::Reader& r)
{
    const auto hi = uint32_t(r.i32());
    const auto lo = uint32_t(r.i32());
    return int64_t(uint64_t(hi) << 32 | lo);
}

constexpr int16_t NumericPos = 0x0000;
constexpr int16_t NumericNeg = 0x4000;
constexpr int16_t NumericNaN = int16_t(0xC000);

}

uint32_t result_oid(sql::SqlType t) noexcept
{
    return t.id == TypeId::unknown ? 25 : sql::pg_type_oid(t);
}

std::optional<std::string> numeric_text_to_binary(std::string_view text)
{
    if (text == "NaN") return be16(0) + be16(0) + be16(NumericNaN) + be16(0);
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

std::optional<std::string> numeric_binary_to_text(std::string_view bytes)
{
    pgwire::Reader r(bytes);
    const int16_t n = r.i16();
    const int16_t weight = r.i16();
    const int16_t sign = r.i16();
    const int16_t dscale = r.i16();
    if (!r.ok() || n < 0 || dscale < 0) return std::nullopt;
    std::vector<int16_t> d;
    for (int k = 0; k < n; k++) {
        const int16_t x = r.i16();
        if (x < 0 || x > 9999) return std::nullopt;
        d.push_back(x);
    }
    if (!r.done()) return std::nullopt;
    if (sign == NumericNaN) return std::string("NaN");
    if (sign != NumericPos && sign != NumericNeg) return std::nullopt;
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
            return std::string(v.s);
        case TypeId::date: return be32(int32_t(v.i));
        case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: return be64(v.i);
        case TypeId::interval: return be64(v.iv.us) + be32(v.iv.days) + be32(v.iv.months);
        case TypeId::numeric: case TypeId::ubigint: {
            auto t = sql::format(v);
            return t ? numeric_text_to_binary(*t) : std::nullopt;
        }
        case TypeId::oid: return be32(int32_t(uint32_t(v.i)));
        case TypeId::regclass: case TypeId::regproc: case TypeId::regtype: case TypeId::regnamespace:
            return be32(int32_t(sql::reg_oid(v.s)));   // regclasssend: the oid
        case TypeId::name: return std::string(v.s);
        case TypeId::array: {
            // array_send: ndim (0: empty), has-nulls, the element's OID, the
            // dimension's length and lower bound 1, the elements.
            auto a = sql::ArrayView::of(v.s);
            if (!a) return std::nullopt;
            bool nulls = false;
            for (sql::Value e: *a) nulls |= e.null;
            std::string out = be32(a->size() ? 1 : 0) + be32(nulls ? 1 : 0) + be32(int32_t(sql::pg_type_oid(a->elem())));
            if (a->size()) out += be32(int32_t(a->size())) + be32(1);
            for (sql::Value e: *a) {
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
        case TypeId::record: {
            // record_send: the count, then each field's OID, length (-1 NULL), bytes.
            const auto fields = sql::record_fields(v.s);
            std::string out = be32(int32_t(fields.size()));
            for (const auto& f: fields) {
                out += be32(int32_t(sql::pg_type_oid(f.type)));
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

Expected<Value> from_binary(uint32_t oid, std::string_view bytes, std::string& keep)
{
    pgwire::Reader r(bytes);
    // The fixed-size types' sizes.
    size_t size = 0;
    switch (oid) {
        case 16: size = 1; break;
        case 21: size = 2; break;
        case 23: case 700: case 1082: size = 4; break;
        case 20: case 701: case 1083: case 1114: case 1184: size = 8; break;
        case 1186: size = 16; break;
        default: break;
    }
    if (size && bytes.size() != size) {
        return bad(std::format("incorrect binary data format in bind parameter: {} bytes for type {}", bytes.size(), oid));
    }
    switch (oid) {
        case 16: return Value::of_bool(bytes[0] != 0);
        case 21: return Value::of_int(TypeId::int2, r.i16());
        case 23: return Value::of_int(TypeId::int4, r.i32());
        case 20: return Value::of_int(TypeId::int8, read64(r));
        case 700: return Value::of_float(TypeId::float4, double(std::bit_cast<float>(r.i32())));
        case 701: return Value::of_float(TypeId::float8, std::bit_cast<double>(read64(r)));
        case 25: case 1043: case 1042: case 0: case 705:
            keep.assign(bytes);
            return Value::of_text(oid == 1043 ? TypeId::varchar : oid == 1042 ? TypeId::bpchar : TypeId::text, keep);
        case 17:
            keep.assign(bytes);
            return Value::of_text(TypeId::bytea, keep);
        case 1082: {
            // PostgreSQL's date_recv and timestamp_recv: the type's range, or infinite.
            const int64_t d = r.i32();
            if (!sql::date_valid(d)) return make_error(ErrorCode::INVALID_ARGUMENT, "date out of range (SQLSTATE 22008)");
            return Value::of_int(TypeId::date, d);
        }
        case 1083: return Value::of_int(TypeId::time, read64(r));
        case 1114: case 1184: {
            const int64_t t = read64(r);
            if (!sql::ts_valid(t)) return make_error(ErrorCode::INVALID_ARGUMENT, "timestamp out of range (SQLSTATE 22008)");
            return Value::of_int(oid == 1114 ? TypeId::timestamp : TypeId::timestamptz, t);
        }
        case 1186: {
            sql::Interval iv;
            iv.us = read64(r);
            iv.days = r.i32();
            iv.months = r.i32();
            return Value::of_interval(iv);
        }
        case 1700: {
            auto t = numeric_binary_to_text(bytes);
            if (!t) return bad("incorrect binary data format in bind parameter: numeric");
            keep = *t;
            return Value::of_text(TypeId::unknown, keep);   // parsed as the parameter's type
        }
        case 26: {
            if (bytes.size() != 4) return bad("incorrect binary data format in bind parameter: oid");
            return Value::of_int(TypeId::oid, int64_t(uint32_t(r.i32())));
        }
        case 19:
            keep.assign(bytes);
            return Value::of_text(TypeId::name, keep);
    }
    if (auto elem = sql::elem_of_array_oid(oid)) {
        // array_recv: one dimension (or none: empty).
        const int32_t ndim = r.i32();
        (void)r.i32();   // has-nulls
        const auto elem_oid = uint32_t(r.i32());
        if (!r.ok() || ndim < 0) return bad("incorrect binary data format in bind parameter: array");
        if (ndim > 1) return make_error(ErrorCode::INVALID_ARGUMENT, "Memoria SQL's arrays have one dimension (SQLSTATE 0A000)");
        int32_t n = 0;
        if (ndim == 1) {
            n = r.i32();
            (void)r.i32();   // the lower bound: PostgreSQL's arrays from a client start at 1
        }
        if (!r.ok() || n < 0) return bad("incorrect binary data format in bind parameter: array");
        // The elements as the array's element type (an int4 sent for an int8[]
        // is cast).
        sql::ArrayBuilder b(*elem);
        sql::TextPool pool;
        for (int32_t i = 0; i < n; i++) {
            const int32_t len = r.i32();
            if (!r.ok()) return bad("incorrect binary data format in bind parameter: array");
            if (len < 0) {
                b.push(Value::null_of(*elem));
                continue;
            }
            const auto eb = r.bytes(size_t(len));
            if (!r.ok()) return bad("incorrect binary data format in bind parameter: array");
            std::string ekeep;
            LOGOS_TRY(Value x, from_binary(elem_oid, eb, ekeep));
            if (x.type != *elem) {
                LOGOS_TRY(x, sql::cast(x, sql::SqlType{*elem}, pool));
            }
            b.push(x);
        }
        if (!r.done()) return bad("incorrect binary data format in bind parameter: array");
        keep = std::move(b).finish();
        return Value::of_text(TypeId::array, keep);
    }
    return bad(std::format("binary format of the type of OID {} is not supported", oid));
}

}
