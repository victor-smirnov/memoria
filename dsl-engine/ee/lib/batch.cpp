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

#include <memoria/ee/batch.hpp>

#include <logos/writ/arena_string.hpp>
#include <logos/writ/clone.hpp>
#include <logos/writ/object_array.hpp>
#include <logos/writ/typed_array.hpp>

#include <algorithm>
#include <bit>
#include <numeric>

namespace memoria::ee {

namespace {

constexpr uint32_t NONE = ~uint32_t{0};

// An array of `n` elements copied from `src`: one allocation, no zeroing (Writ's
// W1/W2, Logos 0.172.1).
template <typename T>
Expected<lw::AnyVal> fill_array(lw::Arena& arena, const T* src, size_t n)
{
    LOGOS_TRY(auto* arr, lw::TypedArray<T>::create_from(arena, src, n));
    lw::AnyVal v;
    v.set_ref(arr);
    return v;
}

template <typename T>
const T* elements_of(lw::AnyVal v) noexcept
{
    return reinterpret_cast<const lw::TypedArray<T>*>(v.resolve())->data();
}

const lw::ObjectArray* object_array(lw::AnyVal v) noexcept
{
    return reinterpret_cast<const lw::ObjectArray*>(v.resolve());
}

int compare_slot(Phys p, uint64_t a, uint64_t b, std::string_view ta, std::string_view tb) noexcept
{
    switch (p) {
        case Phys::i64: {
            const auto x = int64_t(a), y = int64_t(b);
            return x < y ? -1 : x > y;
        }
        case Phys::f64: {
            double x, y;
            std::memcpy(&x, &a, 8);
            std::memcpy(&y, &b, 8);
            // A total order for sorting: NaN after every number, equal to
            // NaN (M-R13: NaN broke std::sort's strict weak ordering).
            const bool nx = x != x, ny = y != y;
            if (nx || ny) {
                return nx == ny ? 0 : nx ? 1 : -1;
            }
            return x < y ? -1 : x > y;
        }
        case Phys::var: {
            const int c = ta.compare(tb);
            return c < 0 ? -1 : c > 0;
        }
    }
    return 0;
}

}

uint32_t hash_text(std::string_view s) noexcept
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned char c: s) {
        h = (h ^ c) * 0x100000001b3ull;
    }
    return uint32_t(mix64(h));
}

// ---- Batch

void Batch::bind()
{
    const auto* root = object_array(doc_.root());
    weights_ = elements_of<int64_t>(root->get(0));
    values_ = root->get(1).resolve();
    cols_.clear();
    rows_ = nullptr;
    if (fmt_ == Format::rows) {
        rows_ = elements_of<uint8_t>(root->get(2));
    }
    else {
        for (size_t c = 0; c < layout_->arity(); c++) {
            cols_.push_back(elements_of<uint64_t>(root->get(2 + c)));
        }
    }
}

std::string_view Batch::text(uint32_t index) const noexcept
{
    const auto v = static_cast<const lw::ObjectArray*>(values_)->get(index);
    return reinterpret_cast<const lw::ArenaString*>(v.resolve())->view();
}

size_t Batch::values() const noexcept
{
    return static_cast<const lw::ObjectArray*>(values_)->size();
}

size_t Batch::bytes() const noexcept
{
    return doc_.arena().total_used();
}

Expected<Batch> Batch::compacted() const
{
    LOGOS_TRY(auto copy, lw::compactify(doc_));
    Batch b;
    b.doc_ = std::move(copy);
    b.layout_ = layout_;
    b.fmt_ = fmt_;
    b.n_ = n_;
    b.bind();
    return b;
}

// ---- BatchBuilder

uint64_t BatchBuilder::intern(std::string_view s)
{
    auto it = ids_.find(s);
    if (it == ids_.end()) {
        const auto& t = texts_.emplace_back(s);
        it = ids_.emplace(t, uint32_t(values_.size())).first;
        values_.push_back(t);
    }
    return slot_of(VarRef{it->second, hash_text(s)});
}

void BatchBuilder::clear()
{
    slots_.clear();
    weights_.clear();
    texts_.clear();
    values_.clear();
    ids_.clear();
}

Expected<Batch> BatchBuilder::seal()
{
    const size_t k = layout_->arity();
    const size_t n = weights_.size();
    std::vector<uint32_t> idx(n);
    std::iota(idx.begin(), idx.end(), 0u);
    auto cmp = [&](uint32_t x, uint32_t y) {
        const uint64_t* a = slots_.data() + size_t(x) * k;
        const uint64_t* b = slots_.data() + size_t(y) * k;
        for (size_t c = 0; c < k; c++) {
            if (a[c] == b[c]) {
                continue;
            }
            const Phys p = layout_->cols[c];
            // Bits that differ may still compare equal (-0.0 and 0.0): the
            // next columns decide then (M-R13: the first such column did).
            const int r = compare_slot(p, a[c], b[c],
                                p == Phys::var ? values_[var_of(a[c]).index] : std::string_view{},
                                p == Phys::var ? values_[var_of(b[c]).index] : std::string_view{});
            if (r != 0) {
                return r < 0;
            }
        }
        return false;
    };
    std::sort(idx.begin(), idx.end(), cmp);

    // Consolidated: interned values make equal tuples equal slots.
    std::vector<uint64_t> out;
    std::vector<int64_t> w;
    out.reserve(n * k);
    w.reserve(n);
    for (size_t i = 0; i < n;) {
        const uint64_t* t = slots_.data() + size_t(idx[i]) * k;
        int64_t sum = 0;
        size_t j = i;
        for (; j < n && std::equal(t, t + k, slots_.data() + size_t(idx[j]) * k); j++) {
            sum += weights_[idx[j]];
        }
        if (sum != 0) {
            out.insert(out.end(), t, t + k);
            w.push_back(sum);
        }
        i = j;
    }
    auto r = write(*layout_, fmt_, out, w, values_);
    clear();
    return r;
}

Expected<Batch> BatchBuilder::write(const BatchLayout& layout, Format fmt, std::span<const uint64_t> slots,
                                    std::span<const int64_t> weights, std::span<const std::string_view> values)
{
    const size_t k = layout.arity();
    const size_t n = weights.size();
    size_t text_bytes = 0;
    for (auto v: values) {
        text_bytes += v.size() + 16;
    }
    const size_t estimate = 256 + n * (k * 8 + 8) + k * 64 + values.size() * 8 + text_bytes;
    LOGOS_TRY(auto doc, lw::WritCtr::make(estimate));
    auto& arena = doc.arena();

    LOGOS_TRY(auto* root, lw::ObjectArray::create(arena, 2 + (fmt == Format::rows ? 1 : k)));
    LOGOS_TRY(auto wv, fill_array<int64_t>(arena, weights.data(), n));
    LOGOS_TRY_VOID(root->push_back(wv, arena));

    LOGOS_TRY(auto* table, lw::ObjectArray::create(arena, std::max<size_t>(values.size(), 1)));
    for (auto v: values) {
        LOGOS_TRY(auto* s, lw::ArenaString::create(arena, v));
        lw::AnyVal sv;
        sv.set_ref(s);
        LOGOS_TRY_VOID(table->push_back(sv, arena));
    }
    lw::AnyVal tv;
    tv.set_ref(table);
    LOGOS_TRY_VOID(root->push_back(tv, arena));

    if (fmt == Format::rows) {
        LOGOS_TRY(auto rv, fill_array<uint64_t>(arena, slots.data(), n * k));
        LOGOS_TRY_VOID(root->push_back(rv, arena));
    }
    else {
        // Each column written once, in place: no buffer, no zeroing.
        for (size_t c = 0; c < k; c++) {
            LOGOS_TRY(auto* arr, lw::TypedArray<uint64_t>::create(arena, n ? 0 : 1));
            LOGOS_TRY(uint64_t* col, arr->extend_uninit(n, arena));
            for (size_t i = 0; i < n; i++) {
                col[i] = slots[i * k + c];
            }
            lw::AnyVal cv;
            cv.set_ref(arr);
            LOGOS_TRY_VOID(root->push_back(cv, arena));
        }
    }
    lw::AnyVal rootv;
    rootv.set_ref(root);
    doc.set_root(rootv);

    Batch b;
    b.doc_ = std::move(doc);
    b.layout_ = &layout;
    b.fmt_ = fmt;
    b.n_ = n;
    b.bind();
    return b;
}

// ---- merge

Expected<Batch> merge(const Batch& a, const Batch& b)
{
    const BatchLayout& layout = a.layout();
    const size_t k = layout.arity();
    std::vector<uint32_t> map_a(a.values(), NONE), map_b(b.values(), NONE);
    std::vector<std::string_view> values;
    std::unordered_map<std::string_view, uint32_t> ids;
    auto remap = [&](const Batch& from, std::vector<uint32_t>& map, uint64_t s) {
        const VarRef v = var_of(s);
        uint32_t& m = map[v.index];
        if (m == NONE) {
            const auto t = from.text(v.index);
            auto [it, fresh] = ids.emplace(t, uint32_t(values.size()));
            if (fresh) {
                values.push_back(t);
            }
            m = it->second;
        }
        return slot_of(VarRef{m, v.hash});
    };

    std::vector<uint64_t> out;
    std::vector<int64_t> w;
    out.reserve((a.size() + b.size()) * k);
    w.reserve(a.size() + b.size());
    std::vector<uint64_t> t(k);   // any number of columns (M-R13: 64 on the stack)
    auto emit = [&](const Batch& from, std::vector<uint32_t>& map, size_t r, int64_t weight) {
        if (weight == 0) {
            return;
        }
        for (size_t c = 0; c < k; c++) {
            const uint64_t s = from.slot(r, c);
            t[c] = layout.cols[c] == Phys::var ? remap(from, map, s) : s;
        }
        out.insert(out.end(), t.begin(), t.end());
        w.push_back(weight);
    };
    auto cmp = [&](size_t i, size_t j) {
        for (size_t c = 0; c < k; c++) {
            const Phys p = layout.cols[c];
            const uint64_t x = a.slot(i, c), y = b.slot(j, c);
            if (p != Phys::var && x == y) {
                continue;
            }
            const int r = compare_slot(p, x, y, p == Phys::var ? a.text(var_of(x).index) : std::string_view{},
                                       p == Phys::var ? b.text(var_of(y).index) : std::string_view{});
            if (r) {
                return r;
            }
        }
        return 0;
    };
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        const int c = cmp(i, j);
        if (c < 0) {
            emit(a, map_a, i, a.weight(i));
            i++;
        }
        else if (c > 0) {
            emit(b, map_b, j, b.weight(j));
            j++;
        }
        else {
            emit(a, map_a, i, a.weight(i) + b.weight(j));
            i++;
            j++;
        }
    }
    for (; i < a.size(); i++) {
        emit(a, map_a, i, a.weight(i));
    }
    for (; j < b.size(); j++) {
        emit(b, map_b, j, b.weight(j));
    }
    return BatchBuilder::write(layout, a.format(), out, w, values);
}

// ---- ColumnIndex

ColumnIndex::ColumnIndex(const Batch& b, size_t col)
{
    const size_t n = b.size();
    const size_t cap = std::bit_ceil(std::max<size_t>(n * 2, 16));
    heads_.assign(cap, NONE);
    next_.resize(n);
    mask_ = cap - 1;
    const Phys p = b.layout().cols[col];
    for (uint32_t r = 0; r < n; r++) {
        const uint64_t h = hash_slot(p, b.slot(r, col)) & mask_;
        next_[r] = heads_[h];
        heads_[h] = r;
    }
}

}
