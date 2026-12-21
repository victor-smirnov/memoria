
// Copyright 2011-2025 Victor Smirnov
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

#include <memoria/prototypes/bt/bt_names.hpp>

#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/rides/driver.hpp>
#include <memoria/prototypes/bt/rides/standard.hpp>

#include <memoria/prototypes/bt/bt_leaf_scan.hpp>

#include <limits>

namespace memoria {

namespace bt {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) FindPart {
    using MyType = bt::ReadCtr<Ctx>;

public:
    // Types: the context Ctx

    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using Position = typename Ctx::layout::Position;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using TreePathT = typename Ctx::nodes::TreePathT;
    using BlockIteratorStatePtr = IterSharedPtr<bt::BlockIterState<Ctx>>;
    using ShuttleTypes = bt::ShuttleTypes<Ctx>;

    using LeafStreamsStructList = typename Ctx::layout::LeafStreamsStructList;

    template <typename LeafPath>
    using TargetType = typename Ctx::layout::template TargetType<LeafPath>;

    struct SizesFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.size_sums(std::forward<decltype(args)>(args)...);
        }
    };
    Expected<Position> ctr_sizes(this const MyType& self)
    {
        LOGOS_TRY(auto node, self.ctr_get_root_node());
        return self.node_dispatcher().dispatch(node, SizesFn());
    }

    // The size of the container: the number of entries of its first data
    // stream (the keys of a Multimap).
    Expected<CtrSizeT> ctr_size(this const MyType& self)
    {
        LOGOS_TRY(auto sizes, self.ctr_sizes());
        return sizes[0];
    }

    // The container API (TEMPORARY boundary).
    CtrSizeT size(this const MyType& self)
    {
        return value_or_throw(self.ctr_size());
    }

public:
    template <typename StateTypeT>
    Expected<IterSharedPtr<StateTypeT>> ctr_next_leaf(this const MyType& self, const StateTypeT* current)
    {

        IterSharedPtr<StateTypeT> state = self.make_block_iterator_state(std::type_identity<StateTypeT>{});
        state->prepare_ride(*current);
        auto tmp = current->prepare_next_leaf();
        LOGOS_TRY(auto has_next, self.ctr_get_next_node(state->path(), 0));
        if (has_next) {
            state->iter_carry_prefix_to_next_leaf(*current);
            state->on_next_leaf(tmp);
            state->iter_prefix_source("ctr_next_leaf");
            return std::move(state);
        }
        else {
            return IterSharedPtr<StateTypeT>{};
        }
    }

    // The next leaf with entries of stream S: leaves of none after this one
    // (a multimap's leaves of values only, under S = 0) are passed by the
    // sizes in their parents, not visited (ctr_get_next_node_in). Not a ride:
    // the path moves as ctr_next_leaf's does, and the prefixes are carried,
    // the passed subtrees' sizes added. Null when no leaf after this one has
    // entries of S.
    template <size_t S, typename StateTypeT>
    Expected<IterSharedPtr<StateTypeT>> ctr_next_leaf_in(this const MyType& self, const StateTypeT* current)
    {
        IterSharedPtr<StateTypeT> state = self.make_block_iterator_state(std::type_identity<StateTypeT>{});
        state->prepare_ride(*current);
        auto tmp = current->prepare_next_leaf();
        Position skipped{};
        LOGOS_TRY(auto has_next, self.template ctr_get_next_node_in<S>(state->path(), 0, skipped));
        if (!has_next) {
            return IterSharedPtr<StateTypeT>{};
        }
        if (current->iter_prefix_valid()) {
            Position p = current->iter_leaf_prefix();
            const Position sizes = self.ctr_leaf_sizes(current->path().leaf());
            for (size_t s = 0; s < static_cast<size_t>(Ctx::layout::table.streams); s++) {
                p[s] += sizes[s] + skipped[s];
            }
            state->iter_set_leaf_prefix(p);
        }
        else {
            state->iter_invalidate_prefix();
        }
        state->on_next_leaf(tmp);
        state->iter_prefix_source("ctr_next_leaf_in");
        return std::move(state);
    }

    template <typename StateTypeT>
    Expected<IterSharedPtr<StateTypeT>> ctr_prev_leaf(this const MyType& self, const StateTypeT* current)
    {

        IterSharedPtr<StateTypeT> state = self.make_block_iterator_state(std::type_identity<StateTypeT>{});
        state->prepare_ride(*current);
        auto tmp = current->prepare_prev_leaf();

        LOGOS_TRY(auto has_prev, self.ctr_get_prev_node(state->path(), 0));
        if (has_prev) {
            state->iter_carry_prefix_to_prev_leaf(*current);
            state->on_prev_leaf(tmp);
            state->iter_prefix_source("ctr_prev_leaf");
            return std::move(state);
        }
        else {
            return IterSharedPtr<StateTypeT>{};
        }
    }


    // Leaf scans. ctr_scan_leaves<S>(start, fn) calls fn(state) for every
    // leaf from `start`'s, forward: the first time at `start`'s position, then
    // at the start of each next leaf. `state` is the scan's own copy of
    // `start`, which moves to the next leaf in place (no new iterator per
    // leaf, no ride): its path goes to the next leaf, its prefixes add the
    // sizes of the leaf it leaves, so iter_leaf_prefix() stays a read. fn may
    // change the leaf (clone its path, update it) but not the tree's shape.
    // fn returns a LeafScanStep (or Expected of one): on to the next leaf,
    // stop, or skip to global position `target` of stream S, a ride from the
    // state's position (not from the root) for scans over sparse positions.
    // The result: true when fn stopped the scan, false when it passed the
    // last leaf (or a skip went past the end).

    template <int S, typename StateTypeT, typename Fn>
    Expected<bool> ctr_scan_leaves(this const MyType& self, const StateTypeT* start, Fn&& fn)
    {
        if (!start || start->is_before_start()) {
            return false;
        }

        IterSharedPtr<StateTypeT> state = self.make_block_iterator_state(std::type_identity<StateTypeT>{});
        state->prepare_ride(*start);
        state->finish_ride(static_cast<size_t>(start->iter_leaf_position(S)),
                           static_cast<size_t>(self.ctr_leaf_sizes(start->path().leaf())[S]), false);
        state->iter_prefix_source("ctr_scan_leaves");

        while (true)
        {
            LeafScanStep step;
            if constexpr (std::is_same_v<std::remove_cvref_t<decltype(fn(*state))>, LeafScanStep>) {
                step = fn(*state);
            }
            else {
                LOGOS_TRY(auto st, fn(*state));
                step = st;
            }

            if (step.kind == LeafScanStep::Kind::stop) {
                return true;
            }
            else if (step.kind == LeafScanStep::Kind::skip)
            {
                const CtrSizeT here = state->iter_leaf_prefix(S) + static_cast<CtrSizeT>(state->iter_leaf_position(S));
                const CtrSizeT target = static_cast<CtrSizeT>(step.target);
                if (target < here) {
                    return make_error(ErrorCode::INVALID_ARGUMENT, "ctr_scan_leaves: a skip back from {} to {}", here, target);
                }
                const size_t size = static_cast<size_t>(self.ctr_leaf_sizes(state->path().leaf())[S]);
                const size_t pos = static_cast<size_t>(state->iter_leaf_position(S));
                if (pos < size && target - here < static_cast<CtrSizeT>(size - pos)) {
                    // In this leaf: fn is called here again at the new position.
                    state->finish_ride(pos + static_cast<size_t>(target - here), size, false);
                    continue;
                }
                if (pos < size) {
                    LOGOS_TRY(auto next, self.template ctr_skip_fw<S>(state.get(), target - here));
                    if (!next || next->is_after_end()) {
                        return false;
                    }
                    state = std::move(next);
                    continue;
                }
                // At the end of the leaf: to the next one, then on from there.
                const CtrSizeT rest = target - here;
                LOGOS_TRY(bool moved, self.ctr_scan_next_leaf(*state));
                if (!moved) {
                    return false;
                }
                if (rest > 0) {
                    LOGOS_TRY(auto next, self.template ctr_skip_fw<S>(state.get(), rest));
                    if (!next || next->is_after_end()) {
                        return false;
                    }
                    state = std::move(next);
                }
                continue;
            }

            LOGOS_TRY(bool moved, self.ctr_scan_next_leaf(*state));
            if (!moved) {
                return false;
            }
        }
    }

    // The scan's step to the next leaf, in place.
    template <typename StateTypeT>
    Expected<bool> ctr_scan_next_leaf(this const MyType& self, StateTypeT& state)
    {
        // The prefixes are read before the path moves (a read checks them
        // against the path's leaf).
        const bool valid = state.iter_prefix_valid();
        Position p = valid ? state.iter_leaf_prefix() : Position{};
        const Position sizes = self.ctr_leaf_sizes(state.path().leaf());
        auto tmp = state.prepare_next_leaf();
        LOGOS_TRY(auto has_next, self.ctr_get_next_node(state.path(), 0));
        if (!has_next) {
            return false;
        }
        if (valid) {
            for (size_t s = 0; s < bt::BlockIterState<Ctx>::Streams; s++) {
                p[s] += sizes[s];
            }
            state.iter_set_leaf_prefix(p);
        }
        else {
            state.iter_invalidate_prefix();
        }
        state.on_next_leaf(tmp);
        // A new iterator per leaf had empty caches (the spans of the leaf's
        // data); the scan's state drops those of the leaf it left.
        state.iter_reset_caches();
        state.iter_prefix_source("ctr_scan_leaves");
        return true;
    }

    // Rides (bt/rides): the iterator at the end of ride RD, made by the
    // compiled driver. The iterator's prefixes follow from the child indexes
    // the ride read and chose: from the root, the children before its path
    // in every branch; from an iterator, that iterator's prefixes with the
    // levels the ride changed replaced. The chunk sets its position and its
    // caches in finish_ride() from the ride's final leaf position and size.

    // The children before child `idx` of a branch, in every stream.
    Position ctr_branch_prefix(this const MyType& self, const TreeNodeConstPtr& node, size_t idx)
    {
        Position out{};
        self.branch_dispatcher().dispatch(node, typename bt::BlockIterState<Ctx>::BranchPrefixFn{}, idx, out);
        return out;
    }

    template <const auto& RD, typename StateTypeT, typename Target = uint64_t>
    Expected<IterSharedPtr<StateTypeT>> ctr_ride_root(this const MyType& self, std::type_identity<StateTypeT> state_tag,
                                                      const Target& target = Target{}, rides::Result* result = nullptr)
    {
        static_assert(rides::ride_of(RD).start == rides::Start::root, "ctr_ride_root: a ride from the root");

        // The ride builds its path in the state's (a pooled state keeps its
        // path's storage).
        IterSharedPtr<StateTypeT> state = self.make_block_iterator_state(state_tag);
        static const TreePathT empty{};   // a ride from the root starts from no path
        // The result read in place, [[indeterminate]]: C++26 would zero the
        // ride indexes it holds before the call writes them (and LOGOS_TRY
        // would copy it, zeroed again).
        auto ride [[indeterminate]] = rides::run_into<RD>(self, empty, 0, target, state->path());
        if (!ride) [[unlikely]] {
            return std::unexpected(std::move(ride.error()));
        }
        auto& r = *ride;
        if (result) {
            *result = r.result;
        }

        // The prefixes stay pending (the children the ride chose): a point
        // read does not read them, a read or a change of the path sums them.
#ifndef NDEBUG
        for (size_t l = 1; l < state->path().size(); l++) {
            MEMORIA_ASSERT(r.indexes.has_chosen(l), ==, true);
        }
#endif
        state->iter_set_prefix_pending(r.indexes.chosen);
        state->finish_ride(r.result.leaf_pos, r.result.leaf_size, r.result.before_start);
        state->iter_prefix_source(rides::ride_of(RD).name);
        return std::move(state);
    }

    // From `current`, at position `start_pos` of the ride's stream in its
    // leaf. With `result`, the ride's result too (its accumulators).
    template <const auto& RD, typename StateTypeT, typename Target = uint64_t>
    Expected<IterSharedPtr<StateTypeT>> ctr_ride_from(this const MyType& self, const StateTypeT* current, size_t start_pos,
                                                      const Target& target = Target{}, rides::Result* result = nullptr)
    {
        static_assert(rides::ride_of(RD).start == rides::Start::forward || rides::ride_of(RD).start == rides::Start::backward,
                      "ctr_ride_from: a ride from a position");

        auto ride [[indeterminate]] = rides::run_at<RD>(self, current->path(), start_pos, target);   // as in ctr_ride_root()
        if (!ride) [[unlikely]] {
            return std::unexpected(std::move(ride.error()));
        }
        auto& r = *ride;
        if (result) {
            *result = r.result;
        }

        IterSharedPtr<StateTypeT> next = self.make_block_iterator_state(std::type_identity<StateTypeT>{});
        next->prepare_ride(*current);
        next->path() = std::move(r.path);

        if (current->iter_prefix_valid())
        {
            const TreePathT& from = current->path();
            const TreePathT& to = next->path();
            Position p = current->iter_leaf_prefix();
            for (size_t l = 1; l < to.size(); l++)
            {
                if (r.indexes.has_chosen(l))
                {
                    MEMORIA_ASSERT(r.indexes.has_started(l), ==, true);
                    Position new_part = self.ctr_branch_prefix(to[l], r.indexes.chosen[l]);
                    Position old_part = self.ctr_branch_prefix(from[l], r.indexes.started[l]);
                    for (size_t s = 0; s < bt::BlockIterState<Ctx>::Streams; s++) {
                        p[s] += new_part[s];
                        p[s] -= old_part[s];
                    }
                }
            }
            next->iter_set_leaf_prefix(p);
        }
        else {
            next->iter_invalidate_prefix();
        }

        next->finish_ride(r.result.leaf_pos, r.result.leaf_size, r.result.before_start);
        next->iter_prefix_source(rides::ride_of(RD).name);
        return std::move(next);
    }

    // A forward ride RD from a chunk of stream S (layout index) at its
    // position. Nothing when the chunk's offset is past the end of its leaf.
    template <const auto& RD, int S, typename StateTypeT, typename Target>
    Expected<IterSharedPtr<StateTypeT>> ctr_ride_fw_from(this const MyType& self, const StateTypeT* current, const Target& target,
                                                         rides::Result* result = nullptr)
    {
        // The position in the leaf (a chunk's offset in its chunk is not:
        // a multimap's values chunk counts from its run's start).
        const size_t size = static_cast<size_t>(self.ctr_leaf_sizes(current->path().leaf())[S]);
        if (static_cast<size_t>(current->iter_leaf_position(S)) >= size) {
            return IterSharedPtr<StateTypeT>{};
        }
        const size_t pos = static_cast<size_t>(current->iter_leaf_position(S));
        return self.template ctr_ride_from<RD>(current, pos, target, result);
    }

    // A backward ride RD from a chunk of stream S. Nothing from before the
    // start.
    template <const auto& RD, int S, typename StateTypeT, typename Target>
    Expected<IterSharedPtr<StateTypeT>> ctr_ride_bw_from(this const MyType& self, const StateTypeT* current, const Target& target)
    {
        if (current->is_before_start()) {
            return IterSharedPtr<StateTypeT>{};
        }
        const size_t pos = static_cast<size_t>(current->iter_leaf_position(S));
        return self.template ctr_ride_from<RD>(current, pos, target);
    }

    // An uptree ride RD at position `pos` of a path: its side accumulators.
    template <const auto& RD, typename Target = uint64_t>
    Expected<rides::Result> ctr_ride_uptree(this const MyType& self, const TreePathT& path, size_t pos,
                                            const Target& target = Target{})
    {
        static_assert(rides::ride_of(RD).start == rides::Start::uptree, "ctr_ride_uptree: an uptree ride");
        auto ride [[indeterminate]] = rides::run_at<RD>(self, path, pos, target);   // as in ctr_ride_root()
        if (!ride) [[unlikely]] {
            return std::unexpected(std::move(ride.error()));
        }
        auto& r = *ride;
        return r.result;
    }

    // next(n) of a chunk of data stream S: n elements forward from its
    // position.
    // From before the start the first step is to the first element (Q-R17:
    // it was to the second, the mirror of ctr_skip_bw's after-the-end). A
    // step count is bounded by 2^62, more than any container's elements (the
    // ride's target counts from the leaf's start: a count near 2^64 wrapped).
    template <int S, typename StateTypeT>
    Expected<IterSharedPtr<StateTypeT>> ctr_skip_fw(this const MyType& self, const StateTypeT* current, CtrSizeT n)
    {
        uint64_t steps = std::min<uint64_t>(static_cast<uint64_t>(n), uint64_t(1) << 62);
        if (current->is_before_start())
        {
            const size_t size = static_cast<size_t>(self.ctr_leaf_sizes(current->path().leaf())[S]);
            if (steps == 0 || size == 0) {
                IterSharedPtr<StateTypeT> same = self.make_block_iterator_state(std::type_identity<StateTypeT>{});
                same->prepare_ride(*current);
                same->finish_ride(0, size, steps == 0);
                same->iter_prefix_source("ctr_skip_fw");
                return std::move(same);
            }
            steps--;
            if (steps == 0) {
                IterSharedPtr<StateTypeT> first = self.make_block_iterator_state(std::type_identity<StateTypeT>{});
                first->prepare_ride(*current);
                first->finish_ride(0, size, false);
                first->iter_prefix_source("ctr_skip_fw");
                return std::move(first);
            }
            return self.template ctr_ride_from<rides::standard::skip_fw_in<S>>(current, 0, steps);
        }
        return self.template ctr_ride_fw_from<rides::standard::skip_fw_in<S>, S>(current, steps);
    }

    // prev(n): n elements back. Nothing from before the start. From after the
    // end of its leaf the first step back is to the leaf's last element (a
    // backward ride starts at an element).
    template <int S, typename StateTypeT>
    Expected<IterSharedPtr<StateTypeT>> ctr_skip_bw(this const MyType& self, const StateTypeT* current, CtrSizeT n)
    {
        if (current->is_before_start()) {
            return IterSharedPtr<StateTypeT>{};
        }

        size_t pos = static_cast<size_t>(current->iter_leaf_position(S));
        const size_t size = static_cast<size_t>(self.ctr_leaf_sizes(current->path().leaf())[S]);
        uint64_t steps = static_cast<uint64_t>(n);
        if (pos >= size && size > 0)
        {
            if (steps == 0) {
                // Where it is: a copy.
                IterSharedPtr<StateTypeT> same = self.make_block_iterator_state(std::type_identity<StateTypeT>{});
                same->prepare_ride(*current);
                same->finish_ride(pos, size, false);
                same->iter_prefix_source("ctr_skip_bw");
                return std::move(same);
            }
            pos = size - 1;
            steps--;
        }
        return self.template ctr_ride_from<rides::standard::skip_bw_in<S>>(current, pos, steps);
    }

};

} // namespace bt

}
