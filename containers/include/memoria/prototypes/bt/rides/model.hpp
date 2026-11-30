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

// The model of a container's content as plain data, and the reference
// implementation of every query the containers answer with shuttles today
// (docs/btfl-rides-design.md, "Model and oracle").
//
// A data stream is a std::vector of its elements; a BTFL container adds its
// structure stream, a std::vector of symbols, one per data element; the
// allocation map is its bitmap, one std::vector of bits per level. The
// model knows nothing of nodes: the shape of the tree (where the leaves
// end) is an input of the few queries whose result depends on it.
//
// Every function here is plain and obvious on purpose, linear where a tree
// would be logarithmic: it is the oracle the containers are checked
// against, and later the data the rides interpreter runs on. No Memoria
// header besides SeqOpType.

#include <memoria/core/types.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace memoria::bt::rides::model {

// ---------------------------------------------------------------------------
// Positions in one stream

// Where a skip lands. A forward skip past the last element is after the end
// (pos == size); a backward skip past the first one is before the start
// (pos == 0).
struct SkipResult {
    size_t pos;
    bool before_start;
    bool after_end;
};

inline SkipResult skip_fw(size_t size, size_t pos, size_t n)
{
    if (pos + n >= size) {
        return SkipResult{size, false, true};
    }
    return SkipResult{pos + n, false, false};
}

inline SkipResult skip_bw(size_t size, size_t pos, size_t n)
{
    (void)size;
    if (n > pos) {
        return SkipResult{0, true, false};
    }
    return SkipResult{pos - n, false, false};
}

// The first position whose key is not less than `key` in a sorted stream,
// and whether the key there equals `key`.
struct FindResult {
    size_t pos;
    bool found;
};

template <typename T, typename K>
FindResult find_ge(const std::vector<T>& keys, const K& key)
{
    size_t pos = 0;
    while (pos < keys.size() && keys[pos] < key) {
        pos++;
    }
    return FindResult{pos, pos < keys.size() && keys[pos] == key};
}

// ---------------------------------------------------------------------------
// Symbol sequences: rank and select for every SeqOpType

// Whether symbol `s` is in the class `op` of `symbol`: EQ is s == symbol, LT
// is s < symbol, and so on. EQ_NLT is not a class; it has its own select.
inline bool symbol_matches(size_t s, size_t symbol, SeqOpType op)
{
    switch (op) {
        case SeqOpType::EQ:  return s == symbol;
        case SeqOpType::NEQ: return s != symbol;
        case SeqOpType::LT:  return s < symbol;
        case SeqOpType::LE:  return s <= symbol;
        case SeqOpType::GT:  return s > symbol;
        case SeqOpType::GE:  return s >= symbol;
        default: throw std::invalid_argument("symbol_matches: EQ_NLT is not a symbol class");
    }
}

inline const char* op_name(SeqOpType op)
{
    switch (op) {
        case SeqOpType::EQ:     return "EQ";
        case SeqOpType::NEQ:    return "NEQ";
        case SeqOpType::LT:     return "LT";
        case SeqOpType::LE:     return "LE";
        case SeqOpType::GT:     return "GT";
        case SeqOpType::GE:     return "GE";
        case SeqOpType::EQ_NLT: return "EQ_NLT";
    }
    return "?";
}

// The number of symbols of the class in [start, end).
template <typename Sym>
size_t rank(const std::vector<Sym>& seq, size_t start, size_t end, size_t symbol, SeqOpType op)
{
    size_t cnt = 0;
    for (size_t c = start; c < end && c < seq.size(); c++) {
        cnt += symbol_matches(seq[c], symbol, op);
    }
    return cnt;
}

template <typename Sym>
size_t rank(const std::vector<Sym>& seq, size_t end, size_t symbol, SeqOpType op) {
    return rank(seq, 0, end, symbol, op);
}

// The position of the symbol of the class number `rank` (from 0) at or
// after `start`. EQ_NLT: the symbol `symbol` number `rank`, but the search
// stops at the first symbol less than `symbol` and returns its position.
template <typename Sym>
std::optional<size_t> select_fw(const std::vector<Sym>& seq, size_t start, size_t rank, size_t symbol, SeqOpType op)
{
    size_t cnt = 0;
    for (size_t c = start; c < seq.size(); c++)
    {
        if (op == SeqOpType::EQ_NLT) {
            if (seq[c] < symbol) {
                return c;
            }
            if (seq[c] == symbol) {
                if (cnt == rank) {
                    return c;
                }
                cnt++;
            }
        }
        else if (symbol_matches(seq[c], symbol, op)) {
            if (cnt == rank) {
                return c;
            }
            cnt++;
        }
    }
    return std::nullopt;
}

// The position of the symbol of the class number `rank` (from 0) at or
// before `start`, counting backward.
template <typename Sym>
std::optional<size_t> select_bw(const std::vector<Sym>& seq, size_t start, size_t rank, size_t symbol, SeqOpType op)
{
    size_t cnt = 0;
    for (size_t c = start + 1; c > 0; c--)
    {
        size_t p = c - 1;
        if (p >= seq.size()) {
            continue;
        }
        if (symbol_matches(seq[p], symbol, op)) {
            if (cnt == rank) {
                return p;
            }
            cnt++;
        }
    }
    return std::nullopt;
}

// The length of the run of `symbol` that starts at `start`.
template <typename Sym>
size_t count_fw(const std::vector<Sym>& seq, size_t start, size_t symbol)
{
    size_t c = start;
    while (c < seq.size() && seq[c] == symbol) {
        c++;
    }
    return c - start;
}

// ---------------------------------------------------------------------------
// BTFL with two data streams: Multimap. Stream 0 holds the keys, stream 1
// the values, the structure stream a symbol per element: 0 for a key, then
// 1 for each of its values.

template <typename Key, typename Value>
struct MultimapModel {
    std::vector<Key> keys;
    std::vector<Value> values;
    std::vector<uint8_t> structure;

    size_t size() const {
        return keys.size();
    }

    // The structure position of key number `k`; the structure's size for
    // k == size().
    size_t key_structure_pos(size_t k) const
    {
        auto pos = select_fw(structure, 0, k, 0, SeqOpType::EQ);
        return pos ? *pos : structure.size();
    }

    // The values of key number `k`: the ordinal of its first value in
    // stream 1 and their number.
    struct ValuesWindow {
        size_t offset;
        size_t size;
    };

    ValuesWindow values_window(size_t k) const
    {
        size_t key_pos = key_structure_pos(k);
        size_t next_pos = key_structure_pos(k + 1);
        size_t offset = rank(structure, key_pos, 1, SeqOpType::EQ);
        return ValuesWindow{offset, next_pos - key_pos - 1};
    }

    std::vector<Value> values_of(size_t k) const
    {
        auto w = values_window(k);
        return std::vector<Value>(values.begin() + w.offset, values.begin() + w.offset + w.size);
    }

    FindResult find(const Key& key) const {
        return find_ge(keys, key);
    }

    // Inserts key number `k` with its values (k <= size()).
    void insert_at(size_t k, const Key& key, const std::vector<Value>& vals)
    {
        // At the end the positions are the sizes; no search.
        size_t key_pos = k == size() ? structure.size() : key_structure_pos(k);
        size_t value_off = k == size() ? values.size() : rank(structure, key_pos, 1, SeqOpType::EQ);

        keys.insert(keys.begin() + k, key);
        values.insert(values.begin() + value_off, vals.begin(), vals.end());

        std::vector<uint8_t> syms(1 + vals.size(), 1);
        syms[0] = 0;
        structure.insert(structure.begin() + key_pos, syms.begin(), syms.end());
    }

    void remove_at(size_t k)
    {
        size_t key_pos = key_structure_pos(k);
        auto w = values_window(k);
        keys.erase(keys.begin() + k);
        values.erase(values.begin() + w.offset, values.begin() + w.offset + w.size);
        structure.erase(structure.begin() + key_pos, structure.begin() + key_pos + 1 + w.size);
    }

    // Multimap::upsert: true if the key was there (its values replaced).
    bool upsert(const Key& key, const std::vector<Value>& vals)
    {
        auto f = find(key);
        if (f.found) {
            remove_at(f.pos);
        }
        insert_at(f.pos, key, vals);
        return f.found;
    }

    bool remove(const Key& key)
    {
        auto f = find(key);
        if (f.found) {
            remove_at(f.pos);
        }
        return f.found;
    }

    // Key ordinals [from, to) with their values.
    void remove_keys(size_t from, size_t to)
    {
        for (size_t c = to; c > from; c--) {
            remove_at(c - 1);
        }
    }

    // The streams agree: as many 0 symbols as keys, 1 symbols as values, and
    // a value never precedes the first key. Empty when they do.
    std::string check() const
    {
        if (rank(structure, structure.size(), 0, SeqOpType::EQ) != keys.size()) {
            return "the structure stream's count of symbol 0 is not the number of keys";
        }
        if (rank(structure, structure.size(), 1, SeqOpType::EQ) != values.size()) {
            return "the structure stream's count of symbol 1 is not the number of values";
        }
        if (structure.size() != keys.size() + values.size()) {
            return "the structure stream has a symbol other than 0 and 1";
        }
        if (!structure.empty() && structure[0] != 0) {
            return "the structure stream starts with a value";
        }
        return {};
    }
};

// ---------------------------------------------------------------------------
// The allocation map: a bitmap with LEVELS levels. Bit i of level L covers
// level-0 bits [i << L, (i + 1) << L) and is set (allocated) when any of them
// is. Positions are level-0 bits; a unit of level L is one bit of level L.

struct AllocationMapModel {
    static constexpr size_t LEVELS = 9;

    std::array<std::vector<uint8_t>, LEVELS> levels;

    size_t size() const {
        return levels[0].size();
    }

    size_t units(size_t level) const {
        return levels[level].size();
    }

    bool allocated(size_t level, size_t unit) const {
        return levels[level][unit] != 0;
    }

    // Grows by `bits` free level-0 bits; `bits` and size() are multiples of
    // 1 << (LEVELS - 1), as the container's leaves are.
    void expand(size_t bits)
    {
        size_t size0 = size() + bits;
        for (size_t ll = 0; ll < LEVELS; ll++) {
            levels[ll].resize(size0 >> ll, 0);
        }
    }

    // Sets or clears `count` units of `level` from unit `unit`, and every
    // level-0 bit under them; the levels above follow.
    void setup(size_t level, size_t unit, size_t count, bool allocate)
    {
        size_t from0 = unit << level;
        size_t to0 = std::min((unit + count) << level, size());
        for (size_t c = from0; c < to0; c++) {
            levels[0][c] = allocate;
        }
        rebuild(from0, to0);
    }

    // Recomputes the levels above 0 over the level-0 range [from0, to0).
    void rebuild(size_t from0, size_t to0)
    {
        size_t from = from0, to = to0;
        for (size_t ll = 1; ll < LEVELS; ll++) {
            from = from / 2;
            to = (to + 1) / 2;
            for (size_t c = from; c < to && c < levels[ll].size(); c++) {
                levels[ll][c] = levels[ll - 1][2 * c] | levels[ll - 1][2 * c + 1];
            }
        }
    }

    // Free units of the level in [0, end_unit).
    size_t rank(size_t level, size_t end_unit) const
    {
        size_t cnt = 0;
        for (size_t c = 0; c < end_unit && c < units(level); c++) {
            cnt += !levels[level][c];
        }
        return cnt;
    }

    size_t free_units(size_t level) const {
        return rank(level, units(level));
    }

    // The free unit number `rank` (from 0) at or after `start_unit`.
    std::optional<size_t> select0(size_t level, size_t start_unit, size_t rank) const
    {
        size_t cnt = 0;
        for (size_t c = start_unit; c < units(level); c++) {
            if (!levels[level][c]) {
                if (cnt == rank) {
                    return c;
                }
                cnt++;
            }
        }
        return std::nullopt;
    }

    // The number of free units of the level from `unit` on, up to the first
    // allocated one.
    size_t count_free(size_t level, size_t unit) const
    {
        size_t c = unit;
        while (c < units(level) && !levels[level][c]) {
            c++;
        }
        return c - unit;
    }

    bool all_allocated(size_t level, size_t unit, size_t count) const
    {
        for (size_t c = unit; c < unit + count; c++) {
            if (c >= units(level) || !levels[level][c]) {
                return false;
            }
        }
        return true;
    }

    // An allocation: `units` units of `level` from level-0 position `pos`.
    struct Extent {
        size_t pos;
        size_t units;
        size_t level;

        bool operator==(const Extent&) const = default;
        auto operator<=>(const Extent&) const = default;
    };

    // AllocationMap::find_unallocated: the free units of the level in order,
    // run by run, until `required` are found; a run is cut into extents of
    // at most `max_units` units, and the last one to what is still required.
    // Returns the number of units found.
    size_t find_unallocated(size_t level, size_t required, size_t max_units, std::vector<Extent>& out) const
    {
        auto push = [&](size_t unit, size_t len) {
            while (len > 0) {
                size_t n = std::min(len, max_units);
                out.push_back(Extent{unit << level, n, level});
                unit += n;
                len -= n;
            }
        };

        size_t sum = 0;
        auto unit = select0(level, 0, 0);
        while (unit)
        {
            size_t len = count_free(level, *unit);
            if (sum + len < required) {
                push(*unit, len);
                sum += len;
                unit = select0(level, *unit + len, 0);
            }
            else {
                push(*unit, required - sum);
                sum = required;
                break;
            }
        }
        return sum;
    }

    // The free units that AllocationMap::scan reports: free at their level
    // and, below the top level, with an allocated unit above. Sorted by
    // (level, unit). Independent of the leaves, which hold whole top-level
    // units.
    std::vector<std::pair<size_t, size_t>> maximal_free_units() const
    {
        std::vector<std::pair<size_t, size_t>> out;
        for (size_t ll = 0; ll < LEVELS; ll++) {
            for (size_t c = 0; c < units(ll); c++) {
                bool upper_allocated = ll == LEVELS - 1 || levels[ll + 1][c / 2];
                if (!levels[ll][c] && upper_allocated) {
                    out.emplace_back(ll, c);
                }
            }
        }
        return out;
    }

    // The units where this map and `other` differ, over the level-0 bits
    // both have, as (level, unit), sorted.
    std::vector<std::pair<size_t, size_t>> mismatches(const AllocationMapModel& other) const
    {
        std::vector<std::pair<size_t, size_t>> out;
        size_t size0 = std::min(size(), other.size());
        for (size_t ll = 0; ll < LEVELS; ll++) {
            for (size_t c = 0; c < (size0 >> ll); c++) {
                if (levels[ll][c] != other.levels[ll][c]) {
                    out.emplace_back(ll, c);
                }
            }
        }
        return out;
    }

    // The number of leaves the (sorted) allocations fall into, for leaves
    // that end at the level-0 positions `leaf_ends` (ascending).
    size_t count_leaves(const std::vector<Extent>& allocations, const std::vector<size_t>& leaf_ends) const
    {
        std::vector<size_t> touched;
        for (const auto& alc: allocations)
        {
            size_t from = alc.pos;
            size_t to = alc.pos + (alc.units << alc.level);
            size_t leaf_start = 0;
            for (size_t l = 0; l < leaf_ends.size(); l++) {
                if (from < leaf_ends[l] && to > leaf_start) {
                    touched.push_back(l);
                }
                leaf_start = leaf_ends[l];
            }
        }
        std::sort(touched.begin(), touched.end());
        touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
        return touched.size();
    }

    // AllocationMap::populate_allocation_pool for leaves ending at
    // `leaf_ends`. From the first leaf with a free unit of `level`, each
    // leaf moves its free runs, from the top level down to `level`, into
    // the pool (Pool::add(pos0, size0, level)), until the pool refuses one
    // at that level; then the next leaf with a free unit of `level`. Stops
    // when the pool has no room for `level`, holds less than `cost` level-0
    // blocks or a leaf adds nothing. Returns whether a leaf was updated.
    template <typename Pool>
    bool populate_allocation_pool(Pool& pool, size_t level, uint64_t cost, const std::vector<size_t>& leaf_ends)
    {
        auto leaf_of = [&](size_t pos0) {
            size_t l = 0;
            while (l < leaf_ends.size() && leaf_ends[l] <= pos0) {
                l++;
            }
            return l;
        };

        auto first = select0(level, 0, 0);
        size_t leaf = first ? leaf_of(*first << level) : leaf_ends.size();

        size_t cnt = 0;
        while (leaf < leaf_ends.size() && pool.has_room(level) && pool.level0_total() >= cost)
        {
            size_t base = leaf ? leaf_ends[leaf - 1] : 0;
            size_t limit = leaf_ends[leaf];

            bool updated = false;
            for (size_t ll = LEVELS; ll > level; ll--)
            {
                size_t lvl = ll - 1;
                size_t unit = base >> lvl;
                size_t end_unit = limit >> lvl;
                while (unit < end_unit)
                {
                    if (levels[lvl][unit]) {
                        unit++;
                        continue;
                    }
                    size_t len = 0;
                    while (unit + len < end_unit && !levels[lvl][unit + len]) {
                        len++;
                    }
                    if (!pool.add(unit << lvl, len << lvl, lvl)) {
                        break;
                    }
                    updated = true;
                    setup(lvl, unit, len, true);
                    unit += len;
                }
            }

            if (!updated) {
                break;
            }
            cnt++;

            auto next = select0(level, limit >> level, 0);
            leaf = next ? leaf_of(*next << level) : leaf_ends.size();
        }

        return cnt > 0;
    }
};

}
