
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

// The OLTP store (docs/oltp-store-design.md): an SWMR store of CowLite in
// QUEUE reclamation behind IOLTPStore.

#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/store/swmr/block/swmr_file_store.hpp>

#include <cstring>
#include <filesystem>
#include <fstream>

namespace memoria {

namespace {

using Profile = CowLiteProfile;
using ApiProfileT = ApiProfile<Profile>;
using StoreT = FileSWMRStore<Profile>;

class OLTPStoreImpl final: public IOLTPStore<ApiProfileT> {
    SharedPtr<StoreT> store_;

public:
    OLTPStoreImpl(SharedPtr<StoreT> store) noexcept:
        store_(std::move(store))
    {}

    ReadOnlySnapshotPtr open() override {
        return store_->open();
    }

    WritableSnapshotPtr begin() override {
        return store_->begin();
    }

    Optional<SequenceID> check(const CheckResultConsumerFn& consumer) override {
        return store_->check(consumer);
    }

    U8String describe() const override {
        return format_u8("OLTPStore<{}>", TypeNameFactory<Profile>::name());
    }

    void set_async(bool is_async) override {
        store_->set_sync_commits(!is_async);
    }

    bool is_async() const override {
        return !store_->sync_commits();
    }

    // A new store file with the head's state (docs/oltp-store-design.md,
    // P9), durable when this returns. Without compaction: the head's image,
    // every block at its position. With it: the containers copied into a
    // new store, each one's blocks by levels, so a scan of the copy reads
    // forward.
    void copy_to(U8String path, bool with_compaction) override
    {
        // B19: a regular file is made, never overwritten; a partition is
        // the copy's whole device (both copies alike).
        const std::string target = path.to_std_string();
        const bool partition = store::is_block_device_path(target);
        if (!partition && std::filesystem::exists(target)) {
            MEMORIA_MAKE_GENERIC_ERROR("Provided file {} already exists", path).do_throw();
        }
        // Set once this call made the copy's device: only then is a failed
        // copy discarded (a refusal before it, of a partition holding a file
        // system or of a file another copy made meanwhile, touches nothing).
        bool created = false;
        try {
            if (with_compaction) {
                copy_compacted(path, created);
            }
            else {
                copy_image(target, partition, created);
            }
        }
        catch (...) {
            // A failed copy leaves nothing that opens (a retry finds no
            // file in its way).
            if (created) {
                discard_copy(target, partition);
            }
            throw;
        }
    }

private:
    // Without compaction: the head's image, every block at its position.
    void copy_image(const std::string& target, bool partition, bool& created)
    {
        // The head's store size: the file may be larger (G1). A commit
        // before the image is taken may grow it: write_head_image() grows
        // the copy to the head it takes.
        const uint64_t size = store_->head_file_size();
        // Again after head_file_size() (it may suspend): a file another
        // fiber's copy made meanwhile is not truncated.
        if (!partition && std::filesystem::exists(target)) {
            MEMORIA_MAKE_GENERIC_ERROR("Provided file {} already exists", target).do_throw();
        }
        auto device = store::FileDevice::open(target, {.create = true, .initial_size = size});
        if (!device) {
            throw_error(std::move(device).error());
        }
        created = true;
        store_->write_head_image(**device);
    }

    // With compaction: the containers copied into a new store, each one's
    // blocks by levels, so a scan of the copy reads forward.
    void copy_compacted(U8String path, bool& created)
    {
        auto src = store_->open_head_snapshot();

        // The copy starts at the smallest store and grows to its data
        // (docs/swmr-file-growth-design.md).
        SWMRParams params(2);
        params.reclamation(SWMRReclamation::QUEUE);
        auto copy = MakeShared<StoreT>(path, params, CreateFileStore{});
        created = true;
        copy->init_store();

        auto snp = copy->begin();
        try {
            auto writer = memoria_dynamic_pointer_cast<SWMRStoreWritableSnapshotBase<Profile>>(snp);
            for (const auto& ctr_id: src->container_names()) {
                writer->import_compacted(*src, ctr_id);
            }
            snp->commit(ConsistencyPoint::YES);
        }
        catch (...) {
            if (!snp->is_committed()) {
                try { snp->rollback(); } catch (...) {}
            }
            snp.reset();
            // Closed here, before the copy is discarded (its destructor
            // would close it as a valid empty store).
            try { copy->close(); } catch (...) {}
            throw;
        }
        copy->close();
    }

    static void discard_copy(const std::string& target, bool partition) noexcept
    {
        try {
            if (!partition) {
                std::error_code ec;
                std::filesystem::remove(target, ec);
                return;
            }
            // A partition stays: its two header slots are zeroed, so the
            // copy does not open.
            auto device = store::FileDevice::open(target, {});
            if (device) {
                store::AlignedBuffer zeros(2 * 4096);
                std::memset(zeros.data(), 0, zeros.size());
                if ((*device)->write(0, zeros.span())) {
                    (void)(*device)->barrier();
                }
            }
        }
        catch (...) {}
    }

public:
    void flush(bool) override {
        store_->flush(FlushType::DEFAULT);
    }

    void modify(std::function<void (WritableSnapshotPtr)> fn) override
    {
        auto snp = store_->begin();
        try {
            fn(snp);
        }
        catch (...) {
            // Active, prepared or failed: rolled back here (the writer lock
            // went only with the last handle, which a container handle kept
            // from the lambda may hold).
            if (!snp->is_committed()) {
                try { snp->rollback(); } catch (...) {}
            }
            throw;
        }
        // The lambda may commit itself: the work is done.
        if (!snp->is_committed()) {
            snp->commit(ConsistencyPoint::AUTO);
        }
    }

    uint64_t set_cp_snapshot_threshold(uint64_t commits) override {
        return store_->set_cp_snapshot_threshold(commits);
    }

    uint64_t set_cp_allocation_threshold(uint64_t blocks) override {
        return store_->set_cp_allocation_threshold(blocks);
    }

    int64_t set_cp_timeout(int64_t ms) override {
        return store_->set_cp_timeout(ms);
    }

    void set_trim(const SWMRTrimPolicy& policy) override {
        store_->set_trim(policy);
    }

    uint64_t trim(uint64_t min_run) override {
        return store_->trim(min_run);
    }

    void close() override {
        store_->close();
    }

    uint64_t eviction_queue_blocks() override {
        return store_->eviction_queue_blocks();
    }
};

}

SharedPtr<IOLTPStore<ApiProfileT>> create_oltp_store(U8StringView path, const SWMRParams& params)
{
    SWMRParams queue_params = params;
    queue_params.reclamation(SWMRReclamation::QUEUE);

    auto ptr = MakeShared<StoreT>(path, queue_params, CreateFileStore{});
    ptr->init_store();

    return MakeShared<OLTPStoreImpl>(ptr);
}

SharedPtr<IOLTPStore<ApiProfileT>> open_oltp_store(U8StringView path, const SWMRParams& params)
{
    auto ptr = MakeShared<StoreT>(path, params);
    ptr->do_open_store();

    if (MMA_UNLIKELY(!ptr->is_queue_mode())) {
        ptr->close();
        MEMORIA_MAKE_GENERIC_ERROR(
            "{} is an SWMR store with block counters, not an OLTP store: open it with open_lite_swmr_store()",
            path
        ).do_throw();
    }

    return MakeShared<OLTPStoreImpl>(ptr);
}

bool is_oltp_store(U8StringView path)
{
    if (!StoreT::is_my_file(path)) {
        return false;
    }

    // Either header slot: one may be torn.
    using SuperblockT = SWMRSuperblock<Profile>;
    std::ifstream in(U8String(path).to_std_string(), std::ios::binary);
    for (int slot = 0; slot < 2; slot++)
    {
        alignas(8) uint8_t buf[SuperblockT::SLOT_SIZE];
        if (!in.read(ptr_cast<char>(buf), sizeof(buf))) {
            return false;
        }
        const SuperblockT* sb = ptr_cast<const SuperblockT>(buf);
        if (sb->match_magick() && sb->match_profile_hash() && sb->match_version() &&
            SuperblockT::sealed(Span<const uint8_t>(buf, sizeof(buf))))
        {
            return sb->is_queue_reclamation();
        }
    }
    return false;
}

}
