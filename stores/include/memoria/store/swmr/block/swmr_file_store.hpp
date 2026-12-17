
// Copyright 2019-2025 Victor Smirnov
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

#include <memoria/store/swmr/common/block_swmr_store_base.hpp>
#include <memoria/store/device/block_device.hpp>

#include <memoria/store/swmr/block/swmr_block_store_readonly_snapshot_cow.hpp>
#include <memoria/store/swmr/block/swmr_block_store_readonly_snapshot_cowlite.hpp>
#include <memoria/store/swmr/block/swmr_block_store_writable_snapshot_cow.hpp>
#include <memoria/store/swmr/block/swmr_block_store_writable_snapshot_cowlite.hpp>

#include <memoria/core/tools/span.hpp>
#include <memoria/core/memory/ptr_cast.hpp>

#include <filesystem>

#include <fcntl.h>
#include <unistd.h>


#include <mutex>
#include <unordered_set>
#include <functional>

namespace memoria {

struct CreateFileStore{};

template <typename Profile>
class FileSWMRStore: public BlockSWMRStoreBase<Profile>, public EnableSharedFromThis<FileSWMRStore<Profile>> {
    bool destructing_{false};


    using Base = BlockSWMRStoreBase<Profile>;

    using BlockReadOnlySnapshotPtr = SnpSharedPtr<BlockSWMRStoreReadOnlySnapshot<Profile>>;
    using BlockWritableSnapshotPtr = SnpSharedPtr<BlockSWMRStoreWritableSnapshot<Profile>>;

protected:

    using typename Base::ReadOnlySnapshotPtr;
    using typename Base::WritableSnapshotPtr;

    using typename Base::SWMRReadOnlySnapshotPtr;
    using typename Base::SWMRWritableSnapshotPtr;


    using typename Base::SnapshotID;
    using typename Base::SequenceID;
    using typename Base::CDescrPtr;
    using typename Base::CounterStorageT;
    using typename Base::BlockID;
    using typename Base::RemovingBlockConsumerFn;

    using Base::block_counters_;
    using Base::get_superblock;
    using Base::prepare_to_close;
    using Base::device_;
    using Base::cache_;
    using Base::writer_mutex_;
    using Base::history_tree_;
    using Base::read_only_;

    using Base::HEADER_SIZE;
    using Base::BASIC_BLOCK_SIZE;
    using Base::ALLOCATION_MAP_SIZE_STEP;
    using Base::MB;

    using ApiProfileT = ApiProfile<Profile>;

    using LockGuard     = std::lock_guard<fibers::recursive_mutex>;
    using Superblock    = SWMRSuperblock<Profile>;

    U8String file_name_;
    uint64_t file_size_;
    bool open_{false};

    std::unique_ptr<detail::FileLockHandler> lock_;

public:
    const U8String& file_name() const noexcept { return file_name_; }

    using Base::init_store;
    using Base::reader_hub;

    // A store of branches as an OLTP store (docs/sql-branches-design.md
    // 5.0): IOLTPStore's operations, OLTPStoreImpl's for a QUEUE store.
    std::shared_ptr<OLTPReaderHub> reader_hub() override {
        return Base::reader_hub(file_name_.to_std_string());
    }

    void set_cache_bounds(const OLTPCacheBounds& bounds) override
    {
        if (bounds.writer && this->is_attached()) {
            auto& cache = this->block_cache();
            cache.set_bound(swmr_cache_bound(bounds.writer));
            if (auto r = cache.shrink(); !r) {
                throw_error(std::move(r.error()));
            }
        }
        if (bounds.reader || bounds.domain) {
            reader_hub()->set_cache_bounds(bounds.reader, bounds.domain);
        }
    }

    uint64_t cache_resident_bytes() override
    {
        const uint64_t own = this->is_attached() ? this->block_cache().resident_bytes() : 0;
        return own + (this->reader_hub_ ? this->reader_hub_->resident_bytes() : 0);
    }

    uint64_t device_reads() override
    {
        const uint64_t own = this->is_attached() ? this->block_cache().stats().misses : 0;
        return own + (this->reader_hub_ ? this->reader_hub_->device_reads() : 0);
    }

    FileSWMRStore(U8String file_name, const SWMRParams& params, CreateFileStore):
        file_name_(file_name),
        file_size_(compute_file_size(required_file_size(params)))
    {
        // A partition exists already; the device refuses one with a file
        // system (docs/raw-device-design.md, R1).
        if (std::filesystem::exists(file_name.to_std_string()) &&
            !store::is_block_device_path(file_name.to_std_string())) {
            MEMORIA_MAKE_GENERIC_ERROR("Provided file {} already exists", file_name).do_throw();
        }
        // FG3: a store is created within its bound.
        if (const uint64_t bound = max_file_bytes(params.max_file_size()); bound && file_size_ > bound) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "The store's file size {} is larger than its max_file_size {}", file_size_, bound));
        }
        acquire_lock(file_name.data(), true);

        auto device = store::FileDevice::open(file_name_.to_std_string(), {
            .create = true, .initial_size = file_size_, .no_sync = params.is_no_sync()
        });
        this->attach_device(Base::ok_or_throw(std::move(device)), swmr_cache_bound(params.cache_size()));
        this->set_reclamation(params.reclamation());
        this->set_max_file_size(max_file_bytes(params.max_file_size()));
        this->trim_ = params.trim();
        open_ = true;

    }

    FileSWMRStore(U8String file_name, const SWMRParams& params):
        file_name_(file_name)
    {
        read_only_ = params.is_inspection();
        this->read_context_ = params.is_read_context();
        this->set_open_options(params);   // CL2

        if (!read_only_) {
            acquire_lock(file_name.data(), false);
        }
        else if (params.is_shared_lock()) {
            acquire_shared_lock(file_name.data());
        }

        // An inspection opens the file O_RDONLY: it reads what a live writer
        // has written to the file, never the writer's cache.
        auto device = Base::ok_or_throw(store::FileDevice::open(file_name_.to_std_string(), {.read_only = read_only_}));
        // A file's size, or a partition's.
        file_size_ = device->size();
        check_file_size();

        this->attach_device(std::move(device), swmr_cache_bound(params.cache_size()));
        this->set_max_file_size(max_file_bytes(params.max_file_size()));
        this->trim_ = params.trim();
        open_ = true;

    }

    // close() may commit a system snapshot (prepare_to_close -> flush), and a
    // snapshot holds its store; once destruction has begun shared_from_this()
    // throws bad_weak_ptr, so that snapshot gets a non-owning pointer. It
    // lives only inside close().
    //
    // The final consistency point can fail, for example when the store is
    // out of space. The destructor can't report that, so it then releases
    // the file without it, and the store reopens at its last consistency
    // point, as after a crash.
    ~FileSWMRStore() noexcept
    {
        destructing_ = true;
        try {
            close();
        }
        catch (...) {
            try {
                release_file();
            }
            catch (...) {
                // Nothing can be reported from a destructor.
            }
        }
    }

    SharedPtr<FileSWMRStore> owner_ptr()
    {
        if (MMA_UNLIKELY(destructing_)) {
            return SharedPtr<FileSWMRStore>(SharedPtr<FileSWMRStore>(), this);
        }
        return this->shared_from_this();
    }

    virtual void close() override
    {
        LockGuard lock(writer_mutex_);

        if (open_) {
            prepare_to_close();
            release_file();
        }
    }

    // Without a consistency point the cache's dirty blocks are dropped: the
    // store reopens at its last one, as after a crash.
    void release_file()
    {
        if (open_) {
            open_ = false;
            this->detach_device();

            if (lock_) {
                lock_->unlock();
                lock_.reset();
            }
        }
    }

    static void init_profile_metadata()  {
        BlockSWMRStoreWritableSnapshot<Profile>::init_profile_metadata();
    }

    static bool is_my_file(U8String file_name)
    {
        auto name = file_name.to_std_string();

        // A raw partition is a store's too (docs/raw-device-design.md): a
        // block device has no file size, its first block is read as a file's.
        std::error_code ec;
        const auto st = std::filesystem::status(name, ec);
        const bool device = !ec && std::filesystem::is_block_file(st);
        if (!ec && std::filesystem::exists(st)){
            if (device || std::filesystem::file_size(name) > BASIC_BLOCK_SIZE * 2)
            {
                auto memblock = allocate_system<uint8_t>(BASIC_BLOCK_SIZE);

                int fd = ::open(name.c_str(), O_RDONLY);
                if (fd < 0) return false;
                int rr = ::read(fd, memblock.get(), BASIC_BLOCK_SIZE);
                ::close(fd);

                if (rr < BASIC_BLOCK_SIZE) {
                    return false;
                }

                return Base::is_my_block(memblock.get());
            }
        }

        return false;
    }

    virtual U8String describe() const override {
        return format_u8("FileSWMRStore<{}>", TypeNameFactory<Profile>::name());
    }

private:

    void check_file_size()
    {
        if (file_size_ % BASIC_BLOCK_SIZE) {
            MEMORIA_MAKE_GENERIC_ERROR(
                "SWMR Store's file size is not multiple of {}: {}", BASIC_BLOCK_SIZE, file_size_
            ).do_throw();
        }

        if (file_size_ < BASIC_BLOCK_SIZE * 2) {
            MEMORIA_MAKE_GENERIC_ERROR(
                "SWMR Store's file size is too small {}", file_size_
            ).do_throw();
        }
    }

    void check_if_open() override {
        if (!open_) {
            throw_error(make_error(ErrorCode::CONFLICT, "File {} has been already closed", file_name_));
        }
    }





    // A bound in MB past what bytes can count is no bound (0).
    static uint64_t max_file_bytes(uint64_t mb) noexcept {
        return mb > std::numeric_limits<uint64_t>::max() / MB ? 0 : mb * MB;
    }

    // Whole allocation-map steps, at least one: a size below a step was
    // rounded down to 0 (an empty file the store can't be made in; on a
    // partition, 0 means all of it).
    // B1 Pre: a create states the file's size (it threw std::bad_optional_access).
    static uint64_t required_file_size(const SWMRParams& params)
    {
        if (!params.file_size()) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "A store is created with a file size: SWMRParams(file_size_mb)"));
        }
        return *params.file_size();
    }

    static uint64_t compute_file_size(uint64_t file_size_mb)
    {
        const uint64_t allocation_size_mb = ALLOCATION_MAP_SIZE_STEP / MB;
        if (file_size_mb > (std::numeric_limits<uint64_t>::max() / MB) / 2) {
            MEMORIA_MAKE_GENERIC_ERROR("The store's file size {} MB is too large", file_size_mb).do_throw();
        }
        return std::max<uint64_t>(1, div_up(file_size_mb, allocation_size_mb)) * allocation_size_mb * MB;
    }

    void acquire_lock(const char* file_name, bool create_file) {
        auto lock = detail::FileLockHandler::lock_file(file_name, create_file);
        if (!lock) {
            throw_error(make_error(ErrorCode::CONFLICT, "Provided file {} has been already locked", file_name));
        }
        lock_ = std::move(lock);
    }

    void acquire_shared_lock(const char* file_name) {
        auto lock = detail::FileLockHandler::lock_file_shared(file_name);
        if (!lock) {
            throw_error(make_error(ErrorCode::CONFLICT, "Provided file {} is locked by a writer", file_name));
        }
        lock_ = std::move(lock);
    }

    virtual SWMRReadOnlySnapshotPtr do_open_readonly(CDescrPtr snapshot_descr) override
    {
        BlockReadOnlySnapshotPtr ptr{};

//        if (!snapshot_descr->is_read_only_openable()) {
//            MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} is transient.", snapshot_descr->snapshot_id()).do_throw();
//        }

        {
            ptr = snp_make_shared<BlockSWMRStoreReadOnlySnapshot<Profile>>(
                this->owner_ptr(), this, snapshot_descr
            );
        }

        ptr->post_init();
        return std::move(ptr);
    }

    virtual SWMRWritableSnapshotPtr do_open_writable(CDescrPtr snapshot_descr, RemovingBlockConsumerFn fn, bool force) override {
        BlockWritableSnapshotPtr ptr{};

        if ((!force) && snapshot_descr->is_linked()) {
            MEMORIA_MAKE_GENERIC_ERROR("Snapshot {} is already being removed", snapshot_descr->snapshot_id()).do_throw();
        }

        ptr = snp_make_shared<BlockSWMRStoreWritableSnapshot<Profile>>(
            this->owner_ptr(), this, snapshot_descr, fn
        );

        ptr->open_snapshot();
        return std::move(ptr);
    }


    virtual SWMRWritableSnapshotPtr do_create_writable(
            CDescrPtr consistency_point,
            CDescrPtr head,
            CDescrPtr parent,
            CDescrPtr snapshot_descr
    ) override
    {
        auto ptr = snp_make_shared<BlockSWMRStoreWritableSnapshot<Profile>>(
            this->owner_ptr(), this, snapshot_descr
        );

        ptr->init_snapshot(consistency_point, head, parent);
        return std::move(ptr);
    }

    virtual SWMRWritableSnapshotPtr do_create_writable_for_init(CDescrPtr snapshot_descr) override
    {
        auto ptr = snp_make_shared<BlockSWMRStoreWritableSnapshot<Profile>>(
            this->owner_ptr(), this, snapshot_descr
        );

        ptr->init_store_snapshot();
        return std::move(ptr);
    }

    virtual SharedPtr<SWMRStoreBase<Profile>> self_ptr()  override {
        return this->owner_ptr();
    }
};

}
