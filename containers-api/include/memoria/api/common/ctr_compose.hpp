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

// L5 of the containers' API (docs/ctr-api-design.md, section 8):
// composition of containers, from L3's ranges and L4's sources.
//
// Sources over two keyed containers, merged in the order of keys (each
// takes containers or their pointers). Each is a range of entries, and a
// batch source that copies ranges of one side as slices of its frames
// (MergeSource, F5.4):
//
//   set_union(a, b, policy)         the keys of either; a key of both by the
//                                   policy
//   set_intersection(a, b, policy)  the keys of both, by the policy
//   set_difference(a, b)            the entries of a whose keys b has not
//
// Policies for a key of both (maps, multimaps): keep_left, keep_right,
// combine(fn), fn(left value, right value) -> a value the map takes; of a
// multimap, fn(left run, right run) -> a range of values, owned in the merge
// (std::vector).
//
// Operations (a snapshot to create in, where they make a container):
//
//   clone(snapshot, c, id)              a copy                         O(n)
//   split(snapshot, c, pos, id)         [pos, end) moves to a new      O(n - pos)
//                                       container, c keeps [0, pos)
//   split_at_key(snapshot, c, k, id)    split at lower_bound(c, k)
//   concat(a, b)                        b's entries after a's; b stays  O(size(b))
//   merge(snapshot, a, b, id, policy)   a new container of set_union   O(size(a) + size(b))
//
// Laws (tests/unit/ctr_compose_test.cpp): entries(clone(c)) == entries(c),
// and changes of one are not seen in the other; split, then concat, is the
// container; sizes add up; split_at_key leaves keys < k; concat of keyed
// containers requires last_key(a) < first_key(b) (else INVALID_ARGUMENT,
// nothing changed); the merges are the std::set_* algorithms of the entries.
//
// clone and split copy entries by frames, as column slices (ctr::source). The CoW
// stores could do both in O(log n) blocks (a clone shares the tree; the
// tree-level join makes concat O(log n)): that is the store's and the bt
// prototype's work, behind these same functions.

#include <memoria/api/common/ctr_ranges.hpp>
#include <memoria/api/common/ctr_sources.hpp>

#include <algorithm>
#include <functional>
#include <generator>
#include <iterator>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace memoria::ctr {

// ---------------------------------------------------------------------------
// Policies for a key of both containers.

struct keep_left_t {};
struct keep_right_t {};

template <typename Fn>
struct combine_t {
    Fn fn;
};

inline constexpr keep_left_t keep_left{};
inline constexpr keep_right_t keep_right{};

struct combine_fn {
    template <typename Fn>
    constexpr combine_t<std::decay_t<Fn>> operator()(Fn&& fn) const {
        return {std::forward<Fn>(fn)};
    }
};
inline constexpr combine_fn combine{};

namespace detail {

template <typename C>
using EntryT = std::ranges::range_reference_t<EntryRange<C>>;

// Entries with values: a map's (a value), a multimap's (a run).
template <typename C>
concept WithValues = KeyValueInput<C> || GroupInput<C>;

// What an entry's second is: of a map, a value; of a multimap, a run.
template <typename C>
struct EntryValue {
    using type = DTRef<ValueDT<C>>;
};

template <typename C>
    requires GroupInput<C>
struct EntryValue<C> {
    using type = std::remove_cvref_t<decltype(std::declval<const EntryT<C>&>().second)>;
};

template <typename C>
using EntryValueT = typename EntryValue<C>::type;

template <typename C, typename Policy>
struct MergedValue {
    using type = EntryValueT<C>;
};

// What combine's function gives.
template <typename C, typename Fn>
using CombinedT = std::remove_cvref_t<std::invoke_result_t<const Fn&, EntryValueT<C>, EntryValueT<C>>>;

template <typename C, typename Fn>
struct MergedValue<C, combine_t<Fn>> {
    using type = CombinedT<C, Fn>;
};

// Of a multimap, owned values: a run of one side and a range the function
// makes of two runs are one type then.
template <typename C, typename Fn>
    requires GroupInput<C>
struct MergedValue<C, combine_t<Fn>> {
    using type = std::vector<DTValue<RunDT<C>>>;
};

// An element of a merge: of a map, (key, value); of a multimap, (key,
// run); of a set, the key.
template <typename C, typename Policy>
struct MergedEntry {
    using type = DTRef<CtrKeyT<C>>;
};

template <typename C, typename Policy>
    requires WithValues<C>
struct MergedEntry<C, Policy> {
    using type = std::pair<DTRef<CtrKeyT<C>>, typename MergedValue<C, Policy>::type>;
};

template <typename C, typename Policy>
using MergedEntryT = typename MergedEntry<C, Policy>::type;

template <typename E>
decltype(auto) entry_key(const E& e) {
    if constexpr (Pair<E>) {
        return std::get<0>(e);
    }
    else {
        return e;
    }
}

// The entry of a key both have, by the policy.
template <typename C, typename Policy>
MergedEntryT<C, Policy> pick(const EntryT<C>& l, const EntryT<C>& r, const Policy& policy)
{
    if constexpr (!WithValues<C>) {
        return l;
    }
    else if constexpr (std::same_as<Policy, keep_right_t>) {
        return {l.first, r.second};
    }
    else if constexpr (std::same_as<Policy, keep_left_t>) {
        return {l.first, l.second};
    }
    else if constexpr (GroupInput<C>) {
        std::vector<DTValue<RunDT<C>>> run;
        for (auto&& v: std::invoke(policy.fn, l.second, r.second)) {
            run.emplace_back(dt_input<RunDT<C>, CtrProfileT<C>>(v));
        }
        return {l.first, std::move(run)};
    }
    else {
        return {l.first, std::invoke(policy.fn, l.second, r.second)};
    }
}

enum class MergeMode { union_, intersection, difference };

template <typename C, typename Policy, typename A, typename B>
std::generator<MergedEntryT<C, Policy>> merge_keys(A a, B b, Policy policy, MergeMode mode)
{
    auto la = entries(a);
    auto lb = entries(b);
    auto i = la.begin();
    auto j = lb.begin();
    const auto ie = la.end();
    const auto je = lb.end();

    auto only = [&](const EntryT<C>& e) -> MergedEntryT<C, Policy> {
        if constexpr (WithValues<C>) {
            return {e.first, e.second};
        }
        else {
            return e;
        }
    };

    while (i != ie && j != je) {
        auto l = *i;
        auto r = *j;
        const auto& lk = entry_key(l);
        const auto& rk = entry_key(r);
        if (lk < rk) {
            if (mode != MergeMode::intersection) {
                co_yield only(l);
            }
            ++i;
        }
        else if (rk < lk) {
            if (mode == MergeMode::union_) {
                co_yield only(r);
            }
            ++j;
        }
        else {
            if (mode != MergeMode::difference) {
                co_yield pick<C>(l, r, policy);
            }
            ++i;
            ++j;
        }
    }
    if (mode != MergeMode::intersection) {
        for (; i != ie; ++i) {
            co_yield only(*i);
        }
    }
    if (mode == MergeMode::union_) {
        for (; j != je; ++j) {
            co_yield only(*j);
        }
    }
}

template <typename A, typename B>
concept SameKeyed = Keyed<CtrT<A>> && std::same_as<CtrT<A>, CtrT<B>>;

// A policy's combined value: of a map, a value it takes; of a multimap, a
// range of values it takes.
template <typename C, typename Policy>
concept PolicyFor = std::same_as<Policy, keep_left_t> || std::same_as<Policy, keep_right_t> ||
    (KeyValueInput<C> && requires { typename MergedValue<C, Policy>::type; } &&
        ValueFor<typename MergedValue<C, Policy>::type, ValueDT<C>, CtrProfileT<C>>) ||
    (GroupInput<C> && requires { typename CombinedT<C, decltype(Policy::fn)>; } &&
        RunFor<CombinedT<C, decltype(Policy::fn)>, C>);

}

// ---------------------------------------------------------------------------
// Merges as sources (F5.4). The containers must outlive them.
//
// A merge is a range of entries (a generator over the two containers'
// entries, as std::set_* over them) and a batch source: into a container,
// the entries of one side below the other's next key are copied as slices
// of its frames' columns (FrameSource's copy), their number found by a
// galloping search in the frame's keys; a key of both goes by the policy
// (keep_left, keep_right: one side's entry copied, the other's passed;
// combine: the function's value, an entry put as a range source puts it).

template <typename C, typename Policy>
class MergeSource {
    using SizeT = detail::SizeOf<C>;

    const C* a_;
    const C* b_;
    Policy policy_;
    detail::MergeMode mode_;

    Cursor<C> ca_{};
    Cursor<C> cb_{};
    bool started_{};

    std::optional<std::generator<detail::MergedEntryT<C, Policy>>> gen_{};

    // The entries of the cursor's frame from it that are below `key`: a
    // galloping search (1, 2, 4, ...), then a binary one. The first is.
    template <typename Key>
    static size_t count_below(const Cursor<C>& cur, const Key& key)
    {
        const auto keys = cur.keys_rest();
        const size_t m = keys.size();
        size_t bound = 1;
        while (bound < m && keys[bound] < key) {
            bound *= 2;
        }
        size_t lo = bound / 2 + 1;              // keys[bound / 2] < key
        size_t hi = bound < m ? bound : m;      // keys[bound] >= key, or the end
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (keys[mid] < key) {
                lo = mid + 1;
            }
            else {
                hi = mid;
            }
        }
        return lo;
    }

    // As timsort's merge: entry by entry, until one side has given this
    // many in a row; then a galloping search for how many more it gives,
    // copied as slices. A slice costs more than a few entries (the columns'
    // spans, the structure's slice, the runs' bounds), and a search on every
    // entry was most of what keys interleaved one by one cost
    // (Map<BigInt, BigInt>: 316 instructions per entry by slices and
    // searches, 173 by the merged range's entries).
    static constexpr size_t GallopAfter = 8;
    size_t streak_a_{};
    size_t streak_b_{};

    // One entry of the cursor, as a range source puts it.
    template <typename In>
    static void put_one(In& in, Cursor<C>& cur)
    {
        detail::put<C>(in.buffer(), cur.entry());
        cur.advance(1);
    }

    // n <= rest_in_chunk() entries of the cursor, with their runs: the
    // frame's slices, then (a frame's last entry) the heads after it.
    template <typename In>
    static void copy(In& in, Cursor<C>& cur, size_t n)
    {
        const auto& f = *cur.frame();
        const size_t idx = cur.index_in_chunk();
        detail::copy_frame_entries(in, f, idx, n);
        if constexpr (CtrFrameT<C>::Streams == 2) {
            if (idx + n == f.stream(0).size) {
                for (auto ch = cur.chunk()->next_chunk(); ch; ch = ch->next_chunk()) {
                    const auto next = detail::load_frame<C>(ch, CtrFrameT<C>::request_all());
                    detail::copy_frame_head(in, *next);
                    if (next->stream(0).size > 0) {
                        break;
                    }
                }
            }
        }
        cur.advance(static_cast<SizeT>(n));
    }

    // A key of both: by the policy.
    template <typename In>
    void take_both(In& in)
    {
        if constexpr (!detail::WithValues<C> || std::same_as<Policy, keep_left_t>) {
            put_one(in, ca_);
            cb_.advance(1);
        }
        else if constexpr (std::same_as<Policy, keep_right_t>) {
            put_one(in, cb_);
            ca_.advance(1);
        }
        else {
            detail::put<C>(in.buffer(), detail::pick<C>(ca_.entry(), cb_.entry(), policy_));
            ca_.advance(1);
            cb_.advance(1);
        }
    }

    // Whether the merge has entries left.
    bool more() const noexcept
    {
        const bool ha = static_cast<bool>(ca_);
        const bool hb = static_cast<bool>(cb_);
        switch (mode_) {
            case detail::MergeMode::union_:       return ha || hb;
            case detail::MergeMode::intersection: return ha && hb;
            case detail::MergeMode::difference:   return ha;
        }
        return false;
    }

public:
    using SourceCtr = C;

    MergeSource(const C* a, const C* b, Policy policy, detail::MergeMode mode):
        a_(a), b_(b), policy_(std::move(policy)), mode_(mode) {}

    // Whether the entries are of the container `target` (a batch into it
    // would change the leaves they borrow).
    bool borrows(const void* target) const noexcept {
        return target == static_cast<const void*>(a_) || target == static_cast<const void*>(b_);
    }

    // As a range: the merged entries, once.
    auto begin()
    {
        gen_.emplace(detail::merge_keys<C>(a_, b_, policy_, mode_));
        return gen_->begin();
    }

    auto end() noexcept { return std::default_sentinel; }

    template <typename Buffer>
    bool fill(Buffer& b, size_t n)
    {
        InputFrame<C> in(b);
        if (!started_) {
            started_ = true;
            ca_ = cursor(a_, SizeT{0});
            cb_ = cursor(b_, SizeT{0});
        }

        size_t added = 0;
        while (added < n && more())
        {
            const bool ha = static_cast<bool>(ca_);
            const bool hb = static_cast<bool>(cb_);
            if (ha && hb) {
                const auto ka = ca_.key();
                const auto kb = cb_.key();
                if (ka < kb) {
                    streak_b_ = 0;
                    const bool copied = mode_ != detail::MergeMode::intersection;
                    if (++streak_a_ < GallopAfter) {
                        if (copied) {
                            put_one(in, ca_);
                            added++;
                        }
                        else {
                            ca_.advance(1);
                        }
                    }
                    else {
                        const size_t k = count_below(ca_, kb);
                        if (copied) {
                            copy(in, ca_, k);
                            added += k;
                        }
                        else {
                            ca_.advance(static_cast<SizeT>(k));
                        }
                    }
                }
                else if (kb < ka) {
                    streak_a_ = 0;
                    const bool copied = mode_ == detail::MergeMode::union_;
                    if (++streak_b_ < GallopAfter) {
                        if (copied) {
                            put_one(in, cb_);
                            added++;
                        }
                        else {
                            cb_.advance(1);
                        }
                    }
                    else {
                        const size_t k = count_below(cb_, ka);
                        if (copied) {
                            copy(in, cb_, k);
                            added += k;
                        }
                        else {
                            cb_.advance(static_cast<SizeT>(k));
                        }
                    }
                }
                else {
                    streak_a_ = streak_b_ = 0;
                    if (mode_ != detail::MergeMode::difference) {
                        take_both(in);
                        added++;
                    }
                    else {
                        ca_.advance(1);
                        cb_.advance(1);
                    }
                }
            }
            else {
                // One side is left, and more() says it is taken.
                auto& cur = ha ? ca_ : cb_;
                const size_t k = std::min(cur.rest_in_chunk(), n - added);
                copy(in, cur, k);
                added += k;
            }
        }
        return !more();
    }
};

namespace detail {

template <typename C, typename Policy>
struct IsChunkSource<MergeSource<C, Policy>>: std::true_type {};

}

struct set_union_fn {
    template <typename A, typename B, typename Policy = keep_left_t>
        requires detail::SameKeyed<A, B> && detail::PolicyFor<detail::CtrT<A>, Policy>
    auto operator()(const A& a, const B& b, Policy policy = {}) const {
        using C = detail::CtrT<A>;
        return MergeSource<C, Policy>(&detail::ctr_of(a), &detail::ctr_of(b), std::move(policy),
                                      detail::MergeMode::union_);
    }
};
inline constexpr set_union_fn set_union{};

struct set_intersection_fn {
    template <typename A, typename B, typename Policy = keep_left_t>
        requires detail::SameKeyed<A, B> && detail::PolicyFor<detail::CtrT<A>, Policy>
    auto operator()(const A& a, const B& b, Policy policy = {}) const {
        using C = detail::CtrT<A>;
        return MergeSource<C, Policy>(&detail::ctr_of(a), &detail::ctr_of(b), std::move(policy),
                                      detail::MergeMode::intersection);
    }
};
inline constexpr set_intersection_fn set_intersection{};

struct set_difference_fn {
    template <typename A, typename B>
        requires detail::SameKeyed<A, B>
    auto operator()(const A& a, const B& b) const {
        using C = detail::CtrT<A>;
        return MergeSource<C, keep_left_t>(&detail::ctr_of(a), &detail::ctr_of(b), keep_left,
                                           detail::MergeMode::difference);
    }
};
inline constexpr set_difference_fn set_difference{};

// ---------------------------------------------------------------------------
// Operations.

struct clone_fn {
    template <typename Snapshot, typename C, typename ID>
        requires Chunked<detail::CtrT<C>>
    auto operator()(Snapshot& snapshot, const C& c, const ID& id) const {
        return build(snapshot, CtrNameT<detail::CtrT<C>>(), id, source(c));
    }
};
inline constexpr clone_fn clone{};

// [pos, end) to a new container; c keeps [0, pos).
struct split_fn {
    template <typename Snapshot, typename C, typename ID>
        requires Chunked<detail::CtrT<C>> && Removable<detail::CtrT<C>> && detail::Writable<C>
    auto operator()(Snapshot& snapshot, C& c, detail::SizeOf<detail::CtrT<C>> pos, const ID& id) const {
        auto& ctr = detail::ctr_of(c);
        const auto size = ctr.size();
        auto tail = build(snapshot, CtrNameT<detail::CtrT<C>>(), id, source(c, pos, size));
        erase(c, pos, size);
        return tail;
    }
};
inline constexpr split_fn split{};

// Keys not less than `key` to a new container.
struct split_at_key_fn {
    template <typename Snapshot, typename C, typename K, typename ID>
        requires Keyed<detail::CtrT<C>> && Removable<detail::CtrT<C>> && KeyFor<K, detail::CtrT<C>> &&
                 detail::Writable<C>
    auto operator()(Snapshot& snapshot, C& c, const K& key, const ID& id) const {
        // The position first: the cursor borrows c's leaf, which split
        // changes; it must not live through the split.
        const auto pos = lower_bound(c, key).position();
        return split(snapshot, c, pos, id);
    }
};
inline constexpr split_at_key_fn split_at_key{};

// b's entries after a's; b is not changed.
struct concat_fn {
    template <typename A, typename B>
        requires Chunked<detail::CtrT<A>> && std::same_as<CtrNameT<detail::CtrT<A>>, CtrNameT<detail::CtrT<B>>> &&
                 detail::Writable<A>
    void operator()(A& a, const B& b) const {
        append(a, source(b));
    }
};
inline constexpr concat_fn concat{};

// A new container of set_union(a, b, policy).
struct merge_fn {
    template <typename Snapshot, typename A, typename B, typename ID, typename Policy = keep_left_t>
        requires detail::SameKeyed<A, B> && detail::PolicyFor<detail::CtrT<A>, Policy>
    auto operator()(Snapshot& snapshot, const A& a, const B& b, const ID& id, Policy policy = {}) const {
        return build(snapshot, CtrNameT<detail::CtrT<A>>(), id, set_union(a, b, std::move(policy)));
    }
};
inline constexpr merge_fn merge{};

}
