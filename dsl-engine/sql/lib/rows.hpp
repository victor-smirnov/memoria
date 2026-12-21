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

// The executor's intermediates as Writ batches (docs/sql-engine-design.md,
// 6.3): `Rows`, a materialized bag of rows of one layout in a sequence of Writ
// documents, and `RowIndex`, a hash index of its row numbers.

#pragma once

#include <memoria/sql/value.hpp>

#include <memoria/core/error.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace memoria::sql {

using Row = std::vector<Value>;
using RowRef = std::span<const Value>;

// The hash of a row's values (equal under `same`, equal hashes).
uint64_t hash_values(RowRef r) noexcept;
// G15b: so, a string column of a nondeterministic collation (colls[c] its
// id, else 0) hashed by its sort key (its equal strings', equal hashes).
uint64_t hash_values(RowRef r, std::span<const uint16_t> colls) noexcept;
// The ids of a key's nondeterministic collations (empty: none, the bytes').
std::vector<uint16_t> nondet_colls(std::span<const SqlType> types);

// A row of a plan's column types as 64-bit words: the null bitmap (a word per
// 64 columns), then a slot per column: one word (boolean, the integers, the
// floats as f64, a string's index in its batch's value table), three for
// numeric (the coefficient's halves and the scale).
struct RowLayout {
    enum class Kind: uint8_t { boolean, integer, real, numeric, string };

    std::vector<SqlType> types;
    std::vector<Kind> kinds;
    std::vector<uint32_t> slot;   // a column's first word in its row
    // A string column ordered by its bytes: not a bpchar's, an array's, a
    // record's or a reg type's (their order is compare()'s).
    std::vector<uint8_t> bytes_order;
    std::vector<uint16_t> nondet;   // G15b: nondet_colls(types)
    uint32_t null_words{};
    uint32_t stride{};            // the words of a row
    uint32_t strings{};           // the string columns

    RowLayout() = default;
    explicit RowLayout(std::span<const SqlType> t);
    size_t arity() const noexcept { return types.size(); }
};

// A materialization: rows appended, numbered from 0, decoded into `Value`s
// whose strings are views into the batches (valid while the `Rows` lives and
// is not cleared). Each batch is a Writ document of a fixed number of rows
// (about 64 KB of words): the words in a `TypedArray<u64>`, the strings in an
// `ObjectArray` of `ArenaString`s, each once while interning pays (a hit in 1
// of 8 of the first 512).
class Rows {
public:
    Rows();
    explicit Rows(std::span<const SqlType> types);
    Rows(Rows&&) noexcept;
    Rows& operator=(Rows&&) noexcept;
    ~Rows();

    // A row of `arity()` values: `a` then `b` (a row and its keys); its number.
    Expected<uint32_t> append(RowRef a, RowRef b = {});

    size_t size() const noexcept { return n_; }
    bool empty() const noexcept { return n_ == 0; }
    size_t arity() const noexcept { return layout_.arity(); }
    const RowLayout& layout() const noexcept { return layout_; }

    // Columns [from, from + out.size()) of row i.
    void decode(size_t i, std::span<Value> out, size_t from = 0) const noexcept;
    Value cell(size_t i, size_t c) const noexcept;
    // The order of column c of rows a and b as `compare` gives it, from the
    // slots (no Value made but for numeric and char(n)); `nulls`: bit 0 when
    // a's cell is NULL, bit 1 when b's (then `cmp` is 0).
    struct CellOrder {
        int nulls;
        int cmp;
    };
    CellOrder order(size_t a, size_t b, size_t c) const noexcept;
    // `same` of columns [from, from + key.size()) of row i and `key`.
    bool same_as(size_t i, size_t from, RowRef key) const noexcept;

    // The words of row i: the null bitmap, then the slots (layout().slot);
    // valid while the row's batch lives (the JIT reads them, 9.1).
    const uint64_t* row_words(size_t i) const noexcept { return words(i); }
    // `same` of cell (i, c) and a non-null value of the column's type.
    bool cell_is(size_t i, size_t c, const Value& v) const noexcept;

    void clear() noexcept;
    // Releases the batches whose rows are all below row `i` (a queue: the
    // numbers of the other rows stay); such rows must not be read again.
    void drop_before(size_t i) noexcept;
    // The bytes of the batches' arenas.
    size_t bytes() const noexcept;

private:
    struct Batch;
    Expected<Batch*> batch_for_append();
    const uint64_t* words(size_t i) const noexcept;
    Value cell_of(const Batch& b, const uint64_t* w, size_t c) const noexcept;

    RowLayout layout_;
    const Batch& batch(size_t i) const noexcept { return *batches_[(i >> shift_) - base_]; }

    std::vector<std::unique_ptr<Batch>> batches_;
    size_t base_{};               // the batches dropped from the front
    uint32_t shift_{};
    size_t n_{};
};

// A hash index of row numbers: entries in insertion order, chained by hash;
// a probe sees the entries of a hash in the order they were inserted.
class RowIndex {
public:
    void insert(uint64_t h, uint32_t row);

    // fn(row) for each entry of hash h; stops when fn returns false (then false).
    template <typename Fn>
    bool each(uint64_t h, Fn&& fn) const
    {
        if (heads_.empty()) return true;
        for (uint32_t e = heads_[h & mask_]; e != NONE; e = next_[e]) {
            if (hashes_[e] == h && !fn(rows_[e])) return false;
        }
        return true;
    }

    size_t size() const noexcept { return rows_.size(); }
    void clear() noexcept;

    // A cursor over the entries of a hash (the JIT's runtime, 9.1): the first
    // entry of h's chain, the next one, NONE at the end; the caller checks
    // the entry's hash.
    static constexpr uint32_t NONE = ~uint32_t{0};
    uint32_t first(uint64_t h) const noexcept { return heads_.empty() ? NONE : heads_[h & mask_]; }
    uint32_t next(uint32_t e) const noexcept { return next_[e]; }
    uint64_t hash_at(uint32_t e) const noexcept { return hashes_[e]; }
    uint32_t row_at(uint32_t e) const noexcept { return rows_[e]; }

private:
    void rehash(size_t buckets);

    std::vector<uint32_t> heads_, tails_, next_, rows_;
    std::vector<uint64_t> hashes_;
    uint64_t mask_{};
};

// A set of rows (or keys): `Rows` and its `RowIndex`.
class RowSet {
public:
    RowSet() = default;
    explicit RowSet(std::span<const SqlType> types): rows_(types) {}

    // Whether `r` was absent (then it is added).
    Expected<bool> insert(RowRef r);
    // The number of the row equal to `r`, or -1.
    int64_t find(RowRef r) const noexcept;
    // Finds or adds; the row's number and whether it was added.
    Expected<std::pair<uint32_t, bool>> find_or_insert(RowRef r);
    // A row's hash here (its spill partition's too).
    uint64_t hash(RowRef r) const noexcept
    {
        return rows_.layout().nondet.empty() ? hash_values(r) : hash_values(r, rows_.layout().nondet);
    }

    const Rows& rows() const noexcept { return rows_; }
    size_t size() const noexcept { return rows_.size(); }

private:
    Rows rows_;
    RowIndex index_;
};

}
