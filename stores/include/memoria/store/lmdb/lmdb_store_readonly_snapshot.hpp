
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

#include <memoria/store/lmdb/lmdb_store_common.hpp>
#include <memoria/core/tools/simple_2q_cache.hpp>

#include <functional>

#include <lmdb.h>

namespace memoria {

template <typename Profile>
class LMDBStoreReadOnlySnapshot:
        public LMDBStoreSnapshotBase<Profile>,
        public EnableSharedFromThis<LMDBStoreReadOnlySnapshot<Profile>>
{
protected:
    using Base = LMDBStoreSnapshotBase<Profile>;

    using ReadOnlySnapshotPtr = SharedPtr<ISWMRStoreReadOnlySnapshot<Profile>>;

    using typename Base::Store;
    using typename Base::CtrID;
    using typename Base::StoreT;
    using typename Base::BlockID;
    using typename Base::Shared;
    using typename Base::SharedBlockPtr;
    using typename Base::SharedBlockConstPtr;
    using typename Base::Superblock;
    using typename Base::BlockType;
    using typename Base::ApiProfileT;

    using typename Base::DirectoryCtrType;
    using typename Base::SnapshotID;

    using Base::directory_ctr_;
    using Base::superblock_;
    using Base::internal_find_by_root_typed;
    using Base::mdb_env_;
    using Base::transaction_;
    using Base::system_db_;
    using Base::data_db_;
    using Base::get_data_addr;

    using BlockGuardCache = SimpleTwoQueueCache<BlockID, Shared>;
    using BlockCacheEntry = typename BlockGuardCache::EntryT;

    template <typename>
    friend class LMDBStore;

    mutable boost::object_pool<BlockCacheEntry> block_shared_cache_pool_;
    mutable BlockGuardCache block_shared_cache_;

public:
    using Base::find;
    using Base::getBlock;

    LMDBStoreReadOnlySnapshot(
            SharedPtr<Store> store,
            MDB_env* mdb_env,
            MDB_dbi system_db,
            MDB_dbi data_db
    ):
        Base(store, mdb_env),
        block_shared_cache_(16*1024)
    {
        system_db_ = system_db;
        data_db_ = data_db;

        if (const int rc = mdb_txn_begin(mdb_env_, nullptr, MDB_RDONLY, &transaction_)) {
            make_generic_error("Can't start read-only transaction, error = {}", mdb_strerror(rc)).do_throw();
        }

        auto superblock_ptr = get_data_addr(DirectoryCtrID, system_db_);

        // FIXME: handle errors here
        if (superblock_ptr.mv_data) {
            superblock_ = ptr_cast<Superblock>(superblock_ptr.mv_data);
        }
        else {
            // The constructor throws: no destructor aborts the transaction
            // (M-R20, M-R9's open item: it was kept).
            mdb_txn_abort(std::exchange(transaction_, nullptr));
            make_generic_error("Superblock is empty!").do_throw();
        }

    }


    void post_init()
    {
        auto root_block_id = superblock_->directory_root_id();
        if (root_block_id.is_set())
        {
            try {
                directory_ctr_ = this->template internal_find_by_root_typed<DirectoryCtrType>(root_block_id);
            }
            catch (...) {
                mdb_txn_abort(std::exchange(transaction_, nullptr));    // once (M-R9)
                throw;
            }
            directory_ctr_->internal_detouch_from_store();
        }
    }

    virtual ~LMDBStoreReadOnlySnapshot() noexcept {
        if (transaction_) {
            mdb_txn_abort(transaction_);
        }
    }

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> internal_create_by_name(
            const TypeSignature& decl, const CtrID& ctr_id
    )
    {
        auto ptr = this->create_ctr_instance(decl, ctr_id);
        ptr->internal_detouch_from_store();
        return ptr;
    }

protected:
    uint64_t sequence_id() const {
        return mdb_txn_id(transaction_);
    }

    virtual SnpSharedPtr<StoreT> self_ptr() {
        return this->shared_from_this();
    }

    virtual void update_block_legacy(Shared* block) {
        MEMORIA_MAKE_GENERIC_ERROR("update_block_legacy() is not implemented for ReadOnly snapshots").do_throw();
    }

    virtual void resize_block_legacy(Shared* block, int32_t new_size) {
        MEMORIA_MAKE_GENERIC_ERROR("resize_block_legacy() is not implemented for ReadOnly snapshots").do_throw();
    }

    virtual void releaseBlock(Shared* block) noexcept
    {
        block_shared_cache_.attach(static_cast<BlockCacheEntry*>(block), [&](BlockCacheEntry* entry){
            block_shared_cache_pool_.destroy(entry);
        });
    }

    // An inspection's blocks that failed their load validation (few).
    std::vector<std::pair<BlockID, std::string>> inspected_corrupt_;

    void check_inspected_block(const BlockID& id)
    {
        if (MMA_UNLIKELY(!inspected_corrupt_.empty()) && !inspect_raw_reads_active) {
            for (auto& [bad, msg]: inspected_corrupt_) {
                if (bad == id) {
                    throw_error(make_error(ErrorCode::CORRUPT_DATA, "{}", msg));
                }
            }
        }
    }

    virtual SharedBlockConstPtr get_block_legacy(const BlockID& id)
    {
        if (MMA_UNLIKELY(id.is_null())) {
            return SharedBlockConstPtr{};
        }

        auto block = block_shared_cache_.get(id);
        if (block) {
            check_inspected_block(id);
            return block.value();
        }
        else {
            auto block_ptr = get_data_addr(id, data_db_);
            if (block_ptr.mv_data) {
                BlockType* block = ptr_cast<BlockType>(block_ptr.mv_data);

                // Load-time validation, once per block entering the cache.
                // An inspection (docs/store-spec.md ST5) loads a block that
                // fails too, to show it, and gives it only to InspectRawReads:
                // the containers' code that lists, sizes and reads the blocks
                // trusts what it loads (Q-R20: a damaged block crashed
                // datascope).
                {
                    auto valid = validate_loaded_block<Profile>(block, block_ptr.mv_size, id);
                    if (MMA_UNLIKELY(!valid)) {
                        if (!this->store_->is_inspection()) {
                            throw_error(std::move(valid.error()));
                        }
                        inspected_corrupt_.emplace_back(id, memoria::to_string(valid.error()));
                        check_inspected_block(id);
                    }
                }

                BlockCacheEntry* entry = block_shared_cache_pool_.construct(id, block);
                entry->set_store(this);

                block_shared_cache_.insert(entry);

                return entry;
            }
            else {
                make_generic_error("Block {} is not found in the data_db", id).do_throw();
            }
        }
    }

    virtual void remove_block_legacy(const BlockID& id) {
        MEMORIA_MAKE_GENERIC_ERROR("remove_block_legacy() is not implemented for ReadOnly snapshots").do_throw();
    }

    virtual SharedBlockPtr create_block_legacy(int32_t initial_size, const CtrID&) {
        MEMORIA_MAKE_GENERIC_ERROR("create_block_legacy() is not implemented for ReadOnly snapshots").do_throw();
    }

    virtual SharedBlockPtr clone_block_legacy(const SharedBlockConstPtr& block, const CtrID&) {
        MEMORIA_MAKE_GENERIC_ERROR("clone_block_legacy() is not implemented for ReadOnly snapshots").do_throw();
    }

    virtual void set_root_legacy(const CtrID& ctr_id, const BlockID& root)
    {
        MEMORIA_MAKE_GENERIC_ERROR("set_root_legacy() is not implemented for ReadOnly snapshots").do_throw();
    }


    virtual BlockID newId() {
        MEMORIA_MAKE_GENERIC_ERROR("newId() is not implemented for ReadOnly snapshots").do_throw();
    }

    virtual bool isActive() const {
        return false;
    }

    virtual void flush_open_containers() {
        MEMORIA_MAKE_GENERIC_ERROR("flush_open_containers() is not implemented for ReadOnly commits").do_throw();
    }

    virtual bool is_committed() const {
        return true;
    }

    virtual bool is_active() const {
        return false;
    }

    virtual bool is_marked_to_clear() const  {
        return false;
    }

    virtual void drop() {
        MEMORIA_MAKE_GENERIC_ERROR("drop() is not implemented for LMDB store").do_throw();
    }


    bool is_transient()  {
        return true;
    }

    bool is_system_snapshot()  {
        return false;
    }
};

}
