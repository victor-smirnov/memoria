
// Copyright 2017 Victor Smirnov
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

#include <memoria/core/strings/strings.hpp>
#include <memoria/core/tools/stream.hpp>
#include <memoria/core/tools/uuid.hpp>
#include <memoria/core/memory/memory.hpp>
#include <memoria/core/datatypes/traits.hpp>
#include <memoria/core/tools/generic_error.hpp>
#include <memoria/core/tools/checks.hpp>

#include <memoria/api/store/memory_store_common.hpp>

#include <memoria/api/common/ctr_api.hpp>
#include <memoria/api/store/store_api_common.hpp>
#include <memoria/api/store/store_inspect_api.hpp>
#include <memoria/api/store/txn_ctx.hpp>

#include <filesystem>

namespace memoria {


template <typename Profile>
class IMemorySnapshot;

template <typename Profile>
class IMemoryWritableSnapshot;

template <typename Profile>
class IMemoryStore {

    using SnapshotID = ApiProfileSnapshotID<Profile>;

public:
    using StorePtr      = AllocSharedPtr<IMemoryStore>;
    using SnapshotPtr   = SnpSharedPtr<IMemorySnapshot<Profile>>;
    using ReadOnlySnapshotPtr = SnapshotPtr;
    using WritableSnapshotPtr = SnpSharedPtr<IMemoryWritableSnapshot<Profile>>;
    using ProfileT = Profile;

    template <typename CtrName>
    using CtrApiType = ICtrApi<CtrName, Profile>;

    virtual ~IMemoryStore() noexcept {}

    virtual int64_t active_snapshots() = 0;

    virtual void store(U8String file_name, int64_t wait_duration = 0) = 0;
    virtual void store(OutputStreamHandler* output_stream, int64_t wait_duration = 0) = 0;

    virtual SnapshotPtr master() = 0;
    virtual SnapshotPtr find(const SnapshotID& snapshot_id) = 0;
    // kb-anchor: store.memory.find_branch
    virtual SnapshotPtr find_branch(U8StringRef name) = 0;

    virtual void set_master(const SnapshotID& txn_id) = 0;
    virtual void set_branch(U8StringRef name, const SnapshotID& txn_id) = 0;

    //virtual void walk_containers(ContainerWalker<Profile>* walker, const char* allocator_descr = nullptr) = 0;

    virtual void pack() = 0;
    virtual void check(const CheckResultConsumerFn& consumer) = 0;

    virtual void lock() = 0;
    virtual void unlock() = 0;
    virtual bool try_lock() = 0;

    virtual bool is_dump_snapshot_lifecycle() const = 0;
    virtual void set_dump_snapshot_lifecycle(bool do_dump) = 0;

    virtual SnapshotID root_shaphot_id() const = 0;
    virtual std::vector<SnapshotID> children_of(const SnapshotID& snapshot_id) const = 0;
    virtual std::vector<std::string> children_of_str(const SnapshotID& snapshot_id) const = 0;
    virtual void remove_named_branch(const std::string& name) = 0;


    virtual std::vector<SnapshotID> branch_heads() = 0;

    virtual std::vector<SnapshotID> heads() = 0;
    virtual std::vector<SnapshotID> heads(const SnapshotID& start_from) = 0;

    virtual std::vector<SnapshotID> linear_history(
            const SnapshotID& start_id,
            const SnapshotID& stop_id
    ) = 0;

    virtual std::vector<U8String> branch_names() = 0;
    virtual SnapshotID branch_head(const U8String& branch_name) = 0;

    virtual int32_t snapshot_status(const SnapshotID& snapshot_id) = 0;

    virtual SnapshotID snapshot_parent(const SnapshotID& snapshot_id) = 0;

    virtual U8String snapshot_description(const SnapshotID& snapshot_id) = 0;

    virtual PairPtr& pair() = 0;
    virtual const PairPtr& pair() const = 0;

    virtual SharedPtr<StoreMemoryStat<Profile>> memory_stat() = 0;

    // kb-anchor: store.memory.write
    // A write transaction on a child of the master (docs/write-transactions.md):
    // = master()->write(fn).
    template <typename Fn>
    auto write(Fn&& fn) {
        return detail::run_write<Profile>([&] {
            auto master = this->master();
            return WriterAccess::branch(*master);
        }, std::forward<Fn>(fn));
    }
};

template <typename Profile = CoreApiProfile>
using IMemoryStorePtr = typename IMemoryStore<Profile>::StorePtr;




// A memory store's snapshot: a committed one is read; a writer is a child of
// a committed snapshot, made by write() (docs/write-transactions.md).
template <typename Profile>
class IMemorySnapshot: public virtual IROStoreSnapshotCtrOps<Profile> {

    using Base = IROStoreSnapshotCtrOps<Profile>;

    using SnapshotPtr   = SnpSharedPtr<IMemorySnapshot>;
    using SnapshotID    = ApiProfileSnapshotID<Profile>;
    using CtrID         = ApiProfileCtrID<Profile>;

    using StoreT    = IStoreApiBase<Profile>;

public:
    using ROStoreSnapshotPtr = SnpSharedPtr<IROStoreSnapshotCtrOps<Profile>>;
    using WritableSnapshotPtr = SnpSharedPtr<IMemoryWritableSnapshot<Profile>>;

    template <typename CtrName>
    using CtrT = ICtrApi<CtrName, Profile>;

    virtual const SnapshotID& uuid() const = 0;

    virtual void set_as_master() = 0;
    virtual void set_as_branch(U8StringRef name) = 0;
    virtual U8String snapshot_metadata() const = 0;
    // A child is a write transaction: write().
    WritableSnapshotPtr branch() = delete(MEMORIA_WRITE_TXN_BEGIN_MSG);
    virtual bool has_parent() const = 0;
    virtual SnapshotPtr parent() = 0;

    virtual std::vector<U8String> container_names_str() const = 0;

    virtual void dump_dictionary_blocks() = 0;
    virtual void dump_persistent_tree() = 0;

    virtual const PairPtr& pair() const = 0;
    virtual PairPtr& pair() = 0;

    virtual SharedPtr<SnapshotMemoryStat<Profile>> memory_stat() = 0;

    // Inspection: every block reachable in the snapshot, each once, in preorder
    // per container: the root map (system_kind directory, no ctr_id), then the
    // containers in root map order; with ctr_id, that container's blocks only.
    // No file positions; refcount is the block's reference count. A block that
    // can't be read is a record with the error, and its children are not walked.
    virtual InspectCursorPtr<InspectBlockInfo<Profile>> inspect_blocks(const Optional<CtrID>& ctr_id) {
        MEMORIA_MAKE_GENERIC_ERROR("Block inspection is not supported by this store").do_throw();
    }

    // kb-anchor: store.memory.snapshot_write
    // A write transaction on a child of this committed snapshot
    // (docs/write-transactions.md).
    template <typename Fn>
    auto write(Fn&& fn) {
        return detail::run_write<Profile>([&] { return WriterAccess::branch(*this); }, std::forward<Fn>(fn));
    }

protected:
    friend struct WriterAccess;
    virtual WritableSnapshotPtr branch_writer() = 0;
};

// A memory store's writer: an active child snapshot.
template <typename Profile>
class IMemoryWritableSnapshot:
        public virtual IMemorySnapshot<Profile>,
        public virtual IROStoreWritableSnapshotCtrOps<Profile>
{
    using CtrID         = ApiProfileCtrID<Profile>;
public:
    using ROStoreSnapshotPtr = SnpSharedPtr<IROStoreSnapshotCtrOps<Profile>>;

    virtual void set_snapshot_metadata(U8StringRef metadata) = 0;
    virtual void lock_data_for_import() = 0;
    virtual void copy_new_ctr_from(ROStoreSnapshotPtr txn, const CtrID& name) = 0;
    virtual void copy_ctr_from(ROStoreSnapshotPtr txn, const CtrID& name) = 0;

    void rollback() = delete(MEMORIA_WRITE_TXN_END_MSG);

protected:
    friend struct WriterAccess;
    // Discards an active snapshot (its drop()); refused for a committed one.
    virtual void rollback_writer() = 0;
};


namespace detail {

template <typename CtrName, typename Profile>
CtrSharedPtr<ICtrApi<CtrName, Profile>> memory_find(IROStoreSnapshotCtrOps<Profile>& snp, const ApiProfileCtrID<Profile>& ctr_id) {
    return find_or_null<CtrName, Profile>(snp, ctr_id);
}

}

template <typename CtrName, typename Profile>
CtrSharedPtr<ICtrApi<CtrName, Profile>> create(
        const SnpSharedPtr<IMemoryWritableSnapshot<Profile>>& alloc,
        const CtrName& ctr_type_name,
        const ApiProfileCtrID<Profile>& ctr_id
)
{
    auto decl = make_datatype_signature<CtrName>(ctr_type_name);
    auto ctr_ref = alloc->create(decl, ctr_id);
    return memoria_static_pointer_cast<ICtrApi<CtrName, Profile>>(std::move(ctr_ref));
}

template <typename CtrName, typename Profile>
CtrSharedPtr<ICtrApi<CtrName, Profile>> create(
        const SnpSharedPtr<IMemoryWritableSnapshot<Profile>>& alloc,
        const CtrName& ctr_type_name
)
{
    auto decl = make_datatype_signature<CtrName>(ctr_type_name);
    auto ctr_ref = alloc->create(decl);
    return memoria_static_pointer_cast<ICtrApi<CtrName, Profile>>(std::move(ctr_ref));
}

template <typename CtrName, typename Profile>
CtrSharedPtr<ICtrApi<CtrName, Profile>> find(
        const SnpSharedPtr<IMemoryWritableSnapshot<Profile>>& alloc,
        const ApiProfileCtrID<Profile>& ctr_id
)
{
    return detail::memory_find<CtrName, Profile>(*alloc, ctr_id);
}

// A container of a committed snapshot is const, as an SWMR reader's
// (docs/ctr-api-design.md, section 9): a mutation does not compile.
template <typename CtrName, typename Profile>
CtrSharedPtr<const ICtrApi<CtrName, Profile>> find(
        const SnpSharedPtr<IMemorySnapshot<Profile>>& alloc,
        const ApiProfileCtrID<Profile>& ctr_id
)
{
    return detail::memory_find<CtrName, Profile>(*alloc, ctr_id);
}

template <typename CtrName, typename Profile>
CtrSharedPtr<ICtrApi<CtrName, Profile>> find_or_create(
        const SnpSharedPtr<IMemoryWritableSnapshot<Profile>>& alloc,
        const CtrName& ctr_type_name,
        const ApiProfileCtrID<Profile>& ctr_id
)
{
    auto type_name = alloc->ctr_type_name_for(ctr_id);
    if (type_name) {
        return find<CtrName>(alloc, ctr_id);
    }
    else {
        return create<CtrName>(alloc, ctr_type_name, ctr_id);
    }
}

// kb-anchor: store.memory.create
SharedPtr<IMemoryStore<CoreApiProfile>> create_memory_store();
// kb-anchor: store.memory.load
SharedPtr<IMemoryStore<CoreApiProfile>> load_memory_store(U8String path);
SharedPtr<IMemoryStore<CoreApiProfile>> load_memory_store(InputStreamHandler* input_stream);
bool is_memory_store(U8String path);

SharedPtr<IMemoryStore<CoreApiProfile>> create_memory_store_cowlite();
SharedPtr<IMemoryStore<CoreApiProfile>> load_memory_store_cowlite(U8String path);
SharedPtr<IMemoryStore<CoreApiProfile>> load_memory_store_cowlite(InputStreamHandler* input_stream);
bool is_memory_store_cowlite(U8String path);

}

