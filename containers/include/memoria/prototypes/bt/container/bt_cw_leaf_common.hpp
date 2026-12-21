
// Copyright 2015 Victor Smirnov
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

#include <memoria/api/common/ordered_batch.hpp>
#include <memoria/prototypes/bt/tools/bt_tools.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/nodes/leaf_node_so.hpp>

#include <vector>

namespace memoria {

namespace bt {

// The bytes of a view's data (ordered_batch.hpp).
template <typename DT>
inline size_t ctr_view_data_size(const typename DataTypeTraits<DT>::ViewType& view)
{
    return dt_view_data_size<DT>(view);
}


template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) LeafWCommonPart {
    using MyType = bt::WriteCtr<Ctx>;


    // Types: the context Ctx
    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr = typename Ctx::nodes::TreeNodeConstPtr;
    using Position = typename Ctx::layout::Position;
    using TreePathT = typename Ctx::nodes::TreePathT;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;

    using BlockIteratorStatePtr = IterSharedPtr<bt::BlockIterState<Ctx>>;

    using SplitResultT = bt::SplitResult<CtrSizeT>;

public:

    // Whether `pos` is at or after the end of the leaf, in all streams.
    bool ctr_is_at_the_end(this const MyType& self, const TreeNodeConstPtr& leaf, const Position& pos)
    {
        auto sizes = self.ctr_get_leaf_sizes(leaf);
        return pos.sum() >= sizes.sum();
    }

    // The boundaries of the runs of a run-length coded sequence (Sequence's
    // symbols, a BTFL container's structure stream) around `pos` of the
    // leaf: the start of the run that holds symbol `pos` (`forward` false),
    // the end of the run that holds symbol `pos - 1` (`forward` true); `pos`
    // itself where it is a boundary, and for leaves of other structures. In
    // a BTFL leaf the runs are the structure stream's, `pos` its position
    // there, and the boundary's positions in the data streams are the counts
    // of their symbols before it.
    //
    // A run with a pattern of two symbols or more split inside the pattern
    // is two runs on each side: a part of a full leaf may need more room
    // than the whole leaf. A split at a boundary does not grow either part.
    struct LeafRunBoundaryFn {
        template <typename Node>
        Position treeNode(const Node& node, const Position& pos, bool forward) const
        {
            if constexpr (requires { node.template substream<IntList<0, 1>>().find_run(0).local_symbol_idx; }) {
                auto seq = node.template substream<IntList<0, 1>>();
                using P = std::decay_t<decltype(pos[0])>;
                const auto size = static_cast<uint64_t>(seq.size());
                const auto p = static_cast<uint64_t>(pos[0]);

                Position at = pos;
                if (!forward && p < size) {
                    auto loc = seq.find_run(p);
                    at[0] = static_cast<P>(p - loc.local_symbol_idx);
                }
                else if (forward && p > 0 && p <= size) {
                    auto loc = seq.find_run(p - 1);
                    at[0] = static_cast<P>(p - 1 - loc.local_symbol_idx + loc.run.full_run_length());
                }
                return at;
            }
            else if constexpr (Ctx::layout::HasStructureStream) {
                constexpr size_t SS = Ctx::layout::StructureStreamIdx;
                auto seq = node.template substream<IntList<SS, 1>>();
                const auto size = static_cast<uint64_t>(seq.size());
                const auto p = static_cast<uint64_t>(pos[SS]);

                uint64_t b = p;
                if (!forward && p < size) {
                    b = p - seq.find_run(p).local_symbol_idx;
                }
                else if (forward && p > 0 && p <= size) {
                    auto loc = seq.find_run(p - 1);
                    b = p - 1 - loc.local_symbol_idx + loc.run.full_run_length();
                }
                return b == p ? pos : ss_position(seq, b);
            }
            else {
                return pos;
            }
        }

        // The positions in every stream at position `ss` of the structure
        // stream `seq` of a leaf.
        template <typename Seq>
        static Position ss_position(const Seq& seq, uint64_t ss)
        {
            using P = std::decay_t<decltype(std::declval<Position>()[0])>;
            Position at{};
            for (size_t s = 0; s < Ctx::layout::DataStreams; s++) {
                at[s] = static_cast<P>(seq.rank_eq(ss, s));
            }
            at[Ctx::layout::StructureStreamIdx] = static_cast<P>(ss);
            return at;
        }
    };

    Position ctr_leaf_run_start(this const MyType& self, const TreeNodeConstPtr& leaf, const Position& pos)
    {
        return self.leaf_dispatcher().dispatch(leaf, LeafRunBoundaryFn(), pos, false);
    }

    Position ctr_leaf_run_end(this const MyType& self, const TreeNodeConstPtr& leaf, const Position& pos)
    {
        return self.leaf_dispatcher().dispatch(leaf, LeafRunBoundaryFn(), pos, true);
    }

    // Where an insert splits a leaf it has filled at `pos`: at a run's
    // boundary inside the leaf (ctr_leaf_run_start()), the start of the run
    // `pos` is in, or its end when the run starts the leaf; `pos` when
    // the run is the whole leaf.
    Position ctr_leaf_split_point(this const MyType& self, const TreeNodeConstPtr& leaf, const Position& pos)
    {
        const Position start = self.ctr_leaf_run_start(leaf, pos);
        if (start.sum() > 0) {
            return start;
        }

        const Position end = self.ctr_leaf_run_end(leaf, pos);
        if (end.sum() < self.ctr_get_leaf_sizes(leaf).sum()) {
            return end;
        }
        return pos;
    }

    // Splits the leaf of `path` in a half and moves `path` to the half that
    // holds `target_idx`. One data stream.
    Expected<SplitResultT> split_leaf_in_a_half(this MyType& self, TreePathT& path, CtrSizeT target_idx)
        requires (!Ctx::layout::HasStructureStream)
    {
        auto leaf_sizes = self.ctr_get_leaf_sizes(path.leaf());
        CtrSizeT split_idx = div_2(leaf_sizes[0]);

        LOGOS_TRY_VOID(self.ctr_split_leaf(path, Position::create(0, split_idx)));

        // The entry at split_idx is the right half's first (M-R11: `>` kept
        // it in the left half, of split_idx entries, and its only caller,
        // the removal, removed past the end).
        if (target_idx >= split_idx)
        {
            LOGOS_TRY_VOID(self.ctr_expect_next_node(path, 0));
            return SplitResultT(bt::SplitStatus::RIGHT, target_idx - split_idx);
        }
        else {
            return SplitResultT(bt::SplitStatus::LEFT, target_idx);
        }
    }

    Expected<void> ctr_split_leaf(this MyType& self, TreePathT& path,
            const Position& split_at)
    {

        LOGOS_TRY_VOID(self.ctr_split_node(path, 0, [&self, &split_at](const TreeNodePtr& left, const TreeNodePtr& right) {
            return self.ctr_split_leaf_node(left, right, split_at);
        }));

        return {};
    }

    struct SplitNodeFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.split_to(std::forward<decltype(args)>(args)...);
        }
    };
    void ctr_split_leaf_node(this MyType& self, const TreeNodePtr& src, const TreeNodePtr& tgt, const Position& split_at)
    {
        return self.leaf_dispatcher().dispatch(src, tgt, SplitNodeFn(), split_at);
    }

public:


    Expected<void> complete_tree_path(this const MyType& self, TreePathT& path, const TreeNodeConstPtr& node)
    {

        size_t level = node->level();
        path[level] = node;

        if (!node->is_leaf())
        {
            LOGOS_TRY(auto last_child, self.ctr_get_node_last_child(node));
            return self.complete_tree_path(path, last_child);
        }

        return {};
    }


    template <size_t Stream>
    struct PrepareInsertFn {
        PkdUpdateStatus status{PkdUpdateStatus::SUCCESS};

        template <
            size_t Idx,
            typename SubstreamType,
            typename Entry,
            typename UpdateState
        >
        void stream(SubstreamType&& obj, size_t idx, const Entry& entry, UpdateState& update_state) {
            if (is_success(status)) {
                status = obj.prepare_insert(idx, 1, std::get<Idx>(update_state), [&](psize_t block, psize_t row) -> const auto& {
                    return entry.get(bt::StreamTag<Stream>(), bt::StreamTag<Idx>(), block);
                });
            }
        }

        template <typename CtrT, typename NTypes, typename... Args>
        void treeNode(const LeafNodeSO<CtrT, NTypes>& node, size_t idx, Args&&... args) {
            return node.template processSubstreams<IntList<Stream>>(*this, idx, std::forward<Args>(args)...);
        }
    };


    template <size_t Stream>
    struct CommitInsertFn {
        template <
            size_t Idx,
            typename SubstreamType,
            typename Entry,
            typename UpdateState
        >
        void stream(SubstreamType&& obj, size_t idx, const Entry& entry, UpdateState& update_state)
        {
            return obj.commit_insert(idx, 1, std::get<Idx>(update_state), [&](psize_t block, psize_t row) -> const auto& {
                return entry.get(bt::StreamTag<Stream>(), bt::StreamTag<Idx>(), block);
            });
        }

        template <typename CtrT, typename NTypes, typename... Args>
        void treeNode(LeafNodeSO<CtrT, NTypes>& node, size_t idx, Args&&... args) {
            return node.template processSubstreams<IntList<Stream>>(*this, idx, std::forward<Args>(args)...);
        }
    };



    template <size_t Stream, typename Entry>
    bool ctr_try_insert_stream_entry_no_mgr(this MyType& self, const TreeNodePtr& leaf, size_t idx, const Entry& entry)
    {
        auto update_state = self.template ctr_make_leaf_update_state<IntList<Stream>>(leaf.as_immutable());

        PrepareInsertFn<Stream> fn1;
        self.leaf_dispatcher().dispatch(leaf, fn1, idx, entry, update_state);
        if (is_success(fn1.status)) {
            CommitInsertFn<Stream> fn2;
            self.leaf_dispatcher().dispatch(leaf, fn2, idx, entry, update_state);
            pkd_check_consumed(leaf->allocator(), bt::get_allocator_update_state(update_state), "leaf insert");
            return true;
        }
        else {
            return false;
        }
    }



    // The size of the leaves a split makes: the container's nodes' size
    // (its metadata), at least the smallest leaf it works with.
    Expected<int32_t> ctr_new_leaf_size(this const MyType& self)
    {
        using Metadata = typename Ctx::nodes::Metadata;

        int32_t size = -1;
        if (self.root().is_set()) {
            LOGOS_TRY(auto root_block, self.ctr_get_block(self.root()));
            size = get<const Metadata>(root_block->allocator(), bt::CtrCore<Ctx>::METADATA_IDX)->memory_block_size();
        }

        return self.ctr_node_size(false, true, size);
    }

    // Whether `entry` fits into stream `Stream` of an empty leaf of the size
    // the container's new leaves are (ctr_new_leaf_size()): one that does
    // not, does not fit anywhere in the tree (leaves do not grow for an
    // entry). The leaf is laid out in memory of its own, nothing changes:
    // a container refuses such an entry before a mutation.
    template <size_t Stream, typename Entry>
    Expected<bool> ctr_entry_fits_empty_leaf(this const MyType& self, const Entry& entry)
    {
        using LeafNode = typename Ctx::nodes::LeafNode;
        using LeafNodeSO = typename Ctx::nodes::LeafNodeSO;

        LOGOS_TRY(int32_t size, self.ctr_new_leaf_size());

        std::vector<uint64_t> buffer(div_up(static_cast<size_t>(size), sizeof(uint64_t)));
        LeafNode* node = reinterpret_cast<LeafNode*>(buffer.data());
        node->header().set_memory_block_size(size);
        node->set_root(false);
        node->set_leaf(true);

        LeafNodeSO so(const_cast<MyType*>(&self), node);
        so.prepare();
        so.layout();

        auto update_state = so.template make_update_state<IntList<Stream>>();
        PrepareInsertFn<Stream> fn;
        fn.treeNode(so, 0, entry, update_state);
        return is_success(fn.status);
    }

    template <size_t Stream, typename Entry>
    Expected<bool> ctr_try_insert_stream_entry(this MyType& self, TreePathT& path,
            CtrSizeT idx,
            const Entry& entry)
    {

        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));
        LOGOS_TRY_VOID(self.ctr_update_block_guard(path.leaf()));

        return self.template ctr_try_insert_stream_entry_no_mgr<Stream>(path.leaf().as_mutable(), idx, entry);
    }




    struct TryRemoveFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.remove(std::forward<decltype(args)>(args)...);
        }
    };
    template <size_t Stream>
    Expected<PkdUpdateStatus> ctr_try_remove_stream_entry(this MyType& self, TreePathT& path, CtrSizeT idx)
    {

        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));
        LOGOS_TRY_VOID(self.ctr_update_block_guard(path.leaf()));

        TryRemoveFn fn;
        return self.leaf_dispatcher().dispatch(
                path.leaf().as_mutable(),
                fn,
                SizeTList<Stream>{},
                idx, idx + 1
        );
    }

    //=========================================================================================

    template <typename SubstreamsList>
    struct CommitUpdateStreamFn
    {
        template <
            size_t StreamIdx,
            size_t AllocatorIdx,
            size_t Idx,
            typename SubstreamType,
            typename Entry,
            typename UpdateState
        >
        void stream(SubstreamType&& obj, size_t idx, const Entry& entry, UpdateState& update_state)
        {
            return obj.commit_update(idx, 1, std::get<Idx>(update_state), [&](auto block, auto){
                return entry.get(bt::StreamTag<StreamIdx>(), bt::StreamTag<Idx>(), block);
            });
        }

        template <typename CtrT, typename NTypes, typename... Args>
        void treeNode(LeafNodeSO<CtrT, NTypes>& node, size_t idx, Args&&... args)
        {
            return node.template processSubstreams<
                SubstreamsList
            >(
                    *this,
                    idx,
                    std::forward<Args>(args)...
            );
        }
    };

    template <typename SubstreamsList>
    struct PrepareUpdateStreamFn
    {
        PkdUpdateStatus status {PkdUpdateStatus::SUCCESS};

        template <
            size_t StreamIdx,
            size_t AllocatorIdx,
            size_t Idx,
            typename SubstreamType,
            typename Entry,
            typename UpdateState
        >
        void stream(SubstreamType&& obj, size_t idx, const Entry& entry, UpdateState& update_state)
        {
            if (is_success(status)) {
                status = obj.prepare_update(idx, 1, std::get<Idx>(update_state), [&](auto block, auto){
                    return entry.get(bt::StreamTag<StreamIdx>(), bt::StreamTag<Idx>(), block);
                });
            }
        }

        template <typename CtrT, typename NTypes, typename... Args>
        void treeNode(LeafNodeSO<CtrT, NTypes>& node, size_t idx, Args&&... args)
        {
            return node.template processSubstreams<
                SubstreamsList
            >(
                    *this,
                    idx,
                    std::forward<Args>(args)...
            );
        }
    };

    template <typename SubstreamsList, typename Entry>
    Expected<bool> ctr_try_update_stream_entry(this MyType& self, TreePathT& path, CtrSizeT idx, const Entry& entry)
    {

        LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));
        LOGOS_TRY_VOID(self.ctr_update_block_guard(path.leaf().as_mutable()));

        auto update_state = self.template ctr_make_leaf_update_state<SubstreamsList>(path.leaf());
        PrepareUpdateStreamFn<SubstreamsList> fn1;

        if (Ctx::layout::LeafDataLength == LeafDataLengthType::VARIABLE)
        {
            self.leaf_dispatcher().dispatch(
                        path.leaf().as_mutable(),
                        fn1,
                        idx,
                        entry,
                        update_state
            );
        }

        if (is_success(fn1.status)) {
            CommitUpdateStreamFn<SubstreamsList> fn2;
            self.leaf_dispatcher().dispatch(
                        path.leaf().as_mutable(),
                        fn2,
                        idx,
                        entry,
                        update_state
            );
            pkd_check_consumed(path.leaf()->allocator(), bt::get_allocator_update_state(update_state), "leaf update");

            return true;
        }
        return false;
    }



    struct TryMergeNodesFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.merge_with(std::forward<decltype(args)>(args)...);
        }
    };
    Expected<bool> ctr_try_merge_leaf_nodes(this MyType& self, TreePathT& tgt_path, TreePathT& src_path);

    Expected<bool> ctr_merge_leaf_nodes(this MyType& self, TreePathT& tgt, TreePathT& src, bool only_if_same_parent = false);

    Expected<bool> ctr_merge_current_leaf_nodes(this MyType& self, TreePathT& tgt, TreePathT& src);

    struct RemoveSpaceFn {
        auto treeNode(auto&& node, auto&&... args) const {
            return node.remove(std::forward<decltype(args)>(args)...);
        }
    };
    Expected<PkdUpdateStatus> ctr_remove_leaf_content(this MyType& self, TreePathT& path, const Position& start, const Position& end);
};

} // namespace bt



template <typename Ctx>
Expected<bool> bt::LeafWCommonPart<Ctx>::ctr_try_merge_leaf_nodes(this MyType& self, TreePathT& tgt_path, TreePathT& src_path)
{

    self.ctr_check_same_paths(tgt_path, src_path, 1);

    auto src_parent = self.ctr_get_node_parent(src_path, 0);
    auto parent_idx = self.ctr_get_child_idx(src_parent, src_path.leaf()->id());

    LOGOS_TRY_VOID(self.ctr_cow_clone_path(tgt_path, 0));

    TreeNodeConstPtr tgt = tgt_path.leaf();
    TreeNodeConstPtr src = src_path.leaf();

    LOGOS_TRY_VOID(self.ctr_update_block_guard(tgt));

    PkdUpdateStatus res = self.leaf_dispatcher().dispatch_1st_const(src, tgt.as_mutable(), TryMergeNodesFn());

    if (is_success(res))
    {
        LOGOS_TRY_VOID(self.ctr_remove_branch_node_entry(tgt_path, 1, parent_idx));

        LOGOS_TRY_VOID(self.ctr_update_path(tgt_path, 0));

        LOGOS_TRY_VOID(self.ctr_cow_ref_children_after_merge(src));
        self.ctr_content_moved_from(src->id());

        LOGOS_TRY_VOID(self.ctr_remove_merged_node(src->id()));

        self.ctr_check_path(tgt_path, 0);

        return true;
    }
    else {
        return false;
    }
}


template <typename Ctx>
Expected<bool> bt::LeafWCommonPart<Ctx>::ctr_merge_leaf_nodes(this MyType& self, TreePathT& tgt_path, TreePathT& src_path, bool only_if_same_parent)
{

    auto same_parent = self.ctr_is_the_same_parent(tgt_path, src_path, 0);

    if (same_parent)
    {
        LOGOS_TRY(auto merged, self.ctr_merge_current_leaf_nodes(tgt_path, src_path));
        if (!merged)
        {
            self.ctr_assign_path_nodes(tgt_path, src_path);
            LOGOS_TRY_VOID(self.ctr_expect_next_node(src_path, 0));
        }

        return merged;
    }
    else if (!only_if_same_parent)
    {
        LOGOS_TRY(auto merged, self.ctr_merge_branch_nodes(tgt_path, src_path, 1, only_if_same_parent));

        self.ctr_assign_path_nodes(tgt_path, src_path, 0);
        LOGOS_TRY_VOID(self.ctr_expect_next_node(src_path, 0));

        if (merged)
        {
            return self.ctr_merge_current_leaf_nodes(tgt_path, src_path);
        }
    }

    return false;
}


template <typename Ctx>
Expected<bool> bt::LeafWCommonPart<Ctx>::ctr_merge_current_leaf_nodes(this MyType& self, TreePathT& tgt, TreePathT& src)
{

    LOGOS_TRY(auto merged, self.ctr_try_merge_leaf_nodes(tgt, src));
    if (merged)
    {
        LOGOS_TRY_VOID(self.ctr_remove_redundant_root(tgt, 0));
        return true;
    }
    else {
        return false;
    }
}


template <typename Ctx>
Expected<PkdUpdateStatus> bt::LeafWCommonPart<Ctx>::ctr_remove_leaf_content(this MyType& self, TreePathT& path, const Position& start, const Position& end)
{

    TreeNodeConstPtr node = path.leaf();
    LOGOS_TRY_VOID(self.ctr_update_block_guard(node));

    PkdUpdateStatus status = self.leaf_dispatcher().dispatch(node.as_mutable(), RemoveSpaceFn(), start, end);
    if (is_success(status)) {
        LOGOS_TRY_VOID(self.ctr_update_path(path, 0));
    }

    return status;
}



}
