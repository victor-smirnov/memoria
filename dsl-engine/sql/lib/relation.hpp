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

// A relation of Datalog on the core (docs/sql-engine-design.md, 5.5): a set of
// tuples in Writ batches, appended only, numbered in order of insertion; its
// indexes by column sets made on first use and caught up to the read window.

#pragma once

#include "rows.hpp"

#include <cstdint>
#include <deque>
#include <span>
#include <vector>

namespace memoria::sql {

class Relation {
public:
    explicit Relation(std::span<const SqlType> types);

    // A row's flags (8.2, I2): its membership before the step (OLD) and
    // after it (NEW), whether it is an input fact (EDB), whether it is on
    // the step's delta list. Out of a step OLD == NEW.
    enum : uint8_t { OLD = 1, NEW = 2, EDB = 4, LISTED = 8 };

    // Adds the tuple (a rule's or a fact's); false when it is there already.
    // A new row is OLD and NEW out of a step, NEW (and listed) in one; a dead
    // row is revived.
    Expected<bool> insert(RowRef t)
    {
        LOGOS_TRY(auto r, set_.find_or_insert(t));
        if (r.second) {
            flags_.push_back(stepping ? uint8_t(NEW) : uint8_t(OLD | NEW));
            live_++;
            if (stepping) list(r.first);
            return true;
        }
        if (flags_[r.first] & NEW) return false;
        set_new(r.first, true);
        return true;
    }
    // A tuple present (NEW).
    bool contains(RowRef t) const noexcept
    {
        const int64_t r = set_.find(t);
        return r >= 0 && (flags_[size_t(r)] & NEW);
    }
    // The row of a tuple, made (with no flags) when absent.
    Expected<uint32_t> row_of(RowRef t)
    {
        LOGOS_TRY(auto r, set_.find_or_insert(t));
        if (r.second) flags_.push_back(0);
        return r.first;
    }

    uint8_t flags(size_t r) const noexcept { return flags_[r]; }
    void set_edb(uint32_t r, bool on) noexcept
    {
        if (bool(flags_[r] & EDB) == on) return;
        flags_[r] = on ? uint8_t(flags_[r] | EDB) : uint8_t(flags_[r] & ~EDB);
        edb_rows_ += on ? 1 : -1;
    }
    size_t edb_rows() const noexcept { return size_t(edb_rows_); }
    // Sets the row's membership after the step.
    void set_new(uint32_t r, bool on) noexcept
    {
        if (bool(flags_[r] & NEW) != on) live_ += on ? 1 : -1;
        flags_[r] = on ? uint8_t(flags_[r] | NEW) : uint8_t(flags_[r] & ~NEW);
        list(r);
    }
    // The present tuples.
    size_t live() const noexcept { return size_t(live_); }

    // The step's changed rows: those listed whose OLD and NEW differ.
    template <typename Fn>
    void each_change(Fn&& fn) const
    {
        for (uint32_t r: delta_) {
            const uint8_t f = flags_[r];
            if (bool(f & OLD) != bool(f & NEW)) fn(r, (f & NEW) ? 1 : -1);
        }
    }
    bool changed() const noexcept
    {
        for (uint32_t r: delta_) {
            if (bool(flags_[r] & OLD) != bool(flags_[r] & NEW)) return true;
        }
        return false;
    }
    bool only_insertions() const noexcept
    {
        for (uint32_t r: delta_) {
            if ((flags_[r] & OLD) && !(flags_[r] & NEW)) return false;
        }
        return true;
    }
    const std::vector<uint32_t>& listed() const noexcept { return delta_; }
    // The step is over: NEW is the membership.
    void finish_step() noexcept;
    // Rebuilt without the dead rows (row numbers change, indexes are remade).
    Expected<void> compact();
    size_t dead() const noexcept { return size() - live(); }

    // Derivation counts (8.2, I3): valid when `counted`.
    std::vector<int64_t> counts;
    bool counted{};
    bool stepping{};

    size_t size() const noexcept { return set_.size(); }
    const Rows& rows() const noexcept { return set_.rows(); }
    const std::vector<SqlType>& types() const noexcept { return types_; }

    // The read window, set by the driver before each round: a read of the
    // relation sees the rows [0, hi), a read of its delta the rows [mark, hi).
    // Rows inserted during the round are at hi and after: no read sees them.
    size_t hi{};
    size_t mark{};

    // fn(row) for each row in [lo, hi) whose columns `cols` equal `key` (all of
    // [lo, hi) when `cols` is empty); stops when fn returns false (then false).
    // The index of `cols` is caught up to `hi` first, never past it: a read
    // in the round does not change an index another read walks.
    // Only rows with a flag of `mask` are seen (NEW: the present state).
    template <typename Fn>
    bool lookup(std::span<const uint32_t> cols, RowRef key, size_t lo, size_t hi_, uint8_t mask, Fn&& fn)
    {
        if (cols.empty()) {
            for (size_t r = lo; r < hi_; r++) {
                if (!(flags_[r] & mask)) continue;
                if (!fn(uint32_t(r))) return false;
            }
            return true;
        }
        Index& ix = index_of(cols, hi_);
        return ix.index.each(hash_values(key), [&](uint32_t r) {
            if (r < lo || r >= hi_ || !(flags_[r] & mask)) return true;
            for (size_t i = 0; i < cols.size(); i++) {
                if (!same(set_.rows().cell(r, cols[i]), key[i])) return true;
            }
            return fn(r);
        });
    }

    // The index of `cols`, caught up to `upto` (as lookup's).
    const RowIndex& index(std::span<const uint32_t> cols, size_t upto) { return index_of(cols, upto).index; }
    // The same by the index's number, which `slot_of` gives once (the JIT's).
    size_t slot_of(std::span<const uint32_t> cols) { index_of(cols, 0); return last_slot_; }
    const RowIndex& index_at(size_t slot, size_t upto)
    {
        Index& ix = indexes_[slot];
        if (ix.indexed < upto) catch_up(ix, upto);
        return ix.index;
    }

private:
    struct Index {
        std::vector<uint32_t> cols;
        RowIndex index;
        size_t indexed{};
    };
    Index& index_of(std::span<const uint32_t> cols, size_t upto);
    void catch_up(Index& ix, size_t upto);
    size_t last_slot_{};

    void list(uint32_t r)
    {
        if (!(flags_[r] & LISTED)) {
            flags_[r] |= LISTED;
            delta_.push_back(r);
        }
    }

    std::vector<SqlType> types_;
    RowSet set_;
    std::vector<uint8_t> flags_;
    std::vector<uint32_t> delta_;
    int64_t edb_rows_{};
    int64_t live_{};
    std::deque<Index> indexes_;   // stable: a read may make one while another walks one
};

}
