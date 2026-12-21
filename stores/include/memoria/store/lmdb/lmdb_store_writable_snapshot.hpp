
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

#include <vector>
#include <memoria/store/lmdb/lmdb_store_common.hpp>
#include <memoria/store/device/execution_id.hpp>
#include <memoria/store/lmdb/lmdb_store_readonly_snapshot.hpp>

#include <memoria/core/tools/2q_cache.hpp>

#include <type_traits>

template <typename Profile>
class LMDBStoreReadOnlySnapshot;

namespace memoria {

struct InitLMDBStoreTag{};

template <typename Profile>
class LMDBStoreWritableSnapshot:
        public LMDBStoreSnapshotBase<Profile>,
        public ISWMRStoreWritableSnapshot<ApiProfile<Profile>>,
        public EnableSharedFromThis<LMDBStoreWritableSnapshot<Profile>>
{
    using Base = LMDBStoreSnapshotBase<Profile>;
    using typename ISWMRStoreWritableSnapshot<ApiProfile<Profile>>::ROStoreSnapshotPtr;

    using typename Base::Store;
    using typename Base::CtrID;
    using typename Base::StoreT;
    using typename Base::SnapshotID;
    using typename Base::BlockID;
    using typename Base::SharedBlockPtr;
    using typename Base::SharedBlockConstPtr;
    using typename Base::BlockType;
    using typename Base::ApiProfileT;
    using typename Base::Shared;
    using typename Base::Superblock;

    using typename Base::DirectoryCtrType;

    static constexpr size_t LMDB_HEADER_SIZE = 64;

    using UpdatedEntriesMemberHook = boost::intrusive::list_member_hook<
        boost::intrusive::link_mode<
            boost::intrusive::safe_link
        >
    >;

    struct CacheEntryBase: Shared {
        UpdatedEntriesMemberHook upd_hook_;
        bool deleted_{false};

        CacheEntryBase(const BlockID& id, BlockType* block)  :
            Shared(id, block),
            upd_hook_()
        {}

        bool is_updated() const  {
            return upd_hook_.is_linked();
        }

        void set_deleted() {
          deleted_ = true;
        }

        bool is_deleted() const {
          return deleted_;
        }
    };

    using BlockCache = TwoQueueCache<BlockID, CacheEntryBase>;
    using BlockCacheEntry = typename BlockCache::EntryT;

    using UpdatedEntriesList = boost::intrusive::list<
        CacheEntryBase,
        boost::intrusive::member_hook<
            CacheEntryBase,
            UpdatedEntriesMemberHook,
            &CacheEntryBase::upd_hook_
        >
    >;


    static constexpr size_t BASIC_BLOCK_SIZE            = Store::BASIC_BLOCK_SIZE;
    static constexpr size_t SUPERBLOCK_SIZE             = BASIC_BLOCK_SIZE;

    using Base::directory_ctr_;

    using Base::createCtrName;
    using Base::superblock_;
    using Base::getRootID;
    using Base::getBlock;
    using Base::mdb_env_;
    using Base::transaction_;
    using Base::system_db_;
    using Base::data_db_;
    using Base::store_;
    using Base::get_data_addr;
    using Base::mutable_;

    boost::object_pool<BlockCacheEntry> block_cache_entry_pool_;
    BlockCache block_cache_;
    UpdatedEntriesList updated_entries_;

    bool committed_{false};

    // The store's superblock, and the transaction's copy superblock_ points
    // to: the writer changes the copy (the directory's root, the block id
    // counter), and the store's gets it only when the transaction commits.
    // A rollback, or a snapshot dropped without a commit, leaves the store's
    // as it was.
    Superblock* store_superblock_{};
    std::vector<uint8_t> superblock_copy_;
    bool failed_{false};
    bool allocator_initialization_mode_{false};
    // The thread/fiber the writer's mutations are allowed from
    // (docs/write-transactions.md, W3).
    store::ExecutionId owner_{store::ExecutionId::current()};

    template <typename>
    friend class LMDBStore;

public:
    using Base::check;

    LMDBStoreWritableSnapshot(
            SharedPtr<Store> store,
            MDB_env* mdb_env,
            Superblock* superblock,
            MDB_dbi system_db,
            MDB_dbi data_db
    )  :
        Base(store, mdb_env),
        block_cache_(1024*1024, [this](bool keep_entry, BlockCacheEntry* entry){
            return this->evictionFn(keep_entry, entry);
        })
    {
        mutable_ = true;

        store_superblock_ = superblock;
        superblock_copy_.assign(ptr_cast<uint8_t>(superblock), ptr_cast<uint8_t>(superblock) + superblock->superblock_size());
        superblock_ = ptr_cast<Superblock>(superblock_copy_.data());
        system_db_ = system_db;
        data_db_ = data_db;

        if (const int rc = mdb_txn_begin(mdb_env_, nullptr, 0, &transaction_)) {
            make_generic_error("Can't start read-write transaction, error = {}", mdb_strerror(rc)).do_throw();
        }

    }

    void post_init()
    {
        try {
            internal_init_system_ctr<DirectoryCtrType>(
                directory_ctr_,
                superblock_->directory_root_id(),
                DirectoryCtrID
            );
        }
        catch (...) {
            // Aborted once: the destructor aborts a transaction it still has
            // (M-R9: aborted here and there, LMDB freed the environment's
            // write transaction, which mdb_env_close() then used and freed).
            mdb_txn_abort(std::exchange(transaction_, nullptr));
            throw;
        }
    }

    LMDBStoreWritableSnapshot(
            SharedPtr<Store> store,
            MDB_env* mdb_env,
            Superblock* superblock,
            MDB_dbi system_db,
            MDB_dbi data_db,
            InitLMDBStoreTag
    ) :
        Base(store, mdb_env),
        block_cache_(1024*1024, [this](bool keep_entry, BlockCacheEntry* entry){
            return this->evictionFn(keep_entry, entry);
        })
    {
        store_superblock_ = superblock;
        superblock_copy_.assign(ptr_cast<uint8_t>(superblock), ptr_cast<uint8_t>(superblock) + superblock->superblock_size());
        superblock_ = ptr_cast<Superblock>(superblock_copy_.data());
        system_db_ = system_db;
        data_db_ = data_db;

        if (const int rc = mdb_txn_begin(mdb_env_, nullptr, 0, &transaction_)) {
            make_generic_error("Can't start read-write transaction, error = {}", mdb_strerror(rc)).do_throw();
        }

    }

    virtual ~LMDBStoreWritableSnapshot() noexcept {
        if (transaction_ && !committed_) {
            mdb_txn_abort(transaction_);
        }

        block_cache_.for_each_entry([&](BlockCacheEntry* entry){
           ::free(entry->get());
        });
    }

    // A new store gets its containers' directory in its first commit: a
    // snapshot opened before any write must find it.
    void finish_store_initialization() {
        mutable_ = true;
        post_init();
        return commit(ConsistencyPoint::YES);
    }

    void finish_snapshot_opening() {
    }

    virtual SnapshotID snapshot_id() {
        return Base::snapshot_id();
    }

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> create(
            const TypeSignature& decl, const CtrID& ctr_id)
    {
        checkIfConainersCreationAllowed();
        return this->create_ctr_instance(decl, ctr_id);
    }

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> create(const TypeSignature& decl)
    {
        checkIfConainersCreationAllowed();
        auto ctr_id = createCtrName();
        return this->create_ctr_instance(decl, ctr_id);
    }

    bool is_open_writer() const noexcept { return !committed_; }
    const store::ExecutionId& owner() const noexcept { return owner_; }

    // The writer's end, write()'s (docs/write-transactions.md).
    void commit_writer(ConsistencyPoint cp) override { commit(cp); }
    void prepare_writer(ConsistencyPoint cp) override { prepare(cp); }
    void rollback_writer() override { rollback(); }

    void commit(ConsistencyPoint) {
        owner_ = store::ExecutionId::current();
        if (MMA_UNLIKELY(failed_)) {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} has failed and can't be committed, only rolled back", snapshot_id()).do_throw();
        }

        if (!committed_)
        {
            flush_open_containers();
            flush_updated_entries();

            if (superblock_->is_updated()) {
                superblock_->clear_updates();
                write_data(DirectoryCtrID, superblock_, superblock_->superblock_size(), system_db_);
            }

            if (const int rc = mdb_txn_commit(transaction_)) {
                // A failed commit has aborted the transaction (M-R9: the
                // destructor or rollback() aborted it again).
                transaction_ = nullptr;
                make_generic_error("Can't commit read-write transaction, error = {}", mdb_strerror(rc)).do_throw();
            }

            std::memcpy(store_superblock_, superblock_, superblock_->superblock_size());
            committed_ = true;
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Transaction {} has been already committed", snapshot_id()).do_throw();
        }
    }

    virtual void flush_open_containers() {
        this->instance_pool().for_each_open_ctr(this->self_ptr(), [](auto ctr_id, auto ctr){
            ctr->flush();
        });
    }

    virtual bool drop_ctr(const CtrID& ctr_id)
    {
        check_updates_allowed_legacy();
        auto ctr = this->find(ctr_id);
        if (ctr) {
            ctr->drop();
            return true;
        }
        else {
            return false;
        }
    }

    CtrID clone_ctr(const CtrID& ctr_name) {
        return clone_ctr(ctr_name, CtrID{});
    }

    CtrID clone_ctr(const CtrID& ctr_name, const CtrID& new_ctr_name)
    {
        auto root_id = this->get_root_id_legacy(ctr_name);
        auto block   = get_block_legacy(root_id);

        if (block)
        {
            auto ctr_hash = block->ctr_type_hash();
            auto ctr_intf = ProfileMetadata<Profile>::local()->get_container_operations(ctr_hash);

            return ctr_intf->clone_ctr(ctr_name, new_ctr_name, self_ptr());
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Container with name {} does not exist in snapshot", ctr_name).do_throw();
        }
    }


    virtual void set_transient(bool transient)
    {
        if (!transient) {
            make_generic_error("Method set_transient(false) is not implemented for LMDBStore commit").do_throw();
        }
    }

    virtual bool is_transient()  {
        return true;
    }

    virtual bool is_system_snapshot()  {
        return false;
    }

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> find(const CtrID& ctr_id) {
        return Base::find(ctr_id);
    }

    virtual bool is_committed() const  {
        return committed_;
    }

    virtual bool is_active() const  {
        return !committed_;
    }

    virtual bool is_marked_to_clear() const  {
        return false;
    }


    virtual void dump_open_containers() {
        return Base::dump_open_containers();
    }

    virtual bool has_open_containers() {
        return Base::has_open_containers();
    }

    virtual std::vector<CtrID> container_names() const {
        return Base::container_names();
    }

    virtual void check(const CheckResultConsumerFn& consumer) {
        return Base::check(consumer);
    }

    virtual Optional<U8String> ctr_type_name_for(const CtrID& name) {
        return Base::ctr_type_name_for(name);
    }

    virtual void walk_containers(ContainerWalker<Profile>* walker, const char* allocator_descr = nullptr) {
        return Base::walk_containers(walker, allocator_descr);
    }

    virtual void set_root_legacy(const CtrID& ctr_id, const BlockID& root)
    {
        if (MMA_UNLIKELY(ctr_id == DirectoryCtrID))
        {
            if (!root.is_null())
            {
                superblock_->directory_root_id() = root;
                superblock_->touch();
            }
            else {
                MEMORIA_MAKE_GENERIC_ERROR("Containers directory removal attempted").do_throw();
            }
        }
        else {
            if (root.is_set())
            {
                directory_ctr_->replace_and_return(ctr_id, root);
            }
            else {
                directory_ctr_->remove_and_return(ctr_id);
            }
        }
    }

    virtual void remove_block_legacy(const BlockID& id)
    {
        auto res = block_cache_.has_entry(id);

        if (!res)
        {
            return remove_data(id, data_db_);
        }
        else {
            BlockCacheEntry* entry = res.value();

            if (entry->is_linked()) {
                // Not in use: it goes now. A block read from the database, or
                // written to it by an eviction, has its record there.
                block_cache_.remove(id);
                remove_data_if_present(id, data_db_);
                forget_entry(entry);
            }
            else {
                entry->set_deleted();
            }
        }
    }

    virtual SharedBlockPtr create_block_legacy(int32_t initial_size, const CtrID&)
    {
        check_updates_allowed_legacy();

        if (initial_size == -1) {
            initial_size = BASIC_BLOCK_SIZE;
        }

        initial_size = nearest_log2(initial_size) - LMDB_HEADER_SIZE;

        auto block_addr = allocate_system<uint8_t>(initial_size);

        std::memset(block_addr.get(), 0, initial_size);

        auto id = newId();
        BlockType* block = new (block_addr.get()) BlockType(id);

        block->set_memory_block_size(initial_size);

        BlockCacheEntry* entry = block_cache_entry_pool_.construct(id, block);
        entry->set_store(this);
        entry->set_mutable(true);

        block_cache_.insert(entry);
        updated_entries_.push_back(*entry);

        block_addr.release();

        return entry;
    }

    virtual SharedBlockPtr clone_block_legacy(const SharedBlockConstPtr& block, const CtrID&)
    {
        check_updates_allowed_legacy();
        size_t block_size = block->memory_block_size();

        auto block_addr = allocate_system<uint8_t>(block_size);

        std::memcpy(block_addr.get(), block.block(), block_size);

        auto id = newId();
        BlockType* new_block = ptr_cast<BlockType>(block_addr.get());
        new_block->id()   = id;
        new_block->uid()  = id;

        new_block->set_references(0);

        BlockCacheEntry* entry = block_cache_entry_pool_.construct(id, new_block);
        entry->set_store(this);
        entry->set_mutable(true);

        block_cache_.insert(entry);
        updated_entries_.push_back(*entry);

        block_addr.release();

        return SharedBlockPtr{entry};
    }

protected:

    virtual SnpSharedPtr<IStoreApiBase<ApiProfileT>> snapshot_ref_creation_allowed() {
        return SnpSharedPtr<IStoreApiBase<ApiProfileT>>{};
    }


    virtual SnpSharedPtr<IStoreApiBase<ApiProfileT>> snapshot_ref_opening_allowed() {
        return Base::snapshot_ref_opening_allowed();
    }

    virtual SnpSharedPtr<StoreT> self_ptr()  {
        return this->shared_from_this();
    }

private:
    template <typename CtrName, typename CtrInstanceVar>
    void internal_init_system_ctr(
            CtrInstanceVar& assign_to,
            const BlockID& root_block_id,
            const CtrID& ctr_id
    )
    {
        if (root_block_id.is_set())
        {
            auto ctr_ref = this->template internal_find_by_root_typed<CtrName>(root_block_id);
            assign_to = ctr_ref;
        }
        else {
            auto ctr_ref = this->template internal_create_by_name_typed<CtrName>(ctr_id);

            assign_to = ctr_ref;
        }

        assign_to->internal_detouch_from_store();

    }

    void checkIfConainersCreationAllowed() {
        if (MMA_UNLIKELY(committed_)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot has been already committed or rolled back (the transaction has ended)"));
        }
    }

    void check_updates_allowed_legacy() {
        if (MMA_UNLIKELY(committed_)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot has been already committed or rolled back (the transaction has ended)"));
        }
        if (MMA_UNLIKELY(!(owner_ == store::ExecutionId::current()))) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "The snapshot can't be updated from this thread or fiber: its writer runs on another one"));
        }

        if (MMA_UNLIKELY(failed_)) {
            throw_error(make_error(ErrorCode::CONFLICT, "Snapshot has failed, only rollback is allowed"));
        }
    }

public:
    // Space for a mutation (IStoreBase::reserve_blocks()).
    //
    // New and changed blocks live in memory until they are evicted from the
    // block cache or the snapshot is committed; then LMDB writes them, and
    // its B-tree takes pages of the map. So createBlock()/cloneBlock() never
    // fail for space; MDB_MAP_FULL comes from those writes. The reservation
    // checks that the map, beyond its last used page, holds the blocks
    // changed so far and the new ones, counted twice for LMDB's own pages.
    // It is an estimate: LMDB also reuses the free pages of old transactions,
    // which this does not count, so it errs toward OUT_OF_SPACE. A write that
    // still fails at commit is an error of commit(); the LMDB transaction is
    // then aborted and nothing of the snapshot is stored.
    Expected<void> reserve_blocks(const CtrID&, uint64_t blocks, int32_t block_size) override
    {
        LOGOS_TRY_VOID(catch_as_error([&]{ return this->check_updates_allowed_legacy(); }));

        MDB_envinfo info;
        if (int rc = mdb_env_info(mdb_env_, &info)) {
            return make_error(ErrorCode::IO, "LMDB: can't read the environment info: {}", mdb_strerror(rc));
        }

        MDB_stat stat;
        if (int rc = mdb_env_stat(mdb_env_, &stat)) {
            return make_error(ErrorCode::IO, "LMDB: can't read the environment stat: {}", mdb_strerror(rc));
        }

        uint64_t used = (static_cast<uint64_t>(info.me_last_pgno) + 1) * stat.ms_psize;
        uint64_t free = info.me_mapsize > used ? info.me_mapsize - used : 0;

        uint64_t size = block_size > 0 ? static_cast<uint64_t>(block_size) : static_cast<uint64_t>(BASIC_BLOCK_SIZE);
        uint64_t pending = 0;
        for (const auto& entry: updated_entries_) {
            pending += ptr_cast<const BlockCacheEntry>(&entry)->get()->memory_block_size();
        }

        uint64_t required = 2 * (pending + blocks * size);
        if (required > free) {
            return make_error(ErrorCode::OUT_OF_SPACE,
                "LMDB map is full: {} bytes of {} blocks to write, {} bytes free",
                required, updated_entries_.size() + blocks, free
            );
        }

        return {};
    }

    void mark_failed(const Error&) noexcept override
    {
        if (!committed_) {
            failed_ = true;
        }
    }

    bool is_failed() const noexcept override {
        return failed_;
    }

private:

private:
    virtual void update_block_legacy(Shared* block) {
        check_updates_allowed_legacy();

        BlockCacheEntry* entry = ptr_cast<BlockCacheEntry>(block);

        if (!entry->is_updated()) {
            updated_entries_.push_back(*entry);
        }
    }

    virtual void resize_block_legacy(Shared* block, int32_t new_size)
    {
        check_updates_allowed_legacy();

        int32_t block_size = block->get()->memory_block_size();

        new_size = nearest_log2(new_size) - LMDB_HEADER_SIZE;

        auto block_ptr = allocate_system<uint8_t>(new_size);

        uint8_t* block_addr = block_ptr.get();

        int32_t transfer_size = std::min(new_size, block_size);

        std::memcpy(block_addr, block->get(), transfer_size);

        BlockType* new_block = ptr_cast<BlockType>(block_addr);

        ProfileMetadata<Profile>::local()
                ->get_block_operations(new_block->ctr_type_hash(), new_block->block_type_hash())
                ->resize(block->get(), new_block, new_size);

        block->set_block(new_block);

        BlockCacheEntry* entry = ptr_cast<BlockCacheEntry>(block);

        if (!entry->is_updated()) {
            updated_entries_.push_back(*entry);
        }

        block_ptr.release();
    }

    virtual void releaseBlock(Shared* block) noexcept
    {
        BlockCacheEntry* entry = ptr_cast<BlockCacheEntry>(block);

        if (!entry->is_deleted()) {
            return block_cache_.attach(entry);
        }
        else {
            // Removed while in use (remove_block_legacy()): it goes now, from
            // the cache's map and from the database too.
            block_cache_.remove_from_map(entry->id());
            remove_data_if_present(entry->id(), data_db_);
            forget_entry(entry);
        }
    }

    virtual SharedBlockConstPtr get_block_legacy(const BlockID& id)
    {
        if (MMA_UNLIKELY(committed_)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot has been already committed or rolled back (the transaction has ended)"));
        }

        if (MMA_UNLIKELY(id.is_null())) {
            return SharedBlockConstPtr{};
        }

        auto block = block_cache_.get(id);
        if (block) {
            BlockCacheEntry* entry = block.value();
            if (entry->get()) {
                return block.value();
            }
            else {
                auto block_ptr = get_data_addr(id, data_db_);
                if (block_ptr.mv_data)
                {
                    validate_lmdb_block(block_ptr, id);
                    BlockType* block_data = ptr_cast<BlockType>(::malloc(block_ptr.mv_size));
                    std::memcpy(block_data, block_ptr.mv_data, block_ptr.mv_size);
                    entry->set_block(block_data);
                    entry->set_mutable(true);
                    return SharedBlockConstPtr(entry);
                }
                else {
                    make_generic_error("Block {} is not found in the data_db", id).do_throw();
                }
            }
        }
        else {
            auto block_ptr = get_data_addr(id, data_db_);
            if (block_ptr.mv_data) {
                validate_lmdb_block(block_ptr, id);
                BlockType* block = ptr_cast<BlockType>(::malloc(block_ptr.mv_size));
                std::memcpy(block, block_ptr.mv_data, block_ptr.mv_size);

                BlockCacheEntry* entry = block_cache_entry_pool_.construct(id, block);
                entry->set_store(this);
                entry->set_mutable(true);

                block_cache_.insert(entry);

                return SharedBlockConstPtr(entry);
            }
            else {
                make_generic_error("Block {} is not found in the data_db", id).do_throw();
            }
        }
    }


    virtual bool isActive() const  {
        return is_active();
    }

    // Load-time validation of a block read from the database, before it is
    // copied into the cache. Throws the CORRUPT_DATA error (TEMPORARY: getBlock()
    // catches it at the store boundary).
    void validate_lmdb_block(const MDB_val& data, const BlockID& id)
    {
        auto valid = validate_loaded_block<Profile>(ptr_cast<const BlockType>(data.mv_data), data.mv_size, id);
        if (MMA_UNLIKELY(!valid)) {
            throw_error(std::move(valid.error()));
        }
    }

    virtual BlockID newId()  {
        BlockID uuid = BlockID::make_type2(BlockID{}, 9, superblock_->new_block_id());
        return uuid;
    }

    virtual void drop()  {
        MEMORIA_MAKE_GENERIC_ERROR("drop() is not supported for LMDBStore").do_throw();
    }

    void evictionFn(bool keep_entry, BlockCacheEntry* entry)
    {
        if (entry->is_updated()) {
            write_data(entry->id(), entry->get(), entry->get()->memory_block_size(), data_db_);
        }

        if (keep_entry) {
            ::free(entry->get());
            entry->set_block(static_cast<BlockType*>(nullptr));

            if (entry->is_updated()) {
                updated_entries_.erase(updated_entries_.iterator_to(*entry));
            }
        }
        else {
            forget_entry(entry);
        }
    }

    void forget_entry(BlockCacheEntry* entry)
    {
        ::free(entry->get());

        if (entry->is_updated()) {
            updated_entries_.erase(updated_entries_.iterator_to(*entry));
        }

        block_cache_entry_pool_.destroy(entry);
    }

    void flush_updated_entries()
    {
        while (updated_entries_.size())
        {
            auto ii = updated_entries_.begin();
            BlockCacheEntry* entry = ptr_cast<BlockCacheEntry>(&*ii);
            write_data(entry->id(), entry->get(), entry->get()->memory_block_size(), data_db_);

            updated_entries_.erase(ii);
        }
    }

    void write_data(const BlockID& block_id, void* bytes, size_t size, MDB_dbi dbi)
    {
        MDB_val key = {sizeof(block_id), ptr_cast<void>(&block_id)};
        MDB_val data = {size, bytes};

        if (int rc = mdb_put(transaction_, dbi, &key, &data, 0)) {
            make_generic_error("Can't write block {} of {} bytes to the database, error = {}", block_id, size, mdb_strerror(rc)).do_throw();
        }
    }

    /*void write_data(const CtrID& ctr_id, void* bytes, size_t size, MDB_dbi dbi)
    {
        MDB_val key = {sizeof(ctr_id), ptr_cast<void>(&ctr_id)};
        MDB_val data = {size, bytes};

        if (int rc = mdb_put(transaction_, dbi, &key, &data, 0)) {
            make_generic_error("Can't write block {} of {} bytes to the database, error = {}", ctr_id, size, mdb_strerror(rc)).do_throw();
        }
    }*/

    void remove_data(const BlockID& block_id, MDB_dbi dbi)
    {
        MDB_val key = {sizeof(block_id), ptr_cast<void>(&block_id)};
        MDB_val data{};

        if (int rc = mdb_del(transaction_, dbi, &key, &data)) {
            make_generic_error("Can't delete block {} from the database, error = {}", block_id, mdb_strerror(rc)).do_throw();
        }
    }

    void remove_data_if_present(const BlockID& block_id, MDB_dbi dbi)
    {
        MDB_val key = {sizeof(block_id), ptr_cast<void>(const_cast<BlockID*>(&block_id))};
        MDB_val data{};

        int rc = mdb_del(transaction_, dbi, &key, &data);
        if (rc && rc != MDB_NOTFOUND) {
            make_generic_error("Can't delete block {} from the database, error = {}", block_id, mdb_strerror(rc)).do_throw();
        }
    }

    static constexpr size_t nearest_log2(size_t value)  {
        size_t vv = (1 << (Log2(value)));
        return (vv / 2 == value) ? value : vv;
    }

    virtual CtrSharedPtr<CtrReferenceable<ApiProfileT>> internal_create_by_name(
            const TypeSignature& decl, const CtrID& ctr_id
    )
    {
      auto ptr = this->create_ctr_instance(decl, ctr_id);
      ptr->internal_detouch_from_store();
      return ptr;
    }

    virtual void import_new_ctr_from(ROStoreSnapshotPtr txn, const CtrID& name) {}
    virtual void import_ctr_from(ROStoreSnapshotPtr txn, const CtrID& name) {}

    void prepare(ConsistencyPoint cp) {
        MEMORIA_MAKE_GENERIC_ERROR("Method prepare() is not yet implemented").do_throw();
    }

    // Aborts the transaction; the store's superblock stays as it was.
    void rollback() {
        if (committed_) {
            MEMORIA_MAKE_GENERIC_ERROR("The snapshot has been already committed or rolled back").do_throw();
        }

        if (transaction_) {
            mdb_txn_abort(transaction_);
            transaction_ = nullptr;
        }

        committed_ = true;
    }

    bool remove_snapshot(const SnapshotID&) {
        MEMORIA_MAKE_GENERIC_ERROR("Method remove_snapshot() is not supported").do_throw();
    }
    bool remove_branch(U8StringView branch_name) {
        MEMORIA_MAKE_GENERIC_ERROR("Method remove_branch() is not summported").do_throw();
    }
};

}
