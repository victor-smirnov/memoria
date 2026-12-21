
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

#include <memoria/core/error_adapters.hpp>
#include <memoria/store/lmdb/lmdb_store_readonly_snapshot.hpp>
#include <memoria/store/lmdb/lmdb_store_writable_snapshot.hpp>

#include <memoria/core/tools/span.hpp>
#include <memoria/core/memory/ptr_cast.hpp>
#include <memoria/core/strings/string_buffer.hpp>

#include <filesystem>
#include <mutex>
#include <unordered_set>
#include <functional>

#include <fcntl.h>
#include <unistd.h>

#include <lmdb.h>

namespace memoria {

template <typename Profile>
class LMDBStore:
    public ILMDBStore<ApiProfile<Profile>>,
    public EnableSharedFromThis<LMDBStore<Profile>>
{
    using Base = ILMDBStore<ApiProfile<Profile>>;
    using typename Base::ReadOnlySnapshotPtr;
    using typename Base::WritableSnapshotPtr;
    using typename Base::SnapshotID;
    using typename Base::SequenceID;

    using ApiProfileT = ApiProfile<Profile>;

    using LMDBStoreReadOnlySnapshotPtr = SharedPtr<LMDBStoreReadOnlySnapshot<Profile>>;
    using LMDBStoreWritableSnapshotPtr = SharedPtr<LMDBStoreWritableSnapshot<Profile>>;
    using LMDBStoreWritableSnapshotWeakPtr = WeakPtr<LMDBStoreWritableSnapshot<Profile>>;

    using BlockID = ProfileBlockID<Profile>;

    struct CounterStorageT {
        BlockID block_id;
        uint64_t counter;
    };

    static constexpr size_t  BASIC_BLOCK_SIZE = 4096 - 64;
    static constexpr size_t  MB = 1024*1024;

    using LockGuard     = std::lock_guard<std::recursive_mutex>;
    using Superblock    = LMDBSuperblock<Profile>;

    template <typename> friend class LMDBStoreReadonlySnapshot;
    template <typename> friend class LMDBStoreWritableSnapshot;
    template <typename> friend class LMDBStoreSnapshotBase;

    friend SharedPtr<ILMDBStore<ApiProfileT>> open_lmdb_store(U8StringView);
    friend SharedPtr<ILMDBStore<ApiProfileT>> open_lmdb_store_readonly(U8StringView);
    friend SharedPtr<ILMDBStore<ApiProfileT>> inspect_lmdb_store(U8StringView);
    friend SharedPtr<ILMDBStore<ApiProfileT>> create_lmdb_store(U8StringView, uint64_t);

    Superblock* superblock_{};

    U8String file_name_;
    bool inspection_{false};
    MDB_env* mdb_env_{};
    MDB_dbi system_db_{};
    MDB_dbi data_db_{};

    mutable std::recursive_mutex store_mutex_;
    WeakPtr<LMDBStoreWritableSnapshot<Profile>> active_writer_;
public:
    // create store
    LMDBStore(U8String file_name, uint64_t file_size_mb):
        file_name_(file_name)
    {
        if (int rc = mdb_env_create(&mdb_env_)) {
            make_generic_error("Can't create LMDB environment, error = {}", mdb_strerror(rc)).do_throw();
        }

        if (int rc = mdb_env_set_maxdbs(mdb_env_, 50)) {
            mdb_env_close(mdb_env_);
            make_generic_error("Can't set LMDB number of databases in the environment, error = {}", mdb_strerror(rc)).do_throw();
        }

        if (int rc = mdb_env_set_maxreaders(mdb_env_, 1024)) {
            mdb_env_close(mdb_env_);
            make_generic_error("Can't set LMDB maximum number of readers in the environment to 1024, error = {}", mdb_strerror(rc)).do_throw();
        }

        if (int rc = mdb_env_set_mapsize(mdb_env_, MB * file_size_mb)) { // 1MB * 100000
            mdb_env_close(mdb_env_);
            make_generic_error("Can't set LMDB's maximal file size in the environment, error = {}", mdb_strerror(rc)).do_throw();
        }

        // mdb_env_open() creates the file itself. MDB_CREATE is a flag of
        // mdb_dbi_open(): here its value, 0x40000, is MDB_NOMETASYNC, and a
        // commit's meta page would wait for the next commit's sync (a crash
        // could lose the last commit).
        if (int rc = mdb_env_open(mdb_env_, file_name_.data(), MDB_NOSUBDIR | MDB_NOTLS, 0664)) {
            mdb_env_close(mdb_env_);
            make_generic_error("Can't create LMDB database {}, error = {}", file_name_, mdb_strerror(rc)).do_throw();
        }

        MDB_txn* transaction{};

        if (const int rc = mdb_txn_begin(mdb_env_, nullptr, 0, &transaction)) {
            mdb_env_close(mdb_env_);
            make_generic_error("Can't start read-write transaction, error = {}", mdb_strerror(rc)).do_throw();
        }

        if (const int rc = mdb_dbi_open(transaction, "memoria_system", MDB_CREATE, &system_db_)) {
            mdb_txn_abort(transaction);
            mdb_env_close(mdb_env_);
            make_generic_error("Can't create memoria_system database, error = {}", mdb_strerror(rc)).do_throw();
        }

        if (const int rc = mdb_dbi_open(transaction, "memoria_data", MDB_CREATE, &data_db_)) {
            mdb_dbi_close(mdb_env_, system_db_);
            mdb_txn_abort(transaction);
            mdb_env_close(mdb_env_);
            make_generic_error("Can't create memoria_data database, error = {}", mdb_strerror(rc)).do_throw();
        }

        superblock_ = ptr_cast<Superblock>(::malloc(BASIC_BLOCK_SIZE));
        superblock_->init(BASIC_BLOCK_SIZE);

        if (const int rc = mdb_txn_commit(transaction)) {
            // A failed commit has aborted the transaction (M-R9: aborted
            // again, LMDB freed the environment's write transaction twice).
            mdb_dbi_close(mdb_env_, system_db_);
            mdb_dbi_close(mdb_env_, data_db_);
            mdb_env_close(mdb_env_);
            make_generic_error("Can't commit transaction, error = {}", mdb_strerror(rc)).do_throw();
        }

    }

    // An inspection open: read-only; a block that fails its load validation is
    // given only to reads in an InspectRawReads scope (docs/store-spec.md ST5).
    bool is_inspection() const noexcept {
        return inspection_;
    }

    enum class OpenMode {
        READ_WRITE,
        // MDB_RDONLY: readers still register in the lock file.
        READ_ONLY,
        // MDB_RDONLY | MDB_NOLOCK: the lock file is not opened at all.
        INSPECT
    };

    // open store
    LMDBStore(U8String file_name, OpenMode mode):
        file_name_(file_name)
    {
        if (int rc = mdb_env_create(&mdb_env_)) {
            make_generic_error("Can't create LMDB environment").do_throw();
        }

        if (int rc = mdb_env_set_maxdbs(mdb_env_, 50)) {
            mdb_env_close(mdb_env_);
            make_generic_error("Can't set LMDB number of databases in the environment, error = {}", mdb_strerror(rc)).do_throw();
        }

        if (int rc = mdb_env_set_maxreaders(mdb_env_, 1024)) {
            mdb_env_close(mdb_env_);
            make_generic_error("Can't set LMDB maximum number of readers in the environment to 1024, error = {}", mdb_strerror(rc)).do_throw();
        }

        inspection_ = mode == OpenMode::INSPECT;

        unsigned int mode_flags = 0;
        switch (mode) {
            case OpenMode::READ_WRITE: break;
            case OpenMode::READ_ONLY:  mode_flags = MDB_RDONLY; break;
            case OpenMode::INSPECT:    mode_flags = MDB_RDONLY | MDB_NOLOCK; break;
        }

        if (int rc = mdb_env_open(mdb_env_, file_name_.data(), MDB_NOSUBDIR | MDB_NOTLS | mode_flags, 0664)) {
            mdb_env_close(mdb_env_);
            make_generic_error("Can't open LMDB database {}, error = {}", file_name_, mdb_strerror(rc)).do_throw();
        }

        MDB_txn* transaction{};

        if (const int rc = mdb_txn_begin(mdb_env_, nullptr, MDB_RDONLY, &transaction)) {
            mdb_env_close(mdb_env_);
            make_generic_error("Can't start read-only transaction, error = {}", mdb_strerror(rc)).do_throw();
        }

        if (const int rc = mdb_dbi_open(transaction, "memoria_system", 0, &system_db_)) {
            mdb_txn_abort(transaction);
            mdb_env_close(mdb_env_);
            make_generic_error("Can't open memoria_system database, error = {}", mdb_strerror(rc)).do_throw();
        }

        if (const int rc = mdb_dbi_open(transaction, "memoria_data", 0, &data_db_)) {
            mdb_dbi_close(mdb_env_, system_db_);
            mdb_txn_abort(transaction);
            mdb_env_close(mdb_env_);
            make_generic_error("Can't open memoria_data database, error = {}", mdb_strerror(rc)).do_throw();
        }

        MDB_val key = {sizeof(DirectoryCtrID), (void*)&DirectoryCtrID};
        MDB_val val{};

        if (const int rc = mdb_get(transaction, system_db_, &key, &val)) {
            mdb_dbi_close(mdb_env_, system_db_);
            mdb_dbi_close(mdb_env_, data_db_);
            mdb_txn_abort(transaction);
            mdb_env_close(mdb_env_);
            make_generic_error("Can't read superblock from the memoria_system database, error = {}", mdb_strerror(rc)).do_throw();
        }

        if (val.mv_size != BASIC_BLOCK_SIZE) {
            mdb_dbi_close(mdb_env_, system_db_);
            mdb_dbi_close(mdb_env_, data_db_);
            mdb_txn_abort(transaction);
            mdb_env_close(mdb_env_);
            make_generic_error("Superblock size doesn't match, expected = {}, actual = {}", BASIC_BLOCK_SIZE, val.mv_size).do_throw();
        }

        superblock_ = ptr_cast<Superblock>(::malloc(BASIC_BLOCK_SIZE));
        std::memcpy(superblock_, val.mv_data, BASIC_BLOCK_SIZE);

        // The superblock's own size field is trusted by every snapshot
        // (copies of that many bytes; M-R9: a damaged one overflowed the
        // record's buffer at the first commit).
        if (superblock_->superblock_size() != BASIC_BLOCK_SIZE) {
            const auto damaged = superblock_->superblock_size();
            ::free(superblock_);
            superblock_ = nullptr;
            mdb_dbi_close(mdb_env_, system_db_);
            mdb_dbi_close(mdb_env_, data_db_);
            mdb_txn_abort(transaction);
            mdb_env_close(mdb_env_);
            throw_error(make_error(ErrorCode::CORRUPT_DATA, "the superblock says it is {} bytes, not {}", damaged, BASIC_BLOCK_SIZE).error());
        }

        if (const int rc = mdb_txn_commit(transaction)) {
            // A failed commit has aborted the transaction (M-R9: aborted
            // again, LMDB freed the environment's write transaction twice).
            mdb_dbi_close(mdb_env_, system_db_);
            mdb_dbi_close(mdb_env_, data_db_);
            mdb_env_close(mdb_env_);
            make_generic_error("Can't commit reead-only transaction, error = {}", mdb_strerror(rc)).do_throw();
        }

    }

    virtual ~LMDBStore() noexcept {
        mdb_env_close(mdb_env_);
        ::free(superblock_);
    }

    virtual void set_async(bool async)
    {
        std::lock_guard<std::recursive_mutex> lock(store_mutex_);
        if (const int rc = mdb_env_set_flags(mdb_env_, MDB_NOSYNC, async ? 1 : 0)) {
            make_generic_error("Can't set asynchronous mode ({}), error = {}", async, mdb_strerror(rc)).do_throw();
        }        
    }

    virtual void copy_to(U8String path, bool with_compaction)
    {
        if (const int rc = mdb_env_copy2(mdb_env_, path.data(), with_compaction ? MDB_CP_COMPACT : 0)) {
            return make_generic_error("Can't copy database to '{}', error = {}", path, mdb_strerror(rc)).do_throw();
        }
    }

    virtual void flush(bool force) {
        if (const int rc = mdb_env_sync(mdb_env_, force)) {
            return make_generic_error("Can't sync the environment error = {}", mdb_strerror(rc)).do_throw();
        }
    }

    virtual ReadOnlySnapshotPtr open()
    {
        auto ptr = snp_make_shared<LMDBStoreReadOnlySnapshot<Profile>>(
                this->shared_from_this(), mdb_env_, system_db_, data_db_
        );

        ptr->post_init();
        return std::move(ptr);
    }

    virtual ReadOnlySnapshotPtr flush() {
        return ReadOnlySnapshotPtr{};
    }

    WritableSnapshotPtr begin_writer() override { return begin(); }

    WritableSnapshotPtr begin()
    {
        // W4 (docs/write-transactions.md): LMDB's writer lock is the
        // thread's, and a second begin() on it hung.
        if (auto active = active_writer_.lock()) {
            if (active->is_open_writer() && active->owner().thread == std::this_thread::get_id()) {
                throw_error(make_error(ErrorCode::CONFLICT,
                    "A write transaction of this store is already running on this thread"));
            }
        }

        auto ptr = snp_make_shared<LMDBStoreWritableSnapshot<Profile>>(
            this->shared_from_this(), mdb_env_, superblock_, system_db_, data_db_
        );

        ptr->post_init();
        ptr->finish_snapshot_opening();
        active_writer_ = ptr;
        return std::move(ptr);
    }

    virtual void close() {
        make_generic_error("Explicitly closing LMDB store is not supported").do_throw();
    }

    static void init_profile_metadata() noexcept {
        LMDBStoreWritableSnapshot<Profile>::init_profile_metadata();
    }

    static bool is_my_file(U8String file_name)
    {
        auto name = file_name.to_std_string();

        if (std::filesystem::exists(name)){
            uint64_t mdb_block_size = 4096;

            if (std::filesystem::file_size(name) >= mdb_block_size * 2)
            {
                auto memblock = allocate_system<uint8_t>(mdb_block_size);

                int fd = ::open(name.c_str(), O_RDONLY);
                if (fd < 0) {
                    return false;   // M-R9: -1 was read, closed and compared unsigned
                }
                ssize_t rr = ::read(fd, memblock.get(), mdb_block_size);
                ::close(fd);

                if (rr < 0 || static_cast<size_t>(rr) < mdb_block_size) {
                    return false;
                }

                return is_my_block(memblock.get());
            }
        }

        return false;
    }

    // The first meta page: its magic follows the page header, which is 16
    // bytes in LMDB 0.9 and 24 in 1.0 (mp_txnid). The library opens only
    // its own format, so the offset is that of the version it is built with.
    static bool is_my_block(const uint8_t* mem_block) {
        uint32_t mdb_magick = 0xBEEFC0DE;
#if MDB_VERSION_MAJOR >= 1
        constexpr size_t page_header_size = 24;
#else
        constexpr size_t page_header_size = 16;
#endif
        const uint32_t* meta = ptr_cast<uint32_t>(mem_block + page_header_size);
        return *meta == mdb_magick;
    }

    virtual U8String describe() const {
        return format_u8("LMDBStore<{}>", TypeNameFactory<Profile>::name());
    }

private:
    void init_store()
    {
        auto ptr = snp_make_shared<LMDBStoreWritableSnapshot<Profile>>(
            this->shared_from_this(), mdb_env_, superblock_, system_db_, data_db_, InitLMDBStoreTag{}
        );

        return ptr->finish_store_initialization();
    }

    virtual Optional<SequenceID> check(const CheckResultConsumerFn& consumer)
    {
        return do_check(consumer);
    }


    Optional<SequenceID> do_check(const CheckResultConsumerFn& consumer)
    {
        // FIXME: Implementation!
        return Optional<SequenceID>{};
    }
};

}
