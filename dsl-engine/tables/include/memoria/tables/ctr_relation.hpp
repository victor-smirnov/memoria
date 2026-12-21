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

// Memoria's containers as relations of the table model (docs/sql-engine-design.md,
// 3.5 and 3.8), over the containers' API concepts (docs/ctr-api-design.md):
//
//   Map<K, V>        (key, value)   key {key}
//   Set<K>           (key)          key {key}
//   Multimap<K, V>   (key, value)   a row per value; no key
//   Vector<T>        (pos, value)   key {pos}
//
// Every one has the order of its first column, ascending, and three patterns:
// 0 a scan, 1 an eq on the first column, 2 a range on it; each gives the rows in
// that order. A binding of another type than the column's, or a null, selects
// nothing. The container outlives the relation's cursors.

#include <memoria/tables/relation.hpp>

#include <memoria/api/common/ctr_ranges.hpp>
#include <memoria/core/datatypes/catalog.hpp>

#include <bit>
#include <cmath>
#include <optional>

namespace memoria::tables {

namespace detail {

template <typename V>
lw::AnyVal checked_value(Expected<V> v)
{
    if (!v) {
        panic("a container's value: {}", v.error());
    }
    return *v;
}

template <typename DT, typename View>
lw::AnyVal to_cell(lw::Arena& arena, const View& v)
{
    return checked_value(to_writ<DT>(arena, DTTViewType<DT>(v)));
}

}

template <typename CtrPtr>
class CtrRelation final: public Relation {
    using C = ctr::detail::CtrT<CtrPtr>;

    static constexpr bool Keyed = ctr::Searchable<C>;
    static constexpr bool IsGrouped = ctr::Grouped<C>;
    static constexpr bool IsPaired = ctr::Paired<C>;

    using KeyDT = ctr::CtrKeyT<C>;
    using KeyView = DTTViewType<KeyDT>;

    static_assert(Keyed || (!IsGrouped && !IsPaired),
                  "a container without a search by key is read by position: of one column (a Vector)");

    template <typename CC>
    struct ValueOf { using Type = KeyDT; };
    template <ctr::Paired CC>
    struct ValueOf<CC> { using Type = ctr::CtrValueT<CC>; };
    template <ctr::Grouped CC>
    struct ValueOf<CC> { using Type = ctr::CtrRunValueT<CC>; };
    using ValueDT = typename ValueOf<C>::Type;

    using CursorT = ctr::Cursor<C>;

public:
    CtrRelation(CtrPtr ctr, std::string name): ctr_(std::move(ctr)), name_(std::move(name))
    {
        if constexpr (Keyed) {
            schema_.columns.push_back(Column{"key", ColType::of<KeyDT>(), false});
            if constexpr (IsPaired || IsGrouped) {
                schema_.columns.push_back(Column{"value", ColType::of<ValueDT>(), false});
            }
        }
        else {
            schema_.columns.push_back(Column{"pos", ColType::of<BigInt>(), false});
            schema_.columns.push_back(Column{"value", ColType::of<KeyDT>(), false});
        }
        if constexpr (!IsGrouped) {
            schema_.keys.push_back(ColumnSet{0});
        }
        schema_.orders.push_back(Order{SortKey{0, false}});

        const double n = double(ctr::detail::ctr_of(ctr_).size());
        const double depth = std::log2(n + 2) + 1;
        patterns_.push_back(AccessPattern{{}, std::nullopt, 0, n + 1, uint64_t(n)});
        patterns_.push_back(AccessPattern{ColumnSet{0}, std::nullopt, 0, depth, 1});
        patterns_.push_back(AccessPattern{{}, 0, 0, depth + n / 3, uint64_t(n / 3)});
    }

    const Schema& schema() const noexcept override { return schema_; }
    std::span<const AccessPattern> patterns() const noexcept override { return patterns_; }
    std::string name() const override { return name_; }

    std::unique_ptr<Cursor> open(uint32_t pattern, const Bindings& b) const override
    {
        check_bindings(pattern, b);
        auto cur = std::make_unique<Rows>(*this);
        if (pattern == 1) {
            cur->eq(b.eq_value(0));
        }
        else {
            cur->range(b.lo(), b.hi());
        }
        return cur;
    }

private:
    class Rows final: public Cursor {
    public:
        explicit Rows(const CtrRelation& r): r_(r) {}

        void eq(lw::AnyVal v) { range(Bound{v, true}, Bound{v, true}); }

        void range(const std::optional<Bound>& lo, const std::optional<Bound>& hi)
        {
            const auto& c = r_.ctr_;
            if constexpr (Keyed) {
                if (hi) {
                    hi_ = from_writ<KeyDT>(hi->value);
                    hi_inclusive_ = hi->inclusive;
                    if (!hi_) {
                        return;   // nothing: done_ stays true
                    }
                }
                if (lo) {
                    auto k = from_writ<KeyDT>(lo->value);
                    if (!k) {
                        return;
                    }
                    cur_ = ctr::lower_bound(c, *k);
                    if (!lo->inclusive) {
                        while (cur_ && cur_.key() == *k) {
                            cur_.advance();
                        }
                    }
                }
                else {
                    cur_ = ctr::cursor(c, 0);
                }
            }
            else {
                const int64_t size = int64_t(ctr::detail::ctr_of(c).size());
                int64_t from = 0, to = size;
                if (lo) {
                    auto p = from_writ<BigInt>(lo->value);
                    if (!p) {
                        return;
                    }
                    from = lo->inclusive ? *p : *p + 1;
                }
                if (hi) {
                    auto p = from_writ<BigInt>(hi->value);
                    if (!p) {
                        return;
                    }
                    to = hi->inclusive ? *p + 1 : *p;
                }
                from = std::max<int64_t>(from, 0);
                to = std::min(to, size);
                if (from >= to) {
                    return;
                }
                pos_ = from;
                end_ = to;
                cur_ = ctr::cursor(c, from);
            }
            done_ = false;
        }

        bool next(RowBatch& out) override
        {
            out.clear();
            if constexpr (IsGrouped) {
                fill_grouped(out);
            }
            else {
                while (!done_ && !out.full()) {
                    if (!cur_ || past_end()) {
                        done_ = true;
                        break;
                    }
                    auto cells = out.append();
                    if constexpr (Keyed) {
                        cells[0] = detail::to_cell<KeyDT>(out.arena(), cur_.key());
                        if constexpr (IsPaired) {
                            cells[1] = detail::to_cell<ValueDT>(out.arena(), cur_.value());
                        }
                    }
                    else {
                        cells[0] = detail::to_cell<BigInt>(out.arena(), pos_++);
                        cells[1] = detail::to_cell<KeyDT>(out.arena(), cur_.key());
                    }
                    cur_.advance();
                }
            }
            return !out.empty();
        }

    private:
        bool past_end() const
        {
            if constexpr (Keyed) {
                if (!hi_) {
                    return false;
                }
                const KeyView k = cur_.key();
                return hi_inclusive_ ? *hi_ < k : !(k < *hi_);
            }
            else {
                return pos_ >= end_;
            }
        }

        void fill_grouped(RowBatch& out) requires IsGrouped
        {
            while (!done_ && !out.full()) {
                if (!run_) {
                    if (!cur_ || past_end()) {
                        done_ = true;
                        break;
                    }
                    run_.emplace(cur_.run());
                    it_.emplace(run_->begin());
                }
                for (; *it_ != run_->end() && !out.full(); ++*it_) {
                    auto cells = out.append();
                    cells[0] = detail::to_cell<KeyDT>(out.arena(), cur_.key());
                    cells[1] = detail::to_cell<ValueDT>(out.arena(), **it_);
                }
                if (*it_ == run_->end()) {
                    it_.reset();
                    run_.reset();
                    cur_.advance();
                }
            }
        }

        template <typename CC>
        struct RunOf { using Range = int; using It = int; };
        template <ctr::Grouped CC>
        struct RunOf<CC> {
            using Range = decltype(std::declval<const ctr::Cursor<CC>&>().run());
            using It = decltype(std::declval<const Range&>().begin());
        };

        const CtrRelation& r_;
        CursorT cur_;
        bool done_{true};
        std::optional<KeyView> hi_;
        bool hi_inclusive_{};
        int64_t pos_{}, end_{};
        std::optional<typename RunOf<C>::Range> run_;
        std::optional<typename RunOf<C>::It> it_;
    };

    CtrPtr ctr_;
    std::string name_;
    Schema schema_;
    std::vector<AccessPattern> patterns_;
};

// The container as a relation; `ctr` is a container or a pointer to one.
template <typename CtrPtr>
RelationPtr ctr_relation(CtrPtr ctr, std::string name = "ctr")
{
    return std::make_shared<CtrRelation<CtrPtr>>(std::move(ctr), std::move(name));
}

}
