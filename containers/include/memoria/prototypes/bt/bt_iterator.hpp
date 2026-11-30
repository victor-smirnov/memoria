// Copyright 2013-2025 Victor Smirnov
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

#include <memoria/prototypes/bt/factory/assembly.hpp>

#include <memoria/core/tools/assert.hpp>

#include <iostream>
#include <string>
#include <type_traits>
#include <utility>

namespace memoria::bt {

// The state of a position in a container: the path from the root to a leaf,
// the container it is in, the position in the leaf in every stream of the
// layout, and the prefixes: the elements of every stream before the leaf.
// The chunk iterators (MapChunkImpl and the others) derive from it; each
// moves in one stream and sets its position there with
// iter_set_leaf_position(pos, stream). With a structure stream the state
// translates that position to the other streams through the leaf's symbol
// sequence; with one stream there is nothing to translate.
//
// The prefixes (docs/btfl-rides-design.md, "Item 4: done") are what
// the ride that made the iterator accumulated: a ride from the root
// (ctr_ride_root()) adds the children before its path in every branch, a
// ride from a position (ctr_ride_from()) carries the prefixes of the
// iterator it started from over the levels it changed, with the child
// indexes the ride read and chose (no search for a child),
// and next/prev leaf add or subtract a leaf's sizes. So the global position
// in stream s, iter_leaf_prefix(s) + iter_leaf_position(s), is a read. An
// operation that cannot carry them invalidates them, and the next read
// computes them with an uptree ride (iter_uptree_prefix()). With asserts on
// (no NDEBUG), iter_check_prefix() compares the stored prefixes with that
// ride at every read, and fails the assertion on a mismatch, naming the
// operation that set them (iter_prefix_source()). The operations do not
// check themselves: a check there costs an uptree ride per iterator move,
// which the old code did not do. With those checks model.pool.stress.cow
// timed out (900 s) in two full ctest runs of the asan preset; without
// them it took 180 s alone.
template <typename Ctx>
class BlockIterState: public IterSharedFromThis<BlockIterState<Ctx>> {
public:
    using Container         = ReadCtr<Ctx>;
    using CtrPtr            = CtrSharedPtr<Container>;
    using ROAllocator       = ProfileStoreType<typename Ctx::profile>;
    using TreeNodePtr       = typename Ctx::nodes::TreeNodePtr;
    using TreeNodeConstPtr  = typename Ctx::nodes::TreeNodeConstPtr;
    using Position          = typename Ctx::layout::Position;
    using CtrSizeT          = ProfileCtrSizeT<typename Ctx::profile>;
    using TreePathT         = typename Ctx::nodes::TreePathT;
    using CtrT              = Container;

    static constexpr bool HasStructureStream    = Ctx::layout::HasStructureStream;
    static constexpr size_t DataStreams         = static_cast<size_t>(Ctx::layout::DataStreams);
    static constexpr size_t StructureStreamIdx  = static_cast<size_t>(Ctx::layout::StructureStreamIdx);
    static constexpr size_t Streams             = static_cast<size_t>(Ctx::layout::table.streams);

protected:
    CtrSharedPtr<Container> ctr_holder_;
    CtrPtr ctr_ptr_;
    Container* model_{};

private:
    TreePathT path_;

    // The position in the leaf, one per stream of the layout.
    Position leaf_pos_{};

    // The elements of every stream before the leaf; computed on a read when
    // not valid.
    mutable Position leaf_prefix_{};
    mutable bool prefix_valid_{false};
    mutable const char* prefix_source_{"an unknown operation"};

public:
    BlockIterState() = default;
    virtual ~BlockIterState() = default;

    BlockIterState(const BlockIterState& other):
        ctr_holder_(other.ctr_holder_),
        ctr_ptr_(other.ctr_ptr_),
        model_(other.model_),
        path_(other.path_),
        leaf_pos_(other.leaf_pos_),
        leaf_prefix_(other.leaf_prefix_),
        prefix_valid_(other.prefix_valid_),
        prefix_source_(other.prefix_source_)
    {}

    void reset_state() noexcept {
        path_.reset_state();
        ctr_holder_.reset();
        ctr_ptr_.reset();
        prefix_valid_ = false;
    }

    void iter_initialize(const CtrPtr& ctr_holder)
    {
        ctr_ptr_ = ctr_holder;
        model_ = ctr_holder.get();
        ctr_holder_ = ctr_holder;
    }

    Container& ctr() {return *model_;}
    const Container& ctr() const {return *model_;}

    // A ride from `other` starts with its path and its prefixes.
    void prepare_ride(const BlockIterState& other) {
        iter_copy_path(other);
    }

    TreePathT& path() {return path_;}
    const TreePathT& path() const {return path_;}

    // A path from elsewhere: the prefixes are not known.
    void set_path(const TreePathT& path) {
        path_ = path;
        prefix_valid_ = false;
    }

    // The path and the prefixes of another iterator (a chunk made at the
    // position of another).
    void iter_copy_path(const BlockIterState& other)
    {
        path_ = other.path_;
        leaf_prefix_ = other.leaf_prefix_;
        prefix_valid_ = other.prefix_valid_;
        prefix_source_ = other.prefix_source_;
    }

    virtual void iter_reset_caches() = 0;

    // The position in the leaf in stream `stream`.
    CtrSizeT iter_leaf_position(size_t stream = 0) const {
        return leaf_pos_[stream];
    }

    // The positions in the leaf in every stream.
    const Position& iter_leaf_positions() const {
        return leaf_pos_;
    }

    // Sets the position in the leaf in stream `stream`, and the positions in
    // the other streams from it. In a data stream the other data streams get
    // the number of their elements before the element at `pos`, the structure
    // stream the place of that element; in the structure stream each data
    // stream gets the number of its elements before `pos`. The path must be
    // set.
    void iter_set_leaf_position(CtrSizeT pos, size_t stream = 0)
    {
        if constexpr (!HasStructureStream) {
            leaf_pos_[0] = pos;
        }
        else {
            auto seq = structure_seq();

            CtrSizeT ss_pos = stream == StructureStreamIdx ? pos : static_cast<CtrSizeT>(seq.select_fw_eq(pos, stream).idx);
            for (size_t s = 0; s < DataStreams; s++) {
                leaf_pos_[s] = s == stream ? pos : static_cast<CtrSizeT>(seq.rank_eq(ss_pos, s));
            }
            leaf_pos_[StructureStreamIdx] = ss_pos;
        }
    }

    // Sets the positions in every stream at once, as an update of the leaf
    // computed them.
    void iter_set_leaf_positions(const Position& pos) {
        leaf_pos_ = pos;
    }

    // -----------------------------------------------------------------------
    // The prefixes

    // The elements of every stream before the leaf.
    const Position& iter_leaf_prefix() const
    {
        if (!prefix_valid_) {
            leaf_prefix_ = iter_uptree_prefix();
            prefix_valid_ = true;
            prefix_source_ = "an uptree ride at a read";
        }
#ifndef NDEBUG
        else {
            iter_check_prefix();
        }
#endif
        return leaf_prefix_;
    }

    CtrSizeT iter_leaf_prefix(size_t stream) const {
        return iter_leaf_prefix()[stream];
    }

    bool iter_prefix_valid() const { return prefix_valid_; }

    void iter_set_leaf_prefix(const Position& prefix)
    {
        leaf_prefix_ = prefix;
        prefix_valid_ = true;
    }

    void iter_invalidate_prefix() { prefix_valid_ = false; }

    // The next leaf: the prefixes of `from` plus its leaf's sizes.
    void iter_carry_prefix_to_next_leaf(const BlockIterState& from)
    {
        if (!from.prefix_valid_) {
            prefix_valid_ = false;
            return;
        }
        Position p = from.leaf_prefix_;
        Position sizes = ctr().ctr_leaf_sizes(from.path_.leaf());
        for (size_t s = 0; s < Streams; s++) p[s] += sizes[s];
        iter_set_leaf_prefix(p);
    }

    // The previous leaf: the prefixes of `from` minus this leaf's sizes.
    void iter_carry_prefix_to_prev_leaf(const BlockIterState& from)
    {
        if (!from.prefix_valid_) {
            prefix_valid_ = false;
            return;
        }
        Position p = from.leaf_prefix_;
        Position sizes = ctr().ctr_leaf_sizes(path_.leaf());
        for (size_t s = 0; s < Streams; s++) p[s] -= sizes[s];
        iter_set_leaf_prefix(p);
    }

    // The prefixes by a ride from the leaf to the root: in every branch of
    // the path, the children before the path.
    Position iter_uptree_prefix() const
    {
        Position p{};
        for (size_t l = 1; l < path_.size(); l++) {
            Position part = level_prefix(path_, l);
            for (size_t s = 0; s < Streams; s++) p[s] += part[s];
        }
        return p;
    }

    // The operation that set the prefixes, for the message of a failed
    // check.
    void iter_prefix_source(const char* op) { prefix_source_ = op; }

    // With asserts on, the stored prefixes against an uptree ride: an
    // assertion failure naming the operation that set them on a mismatch.
    // Nothing without asserts, or when the prefixes are not stored.
    void iter_check_prefix() const
    {
#ifndef NDEBUG
        if (!prefix_valid_ || path_.size() == 0) return;
        Position fresh = iter_uptree_prefix();
        bool same = true;
        for (size_t s = 0; s < Streams; s++) same = same && fresh[s] == leaf_prefix_[s];
        if (!same) [[unlikely]] {
            std::string stored, rode;
            for (size_t s = 0; s < Streams; s++) {
                stored += (s ? ", " : "") + std::to_string(leaf_prefix_[s]);
                rode += (s ? ", " : "") + std::to_string(fresh[s]);
            }
            ::memoria::assertion_failed(__FILE__, __LINE__, "BlockIterState::iter_check_prefix", "stored prefixes == uptree prefixes",
                ::memoria::format_u8("ASSERT FAILURE: the iterator's prefixes, set by {}, are [{}], an uptree ride gives [{}] "
                                     "(leaf {}, {} levels)", prefix_source_, stored, rode, path_.leaf()->id(), path_.size()));
        }
#endif
    }

    // The global position in stream `stream`: a read.
    CtrSizeT iter_global_position(size_t stream = 0) const {
        return iter_leaf_prefix(stream) + leaf_pos_[stream];
    }

    // The children of the level-l node of `path` before the path's level
    // l - 1 node: their sizes in every stream.
    struct BranchPrefixFn {
        template <size_t S, typename BranchSO>
        static CtrSizeT stream_prefix(const BranchSO& node, size_t end)
        {
            using Paths = typename Ctx::layout::Paths;
            using LeafPath = IntList<static_cast<int32_t>(S), 0>;
            using BranchPath = typename Paths::template BranchPathOfLeaf<LeafPath>;
            constexpr size_t column = static_cast<size_t>(Paths::template leaf_offset<LeafPath>);
            return end ? static_cast<CtrSizeT>(node.template substream<BranchPath>().sum(column, end)) : CtrSizeT{};
        }

        template <typename BranchSO>
        void treeNode(const BranchSO& node, size_t end, Position& out) const
        {
            [&]<size_t... S>(std::index_sequence<S...>) {
                ((out[S] += stream_prefix<S>(node, end)), ...);
            }(std::make_index_sequence<Streams>{});
        }
    };

    Position level_prefix(const TreePathT& path, size_t l) const
    {
        Position out{};
        const size_t idx = ctr().ctr_get_child_idx(path[l], path[l - 1]->id());
        ctr().branch_dispatcher().dispatch(path[l], BranchPrefixFn{}, idx, out);
        return out;
    }

private:
    struct GetStructureSeqFn {
        template <typename LeafNodeSO>
        auto treeNode(const LeafNodeSO& node) {
            return node.template substream<IntList<static_cast<int32_t>(StructureStreamIdx), 1>>();
        }
    };

    auto structure_seq() const {
        return ctr().leaf_dispatcher().dispatch(path_.leaf(), GetStructureSeqFn{});
    }
};

}
