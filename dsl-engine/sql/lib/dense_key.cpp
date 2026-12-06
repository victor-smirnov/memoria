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

#include <memoria/sql/dense_key.hpp>
#include <memoria/sql/datetime.hpp>

#include <bit>
#include <cmath>

namespace memoria::sql::dense {

namespace {

using u128 = unsigned __int128;

constexpr uint8_t IntZero = 0x80;
constexpr uint8_t FloatCode = 0x30;
constexpr uint8_t NumericCode = 0x40;
constexpr uint8_t StringCode = 0x20;

constexpr u128 pow10(int n) noexcept
{
    u128 r = 1;
    for (int i = 0; i < n; i++) r *= 10;
    return r;
}

void put_be(u128 x, size_t n, std::string& out)
{
    for (size_t i = n; i-- > 0;) out.push_back(char(uint8_t(x >> (8 * i))));
}

size_t bytes_of(u128 x) noexcept
{
    size_t n = 0;
    while (x) {
        n++;
        x >>= 8;
    }
    return n;
}

}

void key_append_int(__int128 x, std::string& out)
{
    if (x >= 0) {
        const auto mag = u128(x);
        const size_t n = bytes_of(mag);
        out.push_back(char(IntZero + n));
        put_be(mag, n, out);
    }
    else {
        const u128 mag = -u128(x);   // INT128_MIN's too
        const size_t n = bytes_of(mag);
        out.push_back(char(IntZero - n));
        put_be(~mag, n, out);
    }
}

void key_append(const Value& v, std::string& out)
{
    if (v.null) {
        out.push_back(char(NullCode));
        return;
    }
    if (is_integer(v.type) || is_datetime(v.type) || v.type == TypeId::oid) {
        key_append_int(v.i, out);
        return;
    }
    if (is_reg(v.type)) {
        key_append_int(reg_oid(v.s), out);
        return;
    }
    if (v.type == TypeId::ubigint) {
        key_append_int(__int128(uint64_t(v.i)), out);
        return;
    }
    if (v.type == TypeId::boolean) {
        key_append_int(v.b ? 1 : 0, out);
        return;
    }
    if (v.type == TypeId::interval) {
        key_append_int(interval_span(v.iv), out);
        return;
    }
    if (is_float(v.type)) {
        double d = v.f;
        uint64_t bits = std::isnan(d) ? 0x7ff8000000000000ull : std::bit_cast<uint64_t>(d == 0 ? 0.0 : d);
        bits = (bits >> 63) ? ~bits : bits | (uint64_t{1} << 63);
        out.push_back(char(FloatCode));
        put_be(bits, 8, out);
        return;
    }
    if (v.type == TypeId::numeric) {
        out.push_back(char(NumericCode));
        const __int128 p = __int128(pow10(v.n.scale));
        __int128 q = v.n.coef / p;
        __int128 r = v.n.coef % p;
        if (r < 0) {
            q -= 1;
            r += p;
        }
        key_append_int(q, out);
        if (r == 0) {
            out.push_back(0);
        }
        else {
            out.push_back(1);
            put_be(u128(r) * pow10(38 - v.n.scale), 16, out);
        }
        return;
    }
    // Strings and bytes.
    std::string_view s = v.s;
    if (v.type == TypeId::bpchar) {
        while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    }
    out.push_back(char(StringCode));
    for (char c: s) {
        out.push_back(c);
        if (c == 0) out.push_back(char(0xFF));
    }
    out.push_back(0);
    out.push_back(0);
}

namespace {

size_t int_size(std::string_view key, size_t at) noexcept
{
    const auto c = uint8_t(key[at]);
    const size_t n = c >= IntZero ? c - IntZero : IntZero - c;
    if (n > 16 || at + 1 + n > key.size()) return 0;
    return 1 + n;
}

}

size_t key_column_size(std::string_view key, size_t at) noexcept
{
    if (at >= key.size()) return 0;
    const auto c = uint8_t(key[at]);
    if (c >= IntZero - 16 && c <= IntZero + 16) return int_size(key, at);
    if (c == NullCode) return 1;
    if (c == FloatCode) return at + 9 <= key.size() ? 9 : 0;
    if (c == NumericCode) {
        const size_t n = int_size(key, at + 1);
        if (!n || at + 1 + n >= key.size()) return 0;
        const size_t f = key[at + 1 + n] ? 17 : 1;
        return at + 1 + n + f <= key.size() ? 1 + n + f : 0;
    }
    if (c == StringCode) {
        for (size_t i = at + 1; i + 1 < key.size(); i++) {
            if (key[i] == 0) {
                if (key[i + 1] == 0) return i + 2 - at;
                i++;   // 0x00 0xFF: a zero byte
            }
        }
        return 0;
    }
    return 0;
}

std::optional<int64_t> key_int(std::string_view key, size_t at) noexcept
{
    if (at >= key.size()) return std::nullopt;
    const size_t sz = int_size(key, at);
    const auto c = uint8_t(key[at]);
    if (!sz || c < IntZero - 8 || c > IntZero + 8) return std::nullopt;
    uint64_t x = 0;
    for (size_t i = 1; i < sz; i++) x = (x << 8) | uint8_t(key[at + i]);
    if (c >= IntZero) {
        return int64_t(x);
    }
    const size_t n = sz - 1;
    const uint64_t mask = n == 8 ? ~uint64_t{0} : (uint64_t{1} << (8 * n)) - 1;
    return int64_t(uint64_t{0} - ((~x) & mask));
}

std::optional<int64_t> key_rid(std::string_view key, size_t at) noexcept
{
    size_t last = at;
    while (at < key.size()) {
        const size_t sz = key_column_size(key, at);
        if (!sz) return std::nullopt;
        last = at;
        at += sz;
    }
    return key_int(key, last);
}

}
