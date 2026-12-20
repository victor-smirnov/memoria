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
        case TypeId::date: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: case TypeId::oid: case TypeId::xid:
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

namespace {

// The header's end (the count's offset), the shape read; 0: not an array's header.
size_t read_header(std::string_view b, ArrayShape* shape) noexcept
{
    if (b.size() < Header) return 0;
    if (!(uint8_t(b[0]) & ArrayShapedBit)) return 1;
    if (b.size() < 2) return 0;
    const int nd = uint8_t(b[1]);
    if (nd < 1 || nd > MaxArrayDims) return 0;
    const size_t at = 2 + size_t(nd) * 8;
    if (b.size() < at + 4) return 0;
    if (shape) {
        shape->ndim = nd;
        for (int d = 0; d < nd; d++) {
            shape->dims[d] = load<uint32_t>(b.data() + 2 + d * 4);
            shape->lbs[d] = load<int32_t>(b.data() + 2 + nd * 4 + d * 4);
        }
    }
    return at;
}

}

bool valid_array(std::string_view b) noexcept
{
    ArrayShape shape;
    const size_t at = read_header(b, &shape);
    if (!at) return false;
    const auto elem = uint8_t(uint8_t(b[0]) & ArrayElemMask);
    if (elem > uint8_t(TypeId::xid) || TypeId(elem) == TypeId::array) return false;   // xid: the last TypeId
    if ((uint8_t(b[0]) & ArrayVectorBit) && TypeId(elem) != TypeId::int2 && TypeId(elem) != TypeId::oid) return false;
    const uint32_t n = load<uint32_t>(b.data() + at);
    if (at != 1) {
        // A shape: canonical (not P1's), its count n, within the limits.
        if (shape.plain()) return false;
        uint64_t c = 1;
        for (int d = 0; d < shape.ndim; d++) {
            if (!shape.dims[d]) return false;
            c *= shape.dims[d];
            if (c > MaxArrayItems) return false;
            if (int64_t(shape.lbs[d]) + int64_t(shape.dims[d]) - 1 > INT32_MAX) return false;
        }
        if (c != n) return false;
    }
    size_t pos = at + 4;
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
    if (b.size() < Header) [[unlikely]] return std::nullopt;
    if (!(uint8_t(b[0]) & ArrayShapedBit)) [[likely]] {
        return ArrayView(b, TypeId(uint8_t(b[0]) & ArrayElemMask), load<uint32_t>(b.data() + 1), Header);
    }
    const size_t at = read_header(b, nullptr);
    if (!at) return std::nullopt;
    return ArrayView(b, TypeId(uint8_t(b[0]) & ArrayElemMask), load<uint32_t>(b.data() + at), at + 4);
}

bool ArrayView::vector() const noexcept { return uint8_t(bytes_[0]) & ArrayVectorBit; }

std::optional<std::string> array_as_vector(std::string_view bytes)
{
    auto a = ArrayView::of(bytes);
    if (!a || (a->elem() != TypeId::int2 && a->elem() != TypeId::oid) || a->ndim() > 1) return std::nullopt;
    for (Value v: *a) {
        if (v.null) return std::nullopt;
    }
    ArrayShape s;
    if (a->size()) s.ndim = 1, s.dims[0] = uint32_t(a->size()), s.lbs[0] = 0;
    std::string out = reshape_array(bytes, s);
    out[0] = char(uint8_t(out[0]) | ArrayVectorBit);
    return out;
}

std::string vector_as_array(std::string_view bytes)
{
    std::string out(bytes);
    if (!out.empty()) out[0] = char(uint8_t(out[0]) & ~ArrayVectorBit);
    return out;
}

ArrayShape ArrayView::shape() const noexcept
{
    if (!shaped()) return ArrayShape::linear(n_);
    ArrayShape s;
    (void)read_header(bytes_, &s);
    return s;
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
    size_t pos = start_, next = 0;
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
    if (!has_shape_ || shape_.plain() || n_ == 0) return std::move(out_);
    return reshape_array(out_, shape_);
}

std::string reshape_array(std::string_view bytes, const ArrayShape& s)
{
    auto a = ArrayView::of(bytes);
    std::string out;
    const auto elems = a ? a->elements() : std::string_view();
    const auto elem = a ? a->elem() : TypeId::text;
    const uint32_t n = a ? uint32_t(a->size()) : 0;
    if (s.plain() || n == 0) {
        out.reserve(Header + elems.size());
        out.push_back(char(uint8_t(elem)));
        store<uint32_t>(out, n);
    }
    else {
        out.reserve(2 + size_t(s.ndim) * 8 + 4 + elems.size());
        out.push_back(char(uint8_t(elem) | ArrayShapedBit));
        out.push_back(char(s.ndim));
        for (int d = 0; d < s.ndim; d++) store<uint32_t>(out, s.dims[d]);
        for (int d = 0; d < s.ndim; d++) store<int32_t>(out, s.lbs[d]);
        store<uint32_t>(out, n);
    }
    out.append(elems);
    return out;
}

std::optional<Value> array_element(const ArrayView& a, std::span<const int64_t> idx) noexcept
{
    if (!a.shaped()) [[likely]] {
        if (idx.size() != 1 || idx[0] < 1 || uint64_t(idx[0]) > a.size()) return std::nullopt;
        return a[size_t(idx[0] - 1)];
    }
    const ArrayShape s = a.shape();
    if (int(idx.size()) != s.ndim) return std::nullopt;
    size_t off = 0;
    for (int d = 0; d < s.ndim; d++) {
        const int64_t k = idx[d] - s.lbs[d];
        if (k < 0 || k >= int64_t(s.dims[d])) return std::nullopt;
        off = off * s.dims[d] + size_t(k);
    }
    return a[off];
}

std::string array_slice(const ArrayView& a, std::span<const int64_t> lo, std::span<const int64_t> hi)
{
    const ArrayShape s = a.shape();
    ArrayBuilder b(a.elem());
    if (s.ndim == 0 || int(lo.size()) > s.ndim) return std::move(b).finish();
    int64_t from[MaxArrayDims], to[MaxArrayDims];
    ArrayShape r;
    r.ndim = s.ndim;
    for (int d = 0; d < s.ndim; d++) {
        const int64_t lb = s.lbs[d], ub = lb + int64_t(s.dims[d]) - 1;
        from[d] = size_t(d) < lo.size() ? std::max(lo[d], lb) : lb;
        to[d] = size_t(d) < hi.size() ? std::min(hi[d], ub) : ub;
        if (from[d] > to[d]) return std::move(b).finish();
        r.dims[d] = uint32_t(to[d] - from[d] + 1);
        r.lbs[d] = 1;
    }
    int64_t at[MaxArrayDims];
    for (int d = 0; d < s.ndim; d++) at[d] = s.lbs[d];
    for (Value v: a) {
        bool in = true;
        for (int d = 0; d < s.ndim && in; d++) in = at[d] >= from[d] && at[d] <= to[d];
        if (in) b.push(v);
        for (int d = s.ndim - 1; d >= 0; d--) {
            if (++at[d] < s.lbs[d] + int64_t(s.dims[d])) break;
            at[d] = s.lbs[d];
        }
    }
    b.set_shape(r);
    return std::move(b).finish();
}

Expected<std::string> concat_arrays(std::string_view x, std::string_view y)
{
    auto a = ArrayView::of(x), b = ArrayView::of(y);
    if (!a || !b) return sql_error("XX000", "not an array's bytes");
    if (b->size() == 0) return std::string(x);
    if (a->size() == 0) return std::string(y);
    const ArrayShape p = a->shape(), q = b->shape();
    ArrayShape r;
    auto incompatible = [](std::string detail) {
        return sql_error_detail("2202E", "cannot concatenate incompatible arrays", std::move(detail));
    };
    if (p.ndim == q.ndim) {
        for (int d = 1; d < p.ndim; d++) {
            if (p.dims[d] != q.dims[d] || p.lbs[d] != q.lbs[d]) {
                return incompatible("Arrays with differing element dimensions are not compatible for concatenation.");
            }
        }
        r = p;
        r.dims[0] = p.dims[0] + q.dims[0];
    }
    else if (p.ndim == q.ndim - 1 || p.ndim == q.ndim + 1) {
        const bool left_outer = p.ndim > q.ndim;
        const ArrayShape& outer = left_outer ? p : q;
        const ArrayShape& inner = left_outer ? q : p;
        r = outer;
        r.dims[0] += 1;
        for (int d = 0; d < inner.ndim; d++) {
            if (inner.dims[d] != outer.dims[d + 1] || inner.lbs[d] != outer.lbs[d + 1]) {
                return incompatible("Arrays with differing dimensions are not compatible for concatenation.");
            }
        }
    }
    else {
        return incompatible(std::format("Arrays of {} and {} dimensions are not compatible for concatenation.", p.ndim, q.ndim));
    }
    if (uint64_t(a->size()) + b->size() > MaxArrayItems) {
        return sql_error("54000", std::format("array size exceeds the maximum allowed ({})", MaxArrayItems));
    }
    std::string out;
    out.push_back(char(uint8_t(a->elem())));
    store<uint32_t>(out, uint32_t(a->size() + b->size()));
    out.append(a->elements());
    out.append(b->elements());
    return reshape_array(out, r);
}

Expected<std::string> push_array(std::string_view bytes, const Value& v, bool front)
{
    auto a = ArrayView::of(bytes);
    if (!a) return sql_error("XX000", "not an array's bytes");
    if (a->ndim() > 1) return sql_error("22000", "argument must be empty or one-dimensional array");
    ArrayShape s = a->shape();
    if (s.ndim == 1 && (front ? s.lbs[0] == INT32_MIN : int64_t(s.lbs[0]) + s.dims[0] > INT32_MAX)) {
        return sql_error("22003", "integer out of range");
    }
    ArrayBuilder b(a->elem());
    if (front) b.push(v);
    for (Value w: *a) b.push(w);
    if (!front) b.push(v);
    if (s.ndim == 0) s = ArrayShape::linear(1);
    else s.dims[0]++;
    b.set_shape(s);
    return std::move(b).finish();
}

Expected<std::string> stack_arrays(TypeId elem, std::span<const Value> subs)
{
    const auto mismatch = [] {
        return sql_error("2202E", "multidimensional arrays must have array expressions with matching dimensions");
    };
    bool empty = false, full = false;
    ArrayShape first;
    size_t n = 0;
    for (const auto& v: subs) {
        auto a = v.null ? std::nullopt : ArrayView::of(v.s);
        if (!a || a->size() == 0) {
            empty = true;
            continue;
        }
        const ArrayShape s = a->shape();
        if (!full) first = s;
        else if (!(s == first)) return mismatch();
        full = true;
        n += a->size();
    }
    if (!full) return empty_array(elem);
    if (empty) return mismatch();
    if (first.ndim + 1 > MaxArrayDims) {
        return sql_error("54000", std::format("number of array dimensions ({}) exceeds the maximum allowed ({})", first.ndim + 1, MaxArrayDims));
    }
    if (n > MaxArrayItems) return sql_error("54000", std::format("array size exceeds the maximum allowed ({})", MaxArrayItems));
    ArrayShape r;
    r.ndim = first.ndim + 1;
    r.dims[0] = uint32_t(subs.size());
    r.lbs[0] = 1;
    for (int d = 0; d < first.ndim; d++) r.dims[d + 1] = first.dims[d], r.lbs[d + 1] = first.lbs[d];
    std::string out;
    out.push_back(char(uint8_t(elem)));
    store<uint32_t>(out, uint32_t(n));
    for (const auto& v: subs) out.append(ArrayView::of(v.s)->elements());
    return reshape_array(out, r);
}

Expected<std::optional<std::string>> assign_array(const Value& base, TypeId elem, bool slice, std::span<const int64_t> lo,
                                                  std::span<const int64_t> hi, const Value& v)
{
    std::optional<ArrayView> a;
    if (!base.null) a = ArrayView::of(base.s);
    const ArrayShape S = a ? a->shape() : ArrayShape{};
    const int k = int(lo.size());
    const auto out_of_range = [] { return sql_error("2202E", "array subscript out of range"); };
    const auto wrong_count = [] { return sql_error("2202E", "wrong number of array subscripts"); };
    if (k > MaxArrayDims) {
        return sql_error("54000", std::format("number of array dimensions ({}) exceeds the maximum allowed ({})", k, MaxArrayDims));
    }
    for (int d = 0; d < k; d++) {
        if (!slice && lo[d] == ArrayNoBound) return sql_error("22004", "array subscript in assignment must not be null");
    }
    if (slice && v.null) return std::optional<std::string>();   // the array kept
    std::vector<Value> src;
    if (slice) {
        auto sv = ArrayView::of(v.s);
        if (sv) {
            src.reserve(sv->size());
            for (Value x: *sv) src.push_back(x);
        }
    }
    // The new shape and the region assigned.
    ArrayShape N;
    int64_t from[MaxArrayDims], to[MaxArrayDims];
    if (S.ndim == 0) {
        N.ndim = k;
        for (int d = 0; d < k; d++) {
            int64_t l = lo[d], h = slice ? hi[d] : lo[d];
            if (slice && (l == ArrayNoBound || h == ArrayNoBound)) {
                return sql_error_detail("2202E", "array slice subscript must provide both boundaries",
                                        "When assigning to a slice of an empty array value, slice boundaries must be fully specified.");
            }
            if (h < l) return sql_error("2202E", "upper bound cannot be less than lower bound");
            // ArrayCheckBounds': INT_MAX is not an upper bound.
            if (h >= INT32_MAX) return sql_error("54000", std::format("array upper bound is too large: {}", h));
            if (h - l + 1 > int64_t(MaxArrayItems)) return sql_error("54000", std::format("array size exceeds the maximum allowed ({})", MaxArrayItems));
            from[d] = l, to[d] = h;
            N.dims[d] = uint32_t(h - l + 1);
            N.lbs[d] = int32_t(l);
        }
    }
    else {
        if (slice ? S.ndim < k : S.ndim != k) return wrong_count();
        N = S;
        for (int d = 0; d < S.ndim; d++) {
            const int64_t lb = S.lbs[d], ub = lb + int64_t(S.dims[d]) - 1;
            int64_t l = d < k ? lo[d] : lb, h = d < k ? (slice ? hi[d] : lo[d]) : ub;
            if (l == ArrayNoBound) l = lb;
            if (h == ArrayNoBound) h = ub;
            if (slice && h < l) return sql_error("2202E", "upper bound cannot be less than lower bound");
            from[d] = l, to[d] = h;
            if (S.ndim == 1) {
                const int64_t nl = std::min(lb, l), nu = std::max(ub, h);
                if (nl < INT32_MIN || nu >= INT32_MAX) return sql_error("54000", std::format("array size exceeds the maximum allowed ({})", MaxArrayItems));
                N.lbs[0] = int32_t(nl);
                N.dims[0] = uint32_t(nu - nl + 1);
            }
            else if (l < lb || h > ub) {
                return out_of_range();
            }
        }
    }
    for (int d = 0; d < N.ndim; d++) {
        if (int64_t(N.lbs[d]) + N.dims[d] - 1 >= INT32_MAX) return sql_error("54000", std::format("array size exceeds the maximum allowed ({})", MaxArrayItems));
    }
    uint64_t total = 1, region = 1;
    for (int d = 0; d < N.ndim; d++) {
        total *= N.dims[d];
        region *= uint64_t(to[d] - from[d] + 1);
        if (total > MaxArrayItems) return sql_error("54000", std::format("array size exceeds the maximum allowed ({})", MaxArrayItems));
    }
    if (slice && src.size() < region) return sql_error("2202E", "source array too small");
    std::vector<Value> old;
    if (a) {
        old.reserve(a->size());
        for (Value x: *a) old.push_back(x);
    }
    ArrayBuilder b(elem);
    int64_t at[MaxArrayDims];
    for (int d = 0; d < N.ndim; d++) at[d] = N.lbs[d];
    size_t next = 0;
    for (uint64_t c = 0; c < total; c++) {
        bool in = true, inside_old = S.ndim > 0;
        size_t off = 0;
        for (int d = 0; d < N.ndim; d++) {
            in = in && at[d] >= from[d] && at[d] <= to[d];
            if (inside_old) {
                const int64_t r = at[d] - S.lbs[d];
                if (r < 0 || r >= int64_t(S.dims[d])) inside_old = false;
                else off = off * S.dims[d] + size_t(r);
            }
        }
        if (in) b.push(slice ? src[next++] : v);
        else if (inside_old) b.push(old[off]);
        else b.push(Value::null_of(elem));
        for (int d = N.ndim - 1; d >= 0; d--) {
            if (++at[d] < N.lbs[d] + int64_t(N.dims[d])) break;
            at[d] = N.lbs[d];
        }
    }
    b.set_shape(N);
    return std::optional<std::string>(std::move(b).finish());
}

Expected<void> array_agg_array_push(std::string& state, const Value& v)
{
    if (v.null) return sql_error("22004", "cannot accumulate null arrays");
    auto a = ArrayView::of(v.s);
    if (!a || a->size() == 0) return sql_error("2202E", "cannot accumulate empty arrays");
    const ArrayShape in = a->shape();
    if (state.empty()) {
        if (in.ndim + 1 > MaxArrayDims) {
            return sql_error("54000", std::format("number of array dimensions ({}) exceeds the maximum allowed ({})", in.ndim + 1, MaxArrayDims));
        }
        ArrayShape r;
        r.ndim = in.ndim + 1;
        r.dims[0] = 1;
        r.lbs[0] = 1;
        for (int d = 0; d < in.ndim; d++) r.dims[d + 1] = in.dims[d], r.lbs[d + 1] = in.lbs[d];
        state = reshape_array(v.s, r);
        return {};
    }
    ArrayShape cur;
    const size_t at = read_header(state, &cur);
    bool same = cur.ndim == in.ndim + 1;
    for (int d = 0; same && d < in.ndim; d++) same = cur.dims[d + 1] == in.dims[d] && cur.lbs[d + 1] == in.lbs[d];
    if (!same) return sql_error("2202E", "cannot accumulate arrays of different dimensionality");
    const uint64_t n = uint64_t(load<uint32_t>(state.data() + at)) + a->size();
    if (n > MaxArrayItems) return sql_error("54000", std::format("array size exceeds the maximum allowed ({})", MaxArrayItems));
    state.append(a->elements());
    const uint32_t d0 = cur.dims[0] + 1, nn = uint32_t(n);
    std::memcpy(state.data() + 2, &d0, 4);
    std::memcpy(state.data() + at, &nn, 4);
    return {};
}

std::string array_dims_text(const ArrayShape& s)
{
    std::string r;
    for (int d = 0; d < s.ndim; d++) r += std::format("[{}:{}]", s.lbs[d], int64_t(s.lbs[d]) + s.dims[d] - 1);
    return r;
}

Value ArrayBuilder::value(TextPool& pool) &&
{
    return Value::of_text(TypeId::array, pool.keep(std::move(*this).finish()));
}

std::string empty_array(TypeId elem)
{
    return ArrayBuilder(elem).finish();
}

namespace {

void format_element(std::string& r, const Value& v)
{
    if (v.null) {
        r += "NULL";
        return;
    }
    const std::string t = format(v).value_or("");
    bool quote = t.empty() || (t.size() == 4 && (t[0] == 'n' || t[0] == 'N') && (t[1] == 'u' || t[1] == 'U') &&
                               (t[2] == 'l' || t[2] == 'L') && (t[3] == 'l' || t[3] == 'L'));
    for (char c: t) quote |= c == '{' || c == '}' || c == ',' || c == '"' || c == '\\' || std::isspace(uint8_t(c));
    if (!quote) {
        r += t;
        return;
    }
    r += '"';
    for (char c: t) {
        if (c == '"' || c == '\\') r += '\\';
        r += c;
    }
    r += '"';
}

}

std::string format_array(std::string_view bytes)
{
    auto a = ArrayView::of(bytes);
    if (!a) return "?";
    if (a->vector()) [[unlikely]] {
        // int2vectorout's, oidvectorout's: the elements apart by spaces.
        std::string r;
        for (Value v: *a) {
            if (!r.empty()) r += ' ';
            r += format(v).value_or("");
        }
        return r;
    }
    if (!a->shaped()) [[likely]] {
        std::string r = "{";
        bool first = true;
        for (Value v: *a) {
            if (!first) r += ',';
            first = false;
            format_element(r, v);
        }
        return r + "}";
    }
    // G12: the bounds when one is not 1, then the braces by dimension (array_out's).
    const ArrayShape sh = a->shape();
    std::string r;
    for (int d = 0; d < sh.ndim; d++) {
        if (sh.lbs[d] != 1) {
            r = array_dims_text(sh) + "=";
            break;
        }
    }
    uint32_t at[MaxArrayDims]{};   // the index in each dimension
    for (int d = 0; d < sh.ndim; d++) r += '{';
    for (Value v: *a) {
        format_element(r, v);
        // Close the dimensions this element ends, open the next ones.
        int d = sh.ndim - 1;
        while (d >= 0 && ++at[d] == sh.dims[d]) {
            at[d] = 0;
            r += '}';
            d--;
        }
        if (d < 0) break;
        r += ',';
        for (int e = d + 1; e < sh.ndim; e++) r += '{';
    }
    return r;
}

Expected<Value> parse_array(std::string_view text, SqlType elem, TextPool& pool)
{
    // PostgreSQL's array_in (ReadArrayDimensions, ReadArrayStr) and its errors.
    auto malformed = [&](std::string_view why) {
        return sql_error_detail("22P02", std::format("malformed array literal: \"{}\"", text), why);
    };
    auto unexpected = [&](char c) { return malformed(std::format("Unexpected \"{}\" character.", c)); };
    const auto dims_error = [&] { return malformed("Multidimensional arrays must have sub-arrays with matching dimensions."); };
    size_t i = 0;
    auto skip = [&] {
        while (i < text.size() && std::isspace(uint8_t(text[i]))) i++;
    };
    // [lb:ub]... = : the dimensions given.
    int given = 0;
    int64_t given_lb[MaxArrayDims]{}, given_ub[MaxArrayDims]{};
    skip();
    while (i < text.size() && text[i] == '[') {
        i++;
        skip();
        auto number = [&](int64_t& out) -> bool {
            size_t b = i;
            if (i < text.size() && (text[i] == '-' || text[i] == '+')) i++;
            size_t digits = i;
            while (i < text.size() && std::isdigit(uint8_t(text[i]))) i++;
            if (i == digits) {
                i = b;
                return false;
            }
            int64_t v = 0;
            for (size_t k = digits; k < i; k++) {
                v = v * 10 + (text[k] - '0');
                if (v > int64_t(INT32_MAX) + 2) v = int64_t(INT32_MAX) + 2;
            }
            out = text[b] == '-' ? -v : v;
            return true;
        };
        if (given >= MaxArrayDims) {
            return sql_error("54000", std::format("number of array dimensions exceeds the maximum allowed ({})", MaxArrayDims));
        }
        int64_t lb = 1, ub = 0;
        if (!number(ub)) return malformed("\"[\" must introduce explicitly-specified array dimensions.");
        skip();
        if (i < text.size() && text[i] == ':') {
            i++;
            skip();
            lb = ub;
            if (!number(ub)) return malformed("Missing array dimension value.");
            skip();
        }
        if (i >= text.size() || text[i] != ']') return malformed("Missing \"]\" after array dimensions.");
        i++;
        if (lb < INT32_MIN || lb > INT32_MAX || ub < INT32_MIN || ub > INT32_MAX) {
            return sql_error("54000", "array bound is out of integer range");
        }
        if (ub < lb) return sql_error("2202E", "upper bound cannot be less than lower bound");
        // ArrayCheckBounds': INT_MAX is not an upper bound.
        if (ub == INT32_MAX) return sql_error("54000", std::format("array upper bound is too large: {}", ub));
        given_lb[given] = lb;
        given_ub[given] = ub;
        given++;
        skip();
    }
    if (given) {
        if (i >= text.size() || text[i] != '=') return malformed("Missing \"=\" after array dimensions.");
        i++;
        skip();
    }
    if (i >= text.size() || text[i] != '{') return malformed("Array value must start with \"{\" or dimension information.");
    ArrayBuilder b(elem.id);
    int ndim = 0, nest = 0;
    bool frozen = false, expect_delim = false;
    uint32_t dims[MaxArrayDims]{};
    bool dim_known[MaxArrayDims]{};
    uint32_t nelems[MaxArrayDims]{};
    while (true) {
        skip();
        if (i >= text.size()) return malformed("Unexpected end of input.");
        const char c = text[i];
        if (c == '{') {
            if (expect_delim) return unexpected('{');
            if (nest >= MaxArrayDims) {
                return sql_error("54000", std::format("number of array dimensions exceeds the maximum allowed ({})", MaxArrayDims));
            }
            nelems[nest] = 0;
            nest++;
            if (nest > ndim) {
                if (frozen) return dims_error();
                ndim = nest;
            }
            i++;
            continue;
        }
        if (c == '}') {
            if (nest == 0) return unexpected('}');
            if (nelems[nest - 1] > 0 && !expect_delim) return unexpected('}');
            nest--;
            frozen = true;
            if (!dim_known[nest]) dim_known[nest] = true, dims[nest] = nelems[nest];
            else if (nelems[nest] != dims[nest]) return dims_error();
            i++;
            if (nest == 0) break;
            nelems[nest - 1]++;
            expect_delim = true;
            continue;
        }
        if (c == ',') {
            if (!expect_delim) return unexpected(',');
            expect_delim = false;
            i++;
            continue;
        }
        // An element.
        if (expect_delim) return malformed("Unexpected array element.");
        std::string item;
        bool quoted = false, escaped = false;
        if (c == '"') {
            quoted = true;
            i++;
            while (i < text.size() && text[i] != '"') {
                if (text[i] == '\\' && i + 1 < text.size()) i++;
                item += text[i++];
            }
            if (i >= text.size()) return malformed("Unexpected end of input.");
            i++;
            // PostgreSQL 19's: after the quote only white space to a delimiter or a brace.
            size_t k = i;
            while (k < text.size() && std::isspace(uint8_t(text[k]))) k++;
            if (k >= text.size()) return malformed("Unexpected end of input.");
            if (text[k] != ',' && text[k] != '}' && text[k] != '{') return malformed("Incorrectly quoted array element.");
        }
        else {
            // Unquoted: to the delimiter or a brace, trailing white space dropped
            // (an escaped character kept).
            size_t keep = 0;
            while (i < text.size() && text[i] != ',' && text[i] != '}' && text[i] != '{') {
                if (text[i] == '"') return malformed("Incorrectly quoted array element.");
                if (text[i] == '\\' && i + 1 < text.size()) {
                    item += text[++i];
                    keep = item.size();
                    escaped = true;
                }
                else {
                    item += text[i];
                    if (!std::isspace(uint8_t(text[i]))) keep = item.size();
                }
                i++;
            }
            if (i < text.size() && text[i] == '{') return unexpected('{');
            item.resize(keep);
        }
        if (nest != ndim) return dims_error();
        frozen = true;
        if (!quoted && !escaped && item.size() == 4 && std::equal(item.begin(), item.end(), "NULL", [](char a, char z) { return std::toupper(uint8_t(a)) == z; })) {
            b.push(Value::null_of(elem.id));
        }
        else {
            LOGOS_TRY(auto v, parse_value(item, elem, pool));
            b.push(v);
        }
        if (b.size() > MaxArrayItems) {
            return sql_error("54000", std::format("array size exceeds the maximum allowed ({})", MaxArrayItems));
        }
        nelems[nest - 1]++;
        expect_delim = true;
    }
    skip();
    if (i != text.size()) return malformed("Junk after closing right brace.");
    ArrayShape sh;
    if (b.size() > 0) {
        sh.ndim = ndim;
        for (int d = 0; d < ndim; d++) sh.dims[d] = dims[d], sh.lbs[d] = 1;
    }
    if (given) {
        if (given != ndim && b.size() > 0) return malformed("Specified array dimensions do not match array contents.");
        for (int d = 0; d < given && b.size() > 0; d++) {
            if (given_ub[d] - given_lb[d] + 1 != int64_t(dims[d])) {
                return malformed("Specified array dimensions do not match array contents.");
            }
            sh.lbs[d] = int32_t(given_lb[d]);
        }
        if (b.size() == 0) {
            // '[1:0]={}' only: dimensions of no elements.
            for (int d = 0; d < given; d++) {
                if (given_ub[d] >= given_lb[d]) return malformed("Specified array dimensions do not match array contents.");
            }
        }
    }
    b.set_shape(sh);
    return std::move(b).value(pool);
}

int compare_arrays(std::string_view a, std::string_view b) noexcept
{
    return compare_arrays(a, b, 0);
}

int compare_arrays(std::string_view a, std::string_view b, uint16_t coll) noexcept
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
        if (int c = coll ? compare(u, v, coll) : compare(u, v)) return c;
    }
    if (x->size() != y->size()) return x->size() < y->size() ? -1 : 1;
    if (!x->shaped() && !y->shaped()) [[likely]] return 0;
    // G12: then the shapes (array_cmp's: ndim, each dimension's length and lower bound).
    const ArrayShape p = x->shape(), q = y->shape();
    if (p.ndim != q.ndim) return p.ndim < q.ndim ? -1 : 1;
    for (int d = 0; d < p.ndim; d++) {
        if (p.dims[d] != q.dims[d]) return p.dims[d] < q.dims[d] ? -1 : 1;
        if (p.lbs[d] != q.lbs[d]) return p.lbs[d] < q.lbs[d] ? -1 : 1;
    }
    return 0;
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
    b.set_shape(a->shape());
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
        case TypeId::xid: return 1011;   // PB5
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
        case TypeId::regprocedure: return 2207;
        case TypeId::regconfig: return 3735;
        case TypeId::regdictionary: return 3770;
        case TypeId::json: return 199;
        case TypeId::jsonb: return 3807;
        case TypeId::jsonpath: return 4073;
        case TypeId::uuid: return 2951;
        case TypeId::tsvector: return 3643;
        case TypeId::tsquery: return 3645;
        case TypeId::aclitem: return 1034;
        case TypeId::char_: return 1002;
        case TypeId::bit: return 1561;
        case TypeId::varbit: return 1563;
        default: return 0;
    }
}

std::optional<TypeId> elem_of_array_oid(uint32_t oid) noexcept
{
    for (TypeId t: {TypeId::boolean, TypeId::bytea, TypeId::int2, TypeId::int4, TypeId::text, TypeId::bpchar, TypeId::varchar,
                    TypeId::int8, TypeId::float4, TypeId::float8, TypeId::oid, TypeId::name, TypeId::date, TypeId::time,
                    TypeId::timestamp, TypeId::timestamptz, TypeId::interval, TypeId::numeric, TypeId::regclass,
                    TypeId::regproc, TypeId::regtype, TypeId::regnamespace, TypeId::regprocedure, TypeId::regconfig, TypeId::regdictionary, TypeId::json, TypeId::jsonb, TypeId::jsonpath, TypeId::tsvector, TypeId::tsquery, TypeId::uuid, TypeId::aclitem, TypeId::char_, TypeId::bit, TypeId::varbit, TypeId::xid}) {
        if (pg_array_oid(t) == oid) return t;
    }
    return std::nullopt;
}

}
