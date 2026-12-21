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

// SymbolSpan<AlphabetSize>: a column of symbols in memory a holder keeps
// alive (a container's leaf), in its native encoding: SSRLE runs
// (core/ssrle), as a symbol sequence (PkdSSRLESeq) stores them
// (docs/ctr-api-design.md, section 11, "Spans").
//
// A std::ranges::view: forward and sized; its elements are symbols
// (uint8_t), by value. It is not random access in O(1): it is its runs.
// runs() gives them as they are (a pattern of symbols, repeated), trimmed to
// the span; loops that consume a run at a time are the fast path. at(),
// rank() and select() scan the runs.
//
// It is not a borrowed range: its elements are read from the memory it
// keeps alive.

#include <memoria/core/ssrle/ssrle.hpp>
#include <memoria/core/tools/bitmap.hpp>
#include <memoria/core/tools/optional.hpp>
#include <memoria/core/tools/span.hpp>
#include <memoria/core/datatypes/dt_values.hpp>

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <ranges>
#include <span>
#include <utility>

namespace memoria {

template <size_t AlphabetSize>
class SymbolSpan: public std::ranges::view_interface<SymbolSpan<AlphabetSize>> {
    static_assert(AlphabetSize >= 2 && AlphabetSize <= 256, "symbols are of 1 to 8 bits");

public:
    static constexpr size_t Bps = BitsPerSymbolConstexpr(AlphabetSize);

    using SymbolT   = uint8_t;
    using RunT      = SSRLERun<Bps>;
    using RunTraits = SSRLERunTraits<Bps>;
    using CodeUnitT = typename RunTraits::CodeUnitT;

    // A run, trimmed to the span: the symbols of its pattern repeated, from
    // the run's symbol `offset`, `length` of them.
    struct Run {
        RunT run;
        uint64_t offset;
        uint64_t length;

        SymbolT operator[](uint64_t i) const noexcept {
            return static_cast<SymbolT>(run.pattern_symbol((offset + i) % run.pattern_length()));
        }

        // One symbol, repeated: the run of a stream's entries, say.
        bool uniform() const noexcept {
            return run.pattern_length() == 1;
        }

        // Of a uniform run.
        SymbolT symbol() const noexcept {
            return static_cast<SymbolT>(run.pattern_symbol(0));
        }

        // Symbols `s` in [0, n) of the trimmed run: the run's ranks (a
        // popcount of a pattern at 1 bit per symbol).
        uint64_t count(SymbolT s, uint64_t n) const noexcept
        {
            if (uniform()) {
                return symbol() == s ? n : 0;
            }
            const uint64_t before = offset > 0 ? run.rank_eq(offset, s) : 0;
            return run.rank_eq(offset + n, s) - before;
        }

        uint64_t count(SymbolT s) const noexcept {
            return count(s, length);
        }

        // The position in the trimmed run of the symbol `s` with `rank`
        // symbols `s` before it; rank < count(s).
        uint64_t select(uint64_t rank, SymbolT s) const noexcept
        {
            if (uniform()) {
                return rank;
            }
            const uint64_t before = offset > 0 ? run.rank_eq(offset, s) : 0;
            return run.select_fw_eq(rank + before, s) - offset;
        }
    };

private:
    LWMemHolder* holder_{};
    // The units from the run that holds the first symbol on.
    Span<const CodeUnitT> units_{};
    // Symbols of that run before the span's first.
    uint64_t skip_{};
    uint64_t size_{};

    // A cursor over the runs of the units: valid runs only (a padding is
    // skipped, a null run ends them).
    struct RunCursor {
        Span<const CodeUnitT> units;
        size_t idx{};
        size_t next_idx{};
        RunT run{};

        // To the first valid run at or after idx; false at the end.
        bool load() noexcept
        {
            while (idx < units.size()) {
                next_idx = idx + RunTraits::decode_unit_to(units.data() + idx, run);
                if (run) {
                    return true;
                }
                if (run.is_padding()) {
                    idx += run.run_length();
                }
                else {
                    break;
                }
            }
            run = RunT{};
            return false;
        }

        bool next() noexcept {
            idx = next_idx;
            return load();
        }
    };

public:
    class RunsView;

    // The symbols one by one.
    class iterator {
        RunCursor cursor_{};
        uint64_t in_run_{};     // the symbol's index in the run
        uint64_t rest_{};       // symbols left, this one too

    public:
        using iterator_concept = std::forward_iterator_tag;
        using value_type       = SymbolT;
        using difference_type  = std::ptrdiff_t;

        iterator() noexcept = default;
        iterator(Span<const CodeUnitT> units, uint64_t skip, uint64_t size) noexcept: rest_(size) {
            cursor_.units = units;
            if (rest_ > 0 && cursor_.load()) {
                in_run_ = skip;
            }
            else {
                rest_ = 0;
            }
        }

        SymbolT operator*() const noexcept {
            const auto& r = cursor_.run;
            return static_cast<SymbolT>(r.pattern_symbol(in_run_ % r.pattern_length()));
        }

        iterator& operator++() noexcept
        {
            if (--rest_ > 0 && ++in_run_ == cursor_.run.full_run_length()) {
                in_run_ = 0;
                if (!cursor_.next()) {
                    rest_ = 0;
                }
            }
            return *this;
        }

        iterator operator++(int) noexcept {
            auto tmp = *this;
            ++*this;
            return tmp;
        }

        // Iterators of one span: equal when as many symbols are left.
        friend bool operator==(const iterator& a, const iterator& b) noexcept {
            return a.rest_ == b.rest_;
        }

        friend bool operator==(const iterator& a, std::default_sentinel_t) noexcept {
            return a.rest_ == 0;
        }
    };

    // The runs, trimmed to the span.
    class RunsView: public std::ranges::view_interface<RunsView> {
        Span<const CodeUnitT> units_{};
        uint64_t skip_{};
        uint64_t size_{};

    public:
        class iterator {
            RunCursor cursor_{};
            uint64_t offset_{};
            uint64_t rest_{};

        public:
            using iterator_concept = std::forward_iterator_tag;
            using value_type       = Run;
            using difference_type  = std::ptrdiff_t;

            iterator() noexcept = default;
            iterator(Span<const CodeUnitT> units, uint64_t skip, uint64_t size) noexcept: offset_(skip), rest_(size) {
                cursor_.units = units;
                if (rest_ == 0 || !cursor_.load()) {
                    rest_ = 0;
                }
            }

            Run operator*() const noexcept {
                const uint64_t in_run = cursor_.run.full_run_length() - offset_;
                return Run{cursor_.run, offset_, in_run < rest_ ? in_run : rest_};
            }

            iterator& operator++() noexcept
            {
                const uint64_t in_run = cursor_.run.full_run_length() - offset_;
                if (in_run >= rest_) {
                    rest_ = 0;
                }
                else {
                    rest_ -= in_run;
                    offset_ = 0;
                    if (!cursor_.next()) {
                        rest_ = 0;
                    }
                }
                return *this;
            }

            iterator operator++(int) noexcept {
                auto tmp = *this;
                ++*this;
                return tmp;
            }

            friend bool operator==(const iterator& a, const iterator& b) noexcept {
                return a.rest_ == b.rest_;
            }

            friend bool operator==(const iterator& a, std::default_sentinel_t) noexcept {
                return a.rest_ == 0;
            }
        };

        RunsView() noexcept = default;
        RunsView(Span<const CodeUnitT> units, uint64_t skip, uint64_t size) noexcept:
            units_(units), skip_(skip), size_(size) {}

        iterator begin() const noexcept { return iterator(units_, skip_, size_); }
        iterator end() const noexcept { return iterator(); }
    };

    SymbolSpan() noexcept = default;

    // The symbols [0, size) of the runs in `units`; with no holder, the
    // caller keeps the units alive.
    SymbolSpan(LWMemHolder* holder, Span<const CodeUnitT> units, uint64_t size) noexcept:
        SymbolSpan(holder, units, 0, size) {}

    SymbolSpan(const SymbolSpan& other) noexcept:
        holder_(other.holder_), units_(other.units_), skip_(other.skip_), size_(other.size_)
    {
        if (holder_) {
            holder_->ref_copy();
        }
    }

    SymbolSpan(SymbolSpan&& other) noexcept:
        holder_(std::exchange(other.holder_, nullptr)),
        units_(std::exchange(other.units_, {})),
        skip_(std::exchange(other.skip_, 0)),
        size_(std::exchange(other.size_, 0))
    {}

    ~SymbolSpan() noexcept {
        if (holder_) {
            holder_->unref();
        }
    }

    SymbolSpan& operator=(const SymbolSpan& other) noexcept {
        SymbolSpan tmp(other);
        swap(*this, tmp);
        return *this;
    }

    SymbolSpan& operator=(SymbolSpan&& other) noexcept {
        SymbolSpan tmp(std::move(other));
        swap(*this, tmp);
        return *this;
    }

    friend void swap(SymbolSpan& a, SymbolSpan& b) noexcept {
        std::swap(a.holder_, b.holder_);
        std::swap(a.units_, b.units_);
        std::swap(a.skip_, b.skip_);
        std::swap(a.size_, b.size_);
    }

    iterator begin() const noexcept MEMORIA_LIFETIMEBOUND {
        return iterator(units_, skip_, size_);
    }

    std::default_sentinel_t end() const noexcept {
        return std::default_sentinel;
    }

    uint64_t size() const noexcept {
        return size_;
    }

    bool empty() const noexcept {
        return size_ == 0;
    }

    LWMemHolder* holder() const noexcept {
        return holder_;
    }

    RunsView runs() const noexcept MEMORIA_LIFETIMEBOUND {
        return RunsView(units_, skip_, size_);
    }

    // The symbols [start, start + count), clamped to the span.
    SymbolSpan subspan(uint64_t start, uint64_t count = UINT64_MAX) const noexcept
    {
        const uint64_t from = start < size_ ? start : size_;
        const uint64_t n = count < size_ - from ? count : size_ - from;
        if (n == 0) {
            return SymbolSpan(holder_, {}, 0, 0);
        }

        // The run of the symbol `from`.
        RunCursor cursor{units_};
        uint64_t pos = from + skip_;
        cursor.load();
        while (pos >= cursor.run.full_run_length()) {
            pos -= cursor.run.full_run_length();
            cursor.next();
        }
        return SymbolSpan(holder_, units_.subspan(cursor.idx), pos, n);
    }

    // The symbol at `pos` < size().
    SymbolT at(uint64_t pos) const noexcept
    {
        for (const Run& r: runs()) {
            if (pos < r.length) {
                return r[pos];
            }
            pos -= r.length;
        }
        return 0;
    }

    SymbolT operator[](uint64_t pos) const noexcept {
        return at(pos);
    }

    // The symbols `s` in [0, pos).
    uint64_t rank(uint64_t pos, SymbolT s) const noexcept
    {
        uint64_t total = 0;
        for (const Run& r: runs()) {
            if (pos <= r.length) {
                return total + r.count(s, pos);
            }
            total += r.count(s);
            pos -= r.length;
        }
        return total;
    }

    uint64_t rank(SymbolT s) const noexcept {
        return rank(size_, s);
    }

    // The position of the symbol `s` with `rank` symbols `s` before it; none
    // when there are not as many.
    Optional<uint64_t> select(uint64_t rank, SymbolT s) const noexcept
    {
        uint64_t base = 0;
        for (const Run& r: runs()) {
            const uint64_t here = r.count(s);
            if (rank < here) {
                return base + r.select(rank, s);
            }
            rank -= here;
            base += r.length;
        }
        return Optional<uint64_t>();
    }

    // The symbols into `out` (size() of them; out.size() >= size()).
    void decode(std::span<SymbolT> out) const noexcept
    {
        size_t idx = 0;
        for (const Run& r: runs()) {
            if (r.uniform()) {
                const SymbolT s = r.symbol();
                for (uint64_t i = 0; i < r.length; i++) {
                    out[idx++] = s;
                }
            }
            else {
                for (uint64_t i = 0; i < r.length; i++) {
                    out[idx++] = r[i];
                }
            }
        }
    }

private:
    SymbolSpan(LWMemHolder* holder, Span<const CodeUnitT> units, uint64_t skip, uint64_t size) noexcept:
        holder_(holder), units_(units), skip_(skip), size_(size)
    {
        if (holder_) {
            holder_->ref_copy();
        }
    }
};

}
