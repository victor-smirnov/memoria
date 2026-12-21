
// Copyright 2021-2026 Victor Smirnov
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

#include <memoria/core/types.hpp>

#include <memoria/core/packed/sseq/packed_ssrle_seq.hpp>
#include <memoria/core/datatypes/symbol_span.hpp>
#include <memoria/core/exceptions/exceptions.hpp>


#include <algorithm>
#include <bit>
#include <ostream>
#include <vector>

namespace memoria {

// The structure stream of a batch input (a BTFL container's: which data
// stream each element belongs to), as SSRLE runs. A producer appends runs; the
// leaf fill asks the ranks of a prefix (rank_to) at every size it tries, and
// takes a slice of the runs (symbol_runs) for each insert.
//
// The runs are kept as they are appended, merged with the last one where one
// run holds both (SSRLERun::merge, as a leaf's compaction does), and indexed by
// where each ends and the ranks before it. The buffer was a packed SSRLE
// sequence: every batch was encoded into it (reindex), decoded again for the
// index, and decoded once more for every slice a leaf took
// (docs/ctr-api-design.md, F5.2).
template <size_t AlphabetSize>
class IOSSRLEBuffer {

    using SeqSizeT = uint64_t;
    using SymbolT  = size_t;

    static_assert (AlphabetSize >= 2 && AlphabetSize <= 256, "");
    static constexpr size_t Bps = BitsPerSymbolConstexpr(AlphabetSize);

    using RunTraits = SSRLERunTraits<Bps>;
    using RunT      = SSRLERun<Bps>;
    using RunSizeT  = typename RunTraits::RunSizeT;

    std::vector<RunT> runs_;
    SeqSizeT size_{};

    // The index: where each run ends, and the symbols' ranks before each
    // (AlphabetSize per run, one row more for the end). Extended at the first
    // query after appends, from the first run they changed (appends change
    // only the last run, or add runs): it was rebuilt from all the runs, at
    // every fill of a batch. Kept at every append it cost more: a literal
    // that grows by a symbol an append is counted again each time
    // (docs/packed-performance.md, 5.17).
    mutable std::vector<SeqSizeT> ends_;
    mutable std::vector<SeqSizeT> ranks_ = std::vector<SeqSizeT>(AlphabetSize);
    mutable size_t indexed_{};

public:
    IOSSRLEBuffer() = default;

    IOSSRLEBuffer(IOSSRLEBuffer&&) = delete;
    IOSSRLEBuffer(const IOSSRLEBuffer&) = delete;

    SymbolT alphabet_size() const noexcept {
        return AlphabetSize;
    }

    SeqSizeT size() const noexcept {
        return size_;
    }

    // The symbol at `idx` < size().
    SymbolT symbol(SeqSizeT idx) const
    {
        const size_t k = run_of(idx);
        const RunT& run = runs_[k];
        const SeqSizeT start = k ? ends_[k - 1] : 0;
        return run.pattern_symbol(static_cast<RunSizeT>((idx - start) % run.pattern_length()));
    }

    // The ranks of the symbols in [0, idx) into `values` (values[s] for
    // s < AlphabetSize; the rest zero). idx <= size().
    void rank_to(SeqSizeT idx, Span<SeqSizeT> values) const
    {
        for (SeqSizeT& vv: values) {
            vv = SeqSizeT{};
        }

        ensure_index();
        const auto it = std::upper_bound(ends_.begin(), ends_.end(), idx);
        const size_t k = static_cast<size_t>(it - ends_.begin());
        const size_t n = std::min<size_t>(values.size(), AlphabetSize);
        const SeqSizeT* before = ranks_.data() + k * AlphabetSize;
        for (size_t s = 0; s < n; s++) {
            values[s] = before[s];
        }
        if (k == runs_.size()) {
            return;
        }

        // Within the run: its whole patterns, then a part of one.
        const RunT& run = runs_[k];
        const SeqSizeT start = k ? ends_[k - 1] : 0;
        const SeqSizeT in_run = idx - start;
        const SeqSizeT pl = run.pattern_length();
        const SeqSizeT whole = in_run / pl;
        const SeqSizeT part = in_run % pl;
        for (SeqSizeT c = 0; c < pl; c++) {
            const size_t s = run.pattern_symbol(c);
            if (s < n) {
                values[s] += whole + (c < part ? 1 : 0);
            }
        }
    }

    // The runs of the symbols [start, start + size), cut at both ends.
    std::vector<RunT> symbol_runs(SeqSizeT start, SeqSizeT size) const
    {
        std::vector<RunT> out;
        symbol_runs_to(out, start, size);
        return out;
    }

    // symbol_runs() appended to `out`: a leaf's insert takes them into the
    // runs it edits, with no vector of their own (docs/packed-performance.md,
    // 5.19). The room is reserved once: the runs the slice touches, and the
    // pieces of the cut ones (extract_to makes up to three of a run).
    void symbol_runs_to(std::vector<RunT>& out, SeqSizeT start, SeqSizeT size) const
    {
        if (size == 0) {
            return;
        }
        if (start + size > size_) {
            panic("IOSSRLEBuffer::symbol_runs: [{}, {}) is outside of the buffer's {} symbols", start, start + size, size_);
        }

        size_t k = run_of(start);
        const size_t k_last = run_of(start + size - 1);
        out.reserve(out.size() + (k_last - k + 1) + 4);

        SeqSizeT run_start = k ? ends_[k - 1] : 0;
        SeqSizeT left = size;
        SeqSizeT local = start - run_start;
        while (left > 0)
        {
            const RunT& run = runs_[k];
            const SeqSizeT len = run.full_run_length();
            const SeqSizeT take = std::min(left, len - local);
            if (local == 0 && take == len) {
                out.push_back(run);
            }
            else {
                RunTraits::extract_to(out, run, static_cast<RunSizeT>(local), static_cast<RunSizeT>(take));
            }
            left -= take;
            local = 0;
            k++;
        }
    }

    Expected<void> check() const
    {
        SeqSizeT total{};
        for (const RunT& run: runs_) {
            if (!run || run.pattern_length() == 0 || run.run_length() == 0) {
                return make_error(ErrorCode::CORRUPT_DATA, "IOSSRLEBuffer: an empty run {} in the buffer", run.to_string());
            }
            for (SeqSizeT c = 0; c < run.pattern_length(); c++) {
                if (run.pattern_symbol(c) >= AlphabetSize) {
                    return make_error(ErrorCode::CORRUPT_DATA, "IOSSRLEBuffer: run {} has a symbol outside of the alphabet of {}", run.to_string(), AlphabetSize);
                }
            }
            total += run.full_run_length();
        }
        if (total != size_) {
            return make_error(ErrorCode::CORRUPT_DATA, "IOSSRLEBuffer: the runs hold {} symbols, the buffer says {}", total, size_);
        }
        return {};
    }

    // Nothing to encode: the runs are the buffer. Kept for the batch input's
    // protocol (reindex_ctr_batch_input).
    void reindex() noexcept {}

    void reset() noexcept
    {
        runs_.clear();
        ends_.clear();
        ranks_.assign(AlphabetSize, SeqSizeT{});
        indexed_ = 0;
        size_ = 0;
    }

    void clear() noexcept {
        reset();
    }

    void reset_state() noexcept {
        reset();
    }

    void dump(std::ostream& out) const
    {
        out << "IOSSRLEBuffer: " << size_ << " symbols in " << runs_.size() << " runs\n";
        for (const RunT& run: runs_) {
            out << "  " << run.to_string() << "\n";
        }
    }

    // The runs, merged where one run holds both.
    Span<const RunT> runs() const noexcept {
        return Span<const RunT>(runs_.data(), runs_.size());
    }

    void append(Span<const RunT> runs)
    {
        for (const RunT& run: runs) {
            append(run);
        }
    }

    // Inlined: a producer appends runs of known shape (append_run), and the
    // merge folds to the branch they take; called, it cost a build of
    // Multimap<UBigInt> geo 1 20 instructions a value.
    [[gnu::always_inline]] void append(const RunT& run)
    {
        if (!run || run.run_length() == 0) {
            return;
        }
        size_ += run.full_run_length();

        // Merged as a leaf's compaction merges (compactify_runs): fewer runs
        // here are less work for the leaf that takes them. Merging only the
        // same patterns and two literals cost more in the leaf than it saved
        // here (Multimap<UBigInt> geo 1, a clone: 380 against 352
        // instructions per value).
        if (!runs_.empty() && runs_.back().merge(run))
        {
            // A merge can complete the pattern of the run before. A run
            // that did not merge cannot: the pair is the one that has just
            // failed (docs/packed-performance.md, 5.19).
            while (runs_.size() > 1 && runs_[runs_.size() - 2].merge(runs_.back())) {
                runs_.pop_back();
            }
        }
        else {
            runs_.push_back(run);
        }
        // What changed is the last run (merged into, or new), or runs after.
        indexed_ = std::min(indexed_, runs_.size() - 1);
    }

    // The symbols of a span (a frame's structure column, a slice of it): its
    // runs as they are, cut where the span cuts them.
    template <size_t SpanAlphabet>
        requires (BitsPerSymbolConstexpr(SpanAlphabet) == Bps)
    void append(const SymbolSpan<SpanAlphabet>& span)
    {
        // The span's whole runs after its first are taken as they are: they
        // were compacted where they come from (a leaf's runs), merging them
        // would try pairs that do not merge. The first, and the pieces of
        // cut ones, are merged: they meet the buffer's last run, or a piece
        // of their own run (docs/packed-performance.md, 5.20).
        std::vector<RunT> cut;
        bool first = true;
        for (const auto& r: span.runs()) {
            if (r.offset == 0 && r.length == r.run.full_run_length()) {
                if (first) {
                    append(r.run);
                }
                else {
                    append_as_is(r.run);
                }
            }
            else {
                cut.clear();
                RunTraits::extract_to(cut, r.run, static_cast<RunSizeT>(r.offset), static_cast<RunSizeT>(r.length));
                for (const RunT& c: cut) {
                    append(c);
                }
            }
            first = false;
        }
    }

    void append_run(SymbolT symbol, size_t size)
    {
        if (symbol >= AlphabetSize) {
            panic("IOSSRLEBuffer::append_run: symbol {} is outside of the alphabet of {}", symbol, AlphabetSize);
        }
        append(RunT{1, symbol, static_cast<RunSizeT>(size)});
    }

private:
    // A run after the last, not merged with it. Any runs are a valid
    // buffer; merging is for fewer of them.
    void append_as_is(const RunT& run)
    {
        if (!run || run.run_length() == 0) {
            return;
        }
        size_ += run.full_run_length();
        runs_.push_back(run);
    }

    // The run that holds `idx` < size().
    size_t run_of(SeqSizeT idx) const
    {
        if (idx >= size_) {
            panic("IOSSRLEBuffer: symbol {} is outside of the buffer's {}", idx, size_);
        }
        ensure_index();
        const auto it = std::upper_bound(ends_.begin(), ends_.end(), idx);
        return static_cast<size_t>(it - ends_.begin());
    }

    // The rows of the runs from the first not indexed on.
    void ensure_index() const
    {
        const size_t n = runs_.size();
        if (indexed_ == n) {
            return;
        }
        ends_.resize(n);
        ranks_.resize((n + 1) * AlphabetSize);
        for (size_t k = indexed_; k < n; k++) {
            const RunT& run = runs_[k];
            ends_[k] = (k ? ends_[k - 1] : SeqSizeT{}) + run.full_run_length();
            const SeqSizeT* before = ranks_.data() + k * AlphabetSize;
            SeqSizeT* after = ranks_.data() + (k + 1) * AlphabetSize;
            std::copy(before, before + AlphabetSize, after);
            if constexpr (Bps == 1) {
                // Two symbols: the pattern's ones by popcount, not symbol by
                // symbol (a literal holds up to 64).
                const uint64_t len = run.pattern_length();
                const uint64_t mask = len >= 64 ? ~uint64_t{} : (uint64_t{1} << len) - 1;
                const SeqSizeT ones = static_cast<SeqSizeT>(std::popcount(static_cast<uint64_t>(run.pattern()) & mask));
                after[1] += ones * run.run_length();
                after[0] += (len - ones) * run.run_length();
            }
            else {
                for (SeqSizeT c = 0; c < run.pattern_length(); c++) {
                    after[run.pattern_symbol(c)] += run.run_length();
                }
            }
        }
        indexed_ = n;
    }
};



}
