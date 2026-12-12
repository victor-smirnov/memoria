
// Copyright 2016-2025 Victor Smirnov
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

#include <memoria/core/error_adapters.hpp>
#include <memoria/containers/map/map_factory.hpp>

#include <memoria/core/tools/stream.hpp>
#include <memoria/core/tools/pair.hpp>
#include <memoria/core/tools/latch.hpp>
#include <memoria/core/memory/memory.hpp>

#include <memoria/store/memory_cow/common/store_base_cow.hpp>
#include <memoria/store/memory_cow/common/image_file.hpp>
#include <memoria/store/memory_cow/threads/threads_snapshot_cow_impl.hpp>

#include <chrono>
#include <filesystem>
#include <mutex>
#include <utility>

#include <cstdlib>
#include <memory>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <mutex>

namespace memoria {
namespace store {
namespace memory_cow {

template <typename Profile>
class ThreadsMemoryStoreImpl: public MemoryStoreBase<Profile, ThreadsMemoryStoreImpl<Profile>> {
public:
    using Base      = MemoryStoreBase<Profile, ThreadsMemoryStoreImpl<Profile>>;
    using MyType    = ThreadsMemoryStoreImpl<Profile>;
    using ApiProfileT = ApiProfile<Profile>;
    
    using typename Base::BlockType;

    using SnapshotT             = ThreadsSnapshot<Profile, MyType>;
    using SnapshotPtr           = SnpSharedPtr<SnapshotT>;
    using SnapshotApiPtr        = SnpSharedPtr<IMemorySnapshot<ApiProfileT>>;

    using AllocatorPtr          = AllocSharedPtr<MyType>;
    
    using MutexT		= std::recursive_mutex;
    using SnapshotMutexT	= std::recursive_mutex;
    using StoreMutexT		= std::mutex;

    using LockGuardT		= std::lock_guard<MutexT>;
    using StoreLockGuardT	= std::lock_guard<StoreMutexT>;
    using SnapshotLockGuardT	= std::lock_guard<SnapshotMutexT>;
    
    using typename Base::HistoryNode;
    using typename Base::HistoryNodeBuffer;
    using typename Base::SnapshotID;
    using typename Base::BlockID;
    using typename Base::RCBlockSet;
    using typename Base::Checksum;

    
    using Base::load;

protected:
    using Base::history_tree_;
    using Base::snapshot_map_;
    using Base::named_branches_;
    using Base::master_;
    using Base::snapshot_labels_metadata;
    using Base::records_;
    using Base::write_metadata;
    using Base::write_history_node;
    using Base::write;
    using Base::do_pack;
    using Base::get_labels_for;
    using Base::do_remove_history_node;
    using Base::walk_linear_history;

public:    
    template <typename, typename>
    friend class MemoryStoreBase;
    
    template <typename, typename, typename>
    friend class SnapshotBase;
    
    template <typename, typename>
    friend class ThreadsSnapshot;

    template <typename, typename>
    friend class MemoryStoreBase;

private:
    
    mutable MutexT mutex_;
    mutable StoreMutexT store_mutex_;
    
    CountDownLatch<int64_t> active_snapshots_;
 
public:
    ThreadsMemoryStoreImpl()
    {
        auto snapshot = make_snapshot<SnapshotT>(history_tree_, this, false);
        snapshot->commit(ConsistencyPoint::AUTO);
    }
    
    
    virtual ~ThreadsMemoryStoreImpl() noexcept
    {
        try {
            free_memory(history_tree_);
        }
        catch (const std::exception& ex) {
            println("Can't free memory: {}", ex.what());
            std::terminate();
        }
        catch (...) {
            println("Can't free memory");
            std::terminate();
        }
    }


    ThreadsMemoryStoreImpl(int32_t v): Base(v) {}

private:
    auto ref_active() {
        return active_snapshots_.inc();
    }

    auto unref_active() {
        return active_snapshots_.dec();
    }

protected:
    auto& store_mutex() {
    	return store_mutex_;
    }

    const auto& store_mutex() const {
    	return store_mutex_;
    }

    SnapshotApiPtr upcast(SnapshotPtr&& ptr) {
        return memoria_static_pointer_cast<IMemorySnapshot<ApiProfileT>>(ptr);
    }

public:
    
    int64_t active_snapshots()  {
        return active_snapshots_.get();
    }

    
    MutexT& mutex() {
    	return mutex_;
    }

    const MutexT& mutex() const  {
    	return mutex_;
    }

    void lock() {
    	mutex_.lock();
    }

    void unlock() {
    	mutex_.unlock();
    }

    bool try_lock() {
    	return mutex_.try_lock();
    }
    
    void pack()
    {
        std::lock_guard<MutexT> lock(mutex_);
        return do_pack(history_tree_);
    }


    SnapshotID root_shaphot_id() const
    {
        LockGuardT lock_guard(mutex_);
        return history_tree_->snapshot_id();
    }

    std::vector<SnapshotID> children_of(const SnapshotID& snapshot_id) const
    {
        std::vector<SnapshotID> ids;

        LockGuardT lock_guard(mutex_);

        auto iter = snapshot_map_.find(snapshot_id);
        if (iter != snapshot_map_.end())
        {
            const auto history_node = iter->second;
            for (const auto* child: history_node->children())
            {
                ids.push_back(child->snapshot_id());
            }
        }

        return std::move(ids);
    }

    std::vector<std::string> children_of_str(const SnapshotID& snapshot_id) const
    {
        std::vector<std::string> ids;

        auto uids = children_of(snapshot_id);
        for (const auto& uid: uids)
        {
            ids.push_back(uid.str());
        }

        return std::move(ids);
    }

    void remove_named_branch(const std::string& name)
    {
        LockGuardT lock_guard(mutex_);
        named_branches_.erase(U8String(name));
    }

    std::vector<U8String> branch_names()
    {
        std::lock_guard<MutexT> lock(mutex_);

        std::vector<U8String> branches;

        for (auto pair: named_branches_)
        {
            branches.push_back(pair.first);
        }

        return branches;
    }

    SnapshotID branch_head(const U8String& branch_name)
    {
        std::lock_guard<MutexT> lock(mutex_);

        auto ii = named_branches_.find(branch_name);
        if (ii != named_branches_.end())
        {
            // TODO: need to take a lock here on the snapshot
            return ii->second->snapshot_id();
        }

        return SnapshotID{};
    }

    std::vector<SnapshotID> branch_heads()
    {
        std::lock_guard<MutexT> lock(mutex_);
        std::unordered_set<SnapshotID> ids;

        for (const auto& entry: named_branches_)
        {
            // TODO: need to take a lock here on the snapshot
            ids.insert(entry.second->snapshot_id());
        }

        ids.insert(master_->snapshot_id());

        return std::vector<SnapshotID>(ids.begin(), ids.end());
    }


    std::vector<SnapshotID> heads()
    {
        std::lock_guard<MutexT> lock(mutex_);

        std::vector<SnapshotID> heads;

        walk_version_tree(history_tree_, [&](const auto* history_node) {
            if (history_node->children().size() == 0)
            {
                heads.emplace_back(history_node->snapshot_id());
            }
        });

        return heads;
    }

    virtual std::vector<SnapshotID> heads(const SnapshotID& start_from)
    {
        std::lock_guard<MutexT> lock(mutex_);

        auto ii = snapshot_map_.find(start_from);
        if (ii != snapshot_map_.end())
        {
            std::vector<SnapshotID> heads;

            auto current = ii->second;
            walk_version_tree(current, [&](const auto* history_node) {
                if (history_node->snapshot_id() != start_from && history_node->children().size() == 0)
                {
                    heads.emplace_back(history_node->snapshot_id());
                }
            });

            return heads;
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} is not found.", start_from).do_throw();
        }
    }

    virtual std::vector<SnapshotID> linear_history(
            const SnapshotID& start_id,
            const SnapshotID& stop_id
    )
    {
        // Guarded (M-R19: both mutexes stayed locked for good, as M-R9's
        // memory_stat()); store_mutex_ is not needed.
        LockGuardT lock_guard(mutex_);

        std::vector<SnapshotID> snps;

        walk_linear_history(start_id, stop_id, [&](const auto* history_node) {
            snps.emplace_back(history_node->snapshot_id());
        });

        std::reverse(snps.begin(), snps.end());
        return snps;
    }



    
    SnapshotMetadata<ApiProfileT> describe(const SnapshotID& snapshot_id) const
    {
    	LockGuardT lock_guard2(mutex_);

        auto iter = snapshot_map_.find(snapshot_id);
        if (iter != snapshot_map_.end())
        {
            const auto history_node = iter->second;

            SnapshotLockGuardT snapshot_lock_guard(history_node->snapshot_mutex());

            std::vector<SnapshotID> children;

            for (const auto& node: history_node->children())
            {
                children.emplace_back(node->snapshot_id());
            }

            auto parent_id = history_node->parent() ? history_node->parent()->snapshot_id() : SnapshotID{};

            return SnapshotMetadata<ApiProfileT>(
                parent_id, history_node->snapshot_id(), children, history_node->metadata(), history_node->status()
            );
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot id {} is unknown", snapshot_id).do_throw();
        }
    }


    virtual int32_t snapshot_status(const SnapshotID& snapshot_id)
    {
        LockGuardT lock_guard2(mutex_);

        auto iter = snapshot_map_.find(snapshot_id);
        if (iter != snapshot_map_.end())
        {
            const auto history_node = iter->second;
            SnapshotLockGuardT snapshot_lock_guard(history_node->snapshot_mutex());
            return (int32_t)history_node->status();
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot id {} is unknown", snapshot_id).do_throw();
        }
    }

    SnapshotID snapshot_parent(const SnapshotID& snapshot_id)
    {
        LockGuardT lock_guard2(mutex_);

        auto iter = snapshot_map_.find(snapshot_id);
        if (iter != snapshot_map_.end())
        {
            const auto history_node = iter->second;
            SnapshotLockGuardT snapshot_lock_guard(history_node->snapshot_mutex());

            auto parent_id = history_node->parent() ? history_node->parent()->snapshot_id() : SnapshotID{};
            return parent_id;
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot id {} is unknown", snapshot_id).do_throw();
        }
    }

    U8String snapshot_description(const SnapshotID& snapshot_id)
    {
        LockGuardT lock_guard2(mutex_);

        auto iter = snapshot_map_.find(snapshot_id);
        if (iter != snapshot_map_.end())
        {
            const auto history_node = iter->second;
            SnapshotLockGuardT snapshot_lock_guard(history_node->snapshot_mutex());
            return history_node->metadata();
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot id {} is unknown", snapshot_id).do_throw();
        }
    }




    SnapshotApiPtr find(const SnapshotID& snapshot_id)
    {
        LockGuardT lock_guard(mutex_);

        auto iter = snapshot_map_.find(snapshot_id);
        if (iter != snapshot_map_.end())
        {
            auto history_node = iter->second;

            SnapshotLockGuardT snapshot_lock_guard(history_node->snapshot_mutex());

            if (history_node->is_committed())
            {
                return upcast(make_snapshot<SnapshotT>(history_node, this->shared_from_this()));
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR(
                            "Snapshot {} is {}",
                            history_node->snapshot_id(),
                            (history_node->is_active() ? "active" : "dropped")
                ).do_throw();
            }
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot id {} is unknown", snapshot_id).do_throw();
        }
    }




    SnapshotApiPtr find_branch(U8StringRef name)
    {
        LockGuardT lock_guard(mutex_);

    	auto iter = named_branches_.find(name);
        if (iter != named_branches_.end())
        {
            auto history_node = iter->second;

            SnapshotLockGuardT snapshot_lock_guard(history_node->snapshot_mutex());

            if (history_node->is_committed())
            {
                return upcast(make_snapshot<SnapshotT>(history_node, this->shared_from_this()));
            }
            else {                
                MEMORIA_MAKE_GENERIC_ERROR(
                            "Snapshot {} is {} ",
                            history_node->snapshot_id(),
                            (history_node->is_active() ? "active" : "dropped")
                ).do_throw();
            }
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Named branch \"{}\" is not known", name).do_throw();
        }
    }

    SnapshotApiPtr master()
    {
        // master_ is read under mutex_ (M-R19: its node's mutex was taken
        // from the old master_, which another thread's drop() and pack()
        // could free). Order: mutex_, then the node's.
    	LockGuardT lock_guard(mutex_);
    	SnapshotLockGuardT snapshot_lock_guard(master_->snapshot_mutex());

        return upcast(make_snapshot<SnapshotT>(master_, this->shared_from_this()));
    }

    SnapshotMetadata<ApiProfileT> describe_master() const
    {
    	LockGuardT lock_guard2(mutex_);
    	SnapshotLockGuardT snapshot_lock_guard(master_->snapshot_mutex());

        std::vector<SnapshotID> children;

    	for (const auto& node: master_->children())
    	{
            children.emplace_back(node->snapshot_id());
    	}

        auto parent_id = master_->parent() ? master_->parent()->snapshot_id() : SnapshotID{};

        return SnapshotMetadata<ApiProfileT>(
            parent_id, master_->snapshot_id(), children, master_->metadata(), master_->status()
    	);
    }

    void set_master(const SnapshotID& txn_id)
    {
        LockGuardT lock_guard(mutex_);

        auto iter = snapshot_map_.find(txn_id);
        if (iter != snapshot_map_.end())
        {
            auto history_node = iter->second;

            SnapshotLockGuardT snapshot_lock_guard(history_node->snapshot_mutex());

            if (history_node->is_committed())
            {
                master_ = iter->second;
            }
            else if (history_node->is_dropped())
            {
                MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} has been dropped", txn_id).do_throw();
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} hasn't been committed yet", txn_id).do_throw();
            }
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} is not known in this allocator", txn_id).do_throw();
        }
    }

    void set_branch(U8StringRef name, const SnapshotID& txn_id)
    {
        LockGuardT lock_guard(mutex_);

        auto iter = snapshot_map_.find(txn_id);
        if (iter != snapshot_map_.end())
        {
            auto history_node = iter->second;

            SnapshotLockGuardT snapshot_lock_guard(history_node->snapshot_mutex());

            if (history_node->is_committed())
            {
                named_branches_[name] = history_node;
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} hasn't been committed yet", txn_id).do_throw();
            }
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} is not known in this allocator", txn_id).do_throw();
        }
    }

    virtual void walk_containers(ContainerWalker<Profile>* walker, const char* allocator_descr = nullptr)
    {
        this->build_snapshot_labels_metadata();

    	LockGuardT lock_guard(mutex_);

        walker->beginAllocator("PersistentInMemAllocator", allocator_descr);

        walk_containers(history_tree_, walker);

        walker->endAllocator();

        snapshot_labels_metadata().clear();
    }

    
private:
    virtual void do_store(OutputStreamHandler *output)
    {
        do_pack(history_tree_);

        records_ = 0;

        char signature[16] = "MEMORIA";
        for (size_t c = 7; c < sizeof(signature); c++) signature[c] = 0;
        signature[7] = static_cast<char>(ImageMerkle);

        *ptr_cast<uint64_t>(signature + 8) = Base::PROFILE_HASH;

        output->write(&signature, 0, sizeof(signature));

        write_metadata(*output);
        RCBlockSet stored_blocks;

        walk_version_tree(history_tree_, [&](const HistoryNode* history_tree_node) {
            return write_history_node(*output, history_tree_node, stored_blocks);
        });


        Checksum checksum;
        checksum.records() = records_;

        write(*output, checksum);

        output->close();
        value_or_throw(output->take_status());
    }
    // The store's mutexes, taken when no snapshot is active. Waited for
    // without mutex_ (M-R19: an active snapshot's drop() and its
    // destructor take mutex_ to end, and store() waited holding it: two
    // threads hung for good). A snapshot becomes active under mutex_, so
    // none can between the count seen 0 and the locks.
    std::pair<std::unique_lock<std::remove_reference_t<decltype(mutex_)>>,
              std::unique_lock<std::remove_reference_t<decltype(store_mutex_)>>>
    lock_for_store(int64_t wait_duration)
    {
        // W4 (docs/write-transactions.md): a snapshot active on this thread
        // ends only after this call; waiting for it hung (M-R17).
        {
            LockGuardT lock_guard(mutex_);
            const auto this_thread = std::this_thread::get_id();
            for (const auto& [id, node]: snapshot_map_) {
                SnapshotLockGuardT node_guard(node->snapshot_mutex());
                if (node->is_active() && node->owner().thread == this_thread) {
                    throw_error(make_error(ErrorCode::CONFLICT,
                        "The store can't be stored while this thread's snapshot {} is active (a write transaction in progress)", id));
                }
            }
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_duration);
        for (;;)
        {
            if (wait_duration == 0) {
                active_snapshots_.wait(0);
            }
            else {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
                if (left <= 0 || !active_snapshots_.waitFor(0, left)) {
                    MEMORIA_MAKE_GENERIC_ERROR("Active snapshots commit/drop waiting timeout: {} ms", wait_duration).do_throw();
                }
            }
            std::unique_lock<std::remove_reference_t<decltype(mutex_)>> l1(mutex_, std::defer_lock);
            std::unique_lock<std::remove_reference_t<decltype(store_mutex_)>> l2(store_mutex_, std::defer_lock);
            std::lock(l1, l2);
            if (active_snapshots_.get() == 0) {
                return {std::move(l1), std::move(l2)};
            }
        }
    }

public:

    virtual void store(OutputStreamHandler *output, int64_t wait_duration)
    {
        auto locks = lock_for_store(wait_duration);

        return do_store(output);
    }


    void store(std::filesystem::path file_name, int64_t wait_duration)
    {
        return this->store(file_name.string().c_str(), wait_duration);
    }

    virtual void store(U8String file_name, int64_t wait_duration)
    {
        return this->store(file_name.data(), wait_duration);
    }

    // kb-anchor: store.memory_cow.save_file
    virtual void store(const char* file, int64_t wait_duration)
    {
        auto locks = lock_for_store(wait_duration);

    	auto fileh = value_or_throw(FileOutputStreamHandler::create(file));
        do_store(fileh.get());
        fileh.reset();
        // Sealed with a CRC-32C trailer, verified at load before it is
        // parsed (docs/memory-store-image.md).
        value_or_throw(seal_image_file(file));
    }


    static AllocSharedPtr<IMemoryStore<ApiProfileT>> load(const char* file)
    {
        value_or_throw(verify_image_file(file));
        auto fileh = value_or_throw(FileInputStreamHandler::create(U8String(file).data()));
        return Base::load(fileh.get());
    }

    static AllocSharedPtr<IMemoryStore<ApiProfileT>> load(const U8String& file)
    {
        value_or_throw(verify_image_file(file.data()));
        auto fileh = value_or_throw(FileInputStreamHandler::create(file.data()));
        return Base::load(fileh.get());
    }

    SharedPtr<StoreMemoryStat<ApiProfileT>> memory_stat()
    {
        LockGuardT lock_guard(mutex_);

        detail::BlockSet visited_blocks;

        SharedPtr<StoreMemoryStat<ApiProfileT>> alloc_stat = MakeShared<StoreMemoryStat<ApiProfileT>>(0);

        auto history_visitor = [&](HistoryNode* node) {
            SnapshotLockGuardT snapshot_lock_guard(node->snapshot_mutex());

            // A dropped node no one holds is its last holder's to free: its
            // destructor decided so under this mutex and frees the blocks
            // after (M-R19: this walk read them as they were freed, and its
            // own snapshot's release dropped the node a second time).
            if (node->is_committed() || (node->is_dropped() && node->references() > 0))
            {
                auto snp = make_snapshot<SnapshotT>(node, this->shared_from_this());
                auto snp_stat = snp->do_compute_memory_stat(visited_blocks);
                alloc_stat->add_snapshot_stat(snp_stat);
            }
        };

        this->walk_version_tree(history_tree_, history_visitor);
        alloc_stat->compute_total_size();

        return alloc_stat;
    }

protected:
    
    // The walks of the history tree keep their own stacks (M-R20, M-R18's
    // open item: they recursed once per generation, and a deep history
    // overflowed the thread's stack). Pre-order, children in their order.
    static void preorder(HistoryNode* node, const std::function<void (HistoryNode*)>& fn)
    {
        std::vector<HistoryNode*> stack{node};
        while (!stack.empty())
        {
            HistoryNode* n = stack.back();
            stack.pop_back();
            fn(n);
            const auto& children = n->children();
            for (auto ii = children.rbegin(); ii != children.rend(); ++ii) {
                stack.push_back(*ii);
            }
        }
    }

    // The nodes with each one's children before it.
    static std::vector<HistoryNode*> postorder(HistoryNode* node)
    {
        std::vector<HistoryNode*> order;
        preorder(node, [&](HistoryNode* n) { order.push_back(n); });
        std::reverse(order.begin(), order.end());
        return order;
    }

    void walk_version_tree(HistoryNode* node, std::function<void (HistoryNode*, SnapshotT*)> fn)
    {
        preorder(node, [&](HistoryNode* n) {
            if (n->is_committed())
            {
                auto txn = make_snapshot<SnapshotT>(n, this, false);
                fn(n, txn.get());
            }
        });
    }

    virtual void walk_version_tree(HistoryNode* node, std::function<void (HistoryNode*)> fn)
    {
        preorder(node, fn);
    }

    void walk_containers(HistoryNode* node, ContainerWalker<Profile>* walker)
    {
        // A null entry ends a set of branches.
        std::vector<HistoryNode*> stack{node};
        while (!stack.empty())
        {
            HistoryNode* n = stack.back();
            stack.pop_back();
            if (!n) {
                walker->endSnapshotSet();
                continue;
            }

            SnapshotLockGuardT snapshot_lock_guard(n->snapshot_mutex());

            if (n->is_committed())
            {
                auto txn = make_snapshot<SnapshotT>(n, this, false);
                txn->walkContainers(walker, get_labels_for(n));
            }

            const auto& children = n->children();
            if (children.size())
            {
                walker->beginSnapshotSet("Branches", children.size());
                stack.push_back(nullptr);
                for (auto ii = children.rbegin(); ii != children.rend(); ++ii) {
                    stack.push_back(*ii);
                }
            }
        }
    }

    
    virtual void free_memory(HistoryNode* node)
    {
        if (node)
        {
            // Children first, without recursion (M-R20).
            for (HistoryNode* n: postorder(node))
            {
                if (n->root_id().isSet())
                {
                    auto txn = make_snapshot<SnapshotT>(n, this, true);
                    txn->do_drop();
                }

                delete n;
            }
        }
    }
    
    void do_delete_dropped()
    {
        do_delete_dropped(history_tree_);
    }

    void do_delete_dropped(HistoryNode* node)
    {
//        if (node->is_dropped() && node->root_id().isSet())
//        {
//            if (this->is_dump_snapshot_lifecycle()) {
//                std::cout << "MEMORIA: DELETE snapshot's DATA (do_delete_dropped): " << node->snapshot_id() << std::endl;
//            }

//            SnapshotT::delete_snapshot(node);
//        }

//        for (auto child: node->children())
//        {
//            do_delete_dropped(child);
//        }
    }
    
    virtual void forget_snapshot(HistoryNode* history_node)
    {
    	LockGuardT lock_guard(mutex_);

        snapshot_map_.erase(history_node->snapshot_id());

        if (this->is_dump_snapshot_lifecycle()) {
            std::cout << "MEMORIA: FORGET snapshot from allocator: " << history_node->snapshot_id() << std::endl;
        }

        history_node->remove_from_parent();

        delete history_node;
    }
    
    
    virtual void do_pack(HistoryNode* node, int32_t depth, const std::unordered_set<HistoryNode*>& branches)
    {
        // Children first, without recursion (M-R20, M-R18's open item).
        (void)depth;
        for (HistoryNode* n: postorder(node))
        {
            bool remove_node = false;
            {
                SnapshotLockGuardT lock_guard(n->snapshot_mutex());

                // Not an active node: its destructor's rollback nulls the root,
                // then forgets the node (M-R19: pack() deleted it in between,
                // and the destructor deleted it again).
                if (!n->is_active() && n->root_id().is_null() && n->references() == 0 && branches.find(n) == branches.end())
                {
                    remove_node = true;
                }
            }

            if (remove_node) {
                do_remove_history_node(n);
            }
        }
    }

    class BTreeNodeSerializationHandler: public BTreeTraverseNodeHandler<Profile> {
        MyType& store_;
        OutputStreamHandler& out_;
        RCBlockSet& stored_blocks_;
    public:
        BTreeNodeSerializationHandler(
                MyType& store,
                OutputStreamHandler& out,
                RCBlockSet& stored_blocks
        ) :
            store_(store), out_(out), stored_blocks_(stored_blocks)
        {}

        virtual void process_node(const BlockType* block) {
            stored_blocks_.insert(block);
            return store_.write_ctr_block(out_, block);
        }

        virtual bool proceed_with(const BlockID& block_id) const
        {
            const BlockType* block = detail::IDValueHolderH<BlockID>::template get_block_ptr<BlockType>(block_id);
            return stored_blocks_.count(block) == 0;
        }
    };


    virtual void serialize_snapshot(
            OutputStreamHandler& out,
            const HistoryNode* history_node,
            RCBlockSet& stored_blocks
    )
    {
        auto txn = make_snapshot<SnapshotT>(const_cast<HistoryNode*>(history_node), this, false);
        BTreeNodeSerializationHandler handler(*this, out, stored_blocks);
        return txn->traverse_ctr(history_node->root_id(), handler);
    }


};

}}


}
