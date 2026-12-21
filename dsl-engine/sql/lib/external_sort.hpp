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

#pragma once

// The external algorithms on the session store's spills that more than one
// operator uses (docs/session-store-design.md 5.3): a sort (SS4f) and a set
// read by its rows' hashes (SS4e).

#include "engine.hpp"
#include "spill.hpp"

#include <algorithm>
#include <functional>
#include <optional>
#include <vector>

namespace memoria::sql {

// W3's external sort (docs/sql-work-mem.md), taken out of run_sort for SS4f
// (docs/session-store-design.md 5.3): rows of `types` appended; past
// `budget` bytes (0: none) the rows in memory sorted to a run of a spill; at
// the end the runs and the rows in memory merged. Of equal rows the earlier
// first (stable).
class ExternalSort {
public:
    struct Key {
        size_t col;
        bool desc;
        bool nulls_first;
    };

    ExternalSort(std::vector<SqlType> types, std::vector<Key> keys, Ctx& ctx, int64_t budget):
        types_(std::move(types)), keys_(std::move(keys)), ctx_(&ctx), budget_(budget), rows_(types_), codec_(types_),
        row_(types_.size())
    {}

    // The rows in memory (run_sort's top-N trims them).
    Rows& rows() noexcept { return rows_; }
    const Rows& rows() const noexcept { return rows_; }
    const std::vector<SqlType>& types() const noexcept { return types_; }
    bool spilled() const noexcept { return !runs_.empty(); }
    bool over() const noexcept
    {
        return budget_ > 0 && int64_t(rows_.bytes() + rows_.size() * sizeof(uint32_t)) > budget_;
    }

    // A row (its cells, then `extra`'s); past the budget, checked every 1,024 rows, a run.
    Expected<void> append(RowRef r, RowRef extra = {})
    {
        LOGOS_TRY(uint32_t n, rows_.append(r, extra));
        if ((n & 1023) == 1023 && over()) return spill();
        return {};
    }

    // The rows in memory in order: their numbers.
    std::vector<uint32_t> sorted() const
    {
        std::vector<uint32_t> order(rows_.size());
        for (uint32_t i = 0; i < order.size(); i++) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            for (const Key& k: keys_) {
                const auto o = rows_.order(a, b, k.col);
                if (o.nulls) {
                    if (o.nulls == 3) continue;
                    // A null is first when nulls_first.
                    return (o.nulls == 1) == k.nulls_first;
                }
                if (o.cmp != 0) return k.desc ? o.cmp > 0 : o.cmp < 0;
            }
            return false;
        });
        return order;
    }

    // The rows in memory, sorted, to a run.
    Expected<void> spill()
    {
        if (!file_) {
            LOGOS_TRY(file_, SpillFile::create(ctx_->st));
        }
        const auto order = sorted();
        const uint64_t from = file_->size();
        for (uint32_t i: order) {
            rows_.decode(i, row_);
            LOGOS_TRY_VOID(put(*file_, row_));
        }
        runs_.emplace_back(from, file_->size());
        rows_ = Rows(types_);
        return {};
    }

    // Every row in order to `out`, the first `width` cells of a row in memory
    // decoded when nothing was spilled (all of them otherwise).
    Expected<bool> finish(size_t width, const std::function<Expected<bool> (RowRef)>& out)
    {
        if (runs_.empty()) {
            const auto order = sorted();
            Row r(width);
            for (uint32_t i: order) {
                rows_.decode(i, r);
                LOGOS_TRY(bool m, out(r));
                if (!m) return false;
            }
            return true;
        }
        LOGOS_TRY_VOID(file_->flush());
        // More runs than MERGE_WAYS: merged in passes, each of every run once,
        // MERGE_WAYS at a time in their order (ties stay with the earlier
        // run), into a new file, the old one freed. T-R6
        // (docs/session-store-review.md): the oldest were merged into one run
        // at the front, again and again, all in one file: its writes grew as
        // the square of the runs (1,758 runs: 21 s and 400 MB, against 2 s).
        while (runs_.size() + 1 > MERGE_WAYS) {
            std::optional<SpillFile> next;
            LOGOS_TRY(next, SpillFile::create(ctx_->st));
            std::vector<std::pair<uint64_t, uint64_t>> merged;
            for (size_t first = 0; first < runs_.size(); first += MERGE_WAYS) {
                const uint64_t from = next->size();
                LOGOS_TRY(bool ok, merge(first, std::min(MERGE_WAYS, runs_.size() - first), false, [&](RowRef x) -> Expected<bool> {
                    LOGOS_TRY_VOID(put(*next, x));
                    return true;
                }));
                (void)ok;
                merged.emplace_back(from, next->size());
            }
            LOGOS_TRY_VOID(next->flush());
            file_ = std::move(next);
            runs_ = std::move(merged);
        }
        return merge(0, runs_.size(), true, out);
    }

private:
    static constexpr size_t MERGE_WAYS = 64;

    Expected<void> put(SpillFile& f, RowRef r)
    {
        bytes_.clear();
        codec_.encode(r, bytes_);
        LOGOS_TRY(uint64_t off, f.append(bytes_));
        (void)off;
        return {};
    }

    // -1, 0, 1: the order of two rows (decoded), as `sorted` gives it.
    int order_of(RowRef a, RowRef b) const
    {
        for (const Key& k: keys_) {
            const Value& x = a[k.col];
            const Value& y = b[k.col];
            if (x.null || y.null) {
                if (x.null && y.null) continue;
                return x.null == k.nulls_first ? -1 : 1;
            }
            if (const int c = compare(x, y); c != 0) return (k.desc ? c > 0 : c < 0) ? -1 : 1;
        }
        return 0;
    }

    struct Source {
        std::optional<SpillReader> reader;
        Row cur;
        bool live{};
    };

    // Merges runs [first, first + n) (and the rows in memory, the latest
    // input, last when `memory`); of equal rows the source with the lower
    // number first.
    Expected<bool> merge(size_t first, size_t n, bool memory, const std::function<Expected<bool> (RowRef)>& out)
    {
        std::vector<uint32_t> morder;
        size_t mnext = 0;
        if (memory) morder = sorted();
        const size_t ns = n + (memory ? 1 : 0);
        std::vector<Source> src(ns);
        auto advance = [&](size_t s) -> Expected<void> {
            Source& x = src[s];
            if (s < n) {
                std::string_view b;
                LOGOS_TRY(bool more, x.reader->next(b));
                x.live = more;
                if (more) codec_.decode(b, x.cur);
            }
            else {
                x.live = mnext < morder.size();
                if (x.live) rows_.decode(morder[mnext++], x.cur);
            }
            return {};
        };
        std::vector<size_t> heap;
        // std's heaps are max-heaps: `after(a, b)` puts a below b.
        auto after = [&](size_t a, size_t b) {
            const int o = order_of(src[a].cur, src[b].cur);
            return o != 0 ? o > 0 : a > b;
        };
        for (size_t s = 0; s < ns; s++) {
            src[s].cur.resize(types_.size());
            if (s < n) src[s].reader.emplace(*file_, runs_[first + s].first, runs_[first + s].second);
            LOGOS_TRY_VOID(advance(s));
            if (src[s].live) {
                heap.push_back(s);
                std::push_heap(heap.begin(), heap.end(), after);
            }
        }
        while (!heap.empty()) {
            if (ctx_->due()) [[unlikely]] { LOGOS_TRY_VOID(ctx_->poll_interrupt()); }
            std::pop_heap(heap.begin(), heap.end(), after);
            const size_t s = heap.back();
            LOGOS_TRY(bool m, out(src[s].cur));
            if (!m) return false;
            LOGOS_TRY_VOID(advance(s));
            if (src[s].live) std::push_heap(heap.begin(), heap.end(), after);
            else heap.pop_back();
        }
        return true;
    }

    std::vector<SqlType> types_;
    std::vector<Key> keys_;
    Ctx* ctx_;
    int64_t budget_;
    Rows rows_;
    RowCodec codec_;
    Row row_;
    std::string bytes_;
    std::optional<SpillFile> file_;
    std::vector<std::pair<uint64_t, uint64_t>> runs_;
};

// SS4e (docs/session-store-design.md 5.3): an IN subquery's values past
// work_mem. Added in any order, sealed: sorted by their hash into a spill
// (a repeat of the row before dropped), the first hash of every piece of
// about 1 KiB and its offset in memory, a hash's rows in one piece; and a
// Bloom filter of the hashes, 10 bits a value. A probe the filter does not
// reject reads its hash's piece, the rows' hashes decoded only.
class HashedSpill {
public:
    HashedSpill(std::span<const SqlType> types, Ctx& ctx);

    Expected<void> add(RowRef r);
    Expected<void> seal();
    // Whether a row equal to `r` (`same`, cell by cell) is in it.
    Expected<bool> contains(RowRef r);
    // Every row, in the hashes' order.
    Expected<bool> each(const std::function<Expected<bool> (RowRef)>& fn);
    uint64_t size() const noexcept { return size_; }

private:
    static constexpr uint64_t PIECE = 1024;

    bool maybe(uint64_t h) const noexcept;

    std::vector<SqlType> types_;    // the hash, then the values'
    std::vector<uint16_t> colls_;   // G15b: the values' nondeterministic collations (nondet_colls)
    Ctx* ctx_;
    std::optional<ExternalSort> sort_;
    RowCodec codec_;
    SpillFile file_;
    std::vector<std::pair<int64_t, uint64_t>> pieces_;   // a piece's first hash, its offset
    std::vector<uint64_t> bloom_;                          // a power of two of words
    Row row_;
    uint64_t size_{};
};

}
