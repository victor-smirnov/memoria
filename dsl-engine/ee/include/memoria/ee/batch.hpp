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

// Batches as Writ documents (docs/sql-engine-design.md, 5.3): a prototype of
// the two formats, rows and columns, for the measures of 5.4.
//
// A batch is a sealed, consolidated Z-set of one layout in its own Writ
// document: the weights (`TypedArray<i64>`), the tuples (rows: one
// `TypedArray<u8>` of `count × stride` bytes; columns: a `TypedArray` per
// column) and the value table (`ObjectArray` of the batch's variable-size
// values, each once). A variable-size cell is a `VarRef`: the value's index in
// the table and its hash, so the bytes of a tuple are position-independent and
// a copy of the document (`compactify`) is a copy of plain arrays and the
// table. Every slot of this prototype is 8 bytes (i64, f64, VarRef); nulls and
// narrower datatypes come with the layouts of 5.3.

#pragma once

#include <memoria/core/error.hpp>

#include <logos/writ/document.hpp>

#include <cstdint>
#include <cstring>
#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace memoria::ee {

namespace lw = logos::writ;

enum class Phys: uint8_t { i64, f64, var };
enum class Format: uint8_t { rows, columns };

struct BatchLayout {
    std::vector<Phys> cols;
    uint32_t stride{};
    explicit BatchLayout(std::vector<Phys> c): cols(std::move(c)), stride(uint32_t(cols.size() * 8)) {}
    size_t arity() const noexcept { return cols.size(); }
};

struct VarRef {
    uint32_t index;
    uint32_t hash;
};

inline uint64_t slot_of(VarRef v) noexcept { return uint64_t(v.index) | (uint64_t(v.hash) << 32); }
inline VarRef var_of(uint64_t s) noexcept { return VarRef{uint32_t(s), uint32_t(s >> 32)}; }

uint32_t hash_text(std::string_view s) noexcept;
inline uint64_t mix64(uint64_t x) noexcept
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

// Counters of the comparisons of variable-size values across batches.
struct VarStats {
    uint64_t equal_calls{};
    uint64_t decided_by_hash{};
};
inline VarStats var_stats;

class Batch {
public:
    Batch() = default;

    size_t size() const noexcept { return n_; }
    Format format() const noexcept { return fmt_; }
    const BatchLayout& layout() const noexcept { return *layout_; }

    // A cell's 8 bytes: an i64, an f64's bits, a VarRef.
    uint64_t slot(size_t row, size_t col) const noexcept
    {
        if (fmt_ == Format::rows) {
            uint64_t v;
            std::memcpy(&v, rows_ + row * layout_->stride + col * 8, 8);
            return v;
        }
        return cols_[col][row];
    }
    const uint64_t* row_ptr(size_t row) const noexcept { return reinterpret_cast<const uint64_t*>(rows_ + row * layout_->stride); }
    const uint64_t* column(size_t col) const noexcept { return cols_[col]; }
    int64_t weight(size_t row) const noexcept { return weights_[row]; }
    std::string_view text(uint32_t index) const noexcept;
    size_t values() const noexcept;

    // Variable-size equality across two batches: the hash first.
    static bool var_equal(const Batch& a, uint64_t sa, const Batch& b, uint64_t sb) noexcept
    {
        var_stats.equal_calls++;
        if (var_of(sa).hash != var_of(sb).hash) {
            var_stats.decided_by_hash++;
            return false;
        }
        return a.text(var_of(sa).index) == b.text(var_of(sb).index);
    }

    const lw::WritCtr& doc() const noexcept { return doc_; }
    size_t bytes() const noexcept;

    // The document compacted (`compactify`); the batch over the copy.
    Expected<Batch> compacted() const;

private:
    friend class BatchBuilder;
    friend Expected<Batch> merge(const Batch&, const Batch&);
    void bind();

    lw::WritCtr doc_;
    const BatchLayout* layout_{};
    Format fmt_{};
    size_t n_{};
    const uint8_t* rows_{};
    std::vector<const uint64_t*> cols_;
    const int64_t* weights_{};
    const void* values_{};
};

// Tuples in, a sealed batch out: sorted by all columns (a variable-size value
// by its text), equal tuples' weights summed, zero weights dropped.
class BatchBuilder {
public:
    BatchBuilder(const BatchLayout& layout, Format fmt): layout_(&layout), fmt_(fmt) {}

    // `cells`: an i64, an f64's bits, or (for a var column) an index of `intern`.
    void append(std::span<const uint64_t> cells, int64_t weight = 1)
    {
        slots_.insert(slots_.end(), cells.begin(), cells.end());
        weights_.push_back(weight);
    }
    uint64_t intern(std::string_view s);

    size_t size() const noexcept { return weights_.size(); }
    Expected<Batch> seal();
    void clear();

private:
    friend Expected<Batch> merge(const Batch&, const Batch&);
    static Expected<Batch> write(const BatchLayout& layout, Format fmt, std::span<const uint64_t> slots,
                                 std::span<const int64_t> weights, std::span<const std::string_view> values);

    const BatchLayout* layout_;
    Format fmt_;
    std::vector<uint64_t> slots_;
    std::vector<int64_t> weights_;
    std::deque<std::string> texts_;
    std::vector<std::string_view> values_;
    std::unordered_map<std::string_view, uint32_t> ids_;
};

// Two sealed batches of one layout and format into one, consolidated.
Expected<Batch> merge(const Batch& a, const Batch& b);

// A hash index of a batch's column: row chains by the column's hash.
class ColumnIndex {
public:
    ColumnIndex(const Batch& b, size_t col);

    template <typename Fn>
    void lookup(uint64_t hash, Fn&& fn) const
    {
        for (uint32_t r = heads_[hash & mask_]; r != NONE; r = next_[r]) {
            fn(r);
        }
    }
    static uint64_t hash_slot(Phys p, uint64_t s) noexcept { return p == Phys::var ? mix64(var_of(s).hash) : mix64(s); }

private:
    static constexpr uint32_t NONE = ~uint32_t{0};
    std::vector<uint32_t> heads_, next_;
    uint64_t mask_{};
};

}
