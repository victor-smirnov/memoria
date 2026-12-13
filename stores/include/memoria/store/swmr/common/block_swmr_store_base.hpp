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

// The SWMR store over a block device and a block cache (docs/swmr-aio-design.md,
// A1, A5, A6): every block, snapshot superblock and counter block is a cache
// block; the two header slots are read and written on the device directly, so
// that one is written only by a consistency point, after the data's barrier.

#pragma once

#include <memoria/store/swmr/common/swmr_store_base.hpp>
#include <memoria/store/device/block_cache.hpp>
#include <memoria/store/device/ring_driver.hpp>
#include <memoria/store/swmr/common/block_placement_cache.hpp>
#include <memoria/core/error_adapters.hpp>

#include <cstdlib>
#include <cstring>

namespace memoria {

namespace detail {

// A superblock or counter block in the cache: the pin keeps it resident;
// flush() marks it dirty.
class CacheSBPtrShared final: public SBPtrSharedBase {
    store::CachePin pin_;
    store::BlockCache* cache_;
public:
    CacheSBPtrShared(store::CachePin&& pin, store::BlockCache* cache) noexcept:
        pin_(std::move(pin)), cache_(cache)
    {}

    void release() noexcept override {
        delete this;
    }

    void flush() override {
        cache_->mark_dirty(pin_);
    }
};

// A header slot: a private copy, written only by store_superblock().
class HeapSBPtrShared final: public SBPtrSharedBase {
    store::AlignedBuffer bytes_;
public:
    explicit HeapSBPtrShared(store::AlignedBuffer&& bytes) noexcept:
        bytes_(std::move(bytes))
    {}

    uint8_t* data() noexcept { return bytes_.data(); }

    void release() noexcept override {
        delete this;
    }

    void flush() override {}
};

}

// A block handle that pins its cache block for its life.
template <typename Shared>
class PinnedShared: public Shared {
    store::CachePin pin_;
public:
    template <typename... Args>
    PinnedShared(store::CachePin&& pin, Args&&... args):
        Shared(std::forward<Args>(args)...), pin_(std::move(pin))
    {}

    const store::CachePin& pin() const noexcept { return pin_; }
};

// The cache's bound: SWMRParams::cache_size(), unless MEMORIA_SWMR_CACHE_BOUND
// (bytes) is set; the tests run the store with it at 0, so that every block
// not pinned is evicted (and dirty ones written back) at once.
inline size_t swmr_cache_bound(uint64_t from_params)
{
    if (const char* env = std::getenv("MEMORIA_SWMR_CACHE_BOUND")) {
        return static_cast<size_t>(std::strtoull(env, nullptr, 10));
    }
    return static_cast<size_t>(from_params);
}

template <typename Profile>
class BlockSWMRStoreBase: public SWMRStoreBase<Profile> {
    using Base = SWMRStoreBase<Profile>;
protected:
    using typename Base::SuperblockT;
    using typename Base::CounterBlockT;
    using typename Base::SnapshotDescriptorT;
    using typename Base::CounterStorageT;
    using typename Base::SnapshotID;

    using Base::BASIC_BLOCK_SIZE;
    using Base::HEADER_SIZE;
    using Base::ALLOCATION_MAP_LEVELS;

    using Base::history_tree_;
    using Base::do_open_readonly;
    using Base::block_counters_;
    using Base::writer_mutex_;
    using Base::do_create_writable;
    using Base::do_create_writable_for_init;
    using Base::read_only_;

    using Base::COUNTER_BLOCK_SIZE;

    // The largest block the cache holds: a top-level allocation unit.
    static constexpr size_t MAX_BLOCK_SIZE = BASIC_BLOCK_SIZE << (ALLOCATION_MAP_LEVELS - 1);

    store::BlockDevicePtr device_;
    // A file's I/O goes to the thread's io_uring when it has one
    // (docs/swmr-aio-design.md, S5 D4), synchronous otherwise.
    std::unique_ptr<store::RingDriver> ring_driver_;
    std::unique_ptr<store::BlockCache> cache_;
    // Cow: where the committed blocks are (docs/cow-block-ids.md, B7). An
    // open, and a detach (the store reopens at its last consistency point,
    // whose counter gives the later IDs again), start it empty.
    BlockPlacementCache placement_cache_;

public:
    static void seal_bytes(uint8_t kind, std::span<uint8_t> bytes) noexcept
    {
        switch (kind) {
        case SEAL_NODE:
            ptr_cast<ProfileBlockType<Profile>>(bytes.data())->seal_block(bytes.size());
            break;
        case SEAL_SUPERBLOCK:
            SuperblockT::seal(bytes);
            break;
        case SEAL_CHAIN:
            seal_chain_block(bytes);
            break;
        default:
            break;
        }
    }

protected:
    void attach_device(store::BlockDevicePtr device, size_t cache_bound)
    {
        device_ = std::move(device);
        placement_cache_.clear();
        placement_cache_.set_bound(cache_bound / BASIC_BLOCK_SIZE * 4);
        if (auto* file = dynamic_cast<store::FileDevice*>(device_.get())) {
            ring_driver_ = std::make_unique<store::RingDriver>(*file);
            cache_ = std::make_unique<store::BlockCache>(*ring_driver_, cache_bound, store::BlockCache::Validator{},
                                                         MAX_BLOCK_SIZE);
        }
        else {
            cache_ = std::make_unique<store::BlockCache>(*device_, cache_bound, store::BlockCache::Validator{},
                                                         MAX_BLOCK_SIZE);
        }
        // W1: a node of the open writer's snapshot is recorded with its seal.
        cache_->set_sealer([this](uint8_t kind, std::span<uint8_t> bytes) noexcept {
            seal_bytes(kind, bytes);
            if (kind == SEAL_NODE && this->seal_recorder_) {
                this->seal_recorder_->record_written(bytes);
            }
        });
    }

    // Drops the cache (dirty blocks are lost: the store reopens at its last
    // consistency point) and the device. Handles still alive keep their
    // blocks' bytes.
    void detach_device() noexcept
    {
        placement_cache_.clear();
        cache_.reset();
        ring_driver_.reset();
        device_.reset();
    }

    template <typename T>
    static T ok_or_throw(Expected<T>&& result)
    {
        if (MMA_UNLIKELY(!result)) {
            throw_error(std::move(result.error()));
        }
        if constexpr (!std::is_void_v<T>) {
            return std::move(*result);
        }
    }

public:
    using Base::do_open_store;

    BlockSWMRStoreBase(): Base() {}

    store::BlockCache& block_cache() noexcept { return *cache_; }
    BlockPlacementCache& placement_cache() noexcept { return placement_cache_; }

    // False after close(): snapshots that outlived it read nothing.
    bool is_attached() const noexcept { return cache_ != nullptr; }

    Optional<SWMRCacheStats> cache_stats() override
    {
        if (!cache_) {
            return {};
        }
        auto st = cache_->stats();
        auto qs = cache_->queue().stats();
        return SWMRCacheStats{
            .hits = st.hits, .misses = st.misses, .evictions = st.evictions, .write_backs = st.write_backs,
            .write_back_batches = st.write_back_batches, .flushed = st.flushed, .background = st.background, .prefetches = st.prefetches,
            .prefetch_hits = st.prefetch_hits, .resident_bytes = cache_->resident_bytes(),
            .dirty_bytes = cache_->dirty_bytes(), .read_transfers = qs.reads, .merged = qs.merged,
            .bytes_read = qs.bytes_read,
            .m1_sealed = this->m1_sealed_total_, .m2_rereads = this->m2_rereads_total_,
            .domain_hits = st.domain_hits,
            .bound = cache_->bound(),
        };
    }

    // A cache block of a snapshot's data, created (zeroed, dirty) or loaded.
    // `zero` false: the caller writes every byte (a copy of a block).
    store::CachePin create_block_pin(uint64_t file_pos, size_t size, bool zero = true, uint8_t seal_kind = SEAL_NONE) {
        if (MMA_UNLIKELY(!cache_)) {
            throw_closed();
        }
        auto pin = ok_or_throw(cache_->create(file_pos, size, zero));
        pin.set_seal_kind(seal_kind);
        return pin;
    }

    // 0 after close(): a reader's walk then fails at its next load.
    uint64_t cache_cold_reads() const noexcept {
        return cache_ ? cache_->cold_reads() : 0;
    }

    // Readahead of leaf walks (docs/io-stack-design.md I3 R2), unless
    // MEMORIA_SWMR_READAHEAD=0 (for measurements).
    static bool readahead_enabled() noexcept
    {
        static const bool enabled = [] {
            const char* env = std::getenv("MEMORIA_SWMR_READAHEAD");
            return !(env && env[0] == '0');
        }();
        return enabled;
    }

    // A batch of prefetches, read together when it ends.
    store::BlockCache::PrefetchBatch prefetch_batch() noexcept {
        return store::BlockCache::PrefetchBatch(*cache_);
    }

    // Readahead of a block (no wait, no failure).
    void prefetch_block(uint64_t file_pos, size_t size) noexcept {
        if (cache_) {
            cache_->prefetch(file_pos, size);
        }
    }

    store::CachePin load_block_pin(uint64_t file_pos, size_t size, const store::BlockCache::Validator& validator = {},
                                   uint8_t seal_kind = SEAL_NONE) {
        // A snapshot that outlived its store's close(): the device is gone.
        if (MMA_UNLIKELY(!cache_)) {
            throw_closed();
        }
        auto pin = ok_or_throw(cache_->get(file_pos, size, validator));
        pin.set_seal_kind(seal_kind);
        return pin;
    }

    [[noreturn, gnu::cold]] static void throw_closed() {
        throw_error(make_error(ErrorCode::CONFLICT, "The store has been closed: its snapshots can't be read"));
    }

    // A header slot gets its check word and goes to the device as a FUA
    // write (docs/io-stack-design.md, Q5 step 3): durable when this returns.
    // A consistency point's data barrier is flush_data()'s.
    void store_superblock(SuperblockT* superblock, uint64_t sb_slot) override
    {
        store::AlignedBuffer bytes(BASIC_BLOCK_SIZE);
        std::memcpy(bytes.data(), superblock, sizeof(SuperblockT));
        SuperblockT::seal(bytes.span());
        ok_or_throw(cache_->queue().write(sb_slot * BASIC_BLOCK_SIZE, bytes.span(),
                                          store::IoClass::CHECKPOINT, store::IO_FUA));
    }

    // Zeros: no magic, so an open takes the other slot.
    void invalidate_header_slot(uint64_t sb_slot) override
    {
        // A writer rolled back after its store's close(): nothing can be
        // written (the device is detached), and the header may stay; the
        // store reopens at it.
        if (MMA_UNLIKELY(!is_attached())) {
            throw_closed();
        }
        store::AlignedBuffer bytes(BASIC_BLOCK_SIZE);
        std::memset(bytes.data(), 0, BASIC_BLOCK_SIZE);
        ok_or_throw(cache_->queue().write(sb_slot * BASIC_BLOCK_SIZE, bytes.span(),
                                          store::IoClass::CHECKPOINT, store::IO_FUA));
        flush_header();
    }

    Expected<void> grow_file(uint64_t new_size) override {
        return device_->grow(new_size);
    }

    uint64_t device_max_size() const noexcept override {
        return device_ ? device_->max_size() : ~uint64_t{0};
    }

    // OLTP copy_to() without compaction (docs/oltp-store-design.md, P9): the
    // head's image on a new device of this one's size. Every block the head
    // reaches goes to its own position, read through the cache; the head's
    // allocation map comes along, so the blocks it holds and the head does
    // not reach are the eviction queue now, written as a consistency point
    // writes it: the copy's first commit frees them. The header is a
    // consistency point of the head.
    // R6 (docs/raw-device-design.md): every cached block that starts in the
    // extents. A block is at least 4 KiB and starts on a 4 KiB position.
    void forget_blocks(Span<const typename Base::AllocationMetadataT> extents) override
    {
        // The read contexts' caches drop them before a later head (P3.1).
        if (this->reader_hub_ && this->reader_hub_->has_readers() && extents.size()) {
            std::vector<OLTPReaderHub::Run> runs;
            runs.reserve(extents.size());
            for (const auto& alc: extents) {
                runs.emplace_back(static_cast<uint64_t>(alc.position()) * BASIC_BLOCK_SIZE,
                                  static_cast<uint64_t>(alc.limit() - alc.position()) * BASIC_BLOCK_SIZE);
            }
            this->reader_hub_->log_freed(this->head_sequence_id(), runs);
        }
        if (!cache_ || !cache_->resident_bytes()) {
            return;
        }
        for (const auto& alc: extents) {
            for (uint64_t p = alc.position(); p < static_cast<uint64_t>(alc.limit()); p++) {
                cache_->discard(p * BASIC_BLOCK_SIZE);
            }
        }
    }

    // A read context's (P3.1): the runs its writer freed, out of its cache.
    void discard_cached(std::span<const OLTPReaderHub::Run> runs)
    {
        if (!cache_ || !cache_->resident_bytes()) {
            return;
        }
        for (const auto& [pos, length]: runs) {
            for (uint64_t p = pos; p < pos + length; p += BASIC_BLOCK_SIZE) {
                cache_->discard(p);
            }
        }
    }

    // R6: the blocks a prepared commit frees, held out of its flush.
    void hold_blocks(Span<const typename Base::AllocationMetadataT> extents, bool held) override
    {
        if (!cache_ || !cache_->resident_bytes()) {
            return;
        }
        for (const auto& alc: extents) {
            for (uint64_t p = alc.position(); p < static_cast<uint64_t>(alc.limit()); p++) {
                cache_->hold(p * BASIC_BLOCK_SIZE, held);
            }
        }
    }

    // R3 (docs/raw-device-design.md): AUTO trims a raw partition.
    bool trims_by_default() const override
    {
        auto* file = dynamic_cast<const store::FileDevice*>(device_.get());
        return file && file->is_block_device();
    }

    // Every run in one plug: the device's discards, waited for (D4).
    Expected<void> discard_runs(Span<const std::pair<uint64_t, uint64_t>> runs) override
    {
        if (!device_ || !cache_->queue().limits().discard) {
            return {};
        }
        // A write-back in flight (an eviction of another fiber) of a block
        // in a run would land after the discard: the run listed as
        // discarded would hold data (wear, not data: TR).
        cache_->wait_writes();
        std::vector<store::IoRequest> requests(runs.size());
        std::vector<Expected<void>> statuses(runs.size());
        {
            store::IoQueue::Plug plug(cache_->queue());
            for (size_t c = 0; c < runs.size(); c++) {
                requests[c] = store::IoRequest{
                    .op = store::IoOp::DISCARD, .cls = store::IoClass::WRITEBACK,
                    .pos = runs[c].first * BASIC_BLOCK_SIZE,
                    .length = (runs[c].second - runs[c].first) * BASIC_BLOCK_SIZE,
                    .done = [](store::IoRequest& r, Expected<void>&& status) noexcept {
                        *static_cast<Expected<void>*>(r.context) = std::move(status);
                    },
                    .context = &statuses[c],
                };
                plug.add(requests[c]);
            }
            plug.submit();
        }
        for (auto& status: statuses) {
            LOGOS_TRY_VOID(std::move(status));
        }
        return {};
    }

    // The head's store size (docs/swmr-file-growth-design.md, G1): what a
    // device for write_head_image() must hold.
    uint64_t head_file_size()
    {
        this->check_if_open();
        typename Base::CDescrPtr head;
        {
            typename Base::LockGuard lock(this->history_mutex_);
            head = history_tree_.head();
        }
        return this->get_superblock(head->superblock_ptr())->file_size();
    }

    void write_head_image(store::BlockDevice& out)
    {
        this->check_if_open();
        if (MMA_UNLIKELY(!this->is_queue_mode())) {
            MEMORIA_MAKE_GENERIC_ERROR("A head image is written of an OLTP store only").do_throw();
        }
        typename Base::CDescrPtr head;
        {
            typename Base::LockGuard lock(this->history_mutex_);
            head = history_tree_.head();
        }
        // The queue as the head left it: a writer's own entries join it only
        // when it commits. Taken with the head, before anything suspends (a
        // load below): a commit meanwhile adds entries the head reaches.
        ArenaBuffer<typename Base::AllocationMetadataT> queue;
        for (auto* q: {&this->evc_queue_, &this->evc_young_})
        for (auto& entry: *q) {
            queue.push_back(Span<const typename Base::AllocationMetadataT>(entry.blocks.span()));
        }

        // In use before anything suspends (EQ2): a commit meanwhile released
        // the queue entries only the head reached, and reused their blocks.
        auto snp = do_open_readonly(head);

        // B19: a commit since the copy's device was made may have grown the
        // store: the copy grows to the head taken here.
        const uint64_t head_size = this->get_superblock(head->superblock_ptr())->file_size();
        if (out.size() < head_size) {
            ok_or_throw(out.grow(head_size));
        }

        // HS: the target's header slots zeroed, durable, before any block of
        // the copy (an old store's slots on a partition, its discard not
        // supported or not reading back zeros, opened over a copy a crash
        // cut short).
        {
            store::AlignedBuffer zeros(HEADER_SIZE);
            std::memset(zeros.data(), 0, HEADER_SIZE);
            ok_or_throw(out.write(0, zeros.span()));
            ok_or_throw(out.barrier());
        }

        // Whole device blocks (a superblock is shorter), sealed (S2: a
        // source block may be dirty in the cache, not yet sealed).
        auto write = [&](uint64_t pos, const void* data, size_t size, uint8_t seal_kind) {
            store::AlignedBuffer bytes(div_up(size, BASIC_BLOCK_SIZE) * BASIC_BLOCK_SIZE);
            std::memcpy(bytes.data(), data, size);
            seal_bytes(seal_kind, bytes.span().first(seal_kind == SEAL_NODE ? size : bytes.size()));
            ok_or_throw(out.write(pos, bytes.span()));
        };

        struct Writer: BTreeTraverseNodeHandler<Profile> {
            using BlockType = ProfileBlockType<Profile>;
            using BlockID = ProfileBlockID<Profile>;
            std::function<void (const BlockType*)> fn;
            void process_node(const BlockType* block) override { fn(block); }
            bool proceed_with(const BlockID&) const override { return true; }
        } writer;
        writer.fn = [&](const auto* block) {
            auto alc = snp->resolve_block_allocation(block->id());
            write(alc.position() * BASIC_BLOCK_SIZE, block, block->memory_block_size(), SEAL_NODE);
        };

        auto sb = this->get_superblock(head->superblock_ptr());
        snp->traverse_ctr(sb->directory_root_id(), writer);
        snp->traverse_ctr(sb->allocator_root_id(), writer);
        write(head->superblock_ptr(), sb.get(), sizeof(SuperblockT), SEAL_SUPERBLOCK);

        // The header: slot c % 2 vouches for the head and its queue, with
        // the head's own consistency point c (the copy's next one, c + 1,
        // goes to the other slot; c + 1 here had it rewrite this one in
        // place, HS5); the other one, a consistency point before it, for the
        // head with no queue (it is never chosen while slot c is whole).
        auto header = this->copy_superblock(sb.get());
        header->set_metadata_doc(this->store_params_);
        header->set_clean_status();

        const uint64_t slot = header->consistency_point_sequence_id() % 2;
        const uint64_t area = Base::counters_area_pos(header.get(), slot);
        const uint64_t area_end = area + header->global_block_counters_blocks() / 2 * BASIC_BLOCK_SIZE;
        uint64_t pos = area;
        store::AlignedBuffer blk_bytes(COUNTER_BLOCK_SIZE);
        auto* blk = ptr_cast<SWMREvictionBlock>(blk_bytes.data());
        auto flush_block = [&](uint64_t next) {
            blk->set_next_block_pos(next);
            seal_chain_block(blk_bytes.span());
            ok_or_throw(out.write(pos, blk_bytes.span()));
        };
        blk->init(COUNTER_BLOCK_SIZE, header->consistency_point_sequence_id());
        for (const auto& alc: queue.span())
        {
            if (!blk->available()) {
                if (MMA_UNLIKELY(pos + 2 * COUNTER_BLOCK_SIZE > area_end)) {
                    MEMORIA_MAKE_GENERIC_ERROR("The eviction queue does not fit its area").do_throw();
                }
                flush_block(pos + COUNTER_BLOCK_SIZE);
                pos += COUNTER_BLOCK_SIZE;
                std::memset(blk_bytes.data(), 0, COUNTER_BLOCK_SIZE);
                blk->init(COUNTER_BLOCK_SIZE, header->consistency_point_sequence_id());
            }
            blk->add(alc.raw_data());
        }
        if (blk->size() > 0) {
            flush_block(0);
        }
        header->set_evc_queue(area, queue.size());

        auto write_slot = [&](SuperblockT* superblock, uint64_t sb_slot) {
            superblock->build_superblock_description();
            store::AlignedBuffer bytes(BASIC_BLOCK_SIZE);
            std::memcpy(bytes.data(), superblock, sizeof(SuperblockT));
            SuperblockT::seal(bytes.span());
            ok_or_throw(out.write(sb_slot * BASIC_BLOCK_SIZE, bytes.span()));
        };

        auto other = this->copy_superblock(header.get());
        other->set_evc_queue(0, 0);
        other->mark_for_rollback();       // the consistency point sequence less 2
        other->inc_consistency_point_sequence_id();
        other->set_snapshot_id(header->snapshot_id());

        // The copy's header first, durable, then the stand-in (unordered, a
        // crash could keep the stand-in alone: the copy opened at c - 1 with
        // an empty queue, the head's queue blocks leaked).
        ok_or_throw(out.barrier());
        write_slot(header.get(), slot);
        ok_or_throw(out.barrier());
        if (header->consistency_point_sequence_id() >= 1) {
            write_slot(other.get(), 1 - slot);
            ok_or_throw(out.barrier());
        }
    }

    SharedSBPtr<SuperblockT> copy_superblock(const SuperblockT* superblock) override
    {
        store::AlignedBuffer bytes(BASIC_BLOCK_SIZE);
        std::memcpy(bytes.data(), superblock, sizeof(SuperblockT));
        auto shared = new detail::HeapSBPtrShared(std::move(bytes));
        return SharedSBPtr<SuperblockT>{ptr_cast<SuperblockT>(shared->data()), shared};
    }

    SharedSBPtr<SuperblockT> get_superblock(uint64_t file_pos) override
    {
        if (file_pos < HEADER_SIZE)
        {
            store::AlignedBuffer bytes(BASIC_BLOCK_SIZE);
            ok_or_throw(cache_->queue().read(file_pos, bytes.span()));
            auto shared = new detail::HeapSBPtrShared(std::move(bytes));
            return SharedSBPtr<SuperblockT>{ptr_cast<SuperblockT>(shared->data()), shared};
        }

        // A copy is sealed by its check word when the cache writes it (S2, S3).
        auto pin = load_block_pin(file_pos, BASIC_BLOCK_SIZE, [&](uint64_t, std::span<const uint8_t> bytes) -> Expected<void> {
            if (MMA_UNLIKELY(!SuperblockT::sealed(bytes))) {
                return make_error(ErrorCode::CORRUPT_DATA, "The superblock at {} fails its check word", file_pos);
            }
            return {};
        }, SEAL_SUPERBLOCK);
        SuperblockT* sb = ptr_cast<SuperblockT>(pin.data());
        if (auto problem = sb->id_problem(); MMA_UNLIKELY(!problem.empty())) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA, "The superblock at {}: {}", file_pos, problem));
        }
        return SharedSBPtr<SuperblockT>{sb, new detail::CacheSBPtrShared(std::move(pin), cache_.get())};
    }

    SharedSBPtr<SuperblockT> create_superblock(uint64_t file_pos)
    {
        auto pin = create_block_pin(file_pos, BASIC_BLOCK_SIZE, true, SEAL_SUPERBLOCK);
        SuperblockT* sb = new (pin.data()) SuperblockT();
        return SharedSBPtr<SuperblockT>{sb, new detail::CacheSBPtrShared(std::move(pin), cache_.get())};
    }

    SharedSBPtr<CounterBlockT> get_counter_block(uint64_t file_pos) override
    {
        auto pin = load_block_pin(file_pos, COUNTER_BLOCK_SIZE, [&](uint64_t, std::span<const uint8_t> bytes) -> Expected<void> {
            if (MMA_UNLIKELY(!chain_block_sealed(bytes))) {
                return make_error(ErrorCode::CORRUPT_DATA, "The counters block at {}: its bytes do not hash to its seal", file_pos);
            }
            return {};
        }, SEAL_CHAIN);
        CounterBlockT* blk = ptr_cast<CounterBlockT>(pin.data());
        return SharedSBPtr<CounterBlockT>{blk, new detail::CacheSBPtrShared(std::move(pin), cache_.get())};
    }

    SharedSBPtr<CounterBlockT> new_counter_block(uint64_t file_pos) override
    {
        auto pin = create_block_pin(file_pos, COUNTER_BLOCK_SIZE, true, SEAL_CHAIN);
        CounterBlockT* blk = ptr_cast<CounterBlockT>(pin.data());
        return SharedSBPtr<CounterBlockT>{blk, new detail::CacheSBPtrShared(std::move(pin), cache_.get())};
    }

    uint64_t buffer_size() override {
        if (MMA_UNLIKELY(!device_)) {
            throw_closed();
        }
        return device_->size();
    }

    void follow_file_size(uint64_t file_size) override {
        if (device_) {
            device_->follow_size(file_size);
        }
    }

    uint64_t inspect_buffer_size() override {
        this->check_if_open();
        return device_->size();
    }

    // Steps 1-2 of a consistency point (A5): the dirty blocks, plugged and
    // merged, then a barrier.
    void flush_data(bool = false) override
    {
        this->check_if_open();
        ok_or_throw(cache_->flush());
        // E59 (fsyncgate): a failed barrier may have lost writes the cache
        // took as written (CLEAN); a later barrier reports success over the
        // loss. Writers are refused until a reopen, which starts from the
        // last durable consistency point.
        auto barrier = cache_->queue().flush(store::IoClass::CHECKPOINT);
        if (MMA_UNLIKELY(!barrier)) {
            this->refuse_writers(fmt::format(
                "a barrier failed ({}): writes before it may be lost; reopen the store",
                std::string(barrier.error().message())));
            ok_or_throw(std::move(barrier));
        }
    }

    // Step 4: nothing left; store_superblock()'s write is FUA.
    void flush_header(bool = false) override
    {
        this->check_if_open();
    }

    void do_flush() override
    {
        flush_data();
        flush_header();
    }

    // The store's bytes as the store sees them: the device's, with the
    // cache's resident blocks over them.
    std::vector<uint8_t> read_bytes(uint64_t file_pos, uint64_t length) override
    {
        this->check_if_open();
        uint64_t size = device_->size();
        if (file_pos > size || length > size - file_pos) {
            MEMORIA_MAKE_GENERIC_ERROR(
                "Byte range [{}, {}) is not inside the store of {} bytes",
                file_pos, file_pos + length, size
            ).do_throw();
        }

        uint64_t from = file_pos / BASIC_BLOCK_SIZE * BASIC_BLOCK_SIZE;
        uint64_t to = (file_pos + length + BASIC_BLOCK_SIZE - 1) / BASIC_BLOCK_SIZE * BASIC_BLOCK_SIZE;
        store::AlignedBuffer bytes(to - from);
        ok_or_throw(cache_->read_through(from, bytes.span()));
        return std::vector<uint8_t>(bytes.data() + (file_pos - from), bytes.data() + (file_pos - from) + length);
    }
};

}
