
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


#include <memoria/store/memory_cow/common/snapshot_base_cow.hpp>

#include <memoria/api/store/memory_store_api.hpp>

#include <memoria/core/container/store.hpp>
#include <memoria/core/container/ctr_impl.hpp>

#include <memoria/core/exceptions/exceptions.hpp>

#include <memoria/core/tools/bitmap.hpp>
#include <memoria/core/memory/memory.hpp>
#include <memoria/containers/map/map_factory.hpp>
#include <memoria/core/tools/pair.hpp>
#include <memoria/core/tools/type_name.hpp>



#include <vector>
#include <memory>
#include <mutex>


namespace memoria {
namespace store {
namespace memory_cow {

template <typename Profile, typename PersistentAllocator>
class ThreadsSnapshot: public SnapshotBase<Profile, PersistentAllocator, ThreadsSnapshot<Profile, PersistentAllocator>>
{    
protected:
    using Base = SnapshotBase<Profile, PersistentAllocator, ThreadsSnapshot<Profile, PersistentAllocator>>;
    using MyType = ThreadsSnapshot<Profile, PersistentAllocator>;
    
    using typename Base::PersistentAllocatorPtr;
    using typename Base::HistoryNode;
    using typename Base::SnapshotPtr;
    using typename Base::SnapshotApiPtr;
    using typename Base::WritableSnapshotApiPtr;

    using AllocatorMutexT	= typename std::remove_reference<decltype(std::declval<HistoryNode>().allocator_mutex())>::type;
    using MutexT			= typename std::remove_reference<decltype(std::declval<HistoryNode>().snapshot_mutex())>::type;
    using StoreMutexT		= typename std::remove_reference<decltype(std::declval<HistoryNode>().store_mutex())>::type;

    using LockGuardT			= typename std::lock_guard<MutexT>;
    using StoreLockGuardT		= typename std::lock_guard<StoreMutexT>;
    using AllocatorLockGuardT	= typename std::lock_guard<AllocatorMutexT>;
    
    using typename Base::BlockID;
    using typename Base::CtrID;
    using typename Base::BlockType;
    using typename Base::SnapshotID;
    using typename Base::ApiProfileT;
    
    using Base::history_node_;
    using Base::history_tree_;
    using Base::history_tree_raw_;
    using Base::do_drop;


    template <typename>
    friend class ThreadsMemoryStoreImpl;

    SnapshotApiPtr upcast(SnapshotPtr&& ptr) {
        return memoria_static_pointer_cast<IMemorySnapshot<ApiProfileT>>(std::move(ptr));
    }

    WritableSnapshotApiPtr upcast_writable(SnapshotPtr&& ptr) {
        return memoria_static_pointer_cast<IMemoryWritableSnapshot<ApiProfileT>>(std::move(ptr));
    }

public:
    using Base::has_open_containers;
    using Base::uuid;
    
    
    ThreadsSnapshot(
            HistoryNode* history_node,
            const PersistentAllocatorPtr& history_tree,
            bool remove_cascade = false
    ):
        Base(history_node, history_tree, remove_cascade)
    {
    }

    ThreadsSnapshot(
            HistoryNode* history_node,
            PersistentAllocator* history_tree,
            bool remove_cascade
    ):
        Base(history_node, history_tree, remove_cascade)
    {
    }
 
    virtual ~ThreadsSnapshot() noexcept
    {
    	bool drop1 = false;
    	bool drop2 = false;

    	{
    		LockGuardT snapshot_lock_guard(history_node_->snapshot_mutex());

            if (history_node_->unref() == 0 && history_node_->root_id().isSet())
    		{
    			if (history_node_->is_active())
    			{
    				drop1 = true;
    			}
    			else if(history_node_->is_dropped())
    			{
    				drop2 = true;
    			}
    		}
    	}

    	if (drop1)
    	{
            // Dropped and forgotten before the store counts it inactive
            // (M-R9: a store() waiting for no active snapshot woke and
            // walked this node while do_drop() freed its blocks).
    		do_drop();
    		history_tree_raw_->forget_snapshot(history_node_);
            history_tree_raw_->unref_active();
    	}

    	if (drop2)
    	{
            // FIXME: check if absence of snapshot lock here leads to data races...
    		StoreLockGuardT store_lock_guard(history_node_->store_mutex());
    		do_drop();
    	}
    }

    SnapshotMetadata<ApiProfileT> describe() const
    {
    	std::lock(history_node_->snapshot_mutex(), history_node_->allocator_mutex());

    	AllocatorLockGuardT lock_guard2(history_node_->allocator_mutex(), std::adopt_lock);
    	LockGuardT lock_guard1(history_node_->snapshot_mutex(), std::adopt_lock);

        std::vector<SnapshotID> children;

    	for (const auto& node: history_node_->children())
    	{
            children.emplace_back(node->snapshot_id());
    	}

        auto parent_id = history_node_->parent() ? history_node_->parent()->snapshot_id() : SnapshotID{};

        return SnapshotMetadata<ApiProfileT>(parent_id, history_node_->snapshot_id(), children, history_node_->metadata(), history_node_->status());
    }

    // The writer's begin and end, write()'s (docs/write-transactions.md).
    void commit_writer(ConsistencyPoint cp) override { commit(cp); }
    void rollback_writer() override { rollback(); }
    void adopt_writer() override
    {
        LockGuardT lock_guard(history_node_->snapshot_mutex());
        if (history_node_->is_active()) history_node_->set_owner(store::ExecutionId::current());
    }
    WritableSnapshotApiPtr branch_writer() override { return branch(); }

    void commit(ConsistencyPoint)
    {
    	LockGuardT lock_guard(history_node_->snapshot_mutex());
        // The commit's own mutations (flush, seal) are its fiber's (W3).
        history_node_->set_owner(store::ExecutionId::current());

        if (MMA_UNLIKELY(this->failed_)) {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} has failed and can't be committed, only dropped: {}", uuid(), this->failure_).do_throw();
        }

        if (history_node_->is_active())
        {
            this->flush_open_containers();
            this->seal_snapshot();

            history_node_->commit();
            history_tree_raw_->unref_active();

            if (history_tree_raw_->is_dump_snapshot_lifecycle()) {
                std::cout << "MEMORIA: COMMIT snapshot: " << history_node_->snapshot_id() << std::endl;
            }
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Invalid state: {} for snapshot {}", (int32_t)history_node_->status(), uuid()).do_throw();
        }
    }

    void drop()
    {
    	std::lock(history_node_->allocator_mutex(), history_node_->snapshot_mutex());

    	AllocatorLockGuardT lock_guard2(history_node_->allocator_mutex(), std::adopt_lock);
    	LockGuardT lock_guard1(history_node_->snapshot_mutex(), std::adopt_lock);

        if (history_node_->parent() != nullptr)
        {
            if (history_node_->is_active())
            {
                history_tree_raw_->unref_active();
            }

            if (history_node_->status() == SnapshotStatus::COMMITTED)
            {
                history_tree_raw_->adjust_named_references(history_node_);
            }

            history_node_->mark_to_clear();

            if (history_tree_raw_->is_dump_snapshot_lifecycle()) {
                std::cout << "MEMORIA: MARK snapshot DROPPED: " << history_node_->snapshot_id() << std::endl;
            }
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Can't drop root snapshot {}", uuid()).do_throw();
        }
    }

    // write()'s rollback: an active snapshot is dropped; a committed one is
    // not this transaction's to drop.
    void rollback()
    {
        {
            LockGuardT lock_guard(history_node_->snapshot_mutex());
            if (MMA_UNLIKELY(!history_node_->is_active())) {
                throw_error(make_error(ErrorCode::CONFLICT, "Snapshot {} is not active: can't be rolled back", uuid()));
            }
        }
        drop();
    }

    U8String snapshot_metadata() const
    {
    	LockGuardT lock_guard(history_node_->snapshot_mutex());
        return history_node_->metadata();
    }

    void set_snapshot_metadata(U8StringRef metadata)
    {
    	LockGuardT lock_guard(history_node_->snapshot_mutex());

        if (history_node_->is_active())
        {
            history_node_->set_metadata(metadata);
        }
        else
        {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot has been already committed.").do_throw();
        }
    }

    void lock_data_for_import()
    {
    	std::lock(history_node_->allocator_mutex(), history_node_->snapshot_mutex());

    	AllocatorLockGuardT lock_guard2(history_node_->allocator_mutex(), std::adopt_lock);
    	LockGuardT lock_guard1(history_node_->snapshot_mutex(), std::adopt_lock);

    	if (history_node_->is_active())
    	{
            auto res = has_open_containers();
            if (!res)
            {
                history_node_->lock_data();
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} has open containers", uuid()).do_throw();
            }
    	}
    	else {
            MEMORIA_MAKE_GENERIC_ERROR("Invalid state: {} for snapshot {}", (int32_t)history_node_->status(), uuid()).do_throw();
    	}
    }


    WritableSnapshotApiPtr branch()
    {
    	std::lock(history_node_->allocator_mutex(), history_node_->snapshot_mutex());

    	AllocatorLockGuardT lock_guard2(history_node_->allocator_mutex(), std::adopt_lock);
    	LockGuardT lock_guard1(history_node_->snapshot_mutex(), std::adopt_lock);

        if (history_node_->is_committed())
        {
            HistoryNode* history_node = new HistoryNode(history_node_);
            history_node->ref_root();
            history_node->set_owner(store::ExecutionId::current());

            if (history_tree_raw_->is_dump_snapshot_lifecycle()) {
                std::cout << "MEMORIA: BRANCH snapshot: " << history_node->snapshot_id() << std::endl;
            }

            LockGuardT lock_guard3(history_node->snapshot_mutex());

            history_tree_raw_->snapshot_map_[history_node->snapshot_id()] = history_node;

            return upcast_writable(make_snapshot<MyType>(history_node, history_tree_->shared_from_this()));
        }
        else
        {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} is still being active. Commit it first.", uuid()).do_throw();
        }
    }

    bool has_parent() const
    {
    	AllocatorLockGuardT lock_guard(history_node_->allocator_mutex());
        return history_node_->parent() != nullptr;
    }

    SnapshotApiPtr parent()
    {
    	AllocatorLockGuardT lock_guard2(history_node_->allocator_mutex());

        HistoryNode* history_node;
        {
            LockGuardT lock_guard1(history_node_->snapshot_mutex());
            history_node = history_node_->parent();
        }
        if (!history_node) {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} has no parent.", uuid()).do_throw();
        }

        // The parent is referenced under its own mutex, and a dropped one no
        // one holds is its last holder's to free (M-R19: it was referenced
        // under the child's mutex, as its blocks were freed).
        LockGuardT parent_guard(history_node->snapshot_mutex());
        if (history_node->is_dropped() && history_node->references() == 0) {
            MEMORIA_MAKE_GENERIC_ERROR("The parent {} of snapshot {} is dropped.", history_node->snapshot_id(), uuid()).do_throw();
        }
        return upcast(make_snapshot<MyType>(history_node, history_tree_->shared_from_this()));
    }

    SharedPtr<SnapshotMemoryStat<ApiProfileT>> memory_stat()
    {
        // Held for the computation only (M-R9: std::lock() alone left both
        // locked for good).
        std::lock(history_node_->snapshot_mutex(), history_node_->allocator_mutex());
        std::lock_guard snapshot_lock(history_node_->snapshot_mutex(), std::adopt_lock);
        std::lock_guard allocator_lock(history_node_->allocator_mutex(), std::adopt_lock);
        return this->do_compute_memory_stat();
    }


    SnpSharedPtr<IStoreApiBase<ApiProfileT>> snapshot_ref_creation_allowed()
    {
        this->checkIfConainersCreationAllowed();
        return memoria_static_pointer_cast<IStoreApiBase<ApiProfileT>>(this->shared_from_this());
    }


    SnpSharedPtr<IStoreApiBase<ApiProfileT>> snapshot_ref_opening_allowed()
    {
        this->checkIfConainersOpeneingAllowed();
        return memoria_static_pointer_cast<IStoreApiBase<ApiProfileT>>(this->shared_from_this());
    }
};

}}
}
