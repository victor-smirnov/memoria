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

#include "rows.hpp"

#include <memoria/sql/collation.hpp>

#include <logos/writ/arena_string.hpp>
#include <logos/writ/document.hpp>
#include <logos/writ/object_array.hpp>
#include <logos/writ/pooled.hpp>
#include <logos/writ/typed_array.hpp>

#include <bit>
#include <cstring>

namespace memoria::sql {

namespace lw = logos::writ;

namespace {

using Kind = RowLayout::Kind;

Kind kind_of(TypeId t) noexcept
{
    switch (t) {
        case TypeId::boolean: return Kind::boolean;
        case TypeId::int2:
        case TypeId::int4:
        case TypeId::int8:
        case TypeId::ubigint:
        case TypeId::date:
        case TypeId::time:
        case TypeId::timestamp:
        case TypeId::timestamptz:
        case TypeId::oid: case TypeId::xid: return Kind::integer;
        case TypeId::float4:
        case TypeId::float8: return Kind::real;
        case TypeId::numeric:
        case TypeId::interval: return Kind::numeric;   // its bits in the coefficient's
        default: return Kind::string;
    }
}

// A string's hash, a word at a time (the value table's interning).
uint64_t text_hash(std::string_view s) noexcept
{
    uint64_t h = 0x9E3779B97F4A7C15ull ^ s.size();
    size_t i = 0;
    for (; i + 8 <= s.size(); i += 8) {
        uint64_t w;
        std::memcpy(&w, s.data() + i, 8);
        h = (h ^ w) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    }
    uint64_t w = 0;
    std::memcpy(&w, s.data() + i, s.size() - i);
    // A full finalizer (MurmurHash3's fmix64): the table takes the low bits,
    // and a short text's differing bytes are the word's high ones ("node17").
    h ^= w;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    return h ^ (h >> 33);
}

// The words of a batch: about 64 KB.
constexpr size_t BATCH_WORDS = 8192;

}

uint64_t hash_values(RowRef r) noexcept
{
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (const auto& v: r) {
        h = (h ^ (v.null ? 0x51ull : hash(v))) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    return h;
}

uint64_t hash_values(RowRef r, std::span<const uint16_t> colls) noexcept
{
    if (colls.empty()) return hash_values(r);
    uint64_t h = 0x9E3779B97F4A7C15ull;
    std::string key;
    for (size_t c = 0; c < r.size(); c++) {
        const Value& v = r[c];
        uint64_t x;
        if (v.null) x = 0x51ull;
        else if (c < colls.size() && colls[c] && is_string(v.type)) {
            key.clear();
            std::string_view text = v.s;
            if (v.type == TypeId::bpchar) {
                while (!text.empty() && text.back() == ' ') text.remove_suffix(1);
            }
            collate_sort_key(colls[c], text, key);
            x = hash(Value::of_text(TypeId::bytea, key));
        }
        else x = hash(v);
        h = (h ^ x) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    return h;
}

std::vector<uint16_t> nondet_colls(std::span<const SqlType> types)
{
    std::vector<uint16_t> r;
    for (size_t c = 0; c < types.size(); c++) {
        if (types[c].coll == 0) [[likely]] continue;   // the default's: bytes'
        if (collate_nondeterministic(types[c].coll) && kind_of(types[c].id) == RowLayout::Kind::string
            && types[c].id != TypeId::array && types[c].id != TypeId::record) {
            r.resize(types.size());
            r[c] = types[c].coll;
        }
    }
    return r;
}

// ---- RowLayout

RowLayout::RowLayout(std::span<const SqlType> t): types(t.begin(), t.end()), nondet(nondet_colls(t))
{
    null_words = uint32_t((types.size() + 63) / 64);
    uint32_t at = null_words;
    for (const auto& ty: types) {
        const Kind k = kind_of(ty.id);
        kinds.push_back(k);
        bytes_order.push_back(k == Kind::string && ty.id != TypeId::bpchar && ty.id != TypeId::array &&
                              ty.id != TypeId::record && ty.id != TypeId::jsonb && !is_reg(ty.id) &&
                              ty.id != TypeId::range && ty.id != TypeId::multirange &&
                              ty.id != TypeId::tsvector && ty.id != TypeId::tsquery &&   // FTS1: their keys' order
                              !is_bitstring(ty.id) &&                                     // PB3: bitcmp's
                              (ty.coll == 0 || ty.coll == CollIndeterminate || collation_desc(ty.coll).bytes_order()));
        slot.push_back(at);
        at += k == Kind::numeric ? 3 : 1;
        strings += k == Kind::string;
    }
    stride = std::max<uint32_t>(at, 1);
}

// ---- Rows

struct Rows::Batch {
    lw::WritCtr doc;
    lw::TypedArray<uint64_t>* words{};
    lw::ObjectArray* table{};
    std::vector<std::string_view> texts;   // the table's strings, views into the document
    std::vector<uint32_t> interned;        // open addressing: a text's index + 1, 0 empty
    uint64_t imask{};
    uint32_t n{};

    // Interning: on while it pays, a hit in at least 1 of 8 of the first 512
    // lookups; a batch of distinct strings (keys, names) stores them as they come.
    bool interning{true};
    uint32_t lookups{}, hits{};

    Expected<uint32_t> add(std::string_view s)
    {
        auto& arena = doc.arena();
        LOGOS_TRY(auto* str, lw::ArenaString::create(arena, s));
        lw::AnyVal v;
        v.set_ref(str);
        LOGOS_TRY_VOID(table->push_back(v, arena));
        texts.push_back(str->view());
        return uint32_t(texts.size() - 1);
    }

    Expected<uint32_t> intern(std::string_view s)
    {
        if (!interning) {
            return add(s);
        }
        if (lookups == 512 && hits * 8 < lookups) {
            interning = false;
            interned = {};
            return add(s);
        }
        lookups++;
        if (texts.size() * 2 >= interned.size()) {
            const size_t cap = std::max<size_t>(64, interned.size() * 2);
            interned.assign(cap, 0);
            imask = cap - 1;
            for (uint32_t i = 0; i < texts.size(); i++) {
                size_t at = text_hash(texts[i]) & imask;
                while (interned[at]) at = (at + 1) & imask;
                interned[at] = i + 1;
            }
        }
        size_t at = text_hash(s) & imask;
        while (uint32_t e = interned[at]) {
            if (texts[e - 1] == s) {
                hits++;
                return e - 1;
            }
            at = (at + 1) & imask;
        }
        LOGOS_TRY(uint32_t idx, add(s));
        interned[at] = idx + 1;
        return idx;
    }
};

Rows::Rows() = default;
Rows::Rows(std::span<const SqlType> types): layout_(types)
{
    const size_t per = std::bit_floor(std::max<size_t>(BATCH_WORDS / layout_.stride, 64));
    shift_ = uint32_t(std::countr_zero(per));
}
Rows::Rows(Rows&&) noexcept = default;
Rows& Rows::operator=(Rows&&) noexcept = default;
Rows::~Rows() = default;

Expected<Rows::Batch*> Rows::batch_for_append()
{
    const uint32_t per = uint32_t(1) << shift_;
    if (!batches_.empty() && batches_.back()->n < per) {
        return batches_.back().get();
    }
    auto b = std::make_unique<Batch>();
    // The first batch starts small and grows (a work table of a row, a
    // subquery's few values); the next ones are made whole.
    const size_t rows = batches_.empty() ? std::min<size_t>(per, 16) : per;
    const size_t words = rows * layout_.stride;
    const size_t table = layout_.strings ? rows * layout_.strings : 0;
    // Pooled: a batch's document costs no malloc once the thread's pool is warm.
    LOGOS_TRY(b->doc, lw::make_pooled_doc(256 + words * 8 + table * 8 + table * 16));
    auto& arena = b->doc.arena();
    LOGOS_TRY(auto* root, lw::ObjectArray::create(arena, 2));
    LOGOS_TRY(b->words, lw::TypedArray<uint64_t>::create(arena, words));
    LOGOS_TRY(b->table, lw::ObjectArray::create(arena, std::max<size_t>(table, 1)));
    lw::AnyVal wv, tv, rv;
    wv.set_ref(b->words);
    tv.set_ref(b->table);
    LOGOS_TRY_VOID(root->push_back(wv, arena));
    LOGOS_TRY_VOID(root->push_back(tv, arena));
    rv.set_ref(root);
    b->doc.set_root(rv);
    batches_.push_back(std::move(b));
    return batches_.back().get();
}

Expected<uint32_t> Rows::append(RowRef a, RowRef b)
{
    LOGOS_TRY(Batch* bt, batch_for_append());
    const size_t k = layout_.arity();
    LOGOS_TRY(uint64_t* w, bt->words->extend_uninit(layout_.stride, bt->doc.arena()));
    for (uint32_t i = 0; i < layout_.null_words; i++) {
        w[i] = 0;
    }
    if (k == 0) {
        w[0] = 0;   // a row of no columns is one word
    }
    for (size_t c = 0; c < k; c++) {
        const Value& v = c < a.size() ? a[c] : b[c - a.size()];
        uint64_t* s = w + layout_.slot[c];
        const Kind kind = layout_.kinds[c];
        if (v.null) {
            w[c >> 6] |= uint64_t(1) << (c & 63);
            s[0] = 0;
            if (kind == Kind::numeric) {
                s[1] = s[2] = 0;
            }
            continue;
        }
        if (kind_of(v.type) != kind) [[unlikely]] {
            // A value of another kind than its column's: the binder's error.
            return make_error(ErrorCode::INVALID_ARGUMENT, "a value of type {} in a column of type {}", type_name(SqlType{v.type}),
                              type_name(layout_.types[c]));
        }
        switch (kind) {
            case Kind::boolean: s[0] = v.b; break;
            case Kind::integer: s[0] = uint64_t(v.i); break;
            case Kind::real: std::memcpy(s, &v.f, 8); break;
            case Kind::numeric: {
                // The scale, and above it the kind, the long form and its sign
                // (docs/sql-numeric-design.md, N4); a long value's digits in
                // the batch's table.
                s[2] = uint64_t(uint32_t(v.n.scale)) | uint64_t(v.n.kind) << 32 | uint64_t(v.n.is_long) << 40
                       | uint64_t(v.n.negative) << 41;
                if (v.n.is_long && v.n.kind == Numeric::Kind::finite) {
                    LOGOS_TRY(uint32_t idx, bt->intern(std::string_view(v.n.lng.bytes, v.n.lng.size)));
                    s[0] = idx;
                    s[1] = 0;
                    break;
                }
                const auto u = static_cast<unsigned __int128>(v.n.coef);
                s[0] = uint64_t(u);
                s[1] = uint64_t(u >> 64);
                break;
            }
            case Kind::string: {
                LOGOS_TRY(uint32_t idx, bt->intern(v.s));
                s[0] = idx;
                break;
            }
        }
    }
    bt->n++;
    return uint32_t(n_++);
}

const uint64_t* Rows::words(size_t i) const noexcept
{
    const Batch& b = batch(i);
    return b.words->data() + (i & ((size_t(1) << shift_) - 1)) * layout_.stride;
}

Value Rows::cell_of(const Batch& b, const uint64_t* w, size_t c) const noexcept
{
    const TypeId t = layout_.types[c].id;
    if (w[c >> 6] >> (c & 63) & 1) {
        return Value::null_of(t);
    }
    const uint64_t* s = w + layout_.slot[c];
    switch (layout_.kinds[c]) {
        case Kind::boolean: return Value::of_bool(s[0] != 0);
        case Kind::integer: return Value::of_int(t, int64_t(s[0]));
        case Kind::real: {
            double f;
            std::memcpy(&f, s, 8);
            return Value::of_float(t, f);
        }
        case Kind::numeric: {
            Numeric n;
            n.scale = int32_t(uint32_t(s[2]));
            n.kind = Numeric::Kind(uint8_t(s[2] >> 32));
            n.is_long = (s[2] >> 40) & 1;
            n.negative = (s[2] >> 41) & 1;
            if (n.is_long && n.kind == Numeric::Kind::finite) {
                const std::string_view d = b.texts[uint32_t(s[0])];
                n.lng = Numeric::Long{d.data(), uint32_t(d.size())};
            }
            else {
                n.coef = static_cast<__int128>((static_cast<unsigned __int128>(s[1]) << 64) | s[0]);
            }
            Value v = Value::of_numeric(n);
            v.type = t;   // numeric or interval
            return v;
        }
        case Kind::string: return Value::of_text(t, b.texts[uint32_t(s[0])]);
    }
    return Value::null_of(t);
}

void Rows::decode(size_t i, std::span<Value> out, size_t from) const noexcept
{
    const Batch& b = batch(i);
    const uint64_t* w = words(i);
    for (size_t c = 0; c < out.size(); c++) {
        out[c] = cell_of(b, w, from + c);
    }
}

Value Rows::cell(size_t i, size_t c) const noexcept
{
    return cell_of(batch(i), words(i), c);
}

bool Rows::cell_is(size_t i, size_t c, const Value& v) const noexcept
{
    const uint64_t* w = words(i);
    if (w[c >> 6] >> (c & 63) & 1) return false;
    const uint64_t* s = w + layout_.slot[c];
    switch (layout_.kinds[c]) {
        case Kind::boolean: return (s[0] != 0) == v.b;
        case Kind::integer: return s[0] == uint64_t(v.i);
        default: return same(cell_of(batch(i), w, c), v);
    }
}

Rows::CellOrder Rows::order(size_t a, size_t b, size_t c) const noexcept
{
    const Batch& ba = batch(a);
    const Batch& bb = batch(b);
    const uint64_t* wa = words(a);
    const uint64_t* wb = words(b);
    const int nulls = int(wa[c >> 6] >> (c & 63) & 1) | int(wb[c >> 6] >> (c & 63) & 1) << 1;
    if (nulls) return {nulls, 0};
    const uint64_t* sa = wa + layout_.slot[c];
    const uint64_t* sb = wb + layout_.slot[c];
    switch (layout_.kinds[c]) {
        case Kind::boolean:
        case Kind::integer: {
            if (layout_.types[c].id == TypeId::ubigint) {
                return {0, sa[0] < sb[0] ? -1 : sa[0] > sb[0]};
            }
            const auto x = int64_t(sa[0]), y = int64_t(sb[0]);
            return {0, x < y ? -1 : x > y};
        }
        case Kind::string:
            if (layout_.bytes_order[c]) {
                if (sa[0] == sb[0] && &ba == &bb) return {0, 0};   // one string of one batch
                const int r = ba.texts[uint32_t(sa[0])].compare(bb.texts[uint32_t(sb[0])]);
                return {0, r < 0 ? -1 : r > 0};
            }
            break;
        default: break;
    }
    return {0, compare(cell_of(ba, wa, c), cell_of(bb, wb, c), layout_.types[c].coll)};   // G15: a string's by its collation
}

bool Rows::same_as(size_t i, size_t from, RowRef key) const noexcept
{
    const Batch& b = batch(i);
    const uint64_t* w = words(i);
    for (size_t c = 0; c < key.size(); c++) {
        const Value v = cell_of(b, w, from + c);
        if (!layout_.nondet.empty() && from + c < layout_.nondet.size() && layout_.nondet[from + c]) [[unlikely]] {
            // G15b: equal under the collation
            if (v.null || key[c].null ? v.null != key[c].null : compare(v, key[c], layout_.nondet[from + c]) != 0) return false;
            continue;
        }
        if (!same(v, key[c])) return false;
    }
    return true;
}

void Rows::clear() noexcept
{
    batches_.clear();
    base_ = 0;
    n_ = 0;
}

void Rows::drop_before(size_t i) noexcept
{
    // A batch is whole when it is not the last one.
    size_t drop = 0;
    while (drop + 1 < batches_.size() && ((base_ + drop + 1) << shift_) <= i) drop++;
    if (drop) {
        batches_.erase(batches_.begin(), batches_.begin() + ptrdiff_t(drop));
        base_ += drop;
    }
}

size_t Rows::bytes() const noexcept
{
    size_t r = 0;
    for (const auto& b: batches_) {
        r += b->doc.arena().total_used();
    }
    return r;
}

// ---- RowIndex

void RowIndex::rehash(size_t buckets)
{
    heads_.assign(buckets, NONE);
    tails_.assign(buckets, NONE);
    mask_ = buckets - 1;
    for (uint32_t e = 0; e < rows_.size(); e++) {
        next_[e] = NONE;
        const size_t at = hashes_[e] & mask_;
        if (tails_[at] == NONE) heads_[at] = e;
        else next_[tails_[at]] = e;
        tails_[at] = e;
    }
}

void RowIndex::insert(uint64_t h, uint32_t row)
{
    const uint32_t e = uint32_t(rows_.size());
    rows_.push_back(row);
    hashes_.push_back(h);
    next_.push_back(NONE);
    if (rows_.size() * 2 > heads_.size()) {
        rehash(std::max<size_t>(64, heads_.size() * 2));
        return;
    }
    const size_t at = h & mask_;
    if (tails_[at] == NONE) heads_[at] = e;
    else next_[tails_[at]] = e;
    tails_[at] = e;
}

void RowIndex::clear() noexcept
{
    heads_.clear();
    tails_.clear();
    next_.clear();
    rows_.clear();
    hashes_.clear();
    mask_ = 0;
}

// ---- RowSet

int64_t RowSet::find(RowRef r) const noexcept
{
    int64_t found = -1;
    index_.each(hash(r), [&](uint32_t row) {
        if (rows_.same_as(row, 0, r)) {
            found = row;
            return false;
        }
        return true;
    });
    return found;
}

Expected<std::pair<uint32_t, bool>> RowSet::find_or_insert(RowRef r)
{
    const uint64_t h = hash(r);
    int64_t found = -1;
    index_.each(h, [&](uint32_t row) {
        if (rows_.same_as(row, 0, r)) {
            found = row;
            return false;
        }
        return true;
    });
    if (found >= 0) {
        return std::pair{uint32_t(found), false};
    }
    LOGOS_TRY(uint32_t row, rows_.append(r));
    index_.insert(h, row);
    return std::pair{row, true};
}

Expected<bool> RowSet::insert(RowRef r)
{
    LOGOS_TRY(auto p, find_or_insert(r));
    return p.second;
}

}
