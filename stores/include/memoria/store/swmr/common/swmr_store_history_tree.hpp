
// Copyright 2021 Victor Smirnov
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

#include <memoria/core/strings/string.hpp>
#include <memoria/core/tools/optional.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/tools/span.hpp>
#include <memoria/core/tools/arena_buffer.hpp>

#include <memoria/profiles/common/common.hpp>
#include <memoria/store/swmr/common/swmr_store_snapshot_descriptor.hpp>
#include <memoria/store/swmr/common/swmr_store_datatypes.hpp>
#include <memoria/store/swmr/common/superblock.hpp>

#include <functional>
#include <mutex>
#include <unordered_set>
#include <unordered_map>
#include <stack>


namespace memoria {

template <typename Profile>
class SWMRStoreBase;

template <typename Profile>
class HistoryTree {

    using SnapshotDescriptorT = SnapshotDescriptor<Profile>;
    using CDescrPtr         = typename SnapshotDescriptorT::SharedPtrT;

    using SnapshotID        = ProfileSnapshotID<Profile>;
    using SequeceID         = uint64_t;
    using SnapshotMetadataT = SWMRSnapshotMetadata<ApiProfile<Profile>>;
    using SuperblockT       = SWMRSuperblock<Profile>;

public:
    struct UpdateOp {
        bool reparent;
        SnapshotID snapshot_id;
        SnapshotID new_parent_id;
    };

private:

    static constexpr uint64_t BASIC_BLOCK_SIZE = SWMRStoreBase<Profile>::BASIC_BLOCK_SIZE;

    using EvictionFn        = std::function<void (const UpdateOp&)>;
    using SuperblockFn      = std::function<SharedSBPtr<SuperblockT>(uint64_t)>;

    std::unordered_map<SnapshotID, CDescrPtr> snapshots_;
    std::unordered_map<U8String, CDescrPtr> branch_heads_;

    // load(): the snapshots of removed branches, for parse_snapshot_tree().
    std::unordered_set<SnapshotID> removed_branch_snapshots_;

    CDescrPtr root_;
    CDescrPtr consistency_point1_;
    CDescrPtr consistency_point2_;
    CDescrPtr head_;

    SnapshotDescriptorsList<Profile> eviction_queue_;

    SuperblockFn superblock_fn_;

    // The store's history mutex. Snapshot descriptors take it to count
    // references (readers release theirs in their own threads) and to
    // queue themselves for eviction.
    fibers::recursive_mutex* mutex_{};

public:
    HistoryTree()  :
        root_(),
        consistency_point1_(),
        consistency_point2_(),
        head_()
    {}

    ~HistoryTree()
    {
        release_all();
    }

    // Lets every descriptor go: each one is deleted when its last holder
    // releases it (an attached one never is). Under the history mutex.
    void release_all()
    {
        for (const auto& entry: snapshots_) {
            entry.second->set_new();
        }
        // The tree's links are cut first: a descriptor kept only by its
        // parent's children was released from the parent's destructor,
        // recursively, as deep as the history (a fiber's 1 MiB stack
        // overflowed at 20,000 persistent snapshots). Now each one goes alone.
        for (const auto& entry: snapshots_) {
            entry.second->detach_from_tree();
        }
    }

    // X-R10: a read context's store opened at a consistency point that is
    // not the published one (the writer's next, written but not yet
    // published, or one rolled back) starts again at the published one.
    // Attached after the other, it made two descriptors of one snapshot
    // when the context later followed it: the map kept one, the other one's
    // last holder found it attached and it was never deleted. No reader
    // holds a snapshot yet.
    void restart_at(CDescrPtr consistency_point)
    {
        release_all();
        eviction_queue_.clear();
        snapshots_.clear();
        branch_heads_.clear();
        root_ = head_ = consistency_point1_ = consistency_point2_ = CDescrPtr{};
        load_consistency_point(std::move(consistency_point));
    }

    template <typename... Args>
    CDescrPtr new_snapshot_descriptor(Args&&... args) {
        return new SnapshotDescriptorT(this, std::forward<Args>(args)...);
    }



    bool is_clean() const  {
        return head_ == consistency_point1_;
    }

    int64_t count_volatile_snapshots() const  {
        // FIXME: implement volatile snapshots counter
        return 0;
    }

    bool can_rollback_last_consistency_point() const  {
        return head_ == consistency_point1_ && consistency_point2_ != nullptr;
    }

    void set_mutex(fibers::recursive_mutex* mutex) noexcept {
        mutex_ = mutex;
    }

    fibers::recursive_mutex* mutex() const noexcept {
        return mutex_;
    }

    void set_superblock_fn(SuperblockFn fn)  {
        superblock_fn_ = fn;
    }

    std::vector<U8String> branch_names() const
    {
        std::vector<U8String> names;

        for (const auto& entries: branch_heads_) {
            names.emplace_back(entries.first);
        }

        return names;
    }

    size_t branches_size() const  {
        return branch_heads_.size();
    }

    template <typename Fn>
    void for_each_branch_head(Fn&& fn) const
    {
        for (const auto& [name, descr]: branch_heads_) {
            fn(name, descr);
        }
    }

    // Every snapshot of the history, in no order.
    template <typename Fn>
    void for_each_snapshot(Fn&& fn) const {
        for (const auto& [id, d]: snapshots_) fn(d);
    }

    bool is_branch_head(const SnapshotDescriptorT* d) const {
        auto it = branch_heads_.find(d->branch());
        return it != branch_heads_.end() && it->second.get() == d;
    }

    CDescrPtr get_branch_head(U8StringView name) const
    {
        auto ii = branch_heads_.find(name);
        if (ii != branch_heads_.end()) {
            return ii->second;
        }
        return CDescrPtr{};
    }

    void remove_branch(U8StringView name)  {
        branch_heads_.erase(name);
    }

    CDescrPtr head() const  {
        return head_;
    }

    CDescrPtr consistency_point1() const  {
        return consistency_point1_;
    }

    CDescrPtr consistency_point2() const  {
        return consistency_point2_;
    }

    const SnapshotDescriptorsList<Profile>& eviction_queue() const  {
        return eviction_queue_;
    }

    SnapshotDescriptorsList<Profile>& eviction_queue()  {
        return eviction_queue_;
    }

    U8String mark_branch_transient(SnapshotDescriptorT* descr, U8StringView branch)
    {        
        SnapshotDescriptorT* dd = descr;

        while (true)
        {
            if (dd->parent() && dd->children().size() <= 1) {
                if (!dd->is_transient())
                {
                    dd->set_transient(true);

                    if (!is_pinned(dd)) {
                        eviction_queue_.push_back(*dd);
                    }
                }
            }
            else {
                break;
            }

            dd = dd->parent();
        }

        branch_heads_.erase(branch_heads_.find(U8String(branch)));

        if (!dd->parent() && branch_heads_.empty()) {
            branch_heads_["main"] = descr;
            return "main";
        }

        return branch;
    }

    bool mark_snapshot_transient(const SnapshotID& snapshot_id)
    {
        auto descr = get(snapshot_id);
        if (descr) {
            if (!descr->is_transient())
            {
                // TODO: Need to check the following code for more
                // cases of tree consistency violation.
                if (descr->parent()) {
                    // OK
                }
                else if (descr->children().size() > 1) {
                    MEMORIA_MAKE_GENERIC_ERROR("Can't remove root snapshot {} with multiple children.", descr->snapshot_id()).do_throw();
                }
                else if (descr->children().size() == 0) {
                    MEMORIA_MAKE_GENERIC_ERROR("Can't remove root snapshot {} without children.", descr->snapshot_id()).do_throw();
                }

                descr->set_transient(true);

                return true;
            }
        }

        return false;
    }

    // A commit evicts what is in the queue at its prepare, and only that:
    // readers release descriptors in their own threads, and one may queue
    // its snapshot between this commit's prepare, the release of the
    // evicted blocks and cleanup_eviction_queue(). Such a snapshot is
    // evicted by the next commit; cleaned up now, its blocks were never
    // released and its history entry stayed.
    // `keep` (sorted; COUNTERS with read contexts, docs/sql-branches-design.md
    // 5.0): the sequences a context announced or may open; such a snapshot
    // stays queued, not evicted now.
    void prepare_eviction(const EvictionFn& eviction_fn, const std::vector<uint64_t>* keep = nullptr)
    {
        std::vector<SnapshotDescriptorT*> reparenting_set;

        // A snapshot a reader opened after it was queued stays until the
        // reader is gone (its release queues it again): evicted now, the
        // reader read blocks given away.
        for (auto ii = eviction_queue_.begin(); ii != eviction_queue_.end();) {
            if (ii->is_held_beyond_history()) {
                // A rolled-back prepare may have marked it: not evicted now,
                // and the next reparenting must see it as staying.
                ii->set_evicting(false);
                ii = eviction_queue_.erase(ii);
            }
            else {
                ++ii;
            }
        }

        for (SnapshotDescriptorT& descr: eviction_queue_) {
            const bool kept = keep && std::binary_search(keep->begin(), keep->end(), uint64_t(descr.sequence_id()));
            descr.set_evicting(!kept);
        }

        for (SnapshotDescriptorT& descr: eviction_queue_)
        {
            if (!descr.is_evicting()) {
                continue;
            }
            eviction_fn(UpdateOp{false, descr.snapshot_id()});

            for (auto& chl: descr.children()) {
                if (!chl->is_evicting()) {
                    reparenting_set.push_back(chl.get());
                }
            }
        }

        for (SnapshotDescriptorT* descr: reparenting_set)
        {
            auto parent = descr->parent();
            while (parent && parent->is_evicting()) {
                parent = parent->parent();
            }

            if (parent) {
                eviction_fn(UpdateOp{true, descr->snapshot_id(), parent->snapshot_id()});
            }
            else {
                eviction_fn(UpdateOp{true, descr->snapshot_id(), SnapshotID{}});
            }
        }



//        for (SnapshotDescriptorT& descr: eviction_queue_)
//        {
//            if (descr.parent())
//            {
//                SnapshotDescriptorT* parent = descr.parent();
//                SnapshotID parent_id = parent->snapshot_id();

//                for (auto chl: descr.children()) {
//                    eviction_fn(UpdateOp{true, chl->snapshot_id(), parent_id});
//                }
//            }
//            else {
//                for (auto chl: descr.children()) {
//                    eviction_fn(UpdateOp{true, chl->snapshot_id(), SnapshotID{}});
//                }
//            }

//            eviction_fn(UpdateOp{false, descr.snapshot_id()});
//        }
    }

    void cleanup_eviction_queue()
    {
        for (SnapshotDescriptorT& descr: eviction_queue_)
        {
            if (!descr.is_evicting()) {
                continue;
            }

            if (descr.parent())
            {
                SnapshotDescriptorT* parent = descr.parent();
                parent->children().erase(&descr);

                for (auto chl: descr.children()) {
                    chl->set_parent(parent);
                    parent->children().insert(chl);
                }
            }
            else {
                for (auto chl: descr.children()) {
                    chl->set_parent(nullptr);
                    root_ = chl;
                }
            }
        }

        eviction_queue_.remove_and_dispose_if(
            [](const SnapshotDescriptorT& descr) {
                return descr.is_evicting();
            },
            [&](SnapshotDescriptorT* snapshot_descr)  {
                snapshot_descr->set_evicting(false);
                snapshot_descr->set_new();
                snapshots_.erase(snapshot_descr->snapshot_id());
            }
        );
    }

    CDescrPtr get(const SnapshotID& id)
    {
        auto ii = snapshots_.find(id);
        if (ii != snapshots_.end()) {
            return ii->second;
        }
        return CDescrPtr{};
    }


    // QUEUE reclamation (docs/oltp-store-design.md, P3): the least sequence
    // of a live snapshot, the head's, the last consistency point's, the one
    // before it (CL2, docs/msqld-cluster-design.md: the store can roll back
    // to it) or one a reader holds. Under the history mutex.
    SequeceID oldest_live_sequence() const
    {
        SequeceID oldest = head_ ? head_->sequence_id() : 0;
        if (consistency_point1_) {
            oldest = std::min(oldest, consistency_point1_->sequence_id());
        }
        if (consistency_point2_) {
            oldest = std::min(oldest, consistency_point2_->sequence_id());
        }
        for (const auto& entry: snapshots_) {
            if (entry.second->is_in_use()) {
                oldest = std::min(oldest, entry.second->sequence_id());
            }
        }
        return oldest;
    }

    // O7 (docs/oltp-store-design.md): the head's sequence and those of the
    // snapshots readers use (the writer itself holds the consistency
    // point's, for its allocation map). A young entry waits for those newer
    // than the consistency point it was young against.
    SequeceID head_sequence() const {
        return head_ ? head_->sequence_id() : 0;
    }

    template <typename Fn>
    void for_each_in_use(Fn&& fn) const
    {
        for (const auto& entry: snapshots_) {
            if (entry.second->is_in_use()) {
                fn(entry.second->sequence_id());
            }
        }
    }

    // A read context's store keeps no consistency point but the last (it
    // releases nothing and follows the writer's heads).
    void forget_consistency_point2() {
        consistency_point2_ = CDescrPtr{};
    }

    // A read context's store of a store of branches (docs/sql-branches-design.md
    // 5.0): a head it follows again (it went to another branch's in between)
    // is its head again, out of the eviction queue: one descriptor a
    // snapshot (a second one replaced the first's entry, whose references
    // then went to zero while it was attached).
    void make_head(CDescrPtr descr)
    {
        if (descr->is_linked()) {
            eviction_queue_.erase(eviction_queue_.iterator_to(*descr));
        }
        head_ = consistency_point1_ = descr;
        consistency_point2_ = CDescrPtr{};
        branch_heads_[get_branch_name(descr)] = descr;   // what open() opens
    }

    // A QUEUE store's history when it is opened: the consistency point and
    // the one before it, when the other header slot has it (CL2; it has no
    // history container).
    void load_consistency_point(CDescrPtr consistency_point, CDescrPtr previous = CDescrPtr{})
    {
        consistency_point->set_attached();
        snapshots_[consistency_point->snapshot_id()] = consistency_point;
        branch_heads_[consistency_point->branch()] = consistency_point;
        root_ = head_ = consistency_point1_ = consistency_point;
        if (previous) {
            previous->set_attached();
            snapshots_[previous->snapshot_id()] = previous;
            consistency_point->set_parent(previous.get());
            previous->children().insert(consistency_point);
            root_ = consistency_point2_ = previous;
        }
    }

    // CC1 (docs/msqld-concurrency-design.md): the head made a consistency
    // point after its commit (flush_head()).
    void make_consistency_point(CDescrPtr descr)
    {
        if (consistency_point1_ != descr) {
            consistency_point2_ = consistency_point1_;
            consistency_point1_ = descr;
        }
    }

    void attach_snapshot(CDescrPtr descr, bool consistency_point)
    {
        descr->set_attached();

        if (descr->parent()) {
            descr->parent()->children().insert(descr);
        }
        else {
            root_ = descr;
        }

        U8String branch_name = get_branch_name(descr);
        CDescrPtr last_head = branch_heads_[branch_name];

        snapshots_[descr->snapshot_id()] = descr;
        branch_heads_[branch_name] = descr;

        if (consistency_point)
        {
            consistency_point2_ = consistency_point1_;
            consistency_point1_ = descr;
        }

        head_ = descr;
    }

    void load(
            Span<const std::pair<SnapshotID, SnapshotMetadataT>> metas,
            CDescrPtr consistency_point1,
            CDescrPtr consistency_point2
    )
    {
        for (const auto& pair: metas)
        {
            const SnapshotMetadataT& meta = std::get<1>(pair);
            const SnapshotID& snapshot_id   = std::get<0>(pair);

            auto superblock = superblock_fn_(meta.superblock_file_pos());

            // The superblock at the position is the snapshot's: the history
            // names it by position only, and a lost write there leaves
            // another snapshot's superblock, whose tree passes every check
            // (M-R12: the snapshot opened as the other one).
            if (MMA_UNLIKELY(superblock->snapshot_id() != snapshot_id)) {
                throw_error(make_error(ErrorCode::CORRUPT_DATA,
                    "the history's snapshot {} has the superblock of snapshot {} at block {}",
                    snapshot_id, superblock->snapshot_id(), meta.superblock_file_pos()));
            }

            // A metadata document without the branch-name entry names no branch.
            auto doc = superblock->metadata_doc();
            auto root = doc.root_object();

            U8String branch_name;
            if (root.is_tiny_map()) {
                if (auto bname = root.get(SWMR_METADATA_BRANCH_NAME)) {
                    if (auto str = bname->as_str()) {
                        branch_name = U8String(std::string(*str));
                    }
                }
            }

            CDescrPtr descr = new_snapshot_descriptor(branch_name);

            descr->set_superblock(meta.superblock_file_pos() * BASIC_BLOCK_SIZE, superblock.get());
            descr->set_transient(meta.is_transient());
            descr->set_system_snapshot(meta.is_system_snapshot());
            descr->set_timestamp(meta.timestamp());

            snapshots_[snapshot_id] = descr;
            if (meta.is_removed_branch()) {
                removed_branch_snapshots_.insert(snapshot_id);
            }
        }

        for (const auto& pair: metas)
        {
            const SnapshotMetadataT& meta = std::get<1>(pair);
            const SnapshotID& snapshot_id   = std::get<0>(pair);

            CDescrPtr current = snapshots_[snapshot_id];

            if (meta.parent_snapshot_id())
            {
                auto ii = snapshots_.find(meta.parent_snapshot_id());
                if (ii != snapshots_.end())
                {
                    CDescrPtr parent = ii->second;
                    current->set_parent(parent.get());
                    parent->children().insert(current);
                }
                else {
                    MEMORIA_MAKE_GENERIC_ERROR("Cannot find parent snapshot: {}", meta.parent_snapshot_id()).do_throw();
                }
            }
            else if (!root_) {
                root_ = current;
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Multiple root snapshots in the store: {} and {}", root_->snapshot_id(), snapshot_id).do_throw();
            }
        }

        if (consistency_point1)
        {
            auto cp = get(consistency_point1->snapshot_id());
            if (cp) {
                head_ = consistency_point1_ = cp.get();
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Last snapshot ID is not found {}", consistency_point1->snapshot_id()).do_throw();
            }
        }

        if (consistency_point2)
        {
            auto cp = get(consistency_point2->snapshot_id());
            if (cp) {
                consistency_point2_ = cp.get();
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Previous last snapshot ID is not found {}", consistency_point2->snapshot_id()).do_throw();
            }
        }

        parse_snapshot_tree();

        // Loaded snapshots are in the history as attached ones are: one made
        // transient later (removed, its reader gone) is queued for eviction
        // in this session, not by the next open.
        for (auto& [id, descr]: snapshots_) {
            descr->set_attached();
        }
    }



private:
    class TraverseState {
        CDescrPtr descr_;
        typename SnapshotDescriptorT::ChildIterator ii_;
        bool done_{false};

    public:
        TraverseState(CDescrPtr descr)  :
            descr_(descr),
            ii_(descr->children().begin())
        {}

        bool is_done() const  {
            return done_;
        }

        void done()  {
            done_ = true;
        }

        CDescrPtr descr() const  {
            return descr_;
        }

        CDescrPtr next_child()  {
            if (ii_ != descr_->children().end()) {
                CDescrPtr tmp = *ii_;
                ++ii_;
                return tmp;
            }
            else {
                return nullptr;
            }
        }
    };
public:
    void traverse_tree_preorder(const std::function<bool (CDescrPtr)>& fn) {
        traverse_tree_preorder(root_, fn);
    }

    void traverse_tree_preorder(const std::function<void (CDescrPtr)>& fn) {
        traverse_tree_preorder(root_, [&](CDescrPtr dd){
            fn(dd);
            return true;
        });
    }

    void traverse_tree_preorder(CDescrPtr start, const std::function<bool (CDescrPtr)>& fn)
    {
        if (!start) {
            return;
        }

        std::stack<TraverseState> stack;
        stack.push(TraverseState{start});

        while (!stack.empty())
        {
            TraverseState& state = stack.top();
            if (!state.is_done()) {
                if (!fn(state.descr()))
                {
                    break;
                }

                state.done();
            }

            CDescrPtr child = state.next_child();
            if (child) {
                stack.push(TraverseState{child});
            }
            else {
                stack.pop();
            }
        }
    }

private:
    const U8String& get_branch_name(CDescrPtr descr)  {
        return descr->branch();
    }

    void parse_snapshot_tree()
    {
        uint64_t counter{};
        traverse_tree_preorder([&](CDescrPtr descr){
            ++counter;

//            println("Loading snapshot: {}", descr->snapshot_id());

            // A branch's head is its snapshot with no child on the same
            // branch: a head other branches started from has children (it
            // was lost on a reopen when only leaves were heads, and a
            // transient one was evicted).
            bool head = true;
            for (const auto& chl: descr->children()) {
                if (get_branch_name(chl) == get_branch_name(descr)) {
                    head = false;
                    break;
                }
            }

            // A removed branch's snapshots wait for the eviction a crash
            // undid: no head of a branch.
            if (head && !removed_branch_snapshots_.count(descr->snapshot_id())) {
                branch_heads_[get_branch_name(descr)] = descr;
            }
            else if (descr == consistency_point2_ || descr == consistency_point1_ || !descr->parent()) {
                // do nothing
            }
            else if (descr->is_transient()) {
//                println("*** Parse Tree: enqueue for eviction: {}", descr->snapshot_id());
                eviction_queue_.push_back(*descr.get());
            }
        });

        if (counter != snapshots_.size()) {
            println("Inconsistent history tree: {} :: {}", counter, snapshots_.size());
        }

        removed_branch_snapshots_.clear();
    }
};

template <typename Profile>
inline fibers::recursive_mutex* SnapshotDescriptor<Profile>::history_tree_mutex() const noexcept {
    return history_tree_ ? history_tree_->mutex() : nullptr;
}

template <typename Profile>
inline void SnapshotDescriptor<Profile>::enqueue_for_eviction()
{
    //println("*Enqueue snapshot for eviction: {}", snapshot_id());
    history_tree_->eviction_queue().push_back(*this);
}

template <typename Profile>
inline void SnapshotDescriptor<Profile>::unlink_from_eviction_queue() {
    auto& queue = history_tree_->eviction_queue();
    queue.erase(
        queue.iterator_to(*this)
    );
}

}
