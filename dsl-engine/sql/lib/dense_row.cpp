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

#include <memoria/sql/dense_row.hpp>
#include <memoria/sql/array.hpp>

#include <logos/writ/varint.hpp>

#include <algorithm>
#include <bit>
#include <cstring>

namespace memoria::sql::dense {

namespace {

namespace lw = logos::writ;

constexpr uint64_t MapBits0 = 48;
constexpr uint64_t Low48 = (uint64_t{1} << MapBits0) - 1;

inline uint64_t word_at(const uint8_t* p) noexcept
{
    uint64_t w;
    std::memcpy(&w, p, 8);
    return w;
}

inline void put_word(std::vector<uint8_t>& out, size_t at, uint64_t w)
{
    std::memcpy(out.data() + at, &w, 8);
}

inline size_t map_words(size_t n) noexcept
{
    return n > MapBits0 ? (n - MapBits0 + 63) / 64 : 0;
}

inline size_t padded(size_t bytes) noexcept
{
    return (bytes + 7) & ~size_t(7);
}

// A string's body (the varint of its length, then its bytes), padded: its bytes.
size_t body_size(std::string_view s) noexcept
{
    uint8_t len[8];
    return padded(lw::varint_encode(s.size(), len) + s.size());
}

}

bool in_slot(TypeId t) noexcept
{
    switch (t) {
        case TypeId::boolean: case TypeId::int2: case TypeId::int4: case TypeId::int8: case TypeId::ubigint:
        case TypeId::float4: case TypeId::float8:
        case TypeId::date: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: case TypeId::oid: case TypeId::xid:
            return true;
        default:
            return false;
    }
}

namespace {

constexpr uint64_t External = uint64_t{1} << 32;

// A numeric's extension (docs/sql-numeric-design.md, N4): the coefficient's two
// words, then the scale with the kind, the long form and its sign above it; a
// long value's first word is its digits' size, its digits follow, padded to a
// word.
size_t numeric_size(const Numeric& n) noexcept
{
    return 24 + (n.is_long && n.kind == Numeric::Kind::finite ? (size_t(n.lng.size) + 7) / 8 * 8 : 0);
}

uint64_t numeric_flags(const Numeric& n) noexcept
{
    return uint64_t(uint32_t(n.scale)) | uint64_t(n.kind) << 32 | uint64_t(n.is_long) << 40 | uint64_t(n.negative) << 41;
}

// The row's slots and extension bytes, nothing moved out.
std::pair<size_t, size_t> sizes(std::span<const SqlType> types, std::span<const Value> row)
{
    size_t slots = 0, ext = 0;
    for (size_t c = 0; c < types.size(); c++) {
        const Value& v = row[c];
        if (v.null) continue;
        slots++;
        switch (types[c].id) {
            case TypeId::numeric: ext += numeric_size(v.n); break;
            case TypeId::interval: ext += 16; break;
            default:
                if (!in_slot(types[c].id)) ext += body_size(v.s);
        }
    }
    return {slots, ext};
}

}

size_t encoded_size(std::span<const SqlType> types, std::span<const Value> row)
{
    const auto [slots, ext] = sizes(types, row);
    return 8 * (1 + map_words(types.size()) + slots) + ext;
}

void encode(std::span<const SqlType> types, std::span<const Value> row, std::vector<uint8_t>& out, const PutLarge* put)
{
    const size_t n = types.size();
    const size_t mw = map_words(n);
    auto [slots, ext] = sizes(types, row);

    // The values moved out: the largest first, until the row is within LargeRow.
    std::vector<uint8_t> moved;
    size_t total = 8 * (1 + mw + slots) + ext;
    if (put && total > LargeRow) {
        std::vector<size_t> big;
        for (size_t c = 0; c < n; c++) {
            if (!row[c].null && !in_slot(types[c].id) && types[c].id != TypeId::numeric &&
                types[c].id != TypeId::interval && row[c].s.size() >= LargeValue) {
                big.push_back(c);
            }
        }
        std::ranges::sort(big, [&](size_t a, size_t b) { return row[a].s.size() > row[b].s.size(); });
        moved.assign(n, 0);
        for (size_t c: big) {
            if (total <= LargeRow) break;
            moved[c] = 1;
            const size_t body = body_size(row[c].s);
            ext = ext - body + 16;
            total = total - body + 16;
        }
    }
    const size_t base = out.size();
    const size_t ext_at = base + (1 + mw + slots) * 8;
    out.resize(ext_at + ext, 0);

    uint64_t w0 = uint64_t(n) << MapBits0;
    std::vector<uint64_t> map(mw, 0);
    size_t slot_at = base + (1 + mw) * 8;
    size_t ext_off = 0;   // bytes from the extension's start
    for (size_t c = 0; c < n; c++) {
        const Value& v = row[c];
        if (v.null) continue;
        if (c < MapBits0) w0 |= uint64_t{1} << c;
        else map[(c - MapBits0) / 64] |= uint64_t{1} << ((c - MapBits0) % 64);

        uint64_t slot = 0;
        const TypeId t = types[c].id;
        switch (t) {
            case TypeId::boolean: slot = v.b ? 1 : 0; break;
            case TypeId::float4: {
                const float f = float(v.f);
                slot = std::bit_cast<uint32_t>(f);
                break;
            }
            case TypeId::float8: slot = std::bit_cast<uint64_t>(v.f); break;
            case TypeId::numeric: {
                if (v.n.is_long && v.n.kind == Numeric::Kind::finite) {
                    put_word(out, ext_at + ext_off, v.n.lng.size);
                    put_word(out, ext_at + ext_off + 8, 0);
                    std::memcpy(out.data() + ext_at + ext_off + 24, v.n.lng.bytes, v.n.lng.size);
                }
                else {
                    const auto coef = static_cast<unsigned __int128>(v.n.coef);
                    put_word(out, ext_at + ext_off, uint64_t(coef));
                    put_word(out, ext_at + ext_off + 8, uint64_t(coef >> 64));
                }
                put_word(out, ext_at + ext_off + 16, numeric_flags(v.n));
                slot = ext_off / 8;
                ext_off += numeric_size(v.n);
                break;
            }
            case TypeId::interval: {
                const uint64_t md = uint64_t(uint32_t(v.iv.months)) | (uint64_t(uint32_t(v.iv.days)) << 32);
                put_word(out, ext_at + ext_off, md);
                put_word(out, ext_at + ext_off + 8, uint64_t(v.iv.us));
                slot = ext_off / 8;
                ext_off += 16;
                break;
            }
            default:
                if (in_slot(t)) {
                    slot = uint64_t(v.i);
                }
                else if (!moved.empty() && moved[c]) {
                    const uint64_t rid = (*put)(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(v.s.data()), v.s.size()));
                    put_word(out, ext_at + ext_off, rid);
                    put_word(out, ext_at + ext_off + 8, uint64_t(v.s.size()));
                    slot = (ext_off / 8) | External;
                    ext_off += 16;
                }
                else {
                    uint8_t* p = out.data() + ext_at + ext_off;
                    const size_t lb = lw::varint_encode(v.s.size(), p);
                    if (!v.s.empty()) std::memcpy(p + lb, v.s.data(), v.s.size());
                    slot = ext_off / 8;
                    ext_off += padded(lb + v.s.size());
                }
        }
        put_word(out, slot_at, slot);
        slot_at += 8;
    }
    put_word(out, base, w0);
    for (size_t i = 0; i < mw; i++) put_word(out, base + 8 * (1 + i), map[i]);
}

Expected<void> decode(std::span<const SqlType> types, std::span<const uint8_t> bytes, std::span<Value> row,
                      const std::vector<uint8_t>* used, std::span<const Value> missing, const GetLarge* get)
{
    if (bytes.size() < 8 || bytes.size() % 8 != 0) {
        return make_error(ErrorCode::CORRUPT_DATA, "a dense row of {} bytes", bytes.size());
    }
    const uint8_t* p = bytes.data();
    const uint64_t w0 = word_at(p);
    const size_t n = size_t(w0 >> MapBits0);
    const size_t mw = map_words(n);
    // The map's words are in the row (M-R18: read before the size check,
    // 1023 words past an 8-byte row).
    if (8 * (1 + mw) > bytes.size()) {
        return make_error(ErrorCode::CORRUPT_DATA, "a dense row of {} bytes declares {} columns", bytes.size(), w0 >> MapBits0);
    }
    size_t slots = std::popcount(w0 & Low48);
    for (size_t i = 0; i < mw; i++) slots += size_t(std::popcount(word_at(p + 8 * (1 + i))));
    const size_t slots_at = 8 * (1 + mw);
    const size_t ext_at = slots_at + 8 * slots;
    if (ext_at > bytes.size()) {
        return make_error(ErrorCode::CORRUPT_DATA, "a dense row of {} bytes has {} slots", bytes.size(), slots);
    }
    const size_t ext_size = bytes.size() - ext_at;

    size_t slot = 0;
    uint64_t map = w0 & Low48;
    for (size_t c = 0; c < types.size(); c++) {
        const TypeId t = types[c].id;
        if (c >= n) {
            row[c] = c < missing.size() ? missing[c] : Value::null_of(t);
            continue;
        }
        if (c >= MapBits0 && (c - MapBits0) % 64 == 0) map = word_at(p + 8 * (1 + (c - MapBits0) / 64));
        const bool set = c < MapBits0 ? (map >> c) & 1 : (map >> ((c - MapBits0) % 64)) & 1;
        if (!set) {
            row[c] = Value::null_of(t);
            continue;
        }
        const uint64_t s = word_at(p + slots_at + 8 * slot++);
        if (used && c < used->size() && !(*used)[c]) {
            row[c] = Value::null_of(t);   // not read above the scan
            continue;
        }
        switch (t) {
            case TypeId::boolean: row[c] = Value::of_bool(s != 0); break;
            case TypeId::int2: case TypeId::int4: case TypeId::int8: case TypeId::ubigint:
            case TypeId::date: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: case TypeId::oid: case TypeId::xid:
                row[c] = Value::of_int(t, int64_t(s));
                break;
            case TypeId::float4: row[c] = Value::of_float(t, double(std::bit_cast<float>(uint32_t(s)))); break;
            case TypeId::float8: row[c] = Value::of_float(t, std::bit_cast<double>(s)); break;
            default: {
                const size_t off = size_t(uint32_t(s)) * 8;
                const size_t need = t == TypeId::numeric ? 24 : t == TypeId::interval ? 16 : 1;
                if (off + need > ext_size) {
                    return make_error(ErrorCode::CORRUPT_DATA, "a dense row's column {} refers past its end", c);
                }
                const uint8_t* q = p + ext_at + off;
                if (s & External) {
                    if (off + 16 > ext_size) {
                        return make_error(ErrorCode::CORRUPT_DATA, "a dense row's column {} refers past its end", c);
                    }
                    if (!get) {
                        return make_error(ErrorCode::CORRUPT_DATA, "a dense row's column {} is moved out, no table to read it from", c);
                    }
                    LOGOS_TRY(auto value, (*get)(word_at(q), size_t(word_at(q + 8))));
                    row[c] = Value::of_text(t, value);
                }
                else if (t == TypeId::numeric) {
                    const uint64_t f = word_at(q + 16);
                    Numeric n;
                    n.scale = int32_t(uint32_t(f));
                    n.kind = Numeric::Kind(uint8_t(f >> 32));
                    n.is_long = (f >> 40) & 1;
                    n.negative = (f >> 41) & 1;
                    if (uint8_t(f >> 32) > uint8_t(Numeric::Kind::ninf)) {
                        return make_error(ErrorCode::CORRUPT_DATA, "a dense row's column {} is not a numeric", c);
                    }
                    if (n.is_long && n.kind == Numeric::Kind::finite) {
                        const uint64_t len = word_at(q);
                        if (len < 4 || (len - 4) % 2 != 0 || off + 24 + len > ext_size) {
                            return make_error(ErrorCode::CORRUPT_DATA, "a dense row's column {} is longer than its row", c);
                        }
                        n.lng = Numeric::Long{reinterpret_cast<const char*>(q + 24), uint32_t(len)};
                    }
                    else {
                        const auto coef = (static_cast<unsigned __int128>(word_at(q + 8)) << 64) | word_at(q);
                        n.coef = static_cast<i128>(coef);
                    }
                    row[c] = Value::of_numeric(n);
                }
                else if (t == TypeId::interval) {
                    const uint64_t md = word_at(q);
                    Interval iv;
                    iv.months = int32_t(uint32_t(md));
                    iv.days = int32_t(uint32_t(md >> 32));
                    iv.us = int64_t(word_at(q + 8));
                    row[c] = Value::of_interval(iv);
                }
                else {
                    const auto len = lw::varint_decode(q);
                    if (off + len.bytes_read + len.value > ext_size) {
                        return make_error(ErrorCode::CORRUPT_DATA, "a dense row's column {} is longer than its row", c);
                    }
                    row[c] = Value::of_text(t, std::string_view(reinterpret_cast<const char*>(q + len.bytes_read), len.value));
                }
                if (t == TypeId::array && !valid_array(row[c].s)) {
                    return make_error(ErrorCode::CORRUPT_DATA, "a dense row's column {} is not an array's bytes", c);
                }
            }
        }
    }
    return {};
}

Expected<void> moved_values(std::span<const SqlType> types, std::span<const uint8_t> bytes, std::vector<uint64_t>& rids)
{
    if (bytes.size() < 8 || bytes.size() % 8 != 0) {
        return make_error(ErrorCode::CORRUPT_DATA, "a dense row of {} bytes", bytes.size());
    }
    const uint8_t* p = bytes.data();
    const uint64_t w0 = word_at(p);
    const size_t n = std::min(size_t(w0 >> MapBits0), types.size());
    const size_t mw = map_words(size_t(w0 >> MapBits0));
    // The map's words are in the row (M-R18: read before the size check,
    // 1023 words past an 8-byte row).
    if (8 * (1 + mw) > bytes.size()) {
        return make_error(ErrorCode::CORRUPT_DATA, "a dense row of {} bytes declares {} columns", bytes.size(), w0 >> MapBits0);
    }
    size_t slots = std::popcount(w0 & Low48);
    for (size_t i = 0; i < mw; i++) slots += size_t(std::popcount(word_at(p + 8 * (1 + i))));
    const size_t slots_at = 8 * (1 + mw);
    const size_t ext_at = slots_at + 8 * slots;
    if (ext_at > bytes.size()) {
        return make_error(ErrorCode::CORRUPT_DATA, "a dense row of {} bytes has {} slots", bytes.size(), slots);
    }
    size_t slot = 0;
    uint64_t map = w0 & Low48;
    for (size_t c = 0; c < n; c++) {
        if (c >= MapBits0 && (c - MapBits0) % 64 == 0) map = word_at(p + 8 * (1 + (c - MapBits0) / 64));
        const bool set = c < MapBits0 ? (map >> c) & 1 : (map >> ((c - MapBits0) % 64)) & 1;
        if (!set) continue;
        const uint64_t s = word_at(p + slots_at + 8 * slot++);
        if (in_slot(types[c].id) || !(s & External)) continue;
        const size_t off = ext_at + size_t(uint32_t(s)) * 8;
        if (off + 16 > bytes.size()) {
            return make_error(ErrorCode::CORRUPT_DATA, "a dense row's column {} refers past its end", c);
        }
        rids.push_back(word_at(p + off));
    }
    return {};
}

}
