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

#include <memoria/sql/array.hpp>

#include "engine.hpp"

#include <cctype>
#include <cstring>
#include <format>

namespace memoria::sql {

namespace {

constexpr size_t Header = 5;   // the element's TypeId, n

enum class Enc: uint8_t { byte, word, numeric, interval, bytes };

Enc enc_of(TypeId t) noexcept
{
    switch (t) {
        case TypeId::boolean: return Enc::byte;
        case TypeId::int2: case TypeId::int4: case TypeId::int8: case TypeId::ubigint: case TypeId::float4: case TypeId::float8:
        case TypeId::date: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: case TypeId::oid:
            return Enc::word;
        case TypeId::numeric: return Enc::numeric;
        case TypeId::interval: return Enc::interval;
        default: return Enc::bytes;
    }
}

template <typename T>
T load(const char* p) noexcept
{
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

template <typename T>
void store(std::string& out, T v)
{
    char b[sizeof v];
    std::memcpy(b, &v, sizeof v);
    out.append(b, sizeof v);
}

bool is_float_type(TypeId t) noexcept { return t == TypeId::float4 || t == TypeId::float8; }

}

bool valid_array(std::string_view b) noexcept
{
    if (b.size() < Header) return false;
    const auto elem = uint8_t(b[0]);
    if (elem > uint8_t(TypeId::jsonpath) || TypeId(elem) == TypeId::array) return false;
    const uint32_t n = load<uint32_t>(b.data() + 1);
    size_t pos = Header;
    for (uint32_t i = 0; i < n; i++) {
        if (pos >= b.size()) return false;
        if (b[pos] == 0) {
            pos++;
            continue;
        }
        size_t need = 0;
        switch (enc_of(TypeId(elem))) {
            case Enc::byte: need = 1; break;
            case Enc::word: need = 8; break;
            case Enc::numeric:
                // 1: short, 20 bytes; 2: NaN or an infinity, its kind; 3: long,
                // the scale, the sign, the digits' size and the digits.
                if (b[pos] == 1) need = 20;
                else if (b[pos] == 2) {
                    if (b.size() - pos - 1 < 1 || uint8_t(b[pos + 1]) < 1 || uint8_t(b[pos + 1]) > 3) return false;
                    need = 1;
                }
                else if (b[pos] == 3) {
                    if (b.size() - pos - 1 < 9) return false;
                    need = 9 + size_t(load<uint32_t>(b.data() + pos + 6));
                }
                else return false;
                break;
            case Enc::interval: need = 16; break;
            case Enc::bytes: {
                if (b.size() - pos - 1 < 4) return false;
                need = 4 + size_t(load<uint32_t>(b.data() + pos + 1));
                break;
            }
        }
        if (b.size() - pos - 1 < need) return false;
        pos += 1 + need;
    }
    return pos == b.size();
}

std::optional<ArrayView> ArrayView::of(std::string_view b) noexcept
{
    if (b.size() < Header) return std::nullopt;
    return ArrayView(b, TypeId(uint8_t(b[0])), load<uint32_t>(b.data() + 1));
}

Value ArrayView::read(size_t pos, size_t& next) const noexcept
{
    return detail::get_value(bytes_, pos, elem_, next);
}

Value detail::get_value(std::string_view bytes, size_t pos, TypeId elem_, size_t& next) noexcept
{
    const char* p = bytes.data() + pos;
    if (p[0] == 0) {
        next = pos + 1;
        return Value::null_of(elem_);
    }
    p++;
    switch (enc_of(elem_)) {
        case Enc::byte:
            next = pos + 2;
            return Value::of_bool(p[0] != 0);
        case Enc::word:
            next = pos + 9;
            if (is_float_type(elem_)) return Value::of_float(elem_, load<double>(p));
            return Value::of_int(elem_, load<int64_t>(p));
        case Enc::numeric: {
            Numeric n;
            if (p[-1] == 2) {
                next = pos + 2;
                n.kind = Numeric::Kind(uint8_t(p[0]));
            }
            else if (p[-1] == 3) {
                n.scale = load<int32_t>(p);
                n.negative = p[4] != 0;
                n.is_long = true;
                const uint32_t size = load<uint32_t>(p + 5);
                n.lng = Numeric::Long{p + 9, size};
                next = pos + 10 + size;
            }
            else {
                next = pos + 21;
                n.coef = load<i128>(p);
                n.scale = load<int32_t>(p + 16);
            }
            return Value::of_numeric(n);
        }
        case Enc::interval: {
            next = pos + 17;
            Interval iv;
            iv.us = load<int64_t>(p);
            iv.days = load<int32_t>(p + 8);
            iv.months = load<int32_t>(p + 12);
            return Value::of_interval(iv);
        }
        case Enc::bytes: {
            const auto len = load<uint32_t>(p);
            next = pos + 5 + len;
            return Value::of_text(elem_, std::string_view(p + 4, len));
        }
    }
    next = bytes.size();
    return Value::null_of(elem_);
}

Value ArrayView::operator[](size_t i) const noexcept
{
    size_t pos = Header, next = 0;
    for (size_t k = 0; k < i; k++) {
        (void)read(pos, next);
        pos = next;
    }
    return read(pos, next);
}

Value ArrayView::Iterator::operator*() const noexcept
{
    size_t next;
    return a_->read(pos_, next);
}

ArrayView::Iterator& ArrayView::Iterator::operator++() noexcept
{
    size_t next;
    (void)a_->read(pos_, next);
    pos_ = next;
    at_++;
    return *this;
}

ArrayBuilder::ArrayBuilder(TypeId elem): elem_(elem)
{
    out_.push_back(char(uint8_t(elem)));
    store<uint32_t>(out_, 0);
}

void ArrayBuilder::push(const Value& v)
{
    n_++;
    detail::put_value(out_, elem_, v);
}

void detail::put_value(std::string& out_, TypeId elem_, const Value& v)
{
    if (v.null) {
        out_.push_back(0);
        return;
    }
    if (enc_of(elem_) == Enc::numeric && v.n.is_special()) {
        out_.push_back(2);
        out_.push_back(char(v.n.kind));
        return;
    }
    if (enc_of(elem_) == Enc::numeric && v.n.is_long) {
        out_.push_back(3);
        store<int32_t>(out_, v.n.scale);
        out_.push_back(v.n.negative ? 1 : 0);
        store<uint32_t>(out_, v.n.lng.size);
        out_.append(v.n.lng.bytes, v.n.lng.size);
        return;
    }
    out_.push_back(1);
    switch (enc_of(elem_)) {
        case Enc::byte: out_.push_back(v.b ? 1 : 0); break;
        case Enc::word:
            if (is_float_type(elem_)) store<double>(out_, v.f);
            else store<int64_t>(out_, v.i);
            break;
        case Enc::numeric:
            store<i128>(out_, v.n.coef);
            store<int32_t>(out_, v.n.scale);
            break;
        case Enc::interval:
            store<int64_t>(out_, v.iv.us);
            store<int32_t>(out_, v.iv.days);
            store<int32_t>(out_, v.iv.months);
            break;
        case Enc::bytes:
            store<uint32_t>(out_, uint32_t(v.s.size()));
            out_.append(v.s);
            break;
    }
}

std::string ArrayBuilder::finish() &&
{
    std::memcpy(out_.data() + 1, &n_, 4);
    return std::move(out_);
}

Value ArrayBuilder::value(TextPool& pool) &&
{
    return Value::of_text(TypeId::array, pool.keep(std::move(*this).finish()));
}

std::string empty_array(TypeId elem)
{
    return ArrayBuilder(elem).finish();
}

std::string format_array(std::string_view bytes)
{
    auto a = ArrayView::of(bytes);
    if (!a) return "?";
    std::string r = "{";
    bool first = true;
    for (Value v: *a) {
        if (!first) r += ',';
        first = false;
        if (v.null) {
            r += "NULL";
            continue;
        }
        const std::string t = format(v).value_or("");
        bool quote = t.empty() || (t.size() == 4 && (t[0] == 'n' || t[0] == 'N') && (t[1] == 'u' || t[1] == 'U') &&
                                   (t[2] == 'l' || t[2] == 'L') && (t[3] == 'l' || t[3] == 'L'));
        for (char c: t) quote |= c == '{' || c == '}' || c == ',' || c == '"' || c == '\\' || std::isspace(uint8_t(c));
        if (!quote) {
            r += t;
            continue;
        }
        r += '"';
        for (char c: t) {
            if (c == '"' || c == '\\') r += '\\';
            r += c;
        }
        r += '"';
    }
    return r + "}";
}

Expected<Value> parse_array(std::string_view text, SqlType elem, TextPool& pool)
{
    // PostgreSQL's message (its DETAIL, the why, is not kept: the engine's
    // errors have none).
    auto malformed = [&](std::string_view why) {
        (void)why;
        return sql_error("22P02", std::format("malformed array literal: \"{}\"", text));
    };
    size_t i = 0;
    auto skip = [&] {
        while (i < text.size() && std::isspace(uint8_t(text[i]))) i++;
    };
    skip();
    if (i < text.size() && text[i] == '[') {
        return sql_error("0A000", "Memoria SQL's arrays have lower bound 1: dimension decorations are not supported");
    }
    if (i >= text.size() || text[i] != '{') return malformed("Array value must start with \"{\" or dimension information.");
    i++;
    ArrayBuilder b(elem.id);
    skip();
    if (i < text.size() && text[i] == '}') {
        i++;
        skip();
        if (i != text.size()) return malformed("Junk after closing right brace.");
        return std::move(b).value(pool);
    }
    while (true) {
        skip();
        if (i >= text.size()) return malformed("Unexpected end of input.");
        if (text[i] == '{') return sql_error("0A000", "Memoria SQL's arrays have one dimension");
        std::string item;
        bool quoted = false;
        if (text[i] == '"') {
            quoted = true;
            i++;
            while (i < text.size() && text[i] != '"') {
                if (text[i] == '\\' && i + 1 < text.size()) i++;
                item += text[i++];
            }
            if (i >= text.size()) return malformed("Unexpected end of input.");
            i++;
            skip();
        }
        else {
            // Unquoted: to the delimiter or the brace, trailing white space
            // dropped (an escaped character kept).
            size_t keep = 0;
            while (i < text.size() && text[i] != ',' && text[i] != '}') {
                if (text[i] == '"' || text[i] == '{') return malformed("Unexpected \"" + std::string(1, text[i]) + "\" character.");
                if (text[i] == '\\' && i + 1 < text.size()) {
                    item += text[++i];
                    keep = item.size();
                }
                else {
                    item += text[i];
                    if (!std::isspace(uint8_t(text[i]))) keep = item.size();
                }
                i++;
            }
            item.resize(keep);
            if (item.empty()) return malformed("Unexpected \"" + std::string(1, i < text.size() ? text[i] : ' ') + "\" character.");
        }
        if (i >= text.size()) return malformed("Unexpected end of input.");
        if (!quoted && item.size() == 4 && (item == "NULL" || item == "null" || item == "Null" ||
                                            std::equal(item.begin(), item.end(), "NULL", [](char a, char b) { return std::toupper(uint8_t(a)) == b; }))) {
            b.push(Value::null_of(elem.id));
        }
        else {
            LOGOS_TRY(auto v, parse_value(item, elem, pool));
            b.push(v);
        }
        if (text[i] == ',') {
            i++;
            continue;
        }
        i++;   // '}'
        skip();
        if (i != text.size()) return malformed("Junk after closing right brace.");
        return std::move(b).value(pool);
    }
}

int compare_arrays(std::string_view a, std::string_view b) noexcept
{
    auto x = ArrayView::of(a);
    auto y = ArrayView::of(b);
    if (!x || !y) return int(bool(x)) - int(bool(y));
    auto i = x->begin(), j = y->begin();
    for (; i != x->end() && j != y->end(); ++i, ++j) {
        const Value u = *i, v = *j;
        if (u.null || v.null) {
            if (u.null && v.null) continue;
            return u.null ? 1 : -1;   // NULL after every value
        }
        if (int c = compare(u, v)) return c;
    }
    return x->size() < y->size() ? -1 : x->size() > y->size();
}

uint64_t hash_array(std::string_view a) noexcept
{
    auto x = ArrayView::of(a);
    if (!x) return 0;
    uint64_t h = 0x9E3779B97F4A7C15ull ^ x->size();
    for (Value v: *x) {
        h = (h ^ (v.null ? 0x51ED27ull : hash(v))) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    return h;
}

Expected<Value> cast_array(std::string_view bytes, SqlType to_elem, TextPool& pool, bool assignment)
{
    auto a = ArrayView::of(bytes);
    if (!a) return sql_error("XX000", "not an array's bytes");
    if (a->elem() == to_elem.id && to_elem.mod < 0) {
        return Value::of_text(TypeId::array, bytes);
    }
    ArrayBuilder b(to_elem.id);
    for (Value v: *a) {
        if (v.null) {
            b.push(Value::null_of(to_elem.id));
            continue;
        }
        LOGOS_TRY(auto c, cast(v, to_elem, pool, assignment));
        b.push(c);
    }
    return std::move(b).value(pool);
}

uint32_t pg_array_oid(TypeId elem) noexcept
{
    switch (elem) {
        case TypeId::boolean: return 1000;
        case TypeId::bytea: return 1001;
        case TypeId::int2: return 1005;
        case TypeId::int4: return 1007;
        case TypeId::text: return 1009;
        case TypeId::bpchar: return 1014;
        case TypeId::varchar: return 1015;
        case TypeId::int8: return 1016;
        case TypeId::float4: return 1021;
        case TypeId::float8: return 1022;
        case TypeId::oid: return 1028;
        case TypeId::name: return 1003;
        case TypeId::date: return 1182;
        case TypeId::time: return 1183;
        case TypeId::timestamp: return 1115;
        case TypeId::timestamptz: return 1185;
        case TypeId::interval: return 1187;
        case TypeId::numeric: case TypeId::ubigint: return 1231;
        case TypeId::record: return 2287;
        case TypeId::regclass: return 2210;
        case TypeId::regproc: return 1008;
        case TypeId::regtype: return 2211;
        case TypeId::regnamespace: return 4090;
        case TypeId::json: return 199;
        case TypeId::jsonb: return 3807;
        case TypeId::jsonpath: return 4073;
        default: return 0;
    }
}

std::optional<TypeId> elem_of_array_oid(uint32_t oid) noexcept
{
    for (TypeId t: {TypeId::boolean, TypeId::bytea, TypeId::int2, TypeId::int4, TypeId::text, TypeId::bpchar, TypeId::varchar,
                    TypeId::int8, TypeId::float4, TypeId::float8, TypeId::oid, TypeId::name, TypeId::date, TypeId::time,
                    TypeId::timestamp, TypeId::timestamptz, TypeId::interval, TypeId::numeric, TypeId::regclass,
                    TypeId::regproc, TypeId::regtype, TypeId::regnamespace, TypeId::json, TypeId::jsonb, TypeId::jsonpath}) {
        if (pg_array_oid(t) == oid) return t;
    }
    return std::nullopt;
}

}
