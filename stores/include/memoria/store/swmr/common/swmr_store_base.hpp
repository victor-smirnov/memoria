
// Copyright 2020-2025 Victor Smirnov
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

#include <memoria/store/swmr/common/swmr_store_counters.hpp>
#include <memoria/store/device/execution_id.hpp>
#include <memoria/store/internal/writer.hpp>
#include <memoria/store/swmr/common/swmr_store_smart_ptr.hpp>
#include <memoria/store/swmr/common/swmr_store_readonly_snapshot_base.hpp>
#include <memoria/store/swmr/common/swmr_store_writable_snapshot_base.hpp>

#include <memoria/store/swmr/common/swmr_store_history_view.hpp>
#include <memoria/store/swmr/common/swmr_store_history_tree.hpp>

#include <memoria/store/swmr/common/lite_allocation_map.hpp>
#include <memoria/store/swmr/common/oltp_reader_hub.hpp>

#include <memoria/core/tools/span.hpp>
#include <memoria/core/memory/ptr_cast.hpp>

#include <logos/writ/stringify.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/mutex.hpp>

#include <mutex>
#include <deque>
#include <bit>
#include <unordered_set>
#include <functional>

namespace memoria {

namespace detail {

struct FileLockHandler {
    virtual ~FileLockHandler() noexcept;
    virtual void unlock() = 0;

    // An exclusive lock for a writer, opening the file O_RDWR.
    static std::unique_ptr<FileLockHandler> lock_file(const char* name, bool create);

    // A shared lock for an inspector, opening the file O_RDONLY. It
    // conflicts with a writer's exclusive lock and not with other inspectors.
    static std::unique_ptr<FileLockHandler> lock_file_shared(const char* name);
};

}

template <typename Profile>
class SWMRStoreBase: public ISWMRStore<ApiProfile<Profile>>, public ReferenceCounterDelegate<Profile> {

protected:
    using Base = ISWMRStore<ApiProfile<Profile>>;

    using typename Base::ReadOnlySnapshotPtr;
    using typename Base::WritableSnapshotPtr;
    using typename Base::SnapshotID;
    using typename Base::SequenceID;

    using ApiProfileT = ApiProfile<Profile>;

    using WritableSnapshotT = SWMRStoreWritableSnapshotBase<Profile>;

    using SWMRReadOnlySnapshotPtr     = SnpSharedPtr<SWMRStoreReadOnlySnapshotBase<Profile>>;
    using SWMRWritableSnapshotPtr     = SnpSharedPtr<WritableSnapshotT>;
    using SWMRWritableSnapshotWeakPtr = SnpWeakPtr<SWMRStoreWritableSnapshotBase<Profile>>;

    using SnapshotDescriptorT = SnapshotDescriptor<Profile>;
    using CDescrPtr = typename SnapshotDescriptorT::SharedPtrT;

    using BlockID = ProfileBlockID<Profile>;
    using CtrID = ProfileCtrID<Profile>;

    using SuperblockT = SWMRSuperblock<Profile>;
    using CounterBlockT = SWMRCounterBlock<Profile>;

    using CounterStorageT = CounterStorage<Profile>;
    using RemovingBlockConsumerFn = std::function<void (const BlockID&, const AllocationMetadata<ApiProfileT>&)>;

    using AllocationMetadataT = AllocationMetadata<ApiProfileT>;

public:
    static constexpr size_t  BASIC_BLOCK_SIZE = 4096;

protected:
    static constexpr size_t  HEADER_SIZE = BASIC_BLOCK_SIZE * 2;
    static constexpr int32_t ALLOCATION_MAP_LEVELS    = ICtrApi<AllocationMap, ApiProfileT>::LEVELS;
    static constexpr int32_t ALLOCATION_MAP_SIZE_STEP = ICtrApi<AllocationMap, ApiProfileT>::ALLOCATION_SIZE * BASIC_BLOCK_SIZE;

    // A counter block is 64 KiB, an allocation unit of level 4 (format 3; a
    // top-level unit, 1 MiB, before): two areas of them (A10) fit a store of
    // 2 MiB, and one holds the counters of ~6 MiB of a store.
    static constexpr int32_t COUNTER_BLOCK_LEVEL = 4;
    static constexpr size_t  COUNTER_BLOCK_SIZE  = BASIC_BLOCK_SIZE << COUNTER_BLOCK_LEVEL;
    static constexpr size_t  MB = 1024*1024;

    static_assert(sizeof(SWMRSuperblock<Profile>) <= 4096, "Check superblock size!");

    AllocationPool<ApiProfileT, ALLOCATION_MAP_LEVELS> allocation_pool_{SuperblockT::alc_pool_data_capacity()};

    mutable fibers::recursive_mutex history_mutex_;
    mutable fibers::recursive_mutex writer_mutex_;

    using LockGuard     = std::lock_guard<fibers::recursive_mutex>;

    HistoryTree<Profile> history_tree_;

    std::unordered_set<SnapshotID> removing_persistent_snapshots_;

    template <typename> friend class SWMRStoreReadonlySnapshotBase;
    template <typename> friend class SWMRStoreWritableSnapshotBase;
    template <typename> friend class SWMRStoreSnapshotBase;

    SWMRBlockCounters<Profile> block_counters_;

    // Inspection open (SWMRParams::inspect()): nothing may write to the
    // store's device; it is opened read-only.
    bool read_only_{false};
    // An OLTP store's read context's (SWMRParams::read_context()).
    bool read_context_{false};

    // CL2 (docs/msqld-cluster-design.md): the open drops the last
    // consistency point (SWMRParams::rollback_last_consistency_point()), and
    // the decision on a head a two-phase prepare left
    // (SWMRParams::resolve_in_doubt()).
    bool open_rollback_last_cp_{false};
    SWMRParams::InDoubtResolver in_doubt_resolver_;

public:
    // CL2: the options of an open (before do_open_store()).
    void set_open_options(const SWMRParams& params)
    {
        open_rollback_last_cp_ = params.is_rollback_last_consistency_point();
        in_doubt_resolver_ = params.in_doubt_resolver();
    }
protected:

    // P3.1 (docs/msqld-parallelism-design.md): the read contexts of other
    // threads; made at the first ask (reader_hub()). The writer publishes
    // its consistency points there and keeps their announcements.
    std::shared_ptr<OLTPReaderHub> reader_hub_;
    // The open's own walks (history, BlockMap, counters) validate what they
    // load even in an inspection (ST5 is about what is inspected after it):
    // a damaged node crashed the open.
    bool validating_open_{false};
    // An inspection's blocks that failed their load validation, by file
    // position: given only to InspectRawReads (ST5).
    std::unordered_map<uint64_t, std::string> inspected_corrupt_;
    // B14: a consistency point loaded at an open (or made by the init) has
    // no start time; its timeout counts from the store's open.
    int64_t opened_at_{getTimeInMillis()};

    // The header superblock was not clean when the store was opened.
    bool needs_recovery_{false};

    // In an inspection open block counters are loaded only from a clean
    // store; a writable open always has them.
    bool has_block_counters_{true};

    uint64_t cp_allocation_threshold_{100 * 1024 * 1024 / 4096};
    uint64_t cp_snapshots_threshold_{10000};
    uint64_t cp_timeout_{1000}; // 1 second

    logos::writ::WritCtr store_params_;

    bool active_writer_{false};
    // The fiber the active writer's mutations are allowed from: the one
    // that began it, or the last that prepared, committed or rolled it back
    // (docs/write-transactions.md, W3).
    store::ExecutionId writer_owner_{};

    // W1 (docs/merkle-design.md 2.5): the open writer that records the seals
    // of its blocks the cache writes; null when none records.
    WritableSnapshotT* seal_recorder_{};
    // The commits' M1 and M2 counts, since the open (SWMRCacheStats).
    uint64_t m1_sealed_total_{};
    uint64_t m2_rereads_total_{};

public:
    void set_seal_recorder(WritableSnapshotT* writer) noexcept { seal_recorder_ = writer; }
    void clear_seal_recorder(WritableSnapshotT* writer) noexcept {
        if (seal_recorder_ == writer) {
            seal_recorder_ = nullptr;
        }
    }
    void note_sealing(uint64_t m1_sealed, uint64_t m2_rereads) noexcept {
        m1_sealed_total_ += m1_sealed;
        m2_rereads_total_ += m2_rereads;
    }
protected:

    std::unique_ptr<LiteAllocationMap<ApiProfileT>> allocations_;

    // See ISWMRStore::set_pool_refill_limit().
    uint64_t pool_refill_limit_{Base::NO_POOL_REFILL_LIMIT};

    // Discards of free space (docs/raw-device-design.md, R3): the policy, the
    // blocks freed since the last pass, and the runs the last pass found free
    // (sorted [begin, end) in 4 KiB blocks): they are discarded already.
    SWMRTrimPolicy trim_{};
    uint64_t freed_since_trim_{};
    std::vector<std::pair<uint64_t, uint64_t>> trimmed_;

    // QUEUE reclamation (docs/oltp-store-design.md, P3): the eviction queue
    // in commit order, the blocks commit S no longer reaches under S. They
    // are freed once no live snapshot is older than S.
    SWMRReclamation reclamation_{SWMRReclamation::COUNTERS};

    struct EvictionEntry {
        SequenceID sequence_id;
        ArenaBuffer<AllocationMetadataT> blocks;
        // O7, a young entry: the consistency point its blocks were born after.
        SequenceID young_after{};
    };
    std::deque<EvictionEntry> evc_queue_;

    // O7 (docs/oltp-store-design.md): the young entries, blocks no durable
    // header reaches (born after the last consistency point), in commit
    // order. They wait for the readers and the head only. A snapshot older
    // than the last released one is no longer readable.
    std::deque<EvictionEntry> evc_young_;
    SequenceID young_released_through_{};
    SequenceID young_releasing_through_{};
    // O7: the blocks committed since the last consistency point, by raw
    // allocation metadata. Empty after an open: every block is old then.
    std::unordered_set<uint64_t> born_since_cp_;

    // CC1 (docs/msqld-concurrency-design.md): a writer between the start
    // of its prepare and its commit or rollback, and a flush_head()
    // running. Neither starts while the other runs: both write consistency
    // points, and a writer's prepare reads the last one.
    bool writer_preparing_{false};
    bool head_flushing_{false};
    fibers::mutex cp_wait_mutex_;
    fibers::condition_variable cp_wait_cv_;

    // ConsistencyPoint::AUTO makes every commit a consistency point
    // (IOLTPStore::set_async(false)).
    bool sync_commits_{false};

    // The bound of the store's growth in bytes, 0 for none
    // (docs/swmr-file-growth-design.md, G2).
    uint64_t max_file_size_{};

public:
    uint64_t max_file_size() const noexcept {
        return max_file_size_;
    }

    void set_max_file_size(uint64_t bytes) noexcept {
        max_file_size_ = bytes;
    }

    // The size the device can grow to at most (BlockDevice::max_size()).
    virtual uint64_t device_max_size() const noexcept {
        return ~uint64_t{0};
    }

    // The file grows to `new_size` bytes (a no-op if it is that large). A
    // store whose device can't grow fails.
    virtual Expected<void> grow_file(uint64_t new_size) {
        return make_error(ErrorCode::UNSUPPORTED, "This store can't grow to {} bytes", new_size);
    }

    SWMRReclamation reclamation() const noexcept {
        return reclamation_;
    }

    bool is_queue_mode() const noexcept {
        return reclamation_ == SWMRReclamation::QUEUE;
    }

    // Before the store is initialized: the mode of a store being created.
    void set_reclamation(SWMRReclamation mode) noexcept {
        reclamation_ = mode;
        has_block_counters_ = mode == SWMRReclamation::COUNTERS;
    }

    bool sync_commits() const noexcept {
        return sync_commits_;
    }

    void set_sync_commits(bool value) noexcept {
        sync_commits_ = value;
    }

    // The blocks of the eviction queue's first entries no live snapshot
    // reaches: appended to `out`; the number of the entries. The writer
    // removes them from the queue when it commits.
    size_t collect_releasable_evictions(ArenaBuffer<AllocationMetadataT>& out)
    {
        SequenceID oldest;
        {
            LockGuard lock(history_mutex_);
            oldest = history_tree_.oldest_live_sequence();
        }
        // The read contexts' snapshots (P3.1).
        if (reader_hub_) {
            oldest = std::min<SequenceID>(oldest, reader_hub_->oldest_announced());
        }

        size_t entries = 0;
        for (auto& entry: evc_queue_)
        {
            if (entry.sequence_id > oldest) {
                break;
            }
            out.push_back(Span<const AllocationMetadataT>(entry.blocks.span()));
            entries++;
        }
        return entries;
    }

    bool born_since_cp(const AllocationMetadataT& alc) const {
        return born_since_cp_.count(alc.raw_data()) > 0;
    }

    // O7: the young entries no reader and not the head reaches; as
    // collect_releasable_evictions().
    size_t collect_releasable_young(ArenaBuffer<AllocationMetadataT>& out)
    {
        SequenceID head;
        std::vector<SequenceID> in_use;
        {
            LockGuard lock(history_mutex_);
            head = history_tree_.head_sequence();
            history_tree_.for_each_in_use([&](SequenceID seq) { in_use.push_back(seq); });
        }

        // Entry S, young after C, is reached by the snapshots in [C + 1, S):
        // released when the head and every reader are outside. Of this
        // prepare only: a rolled-back one's mark must not reach a commit.
        young_releasing_through_ = young_released_through_;
        size_t entries = 0;
        for (auto& entry: evc_young_)
        {
            bool held = entry.sequence_id > head;
            for (SequenceID seq: in_use) {
                held |= seq > entry.young_after && seq < entry.sequence_id;
            }
            if (held) {
                break;
            }
            out.push_back(Span<const AllocationMetadataT>(entry.blocks.span()));
            young_releasing_through_ = entry.sequence_id;
            entries++;
        }
        return entries;
    }

    // P3.1: the store's side of its read contexts, made at the first ask
    // with the last consistency point as the published head. The writer's
    // thread.
    std::shared_ptr<OLTPReaderHub> reader_hub(std::string path)
    {
        check_if_open();
        if (MMA_UNLIKELY(read_only_)) {
            throw_error(make_error(ErrorCode::UNSUPPORTED,
                "Read contexts are of a writable store"));
        }
        if (!reader_hub_) {
            LockGuard lock(history_mutex_);
            auto cp = history_tree_.consistency_point1();
            reader_hub_ = std::make_shared<OLTPReaderHub>(std::move(path), OLTPReaderHub::Head{
                cp->sequence_id(), cp->superblock_ptr(), buffer_size()
            });
            // A store of branches: the heads durable now (at or before the
            // consistency point).
            if (!is_queue_mode()) {
                reader_hub_->publish(OLTPReaderHub::Head{cp->sequence_id(), cp->superblock_ptr(), buffer_size()},
                                     published_branch_heads(cp->sequence_id()));
            }
        }
        return reader_hub_;
    }

    // The branches' heads at or before `through` (a consistency point's
    // sequence): what a store of branches publishes. Under the history mutex.
    std::vector<std::pair<std::string, OLTPReaderHub::Head>> published_branch_heads(uint64_t through)
    {
        std::vector<std::pair<std::string, OLTPReaderHub::Head>> heads;
        history_tree_.for_each_branch_head([&](const U8String& name, const CDescrPtr& d) {
            if (d && uint64_t(d->sequence_id()) <= through) {
                heads.emplace_back(name.to_std_string(), OLTPReaderHub::Head{uint64_t(d->sequence_id()), d->superblock_ptr(), buffer_size()});
            }
        });
        return heads;
    }

    // A read context's store (an inspection open of a QUEUE store): the
    // consistency point at `superblock_pos` becomes its head, as a commit
    // attaches one. The heads before it go when no snapshot holds them.
    void follow_consistency_point(uint64_t superblock_pos, uint64_t file_size)
    {
        check_if_open();
        if (MMA_UNLIKELY(!read_only_ || !read_context_)) {
            throw_error(make_error(ErrorCode::UNSUPPORTED,
                "Only a read context's store follows consistency points"));
        }
        follow_file_size(file_size);
        LockGuard lock(history_mutex_);
        auto head = history_tree_.head();
        if (head && head->superblock_ptr() == superblock_pos) {
            return;
        }
        auto sb = get_superblock(superblock_pos);
        // A store of branches' context goes between the branches' heads: one
        // it followed before is in its history still (or gone, if evicted).
        if (auto known = history_tree_.get(sb->snapshot_id())) {
            history_tree_.make_head(known);
            history_tree_.prepare_eviction([](const auto&) {});
            cleanup_eviction_queue();
            return;
        }
        auto descr = history_tree_.new_snapshot_descriptor(superblock_pos, sb.get(), "main");
        descr->set_parent(head.get());
        history_tree_.prepare_eviction([](const auto&) {});
        cleanup_eviction_queue();
        history_tree_.attach_snapshot(descr, true);
        history_tree_.forget_consistency_point2();
    }

    // A read context's store whose file named another consistency point
    // than the published one: the history starts again at `superblock_pos`
    // (HistoryTree::restart_at). Before any snapshot is opened.
    void restart_at_consistency_point(uint64_t superblock_pos, uint64_t file_size)
    {
        check_if_open();
        if (MMA_UNLIKELY(!read_only_ || !read_context_)) {
            throw_error(make_error(ErrorCode::UNSUPPORTED,
                "Only a read context's store follows consistency points"));
        }
        follow_file_size(file_size);
        LockGuard lock(history_mutex_);
        auto sb = get_superblock(superblock_pos);
        auto descr = history_tree_.new_snapshot_descriptor(superblock_pos, sb.get(), "main");
        history_tree_.restart_at(descr);
    }

    // The sequences of the snapshots in use (a read context's announcement).
    std::vector<uint64_t> in_use_sequences() const
    {
        LockGuard lock(history_mutex_);
        std::vector<uint64_t> r;
        history_tree_.for_each_in_use([&](SequenceID seq) { r.push_back(seq); });
        return r;
    }

    // The least sequence of a snapshot in use; OLTPReaderHub::NONE if none.
    uint64_t oldest_in_use() const
    {
        LockGuard lock(history_mutex_);
        uint64_t oldest = OLTPReaderHub::NONE;
        history_tree_.for_each_in_use([&](SequenceID seq) { oldest = std::min<uint64_t>(oldest, seq); });
        return oldest;
    }

    uint64_t head_sequence_id() const
    {
        LockGuard lock(history_mutex_);
        return history_tree_.head_sequence();
    }

    // A read context's device grows with its writer's (P3.1).
    virtual void follow_file_size(uint64_t) {}

    // The head's snapshot, with the store's internals.
    SWMRReadOnlySnapshotPtr open_head_snapshot()
    {
        check_if_open();
        CDescrPtr head;
        {
            LockGuard lock(history_mutex_);
            head = history_tree_.head();
        }
        return do_open_readonly(head);
    }

    // The blocks waiting in the eviction queue.
    uint64_t eviction_queue_blocks() const
    {
        uint64_t blocks = 0;
        for (const auto& entry: evc_queue_) {
            blocks += entry.blocks.size();
        }
        for (const auto& entry: evc_young_) {
            blocks += entry.blocks.size();
        }
        return blocks;
    }

    using Base::flush;

    void set_trim(const SWMRTrimPolicy& policy) override {
        LockGuard lock(writer_mutex_);
        trim_ = policy;
    }

    uint64_t trim(uint64_t min_run) override
    {
        check_if_open();
        throw_if_read_only();
        LockGuard lock(writer_mutex_);
        if (MMA_UNLIKELY(active_writer_)) {
            throw_error(make_error(ErrorCode::CONFLICT, 
                "trim() runs between transactions: a writer snapshot is active; commit or roll it back first"
            ));
        }
        // The space free in memory may be reached by the consistency point
        // on disk (refuse_writers()): nothing is discarded.
        if (MMA_UNLIKELY(!writer_refusal_.empty())) {
            throw_error(make_error(ErrorCode::CONFLICT, "The store takes no writers: {}", writer_refusal_));
        }
        return value_or_throw(trim_pass(min_run ? min_run : trim_.min_run));
    }

    // Whether the policy discards: AUTO asks the device.
    bool trim_enabled() const {
        return trim_.mode == SWMRTrimMode::ON || (trim_.mode == SWMRTrimMode::AUTO && trims_by_default());
    }

    // Blocks free in the map now, or born in the writer and removed by it:
    // nothing reaches them, and their cached bytes are dropped, never written
    // back (docs/raw-device-design.md, R6). The store reuses them at once, so
    // this is no stronger than a reuse.
    virtual void forget_blocks(Span<const AllocationMetadataT>) {}
    virtual void hold_blocks(Span<const AllocationMetadataT>, bool) {}

    // AUTO's answer: a raw partition trims, a file does not (R3).
    virtual bool trims_by_default() const { return false; }

    // Discards the runs ([begin, end) in 4 KiB blocks) and waits for them
    // all (D4). The default device can't tell its medium: nothing.
    virtual Expected<void> discard_runs(Span<const std::pair<uint64_t, uint64_t>>) { return {}; }

    // A pass over the head's free runs of at least `min_run` bytes, the ones
    // the last pass found not discarded again (D1-D4). The bytes discarded.
    // The pass reads the head's allocation map: a read error is its result
    // too, not an exception (a commit runs it after the snapshot is
    // attached, where nothing may throw).
    Expected<uint64_t> trim_pass(uint64_t min_run)
    {
        auto run = catch_as_error([&] { return trim_pass_unchecked(min_run); });
        if (!run) {
            return std::unexpected(std::move(run.error()));
        }
        return std::move(*run);
    }

    Expected<uint64_t> trim_pass_unchecked(uint64_t min_run)
    {
        CDescrPtr head;
        {
            LockGuard lock(history_mutex_);
            head = history_tree_.head();
        }
        if (!head) {
            return uint64_t{};
        }
        const uint64_t min_blocks = std::max<uint64_t>(1, div_up(min_run, BASIC_BLOCK_SIZE));

        // Free in the head's map, or held by the pool (set in the map, but
        // reached by nothing and written before it is read): D1.
        auto runs = do_open_readonly(head)->free_runs(1);
        allocation_pool_.for_each([&](const AllocationMetadataT& alc) {
            runs.emplace_back(alc.position(), alc.limit());
        });
        std::sort(runs.begin(), runs.end());
        {
            std::vector<std::pair<uint64_t, uint64_t>> merged;
            for (const auto& r: runs) {
                if (!merged.empty() && merged.back().second >= r.first) {
                    merged.back().second = std::max(merged.back().second, r.second);
                }
                else {
                    merged.push_back(r);
                }
            }
            std::erase_if(merged, [&](const auto& r) { return r.second - r.first < min_blocks; });
            runs = std::move(merged);
        }


        // What the last pass did not discard: each run less the last runs
        // (both sorted and disjoint).
        std::vector<std::pair<uint64_t, uint64_t>> todo;
        uint64_t bytes{};
        auto t = trimmed_.begin();
        for (const auto& run: runs)
        {
            uint64_t from = run.first;
            while (t != trimmed_.end() && t->second <= from) {
                ++t;
            }
            for (auto u = t; u != trimmed_.end() && u->first < run.second; ++u) {
                if (u->first > from) {
                    todo.emplace_back(from, u->first);
                }
                from = std::max(from, u->second);
            }
            if (from < run.second) {
                todo.emplace_back(from, run.second);
            }
        }
        for (const auto& r: todo) {
            bytes += (r.second - r.first) * BASIC_BLOCK_SIZE;
        }
        freed_since_trim_ = 0;
        if (!todo.empty()) {
            LOGOS_TRY_VOID(discard_runs(Span<const std::pair<uint64_t, uint64_t>>(todo.data(), todo.size())));
        }
        trimmed_ = std::move(runs);
        return bytes;
    }

    void set_pool_refill_limit(uint64_t extra_blocks) override {
        LockGuard lock(writer_mutex_);
        pool_refill_limit_ = extra_blocks;
    }

    uint64_t pool_refill_limit() const {
        return pool_refill_limit_;
    }

    SWMRStoreBase() {
        store_params_ = writ_ok(logos::writ::WritCtr::make(), "store parameters");

        // ER3: a history entry's position (in 4K blocks) is past the header
        // slots and inside the store (0 or 1 loaded a header slot as a
        // snapshot's superblock; one past the file was the device's
        // INVALID_ARGUMENT, a huge one wrapped).
        history_tree_.set_superblock_fn([&](uint64_t file_pos){
            if (MMA_UNLIKELY(file_pos < HEADER_SIZE / BASIC_BLOCK_SIZE ||
                             file_pos >= this->buffer_size() / BASIC_BLOCK_SIZE)) {
                throw_error(make_error(ErrorCode::CORRUPT_DATA,
                    "A history entry's superblock is at {} (4K blocks): outside of the store of {} bytes",
                    file_pos, this->buffer_size()));
            }
            return this->get_superblock(file_pos * BASIC_BLOCK_SIZE);
        });
        history_tree_.set_mutex(&history_mutex_);
    }

    // A writer's record of the blocks it allocates (born_), kept between
    // writers: its capacity, not a heap allocation per writer.
    ArenaBuffer<AllocationMetadataT> spare_born_;
    ArenaBuffer<AllocationMetadataT> take_born_buffer() noexcept {
        return std::move(spare_born_);
    }
    void return_born_buffer(ArenaBuffer<AllocationMetadataT>&& buffer) noexcept {
        buffer.clear();
        spare_born_ = std::move(buffer);
    }

    auto& allocation_pool()  {
        return allocation_pool_;
    }

    auto& history_tree()  {
        return history_tree_;
    }

    auto& history_mutex()  {
        return history_mutex_;
    }

    uint64_t cp_allocation_threshold() const override {
        LockGuard lock(history_mutex_);
        return cp_allocation_threshold_;
    }

    uint64_t cp_snapshot_threshold() const override {
        LockGuard lock(history_mutex_);
        return cp_snapshots_threshold_;
    }

    uint64_t set_cp_allocation_threshold(uint64_t value) override {
        LockGuard lock(history_mutex_);
        auto tmp = cp_allocation_threshold_;
        cp_allocation_threshold_ = value;
        return tmp;
    }

    uint64_t set_cp_snapshot_threshold(uint64_t value) override {
        LockGuard lock(history_mutex_);
        auto tmp = cp_snapshots_threshold_;
        cp_snapshots_threshold_ = value;
        return tmp;
    }

    int64_t cp_timeout() const override {
        LockGuard lock(history_mutex_);
        return cp_timeout_;
    }

    int64_t set_cp_timeout(int64_t value) override
    {
        LockGuard lock(history_mutex_);
        auto tmp = cp_timeout_;
        cp_timeout_ = value;
        return tmp;
    }

    virtual void close() override = 0;

    virtual void flush_data(bool async = false) = 0;
    virtual void flush_header(bool async = false) = 0;

    virtual void check_if_open() = 0;

    virtual SWMRReadOnlySnapshotPtr do_open_readonly(CDescrPtr snapshot_descr) = 0;
    virtual SWMRWritableSnapshotPtr do_create_writable(
            CDescrPtr consistency_point,
            CDescrPtr head,
            CDescrPtr parent,
            CDescrPtr snapshot_descr
    ) = 0;

    virtual SWMRWritableSnapshotPtr do_open_writable(
            CDescrPtr snapshot_descr,
            RemovingBlockConsumerFn fn, bool force = false) = 0;

    virtual SWMRWritableSnapshotPtr do_create_writable_for_init(CDescrPtr snapshot_descr) = 0;
    virtual SharedPtr<SWMRStoreBase<Profile>> self_ptr()  = 0;
    virtual void store_superblock(SuperblockT* superblock, uint64_t sb_slot) = 0;

    // A rollback after prepare() wrote a consistency point's header: the
    // slot is made unusable (and flushed) before anything can reuse the
    // rolled-back snapshot's blocks, so a crash opens the store at the
    // consistency point before it, which the allocator still protects.
    virtual void invalidate_header_slot(uint64_t sb_slot) = 0;
    virtual SharedSBPtr<SuperblockT> get_superblock(uint64_t file_pos) = 0;
    // A private copy of a superblock: a header slot's bytes to be (A5).
    virtual SharedSBPtr<SuperblockT> copy_superblock(const SuperblockT* superblock) = 0;
    virtual SharedSBPtr<CounterBlockT> get_counter_block(uint64_t file_pos) = 0;
    // A counter block about to be written whole: not read first.
    virtual SharedSBPtr<CounterBlockT> new_counter_block(uint64_t file_pos) = 0;
    virtual uint64_t buffer_size() = 0;

    virtual void do_flush() = 0;

    virtual ReadOnlySnapshotPtr flush(FlushType ft) override
    {
        LockGuard lock(writer_mutex_);
        check_if_open();
        throw_if_read_only();

        bool clean;
        {
            LockGuard rlock(history_mutex_);
            clean = history_tree_.is_clean();
        }

        if (!clean)
        {
            auto ii = create_system_snapshot();
            ::memoria::store::internal::commit(ii, ConsistencyPoint::YES);
            return DynamicPointerCast<ISWMRStoreReadOnlySnapshot<ApiProfileT>>(ii);
        }
        else {
            return ReadOnlySnapshotPtr{};
        }
    }

    // CC1 (docs/msqld-concurrency-design.md): the last commit made durable
    // without the writer's lock, an open writer staying open. It writes
    // what a consistency point at that commit would have: the dirty blocks
    // and a barrier, the head's superblock with the next consistency point
    // sequence and the eviction queue's committed entries, into the next
    // header slot. False: the head is a consistency point already. Waits
    // while a writer prepares (to its commit or rollback). QUEUE only: in
    // COUNTERS mode the frees deferred to a consistency point are done by
    // a commit that makes one.
    bool flush_head()
    {
        check_if_open();
        throw_if_read_only();
        if (MMA_UNLIKELY(!is_queue_mode())) {
            throw_error(make_error(ErrorCode::UNSUPPORTED,
                "flush_head() is of a store with QUEUE reclamation; flush() makes a consistency point here"));
        }
        auto head_is_cp = [&] {
            LockGuard lock(history_mutex_);
            auto head = history_tree_.head();
            return !head || head == history_tree_.consistency_point1();
        };
        if (head_is_cp()) {
            return false;
        }
        {
            std::unique_lock lk(cp_wait_mutex_);
            cp_wait_cv_.wait(lk, [&]{ return !writer_preparing_ && !head_flushing_; });
            head_flushing_ = true;
        }
        struct Done {
            SWMRStoreBase& s;
            ~Done() {
                {
                    std::lock_guard lk(s.cp_wait_mutex_);
                    s.head_flushing_ = false;
                }
                s.cp_wait_cv_.notify_all();
            }
        } done{*this};

        CDescrPtr head, cp1;
        {
            LockGuard lock(history_mutex_);
            head = history_tree_.head();
            cp1 = history_tree_.consistency_point1();
        }
        if (!head || head == cp1) {
            return false;
        }
        if (MMA_UNLIKELY(!writer_refusal_.empty())) {
            throw_error(make_error(ErrorCode::CONFLICT, "The store takes no writers: {}", writer_refusal_));
        }

        try {
            auto sb = get_superblock(head->superblock_ptr());
            SequenceID seq = sb->consistency_point_sequence_id();
            if (cp1) {
                auto cp_sb = get_superblock(cp1->superblock_ptr());
                seq = std::max(seq, cp_sb->consistency_point_sequence_id());
            }
            sb->set_consistency_point_sequence_id(seq + 1);
            head->refresh_descriptor(sb.get());

            const uint64_t sb_slot = sb->consistency_point_sequence_id() % 2;
            store_committed_evictions(sb.get(), sb_slot);
            sb->set_clean_status();
            sb->build_superblock_description();
            sb.flush();

            flush_data();

            auto sb0 = copy_superblock(sb.get());
            sb0->set_metadata_doc(store_params_);
            store_superblock(sb0.get(), sb_slot);

            flush_header();
        }
        catch (const std::exception& ex) {
            // The header may or may not have landed: the blocks the
            // writers would reuse now may be the ones it reaches.
            refuse_writers(fmt::format("a consistency point of the head failed ({}); open the store again", ex.what()));
            throw;
        }

        // The blocks committed up to the head are durable: none is young.
        born_since_cp_.clear();
        {
            LockGuard lock(history_mutex_);
            history_tree_.make_consistency_point(head);
            if (reader_hub_) {
                reader_hub_->publish(OLTPReaderHub::Head{head->sequence_id(), head->superblock_ptr(), buffer_size()});
            }
        }
        return true;
    }

    // CC1: a writer's prepare waits for a flush_head() running and holds
    // the next one off until its commit or rollback.
    void begin_preparing()
    {
        std::unique_lock lk(cp_wait_mutex_);
        cp_wait_cv_.wait(lk, [&]{ return !head_flushing_; });
        writer_preparing_ = true;
    }

    void end_preparing() noexcept
    {
        {
            std::lock_guard lk(cp_wait_mutex_);
            writer_preparing_ = false;
        }
        cp_wait_cv_.notify_all();
    }

    // The sequence of the last consistency point: a writer's prepare
    // starts its superblock's from it.
    SequenceID last_cp_sequence()
    {
        CDescrPtr cp1;
        {
            LockGuard lock(history_mutex_);
            cp1 = history_tree_.consistency_point1();
        }
        return cp1 ? get_superblock(cp1->superblock_ptr())->consistency_point_sequence_id() : 0;
    }

    CDescrPtr last_consistency_point()
    {
        LockGuard lock(history_mutex_);
        return history_tree_.consistency_point1();
    }

    virtual Optional<std::vector<SnapshotID>> snapshots(U8StringView branch) override
    {
        using ResultT = Optional<std::vector<SnapshotID>>;

        check_if_open();
        LockGuard lock(history_mutex_);

        auto head_opt = history_tree_.get_branch_head(branch);
        if (head_opt)
        {
            std::vector<SnapshotID> snapshots;

            CDescrPtr node = head_opt.get();
            while (node) {
                snapshots.push_back(node->snapshot_id());
                node = node->parent();
            }

            return ResultT{snapshots};
        }
        else {
            return ResultT{};
        }
    }

    virtual Optional<SnapshotID> parent(const SnapshotID& snapshot_id) override
    {
        using ResultT = Optional<SnapshotID>;

        check_if_open();
        LockGuard lock(history_mutex_);

        auto descr_opt = history_tree_.get(snapshot_id);
        if (descr_opt)
        {
            CDescrPtr descr = descr_opt.get();
            if (descr->parent()) {
                return ResultT{descr->parent()->snapshot_id()};
            }
            else {
                return ResultT{};
            }
        }
        else {
            return ResultT{};
        }
    }

    virtual Optional<bool> is_transient(const SnapshotID& snapshot_id) override
    {
        using ResultT = Optional<bool>;

        check_if_open();
        LockGuard lock(history_mutex_);

        auto descr_opt = history_tree_.get(snapshot_id);
        if (descr_opt)
        {
            CDescrPtr descr = descr_opt.get();
            return ResultT{descr->is_transient()};
        }
        else {
            return ResultT{};
        }
    }

    virtual Optional<bool> is_system_snapshot(const SnapshotID& snapshot_id) override
    {
        using ResultT = Optional<bool>;

        check_if_open();
        LockGuard lock(history_mutex_);

        auto descr_opt = history_tree_.get(snapshot_id);
        if (descr_opt)
        {
            CDescrPtr descr = descr_opt.get();
            return ResultT{descr->is_system_snapshot()};
        }
        else {
            return ResultT{};
        }
    }


    virtual Optional<std::vector<SnapshotID>> children(const SnapshotID& snapshot_id) override
    {
        using ResultT = Optional<std::vector<SnapshotID>>;

        check_if_open();
        LockGuard lock(history_mutex_);

        auto descr_opt = history_tree_.get(snapshot_id);
        if (descr_opt)
        {
            std::vector<SnapshotID> snapshots;

            for (auto chl: descr_opt.get()->children()) {
                snapshots.push_back(chl->snapshot_id());
            }

            return ResultT{snapshots};
        }
        else {
            return ResultT{};
        }
    }

    virtual ReadOnlySnapshotPtr open(const SnapshotID& snapshot_id, bool open_transient_snapshots) override
    {
        check_if_open();
        if (!open_transient_snapshots) {
            return open_persistent(snapshot_id);
        }
        else
        {
            // ST6: no writer's mutex (it is held from begin() to the commit:
            // a reader fiber waited for the whole transaction). The checks
            // run before the open and again after it, as the open may
            // suspend on I/O while a writer prepares; once open, the reader
            // is a use the writer sees.
            auto snapshot = [&]{
                LockGuard rlock(history_mutex_);
                return history_tree_.get(snapshot_id);
            }();

            if (!snapshot) {
                throw_error(make_error(ErrorCode::NOT_FOUND, "Can't find snapshot {}", snapshot_id));
            }

            check_transient_readable(snapshot.get(), snapshot_id);
            auto ro = open_readonly(snapshot.get());
            check_transient_readable(snapshot.get(), snapshot_id);
            return ro;
        }
    }

    void check_transient_readable(const SnapshotDescriptorT* snapshot, const SnapshotID& snapshot_id)
    {
        if (is_queue_mode())
        {
            LockGuard rlock(history_mutex_);
            // A prepared writer has released young entries through
            // young_releasing_through_ (its commit makes it released).
            if (snapshot->sequence_id() < history_tree_.oldest_live_sequence() ||
                snapshot->sequence_id() < young_released_through_ ||
                snapshot->sequence_id() < young_releasing_through_) {
                throw_error(make_error(ErrorCode::CONFLICT, 
                    "Snapshot {} is no longer readable: the OLTP store frees what only older snapshots reach",
                    snapshot_id
                ));
            }
        }

        // Evicted by a prepared writer: its blocks are free already (the
        // commit removes it from the history).
        if (snapshot->is_evicting()) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} is being evicted by the writer's commit", snapshot_id));
        }
    }



    ReadOnlySnapshotPtr open_persistent(const SnapshotID& snapshot_id)
    {
        auto snapshot = [&]{
            LockGuard lock(history_mutex_);
            return history_tree_.get(snapshot_id);
        }();

        if (snapshot)
        {
            if (!snapshot.get()->is_transient()) {
                return open_readonly(snapshot.get());
            }
            else {
                throw_error(make_error(ErrorCode::CONFLICT, "Requested snapshot {} is not persistent", snapshot_id));
            }
        }
        else {
            throw_error(make_error(ErrorCode::NOT_FOUND, "Can't find snapshot {}", snapshot_id));
        }
    }



    virtual ReadOnlySnapshotPtr open() override {
        return open("main");
    }


    virtual ReadOnlySnapshotPtr open(U8StringView branch) override
    {
        check_if_open();

        auto descr = get_branch_head_read_sync(branch);

        if (descr) {
            return do_open_readonly(descr.get());
        }
        else {
            throw_error(make_error(ErrorCode::NOT_FOUND, "Branch '{}' is not found", branch));
        }
    }

    virtual std::vector<U8String> branches() override
    {
        check_if_open();
        LockGuard lock(history_mutex_);
        return history_tree_.branch_names();
    }

    virtual int64_t count_volatile_snapshots() override {
        LockGuard lock(history_mutex_);
        return history_tree_.count_volatile_snapshots();
    }

    // The writers (docs/write-transactions.md: write()'s, through
    // WriterAccess; this class's own begin() and branch_from() for the
    // store's code).
    WritableSnapshotPtr begin_writer() override { return begin(); }
    WritableSnapshotPtr begin_writer(U8StringView branch) override { return begin(branch); }
    WritableSnapshotPtr branch_from_writer(U8StringView source, U8StringView branch_name) override {
        return branch_from(source, branch_name);
    }
    WritableSnapshotPtr branch_from_writer(const SnapshotID& snapshot_id, U8StringView branch_name) override {
        return branch_from(snapshot_id, branch_name);
    }

    WritableSnapshotPtr begin() {
        return begin("main");
    }


    // Continues the branch from its head. A branch that does not exist yet
    // starts from main's head.
    WritableSnapshotPtr begin(U8StringView branch)
    {
        check_if_open();

        if (MMA_UNLIKELY(is_queue_mode() && branch != U8StringView("main"))) {
            throw_error(make_error(ErrorCode::UNSUPPORTED,
                "An OLTP store (QUEUE reclamation) has one branch, 'main': can't begin '{}'", branch));
        }

        return branch_from_impl(branch, branch, true);
    }

    CDescrPtr create_snapshot_descriptor(U8StringView branch_name)
    {
        auto snapshot_descriptor = history_tree_.new_snapshot_descriptor(branch_name);

        snapshot_descriptor->set_start_time(getTimeInMillis());

        {
            LockGuard lock(history_mutex_);
            snapshot_descriptor->set_allocated_basic_blocks_threshold(cp_allocation_threshold_);
            snapshot_descriptor->set_snapshots_threshold(cp_snapshots_threshold_);
            snapshot_descriptor->set_cp_timeout(cp_timeout_);
        }

        return snapshot_descriptor;
    }

    // A writer of branch_name from `from`: a branch that exists continues
    // from its head only (another start would give it two heads), and an
    // OLTP store has one branch.
    // A snapshot's superblock holds its branch's name in its metadata
    // (SWMRSuperblock::METADATA_SIZE, 1536 bytes, with the rest).
    static constexpr size_t MAX_BRANCH_NAME_BYTES = 1024;

    void check_branch_start(U8StringView branch_name, const CDescrPtr& from)
    {
        if (MMA_UNLIKELY(branch_name.size() > MAX_BRANCH_NAME_BYTES || branch_name.size() == 0)) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "branch_from: a branch name is 1 to {} bytes; this one has {}",
                MAX_BRANCH_NAME_BYTES, branch_name.size()));
        }
        CDescrPtr head;
        {
            LockGuard lock(history_mutex_);
            if (auto h = history_tree_.get_branch_head(branch_name)) {
                head = h.get();
            }
        }
        if (MMA_UNLIKELY(is_queue_mode() && !(head && head == from))) {
            throw_error(make_error(ErrorCode::UNSUPPORTED, "This store (QUEUE reclamation) has one branch, 'main'"));
        }
        if (MMA_UNLIKELY(head && head != from)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "branch_from: branch '{}' exists; begin('{}') continues it", branch_name, branch_name));
        }
    }

    void check_no_writers()
    {
        if (MMA_UNLIKELY(active_writer_)) {
            writer_mutex_.unlock();
            if (writer_owner_ == store::ExecutionId::current()) {
                // W4: a write() inside a write() of the same store.
                throw_error(make_error(ErrorCode::CONFLICT, "A write transaction of this store is already running on this fiber"));
            }
            throw_error(make_error(ErrorCode::CONFLICT, "Another writer snapshot is still active. Commit/rollback it first."));
        }
        if (MMA_UNLIKELY(!writer_refusal_.empty())) {
            writer_mutex_.unlock();
            throw_error(make_error(ErrorCode::CONFLICT, "The store takes no writers: {}", writer_refusal_));
        }
        active_writer_ = 1;
        writer_owner_ = store::ExecutionId::current();
    }


    // A writer made without the lock (the store's creation, its own
    // maintenance writers) has no owner to check.
    bool is_writer_owner() const noexcept {
        return !active_writer_ || writer_owner_ == store::ExecutionId::current();
    }

    // A rolled-back consistency point's header could not be invalidated: on
    // disk it may be the last one, and a commit now would reuse the blocks
    // it reaches. No writer runs until the store is opened again (an open
    // finds the consistency points as they are); readers go on.
    void refuse_writers(std::string reason) noexcept {
        writer_refusal_ = std::move(reason);
    }

    // Releases the writer lock taken by check_no_writers(). A writable
    // snapshot releases it when it is committed, rolled back or destroyed,
    // and the creation paths release it when creating the snapshot fails,
    // so a second release is a no-op.
    std::string writer_refusal_;

    void unlock_writer()
    {
        if (active_writer_) {
            active_writer_ = 0;
            writer_owner_ = store::ExecutionId{};
            writer_mutex_.adopt();
            writer_mutex_.unlock();
        }
    }

    // ST1: the writer lock is the writer snapshot's, not the fiber's that
    // began it: prepare(), commit() and rollback() on another fiber (a
    // writer handed over, or dropped there) take it over first (an unlock
    // by a context that did not own it panicked).
    void adopt_writer() noexcept
    {
        if (active_writer_) {
            writer_owner_ = store::ExecutionId::current();
            writer_mutex_.adopt();
        }
    }

    WritableSnapshotPtr branch_from(U8StringView source, U8StringView branch_name) {
        return branch_from_impl(source, branch_name, false);
    }

    // or_main: begin(branch): the branch continued, or started from main's
    // head when it has none. Decided under the writer's mutex (decided
    // before, another fiber's writer that made or removed the branch
    // meanwhile failed it with CONFLICT or NOT_FOUND).
    WritableSnapshotPtr branch_from_impl(U8StringView source, U8StringView branch_name, bool or_main)
    {
        check_if_open();
        throw_if_read_only();

        writer_mutex_.lock();

        check_no_writers();

        try {
            auto descr = get_branch_head_read_sync(source);
            if (!descr && or_main) {
                descr = get_branch_head_read_sync("main");
            }
            if (descr)
            {
                check_branch_start(branch_name, descr);
                CDescrPtr snapshot_descriptor = create_snapshot_descriptor(branch_name);

                SWMRWritableSnapshotPtr ptr = do_create_writable(
                            history_tree_.consistency_point1(),
                            history_tree_.head(),
                            descr,
                            std::move(snapshot_descriptor)
                );



                ptr->finish_snapshot_opening();
                return ptr;
            }
            else {
                throw_error(make_error(ErrorCode::NOT_FOUND, "Requested branch '{}' does not exist", source));
            }
        }
        catch (...) {
            unlock_writer();
            throw;
        }
    }

    WritableSnapshotPtr branch_from(const SnapshotID& snapshot_id, U8StringView branch_name)
    {
        check_if_open();
        throw_if_read_only();

        writer_mutex_.lock();
        check_no_writers();

        try {
            auto descr = [&]{
                LockGuard lock(history_mutex_);
                return history_tree_.get(snapshot_id);
            }();

            if (descr)
            {
                check_branch_start(branch_name, descr.get());
                if (!descr.get()->is_transient())
                {
                    CDescrPtr snapshot_descriptor = create_snapshot_descriptor(branch_name);

                    SWMRWritableSnapshotPtr ptr = do_create_writable(
                                history_tree_.consistency_point1(),
                                history_tree_.head(),
                                descr,
                                std::move(snapshot_descriptor)
                    );
                    ptr->finish_snapshot_opening();
                    return ptr;
                }
                else {
                    throw_error(make_error(ErrorCode::CONFLICT, "Requested snapshot '{}' is not persistent", snapshot_id));
                }
            }
            else {
                throw_error(make_error(ErrorCode::NOT_FOUND, "Requested snapshot '{}' does not exist", snapshot_id));
            }
        }
        catch (...) {
            unlock_writer();
            throw;
        }
    }


    // FIXME: needed only for flush
    WritableSnapshotPtr create_system_snapshot()
    {
        check_if_open();
        throw_if_read_only();

        writer_mutex_.lock();

        check_no_writers();

        try {
            LockGuard lock(history_mutex_);

            U8String last_branch = history_tree_.head()->branch();
            CDescrPtr snapshot_descriptor = create_snapshot_descriptor(last_branch);
            snapshot_descriptor->set_system_snapshot(true);

            SWMRWritableSnapshotPtr ptr = do_create_writable(
                        history_tree_.consistency_point1(),
                        history_tree_.head(),
                        history_tree_.head(),
                        std::move(snapshot_descriptor)
            );

            ptr->finish_snapshot_opening();
            return ptr;
        }
        catch (...) {
            unlock_writer();
            throw;
        }
    }



    virtual void do_prepare(
            CDescrPtr snapshot_descriptor,
            ConsistencyPoint cp,
            bool do_consistency_point,
            SharedSBPtr<SuperblockT> sb,
            WritableSnapshotT* snapshot
    )
    {
        if (do_consistency_point)
        {
            sb->inc_consistency_point_sequence_id();
            snapshot_descriptor->refresh_descriptor(sb.get());

            if (is_queue_mode())
            {
                // No counters: the queue's entries left unreleased are all
                // a restart needs besides the trees.
                store_evictions(sb.get(), snapshot, sb->consistency_point_sequence_id() % 2);
                sb->set_clean_status();
            }
            else if (cp == ConsistencyPoint::FULL)
            {
                // The snapshot's own counter changes are applied to the
                // store's counters only by do_commit(), and a rollback after
                // prepare() must not see them. The counters stored here are
                // the ones of this snapshot, so they include its changes.
                SWMRBlockCounters<Profile> counters = block_counters_;
                for (const auto& entry: snapshot->counters()) {
                    counters.apply(entry.first, entry.second.value);
                }

                store_counters(sb.get(), counters, sb->consistency_point_sequence_id() % 2);
                sb->set_clean_status();
            }

            sb->build_superblock_description();

            flush_data();

            // The slot gets the snapshot's superblock with the store's
            // metadata: one write.
            auto sb_slot = sb->consistency_point_sequence_id() % 2;
            auto sb0 = copy_superblock(sb.get());

            sb0->set_metadata_doc(store_params_);
            store_superblock(sb0.get(), sb_slot);

            flush_header();
        }
        else {
            sb->build_superblock_description();
        }
    }

    // The runs the last trim pass discarded less what a commit wrote in
    // them: a run reused and freed again is discarded again (it was
    // skipped by every later pass). A run it touches is dropped whole.
    void untrim(Span<const AllocationMetadataT> written)
    {
        if (trimmed_.empty() || written.size() == 0) {
            return;
        }
        std::vector<std::pair<uint64_t, uint64_t>> spans;
        spans.reserve(written.size());
        for (const auto& alc: written) {
            spans.emplace_back(alc.position(), alc.limit());
        }
        std::sort(spans.begin(), spans.end());
        std::erase_if(trimmed_, [&](const auto& run) {
            auto it = std::lower_bound(spans.begin(), spans.end(), std::make_pair(run.first, uint64_t{0}));
            if (it != spans.end() && it->first < run.second) {
                return true;
            }
            return it != spans.begin() && std::prev(it)->second > run.first;
        });
    }

    virtual void do_commit(
        CDescrPtr snapshot_descriptor,
        bool do_consistency_point,
        WritableSnapshotT* snapshot
    )
    {
        untrim(snapshot->born().span());

        if (is_queue_mode())
        {
            evc_queue_.erase(evc_queue_.begin(), evc_queue_.begin() + snapshot->evc_released());
            if (snapshot->evc_queued().size() > 0) {
                evc_queue_.push_back(EvictionEntry{
                    snapshot->sequence_id(), std::move(snapshot->evc_queued())
                });
            }
            if (snapshot->evc_young_released() > 0) {
                evc_young_.erase(evc_young_.begin(), evc_young_.begin() + snapshot->evc_young_released());
                young_released_through_ = std::max(young_released_through_, young_releasing_through_);
            }
            // A consistency point's blocks are reached by its header: none
            // is young after it.
            if (do_consistency_point) {
                born_since_cp_.clear();
            }
            else {
                for (const auto& alc: snapshot->born().span()) {
                    born_since_cp_.insert(alc.raw_data());
                }
                // The young it released and queued are gone from the head.
                for (const auto& alc: snapshot->evc_young_queued().span()) {
                    born_since_cp_.erase(alc.raw_data());
                }
            }
            if (snapshot->evc_young_queued().size() > 0) {
                evc_young_.push_back(EvictionEntry{
                    snapshot->sequence_id(), std::move(snapshot->evc_young_queued()), snapshot->young_after()
                });
            }
        }
        else {
            for (const auto& entry: snapshot->counters()) {
                block_counters_.apply(entry.first, entry.second.value);
            }
        }

        {
            LockGuard lock(history_mutex_);

            // We need to cleanup eviction queue before attaching the new snapshot
            // to the history tree. Because attaching may add a new entry to
            // the queue.
            cleanup_eviction_queue();

            // QUEUE keeps CP2 as SWMR does (CL2): its blocks wait in the
            // eviction queue until a newer consistency point retires it.
            history_tree_.attach_snapshot(snapshot_descriptor, do_consistency_point);
            // A consistency point is durable (do_prepare()): the read
            // contexts may open it (P3.1).
            if (do_consistency_point && reader_hub_) {
                const OLTPReaderHub::Head head{
                    snapshot_descriptor->sequence_id(), snapshot_descriptor->superblock_ptr(), buffer_size()
                };
                if (is_queue_mode()) {
                    reader_hub_->publish(head);
                }
                else {
                    // Every branch's head (each durable: the point wrote them).
                    reader_hub_->publish(head, published_branch_heads(head.sequence));
                }
            }

            for (const auto& snapshot_id: snapshot->removing_snapshots())
            {
                auto descr = history_tree_.get(snapshot_id);
                if (descr) {
                    descr->set_transient(true);
                }
            }

            for (const auto& branch_name: snapshot->removing_branches()) {
                history_tree_.remove_branch(branch_name);
            }
        }

        // A consistency point's header is durable (do_prepare()) and no
        // writer runs until unlock_writer(): a pass may discard (D1, D4). A
        // failed discard is a lost hint (D3).
        freed_since_trim_ += snapshot->freed_blocks();
        if (do_consistency_point && trim_enabled() &&
            freed_since_trim_ * BASIC_BLOCK_SIZE >= trim_.after)
        {
            (void)trim_pass(trim_.min_run);
        }

        unlock_writer();
    }

    virtual void do_rollback(CDescrPtr snapshot_descriptor)
    {
        // What the rolled-back prepare marked is not evicted or released.
        {
            LockGuard lock(history_mutex_);
            for (auto& descr: history_tree_.eviction_queue()) {
                descr.set_evicting(false);
            }
        }
        young_releasing_through_ = young_released_through_;
        unlock_writer();
    }


    SharedPtr<ISWMRStoreHistoryView<ApiProfileT>> history_view() override
    {
        check_if_open();

        LockGuard lock(history_mutex_);
        // The history of the head: every commit adds its snapshot to the
        // store-wide history it takes from the head (init_snapshot()). The
        // last consistency point's history lacks the snapshots committed
        // after it without one, and the branch heads may be among them.
        auto head = do_open_readonly(history_tree_.head());

        auto view = MakeShared<SWMRStoreHistoryViewImpl<Profile>>();

        head->for_each_history_entry_batch([&](auto snapshot, auto metas){
            view->load(snapshot, metas);
        });

        for (auto& name: history_tree_.branch_names())
        {
            CDescrPtr head = history_tree_.get_branch_head(name);
            view->load_branch(name, head->snapshot_id());
        }

        view->build_tree();

        return view;
    }

    ReadOnlySnapshotPtr open_readonly(CDescrPtr snapshot_descr) {
        return do_open_readonly(snapshot_descr);
    }


    virtual Optional<SequenceID> check(const CheckResultConsumerFn& consumer) override {
        check_if_open();
        return do_check(consumer, StoreCheckScopeFn<ApiProfileT>{});
    }

    Optional<SequenceID> check_scoped(const CheckResultConsumerFn& consumer, const StoreCheckScopeFn<ApiProfileT>& scope) override {
        check_if_open();
        return do_check(consumer, scope);
    }

    uint64_t basic_block_size() const override {
        return BASIC_BLOCK_SIZE;
    }

    U8String profile_name() const override {
        constexpr std::string_view name = profiles::profile_name<Profile>;
        return U8String(name.data(), name.size());
    }

    Optional<SWMRSuperblockInfo<ApiProfileT>> superblock_info(uint64_t file_pos) override
    {
        check_if_open();
        // Without an addition (file_pos + 4096 wrapped near 2^64).
        const uint64_t size = buffer_size();
        if (file_pos % BASIC_BLOCK_SIZE != 0 || file_pos > size || size - file_pos < BASIC_BLOCK_SIZE) {
            return Optional<SWMRSuperblockInfo<ApiProfileT>>{};
        }

        auto sb = get_superblock(file_pos);
        auto id_text = [](const BlockID& id) -> U8String {
            return id.is_set() ? id.as_any_id().to_u8() : U8String{};
        };

        SWMRSuperblockInfo<ApiProfileT> info;
        info.file_pos = file_pos;
        info.magic_ok = sb->match_magick();
        info.profile_ok = sb->match_profile_hash();
        info.snapshot_id = sb->snapshot_id();
        info.sequence_id = sb->sequence_id();
        info.cp_sequence_id = sb->consistency_point_sequence_id();
        info.clean = sb->is_clean();
        info.version = sb->version();
        info.profile_hash = sb->profile_hash();
        info.file_size = sb->file_size();
        info.superblock_size = sb->superblock_size();
        info.history_root = id_text(sb->history_root_id());
        info.directory_root = id_text(sb->directory_root_id());
        info.allocator_root = id_text(sb->allocator_root_id());
        info.blockmap_root = id_text(sb->blockmap_root_id());
        info.counters_pos = sb->global_block_counters_file_pos();
        info.counters_size = sb->global_block_counters_size();
        info.counters_blocks = sb->global_block_counters_blocks();
        info.reclamation = sb->is_queue_reclamation() ? "QUEUE" : "COUNTERS";
        info.eviction_queue_pos = sb->evc_queue_file_pos();
        info.eviction_queue_size = sb->evc_queue_size();
        info.retired_counters_pos = sb->retired_run(0).pos;
        info.retired_counters_blocks = sb->retired_run(0).blocks;
        info.retired_counters_cp = sb->retired_run(0).cp;
        info.retired_counters2_pos = sb->retired_run(1).pos;
        info.retired_counters2_blocks = sb->retired_run(1).blocks;
        info.retired_counters2_cp = sb->retired_run(1).cp;

        const char* desc = sb->magic_buffer();
        size_t desc_len = 0;
        while (desc_len < SuperblockT::magic_buffer_size() && desc[desc_len]) {
            desc_len++;
        }
        info.description = U8String(std::string(desc, desc_len));

        if (info.magic_ok) {
            try {
                auto text = logos::writ::try_stringify(sb->metadata_doc());
                if (text) {
                    info.metadata = U8String(*text);
                }
                else {
                    info.metadata_error = U8String(text.error());
                }
            }
            catch (const std::exception& ex) {
                info.metadata_error = U8String(std::string(ex.what()));
            }
            catch (...) {
                info.metadata_error = "unreadable metadata";
            }
        }
        else {
            info.metadata_error = "not a superblock: magic numbers mismatch";
        }

        return info;
    }

    std::vector<SnapshotID> expired_snapshots(uint64_t before_us, size_t max) override
    {
        check_if_open();
        LockGuard lock(history_mutex_);
        // A branch's newest snapshot that is no system one (a flush's
        // consistency point over it is the head) is its last commit: kept
        // (G-R4: removed, the branch had no point left and was not listed).
        // A point a branch was made at is kept while the branch is (Neon's:
        // a parent's history at a child's branch point; G-R4: removed, its
        // children went to its parent and the branch's made_at was wrong).
        std::unordered_map<U8String, const SnapshotDescriptorT*> last;
        std::unordered_set<const SnapshotDescriptorT*> bases;
        history_tree_.for_each_snapshot([&](const CDescrPtr& d) {
            if (auto* p = d->parent(); p && p->branch() != d->branch()) bases.insert(p);
            if (d->is_system_snapshot()) return;
            auto& l = last[d->branch()];
            if (!l || l->sequence_id() < d->sequence_id()) l = d.get();
        });
        std::vector<std::pair<uint64_t, SnapshotID>> found;
        history_tree_.for_each_snapshot([&](const CDescrPtr& d) {
            if (!d->is_transient() && d->parent() && d->timestamp() < before_us && !history_tree_.is_branch_head(d.get())
                && !(last.contains(d->branch()) && last[d->branch()] == d.get()) && !bases.contains(d.get())) {
                found.emplace_back(d->timestamp(), d->snapshot_id());
            }
        });
        std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        if (found.size() > max) found.resize(max);
        std::vector<SnapshotID> r;
        r.reserve(found.size());
        for (auto& f: found) r.push_back(f.second);
        return r;
    }

    std::vector<SWMRSnapshotInfo<ApiProfileT>> history_info() override
    {
        check_if_open();
        LockGuard lock(history_mutex_);

        // The head's history container (as history_view() reads it): CP1's
        // lacked the snapshots committed after it, and its flags were stale.
        std::unordered_map<SnapshotID, SWMRSnapshotMetadata<ApiProfileT>> metas;
        if (auto head = history_tree_.head()) {
            auto snp = do_open_readonly(head);
            snp->for_each_history_entry([&](const SnapshotID& id, const SWMRSnapshotMetadata<ApiProfileT>& meta) {
                metas[id] = meta;
            });
        }

        std::vector<SWMRSnapshotInfo<ApiProfileT>> result;
        history_tree_.traverse_tree_preorder([&](CDescrPtr descr) {
            SWMRSnapshotInfo<ApiProfileT> info;
            info.snapshot_id = descr->snapshot_id();
            if (descr->parent()) {
                info.parent_id = descr->parent()->snapshot_id();
            }
            info.branch = descr->branch();
            info.sequence_id = descr->sequence_id();
            info.cp_sequence_id = descr->consistency_point_sequence_id();
            info.superblock_pos = descr->superblock_ptr();
            info.transient = descr->is_transient();
            info.system = descr->is_system_snapshot();

            auto ii = metas.find(info.snapshot_id);
            if (ii != metas.end()) {
                info.has_metadata = true;
                info.flags = ii->second.flags();
                info.timestamp = ii->second.timestamp();
                if (ii->second.has_ttl()) {
                    info.ttl = ii->second.ttl();
                }
            }

            result.push_back(std::move(info));
        });

        return result;
    }

    // The writer's walk over the snapshots its prepare() marked evicting.
    // They are collected under the history mutex and walked without it
    // (ST6: the walk reads blocks; a reader's open() or a descriptor's
    // release waited for it). An evicting descriptor stays in the queue
    // until this writer's commit or rollback, and readers refuse it.
    void for_all_evicting_snapshots(std::function<void (SnapshotDescriptorT*)> fn)
    {
        std::vector<SnapshotDescriptorT*> evicting;
        {
            LockGuard lock(history_mutex_);
            for (auto& descr: history_tree_.eviction_queue()) {
                if (descr.is_evicting()) {
                    evicting.push_back(&descr);
                }
            }
        }
        for (SnapshotDescriptorT* descr: evicting) {
            fn(descr);
        }
    }

    void register_allocation(const AllocationMetadataT& alc)
    {
        if (allocations_) {
            allocations_->append(alc);
        }
    }

protected:

    // The history's snapshots in sequence order, as descriptors: a walk
    // over them (check(), B20; the counters' rebuild) opens one snapshot at
    // a time (it opened them all at once: memory grew with the history, past
    // the cache bound, by the system containers' pinned roots).
    std::vector<CDescrPtr> ordered_snapshot_descriptors()
    {
        std::vector<CDescrPtr> descrs;

        // QUEUE: a snapshot older than the oldest live one may have blocks
        // freed and reused (it is evicted at the next commit).
        const SequenceID oldest = is_queue_mode() ? history_tree_.oldest_live_sequence() : 0;
        history_tree_.traverse_tree_preorder([&](CDescrPtr descr){
            if (descr->sequence_id() >= oldest) {
                descrs.push_back(descr);
            }
        });

        std::sort(descrs.begin(), descrs.end(), [&](const auto& one, const auto& two) -> bool {
            return one->sequence_id() < two->sequence_id();
        });

        return descrs;
    }

    Optional<SequenceID> do_check(const CheckResultConsumerFn& consumer, const StoreCheckScopeFn<ApiProfileT>& scope)
    {
        // FIXME:
        // Writer mutex is needed because we are touching counters here.
        // Need another lightweight method to check the data only without
        // taking writer lock

        LockGuard lock(writer_mutex_);

        try {
            allocations_ = make_lite_allocation_map();
        }
        catch (const std::exception& ex) {
            // The head's allocation map does not load (B20: a finding).
            consumer(CheckSeverity::ERROR, format_u8(
                "The store's allocation map does not load, nothing is checked: {}", ex.what()));
            return Optional<SequenceID>{};
        }
        // Reset however the check ends (an error out of it kept the map).
        struct ResetAllocations {
            SWMRStoreBase* store;
            ~ResetAllocations() noexcept {
                if (store->allocations_) {
                    try { store->allocations_->close(); } catch (...) {}
                    store->allocations_.reset();
                }
            }
        } reset_allocations{this};

        bool complete = true;
        auto snapshots = ordered_snapshot_descriptors();

        if (snapshots.size() > 0)
        {
            SnapshotCheckState<Profile> check_state;

            // B20: damage is a finding. A snapshot that does not open or
            // whose walk fails (a node that does not load) is reported, the
            // others are checked; the store-wide checks, which need every
            // snapshot's blocks, are then skipped (they would report the
            // unwalked blocks).
            for (auto& descr: snapshots)
            {
                try {
                    auto snapshot = do_open_readonly(descr);
                    snapshot->add_superblock(*allocations_.get());
                    if (scope) {
                        SnapshotID snapshot_id = snapshot->snapshot_id();
                        snapshot->check_scoped(consumer, [&](const Optional<CtrID>& ctr_id) {
                            scope(snapshot_id, ctr_id);
                        });
                    }
                    else {
                        snapshot->check(consumer);
                    }
                    snapshot->build_block_refcounters(check_state.counters);
                }
                catch (const std::exception& ex) {
                    complete = false;
                    consumer(CheckSeverity::ERROR, format_u8(
                        "Snapshot {}: the check stopped: {}", descr->snapshot_id(), ex.what()));
                }
            }

            if (scope) {
                scope(Optional<SnapshotID>{}, Optional<CtrID>{});
            }

            if (!complete) {
                consumer(CheckSeverity::ERROR, format_u8(
                    "The block counters, dead IDs, the eviction queue and the allocations are not checked: "
                    "a snapshot could not be walked"));
                return snapshots.back()->sequence_id();
            }

            if (has_block_counters_) {
                check_refcounters(check_state.counters, consumer);
                check_dead_block_ids(consumer);
            }
            if (is_queue_mode()) {
                check_eviction_queue(consumer);
            }
            do_check_allocations(consumer);

            allocations_->close();
            allocations_.reset();
            return snapshots.back()->sequence_id();
        }
        else {
            allocations_->close();
            allocations_.reset();
            return Optional<SequenceID>{};
        }
    }

    // QUEUE (docs/oltp-store-design.md, P3): a block the head reaches has
    // one parent, and the eviction queue holds no block twice and none the
    // head reaches (it would be freed under the head).
    void check_eviction_queue(const CheckResultConsumerFn& consumer)
    {
        auto head = do_open_readonly(history_tree_.head());
        SWMRBlockCounters<Profile> counters;
        head->build_block_refcounters(counters);

        std::unordered_set<uint64_t> reached;
        counters.for_each([&](const BlockID& block_id, uint64_t refs) {
            if (refs != 1) {
                consumer(CheckSeverity::ERROR, format_u8(
                    "Block {} of the head has {} parents in an OLTP store", block_id, refs
                ));
            }
            reached.insert(head->resolve_block_allocation(block_id).raw_data());
        });
        {
            auto head_sb = get_superblock(history_tree_.head()->superblock_ptr());
            reached.insert(AllocationMetadataT::from_ln(
                head_sb->superblock_file_pos() / BASIC_BLOCK_SIZE, 1,
                std::countr_zero(head_sb->superblock_size() / BASIC_BLOCK_SIZE)
            ).raw_data());
        }

        std::unordered_set<uint64_t> queued;
        for (auto* q: {&evc_queue_, &evc_young_})
        for (auto& entry: *q) {
            for (const auto& alc: entry.blocks.span()) {
                if (!queued.insert(alc.raw_data()).second) {
                    consumer(CheckSeverity::ERROR, format_u8(
                        "Block at {} (level {}) is in the eviction queue twice", alc.position(), alc.level()
                    ));
                }
                if (reached.count(alc.raw_data())) {
                    consumer(CheckSeverity::ERROR, format_u8(
                        "Block at {} (level {}) is in the eviction queue under {} and the head reaches it",
                        alc.position(), alc.level(), entry.sequence_id
                    ));
                }
            }
        }

        // R-durable and O7 (docs/oltp-store-design.md): a block the last
        // consistency point reaches, which a crash reopens, is reached by
        // the head or waits in the queue of P3, never in the young entries:
        // they are released before the next consistency point.
        auto cp_descr = history_tree_.consistency_point1();
        if (cp_descr && cp_descr != history_tree_.head())
        {
            std::unordered_set<uint64_t> young;
            for (auto& entry: evc_young_) {
                for (const auto& alc: entry.blocks.span()) {
                    young.insert(alc.raw_data());
                }
            }
            std::unordered_set<uint64_t> old;
            for (auto& entry: evc_queue_) {
                for (const auto& alc: entry.blocks.span()) {
                    old.insert(alc.raw_data());
                }
            }
            auto check_cp_block = [&](const AllocationMetadataT& alc) {
                const uint64_t raw = alc.raw_data();
                if (young.count(raw)) {
                    consumer(CheckSeverity::ERROR, format_u8(
                        "Block at {} (level {}) is reached by the last consistency point and is a young entry",
                        alc.position(), alc.level()
                    ));
                }
                else if (!reached.count(raw) && !old.count(raw)) {
                    consumer(CheckSeverity::ERROR, format_u8(
                        "Block at {} (level {}) is reached by the last consistency point, but neither the head "
                        "reaches it nor the eviction queue holds it", alc.position(), alc.level()
                    ));
                }
            };
            auto cp = do_open_readonly(cp_descr);
            SWMRBlockCounters<Profile> cp_counters;
            cp->build_block_refcounters(cp_counters);
            cp_counters.for_each([&](const BlockID& block_id, uint64_t) {
                check_cp_block(cp->resolve_block_allocation(block_id));
            });
        }
    }

    std::unique_ptr<LiteAllocationMap<ApiProfileT>> make_lite_allocation_map()
    {
        auto ptr = do_open_readonly(history_tree_.head());
        return std::make_unique<LiteAllocationMap<ApiProfileT>>(ptr->allocation_map_size());
    }

    void check_refcounters(const SWMRBlockCounters<Profile>& counters, const CheckResultConsumerFn& consumer)
    {
        block_counters_.diff(counters);

        if (counters.size() != block_counters_.size())
        {
            auto msg = format_u8(
                        "Check failure: mismatched number of counters. Expected: {}, actual: {}",
                        block_counters_.size(),
                        counters.size());

            return consumer(CheckSeverity::ERROR, msg);
        }

        counters.for_each([&](const BlockID& block_id, uint64_t counter) {
            auto res = block_counters_.get(block_id);

            if (res) {
                if (*res != counter) {
                    auto msg = format_u8(
                                "Counter values mismatch for the block ID {}. Expected: {}, actual: {}",
                                block_id,
                                *res,
                                counter);

                    return consumer(CheckSeverity::ERROR, msg);
                }
            }
            else {
                auto msg = format_u8(
                            "Actual counter for the block ID {} is not found in the store's block_counters structure.",
                            block_id
                );

                return consumer(CheckSeverity::ERROR, msg);
            }
        });
    }

    void do_check_allocations(const CheckResultConsumerFn& consumer)
    {
        auto ptr = do_open_readonly(history_tree_.head());

        // The store's size (docs/swmr-file-growth-design.md, G1, G5): the
        // head's map covers its file_size, which lies in the file.
        {
            auto sb = get_superblock(history_tree_.head()->superblock_ptr());
            const uint64_t map_bytes = static_cast<uint64_t>(ptr->allocation_map_size()) * BASIC_BLOCK_SIZE;
            if (map_bytes != sb->file_size()) {
                consumer(CheckSeverity::ERROR, format_u8(
                    "The allocation map covers {} bytes, the head's file_size is {}", map_bytes, sb->file_size()
                ));
            }
            if (sb->file_size() > buffer_size()) {
                consumer(CheckSeverity::ERROR, format_u8(
                    "The head's file_size {} is past the file's end {}", sb->file_size(), buffer_size()
                ));
            }
        }

        ptr->add_system_blocks(*allocations_.get());

        // The frees deferred to the next consistency point: no snapshot
        // uses these blocks, and the head's map keeps them allocated until
        // then (docs/allocation-pool.md, "Frees").
        for (const auto& alc: history_tree_.head()->postponed_deallocations().span()) {
            allocations_->append(alc);
        }

        // QUEUE: the blocks waiting in the eviction queue, the young too.
        for (auto* q: {&evc_queue_, &evc_young_})
        for (auto& entry: *q) {
            for (const auto& alc: entry.blocks.span()) {
                allocations_->append(alc);
            }
        }

        ptr->check_allocation_map(*allocations_.get(), consumer);
    }



    virtual void ref_block_legacy(const BlockID& block_id) override {
        block_counters_.inc(block_id);
    }

    virtual void unref_block_legacy(const BlockID& block_id, const std::function<void ()>& on_zero) override {
        auto zero = block_counters_.dec(block_id);
        if (zero) {
            return on_zero();
        }
    }

    virtual Optional<int64_t> count_refs(const BlockID& block_id) override {
        return block_counters_.get(block_id);
    }


    void cleanup_eviction_queue() {
        history_tree_.cleanup_eviction_queue();
    }

    static bool is_my_block(const uint8_t* mem_block) {
        const SuperblockT* sb0 = ptr_cast<SuperblockT>(mem_block);
        return sb0->match_magick() && sb0->match_profile_hash();
    }

    void throw_if_read_only() {
        if (read_only_) {
            throw_error(make_error(ErrorCode::CONFLICT, "The store is in the read-only mode"));
        }
    }

    bool needs_recovery() const override {
        return needs_recovery_;
    }

    bool has_block_counters() const override {
        return has_block_counters_;
    }

    uint64_t count_refs(const AnyID& block_id) override
    {
        LockGuard lock(writer_mutex_);

        if (!has_block_counters_) {
            throw_error(make_error(ErrorCode::CONFLICT, 
                "Block counters are not available: the store needs recovery and was opened for inspection"
            ));
        }

        BlockID id = cast_to<BlockID>(block_id);
        auto val = block_counters_.get(id);

        if (val) {
            return val.value();
        }
        else {
            return 0;
        }
    }

    InspectCursorPtr<SWMRBlockCounter> inspect_block_counters() override
    {
        check_if_open();
        if (!has_block_counters_) {
            throw_error(make_error(ErrorCode::CONFLICT, 
                "Block counters are not available: the store needs recovery and was opened for inspection"
            ));
        }

        // A copy (M-R17: the cursor's iterators into the live map dangled
        // after close() cleared it, or a commit rehashed it).
        std::vector<SWMRBlockCounter> counters;
        counters.reserve(block_counters_.size());
        for (const auto& [id, counter]: block_counters_) {
            counters.push_back(SWMRBlockCounter{
                .block_id = id.as_any_id().to_u8(),
                .refcount = static_cast<uint64_t>(counter.value)
            });
        }

        class Cursor final: public IInspectCursor<SWMRBlockCounter> {
            std::vector<SWMRBlockCounter> counters_;
            size_t pos_{};
        public:
            explicit Cursor(std::vector<SWMRBlockCounter> counters):
                counters_(std::move(counters))
            {}

            bool next(SWMRBlockCounter& out) override {
                if (pos_ == counters_.size()) {
                    return false;
                }
                out = std::move(counters_[pos_++]);
                return true;
            }
        };

        return std::make_unique<Cursor>(std::move(counters));
    }

    void traverse(SWMRStoreGraphVisitor<ApiProfileT>& visitor) override
    {
        LockGuard lock(history_mutex_);

        using VisitedBlocks = std::unordered_set<BlockID>;
        using CtrType = typename SWMRStoreGraphVisitor<ApiProfileT>::CtrType;

        VisitedBlocks visited_blocks;

        visitor.start_graph();

        std::unordered_set<BlockID> visited_nodes;

        history_tree_.traverse_tree_preorder([&](CDescrPtr snapshot_descr){
            visitor.start_snapshot(snapshot_descr->snapshot_id(), snapshot_descr->sequence_id());

            auto snapshot = do_open_readonly(snapshot_descr);
            auto sb = get_superblock(snapshot_descr->superblock_ptr());

            if (sb->blockmap_root_id().is_set()) {
                snapshot->traverse_ctr_cow_tree(sb->blockmap_root_id(), visited_blocks, visitor, CtrType::BLOCKMAP);
            }

            snapshot->traverse_ctr_cow_tree(sb->allocator_root_id(), visited_blocks, visitor, CtrType::ALLOCATOR);
            snapshot->traverse_ctr_cow_tree(sb->history_root_id(), visited_blocks, visitor, CtrType::HISTORY);
            snapshot->traverse_cow_containers(visited_blocks, visitor);

            visitor.end_snapshot();
        });

        visitor.end_graph();
    }


    uint64_t count_blocks(const BlockID& block_id)
    {
        auto ii = block_counters_.get(block_id);
        return ii ? *ii : 0ull;
    }


    std::vector<typename HistoryTree<Profile>::UpdateOp> prepare_eviction()
    {
        using UpdateOp = typename HistoryTree<Profile>::UpdateOp;

        LockGuard lock(history_mutex_);
        std::vector<UpdateOp> data;

        // A store of branches with read contexts: what they announced or
        // may open stays (RC-L1, docs/sql-branches-design.md 5.0).
        std::vector<uint64_t> keep;
        const bool keeping = reader_hub_ && !is_queue_mode();
        if (keeping) {
            keep = reader_hub_->protected_sequences();
        }
        history_tree_.prepare_eviction([&](const UpdateOp& op){
            data.push_back(op);
        }, keeping ? &keep : nullptr);

        return data;
    }


protected:
    // The block counters live in two areas back to back, one per header slot
    // (format 3, docs/swmr-aio-design.md A10). A CLEAN header vouches for its
    // slot's area, and a consistency point (or close()) writes only the area
    // of the slot its header goes to: the area the other slot's header
    // vouches for stays as it was, whatever a crash tears.
    static uint64_t counters_area_pos(const SuperblockT* superblock, uint64_t sb_slot)
    {
        uint64_t area_blocks = superblock->global_block_counters_blocks() / 2;
        return superblock->global_block_counters_file_pos() + sb_slot * area_blocks * BASIC_BLOCK_SIZE;
    }

    void store_counters(SuperblockT* superblock, const SWMRBlockCounters<Profile>& block_counters, uint64_t sb_slot)
    {
        uint64_t counters_block_pos = counters_area_pos(superblock, sb_slot);
        uint64_t counter_block_size = COUNTER_BLOCK_SIZE;
        // The slot's area ends here: past it is the other slot's area (HS9),
        // or past the run. The sizing keeps the counters inside; a store
        // that breaks it fails the commit rather than tear the other area.
        const uint64_t area_end = counters_block_pos +
            superblock->global_block_counters_blocks() / 2 * BASIC_BLOCK_SIZE;

        SharedSBPtr<CounterBlockT> last;
        for (auto cntr_ii = block_counters.begin(); cntr_ii != block_counters.end();)
        {
            if (MMA_UNLIKELY(counters_block_pos + counter_block_size > area_end)) {
                throw_error(make_error(ErrorCode::INTERNAL,
                    "The block counters ({}) do not fit their area of {} bytes",
                    block_counters.size(), superblock->global_block_counters_blocks() / 2 * BASIC_BLOCK_SIZE));
            }
            if (last) {
                last->set_next_block_pos(counters_block_pos);
                last.flush();
            }

            auto blk = new_counter_block(counters_block_pos);
            blk->init(counter_block_size, superblock->consistency_point_sequence_id());

            while (blk->available() && cntr_ii != block_counters.end())
            {
                blk->add_counter(CounterStorageT{
                    cntr_ii->first,
                    cntr_ii->second.value
                });

                ++cntr_ii;
            }

            counters_block_pos += counter_block_size;
            last = blk;
        }

        if (last) {
            last.flush();
        }

        superblock->set_global_block_counters_size(block_counters.size());
    }



    // QUEUE: the entries of the eviction queue a consistency point leaves,
    // the ones its snapshot did not release and its own, into the counters
    // area of its header slot (as SWMR's counters, A10).
    void store_evictions(SuperblockT* superblock, WritableSnapshotT* snapshot, uint64_t sb_slot)
    {
        store_evictions_of(superblock, sb_slot, [&](auto&& add) {
            for (size_t c = snapshot->evc_released(); c < evc_queue_.size(); c++) {
                for (const auto& alc: evc_queue_[c].blocks.span()) {
                    add(alc);
                }
            }
            for (const auto& alc: snapshot->evc_queued().span()) {
                add(alc);
            }
            // O7: the young entries a commit after the consistency point would
            // release; after an open they are entries like the others.
            for (size_t c = snapshot->evc_young_released(); c < evc_young_.size(); c++) {
                for (const auto& alc: evc_young_[c].blocks.span()) {
                    add(alc);
                }
            }
            for (const auto& alc: snapshot->evc_young_queued().span()) {
                add(alc);
            }
        });
    }

    // CC1: a consistency point of the head (flush_head()): the committed
    // entries, every one (no prepared writer released any).
    void store_committed_evictions(SuperblockT* superblock, uint64_t sb_slot)
    {
        store_evictions_of(superblock, sb_slot, [&](auto&& add) {
            for (auto& e: evc_queue_) {
                for (const auto& alc: e.blocks.span()) {
                    add(alc);
                }
            }
            for (auto& e: evc_young_) {
                for (const auto& alc: e.blocks.span()) {
                    add(alc);
                }
            }
        });
    }

    template <typename EachFn>
    void store_evictions_of(SuperblockT* superblock, uint64_t sb_slot, EachFn&& each)
    {
        const uint64_t start = counters_area_pos(superblock, sb_slot);
        const uint64_t end = start + superblock->global_block_counters_blocks() / 2 * BASIC_BLOCK_SIZE;
        uint64_t pos = start;
        uint64_t size = 0;

        SharedSBPtr<CounterBlockT> last;
        SWMREvictionBlock* blk{};

        auto add = [&](const AllocationMetadataT& alc) {
            if (!blk || !blk->available())
            {
                if (MMA_UNLIKELY(pos + COUNTER_BLOCK_SIZE > end)) {
                    MEMORIA_MAKE_GENERIC_ERROR(
                        "The eviction queue does not fit its area of {} bytes", end - start
                    ).do_throw();
                }

                auto next = new_counter_block(pos);
                if (last) {
                    blk->set_next_block_pos(pos);
                    last.flush();
                }
                last = next;
                blk = ptr_cast<SWMREvictionBlock>(next.get());
                blk->init(COUNTER_BLOCK_SIZE, superblock->consistency_point_sequence_id());
                pos += COUNTER_BLOCK_SIZE;
            }
            blk->add(alc.raw_data());
            size++;
        };

        each(add);

        if (last) {
            last.flush();
        }

        superblock->set_evc_queue(start, size);
    }

    // QUEUE: the entries the consistency point opened left. They are at or
    // before it, so the first commit frees them.
    void load_evictions(const SuperblockT* superblock)
    {
        EvictionEntry entry{superblock->sequence_id(), {}};

        uint64_t pos = superblock->evc_queue_file_pos();
        const uint64_t size = superblock->evc_queue_size();
        const uint64_t slot = superblock->consistency_point_sequence_id() % 2;
        for (uint64_t cnt = 0, visited = 0; cnt < size; visited++)
        {
            check_chain_block(superblock, slot, pos, visited, 1, 1, "An eviction queue");
            auto blk0 = get_counter_block(pos);
            const SWMREvictionBlock* blk = ptr_cast<const SWMREvictionBlock>(blk0.get());
            check_chain_block(superblock, slot, pos, visited, blk->size(),
                              std::min<uint64_t>(blk->capacity(), SWMREvictionBlock::capacity_for(COUNTER_BLOCK_SIZE)),
                              "An eviction queue");
            check_chain_cp(superblock, pos, blk->cp(), "An eviction queue");
            if (MMA_UNLIKELY(blk->size() > size - cnt)) {
                throw_error(make_error(ErrorCode::CORRUPT_DATA,
                    "Eviction queue block at {} has {} entries, {} are left of {}", pos, blk->size(), size - cnt, size
                ));
            }
            for (uint64_t raw: blk->entries()) {
                entry.blocks.push_back(AllocationMetadataT::from_raw(raw));
            }
            cnt += blk->size();
            check_chain_forward(pos, blk->next_block_pos(), cnt < size, "An eviction queue");
            pos = blk->next_block_pos();
        }

        evc_queue_.clear();
        evc_young_.clear();
        if (entry.blocks.size() > 0) {
            evc_queue_.push_back(std::move(entry));
        }
    }

    virtual void prepare_to_close()
    {
        if (read_only_) {
            return;
        }

        // Writers refused (refuse_writers()): nothing more is written; the
        // store reopens at what is on disk, as after a crash.
        if (!this->active_writer_ && writer_refusal_.empty())
        {
            // The store is left clean (its counters stored) by a consistency
            // point of its own, FULL, in the other header slot: a crash that
            // tears its header leaves the last one. (It rewrote the last
            // consistency point's header in place, and a torn write lost
            // that consistency point's commits.)
            bool clean_history;
            {
                LockGuard rlock(history_mutex_);
                clean_history = history_tree_.is_clean();
            }
            bool clean_header = true;
            if (CDescrPtr cp = history_tree_.consistency_point1()) {
                auto sb_slot = cp->consistency_point_sequence_id() % 2;
                clean_header = get_superblock(sb_slot * BASIC_BLOCK_SIZE)->is_clean();
            }
            if (!clean_history || !clean_header) {
                auto snp = create_system_snapshot();
                ::memoria::store::internal::commit(snp, is_queue_mode() ? ConsistencyPoint::YES : ConsistencyPoint::FULL);
            }
            block_counters_.clear();
        }
    }


    // Why a header slot can't be used, or empty when it can: its magic,
    // profile hash, format version and check word.
    static U8String header_slot_problem(const SuperblockT* sb, const char* which)
    {
        if (!sb->match_magick()) {
            return format_u8("{} SWMR store header magick number mismatch: {}, expected {};  {}, expected {}",
                             which, sb->magick1(), SuperblockT::MAGICK1, sb->magick2(), SuperblockT::MAGICK2);
        }
        if (!sb->match_profile_hash()) {
            return format_u8("{} SWMR store header profile hash mismatch: {}, expected {}",
                             which, sb->profile_hash(), SuperblockT::PROFILE_HASH);
        }
        if (!sb->match_version()) {
            return format_u8("{} SWMR store header has format version {}, this build reads version {} only "
                             "(no migration: recreate the store)", which, sb->version(), SuperblockT::VERSION);
        }
        if (!SuperblockT::sealed(Span<const uint8_t>(ptr_cast<const uint8_t>(sb), SuperblockT::SLOT_SIZE))) {
            return format_u8("{} SWMR store header fails its check word (a torn write)", which);
        }
        return U8String{};
    }

    virtual void do_open_store()
    {
        opened_at_ = getTimeInMillis();
        validating_open_ = true;
        struct EndValidation {
            bool& flag;
            ~EndValidation() noexcept { flag = false; }
        } end_validation{validating_open_};

        SharedSBPtr<SuperblockT> sb0 = get_superblock(0);
        SharedSBPtr<SuperblockT> sb1 = get_superblock(BASIC_BLOCK_SIZE);

        // A slot that fails (a write torn by a crash) leaves the other one:
        // the last consistency point but one, or the last.
        U8String problem0 = header_slot_problem(sb0.get(), "First");
        U8String problem1 = header_slot_problem(sb1.get(), "Second");
        if (!problem0.is_empty() && !problem1.is_empty()) {
            // B2: neither slot opens (damaged, or not a store of this kind).
            throw_error(make_error(ErrorCode::CORRUPT_DATA, "{}; {}", problem0, problem1));
        }
        else if (!problem0.is_empty()) {
            sb0 = sb1;
        }
        else if (!problem1.is_empty()) {
            sb1 = sb0;
        }
        bool one_slot = !problem0.is_empty() || !problem1.is_empty();

        // CL2 (docs/msqld-cluster-design.md): the last consistency point
        // dropped, by the open's option or by the decision on a head a
        // two-phase prepare left in doubt. The older slot's point is
        // protected (format 11: SWMR's history keeps CP2, QUEUE's eviction
        // queue releases nothing it reaches), so the store opens there as
        // if the newer header had never been written.
        {
            const bool newer0 = sb0->consistency_point_sequence_id() > sb1->consistency_point_sequence_id();
            SharedSBPtr<SuperblockT>& newer = newer0 ? sb0 : sb1;
            SharedSBPtr<SuperblockT>& older = newer0 ? sb1 : sb0;
            const bool has_older = !one_slot && older->snapshot_id().is_set();
            bool drop = false;
            if (!read_context_ && newer->snapshot_id().is_set() && newer->prepared_mark().is_set()) {
                if (read_only_) {
                    // An inspection presumes the abort: it reads what is surely committed.
                    if (!has_older) {
                        throw_error(make_error(ErrorCode::CONFLICT,
                            "The store's last consistency point is in doubt (a two-phase prepare, transaction {}) "
                            "and there is no consistency point before it to read", newer->prepared_mark()));
                    }
                    drop = true;
                }
                else if (in_doubt_resolver_) {
                    drop = !in_doubt_resolver_(newer->prepared_mark());
                }
                else {
                    throw_error(make_error(ErrorCode::CONFLICT,
                        "The store's last consistency point is in doubt (a two-phase prepare, transaction {}): "
                        "open it with SWMRParams::resolve_in_doubt()", newer->prepared_mark()));
                }
            }
            if (open_rollback_last_cp_ && !read_only_) {
                drop = true;
            }
            if (drop) {
                if (!has_older) {
                    throw_error(make_error(ErrorCode::CONFLICT,
                        "The store has no consistency point before its last one to roll back to"));
                }
                if (!read_only_) {
                    invalidate_header_slot(newer0 ? 0 : 1);
                }
                newer = older;
                one_slot = true;
            }
        }

        if (sb0->snapshot_id().is_null() && sb1->snapshot_id().is_null())
        {
            if (read_only_) {
                MEMORIA_MAKE_GENERIC_ERROR(
                    "The SWMR store was only partially initialized and has no snapshots to inspect"
                ).do_throw();
            }

            // the file was only partially initialized, continue
            // the process with full initialization.
            set_reclamation(sb0->reclamation());
            return init_store();
        }

        // LY5 before any snapshot superblock is read: the header records the
        // consistency point's file size (a cut below a superblock failed
        // with the device's read error).
        {
            const auto& header = sb0->consistency_point_sequence_id() > sb1->consistency_point_sequence_id() ? sb0 : sb1;
            if (header->file_size() > buffer_size()) {
                throw_error(make_error(ErrorCode::CORRUPT_DATA,
                    "The store's file is {} bytes, shorter than the {} bytes its last consistency point records: "
                    "the file has been truncated or copied in part",
                    buffer_size(), header->file_size()));
            }
        }

        CDescrPtr consistency_point1_ptr;
        CDescrPtr consistency_point2_ptr;
        SharedSBPtr<SuperblockT> main_sb;

        if (sb0->consistency_point_sequence_id() > sb1->consistency_point_sequence_id())
        {
            main_sb = sb0;

            consistency_point1_ptr = history_tree_.new_snapshot_descriptor(
                        sb0->superblock_file_pos(),
                        get_superblock(sb0->superblock_file_pos()).get(),
                        ""
            );

            store_params_ = sb0->metadata_doc();

            // QUEUE keeps CP2 as well (CL2: format 11 protects it); a read
            // context its consistency point only.
            // A copy_to() copy's other slot is a stand-in of the same
            // snapshot: one descriptor of a snapshot (two leaked one).
            if (!one_slot && sb1->snapshot_id().is_set() && sb1->snapshot_id() != sb0->snapshot_id() &&
                !(main_sb->is_queue_reclamation() && read_context_))
            {
                consistency_point2_ptr = history_tree_.new_snapshot_descriptor(
                            sb1->superblock_file_pos(),
                            get_superblock(sb1->superblock_file_pos()).get(),
                            ""
                );
            }
        }
        else {
            main_sb = sb1;

            consistency_point1_ptr = history_tree_.new_snapshot_descriptor(
                        sb1->superblock_file_pos(),
                        get_superblock(sb1->superblock_file_pos()).get(),
                        ""
            );

            store_params_ = sb1->metadata_doc();

            // QUEUE keeps CP2 as well (CL2: format 11 protects it); a read
            // context its consistency point only.
            if (!one_slot && sb0->snapshot_id().is_set() && sb0->snapshot_id() != sb1->snapshot_id() &&
                !(main_sb->is_queue_reclamation() && read_context_))
            {
                consistency_point2_ptr = history_tree_.new_snapshot_descriptor(
                            sb0->superblock_file_pos(),
                            get_superblock(sb0->superblock_file_pos()).get(),
                            ""
                );
            }
        }

        auto cp1_sb = get_superblock(consistency_point1_ptr->superblock_ptr());

        // The consistency point's blocks lie below its file_size: a file
        // cut shorter (copied in part, truncated) has lost some of them, and
        // a growth would fill them with zeros (G1, G5).
        if (cp1_sb->file_size() > buffer_size()) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "The store's file is {} bytes, shorter than the {} bytes its last consistency point records: "
                "the file has been truncated or copied in part",
                buffer_size(), cp1_sb->file_size()));
        }

        // A read context of a store of branches (docs/sql-branches-design.md
        // 5.0): as QUEUE's, the consistency point only; it follows the heads
        // the writer publishes and reads no counters (their area is the
        // writer's, rewritten at its points).
        if (read_context_ && !main_sb->is_queue_reclamation())
        {
            set_reclamation(SWMRReclamation::COUNTERS);
            has_block_counters_ = false;
            consistency_point1_ptr->set_branch("main");   // the context's own chain: it opens heads by position
            history_tree_.load_consistency_point(consistency_point1_ptr.get());
            needs_recovery_ = false;
            return;
        }

        if (main_sb->is_queue_reclamation())
        {
            // No history container and no counters: the consistency point,
            // the queue it left and the pool.
            set_reclamation(SWMRReclamation::QUEUE);
            consistency_point1_ptr->set_branch("main");
            if (consistency_point2_ptr) consistency_point2_ptr->set_branch("main");
            history_tree_.load_consistency_point(consistency_point1_ptr.get(), consistency_point2_ptr.get());
            // The queue is the writer's: a read context's store frees
            // nothing. Its chain is in the header slot's counters area,
            // which a live writer's consistency point two after rewrites: a
            // read context opened while the writer committed read it torn
            // and failed with "a lost write" (found by the sequences' S1
            // test, 8 reader threads). An inspection for checks loads it.
            if (!read_context_) {
                load_evictions(main_sb.get());
            }
            needs_recovery_ = false;

            if (!read_only_) {
                allocation_pool_.load(
                    cp1_sb->allocation_pool_data(),
                    HEADER_SIZE / BASIC_BLOCK_SIZE,
                    cp1_sb->file_size() / BASIC_BLOCK_SIZE
                );
            }
            return;
        }

        // Read snapshot history and
        // preload all transient snapshots into the
        // eviction queue
        auto ptr = do_open_readonly(consistency_point1_ptr.get());

        using MetaT = std::pair<SnapshotID, SWMRSnapshotMetadata<ApiProfile<Profile>>>;
        std::vector<MetaT> metas;

        ptr->for_each_history_entry([&](const auto& snapshot_id, const auto& snapshot_meta) {
            metas.push_back(MetaT(snapshot_id, snapshot_meta));
        });

        history_tree_.load(metas, consistency_point1_ptr.get(), consistency_point2_ptr.get());

        needs_recovery_ = !main_sb->is_clean();

        if (read_only_)
        {
            // The allocation pool is needed only for writing. Rebuilding the
            // counters of an unclean store would walk every snapshot; an
            // inspector that wants them can compute them itself.
            has_block_counters_ = !needs_recovery_;
            if (has_block_counters_) {
                read_block_counters(main_sb);
                // check() compares them with the BlockMap (B6).
                dead_block_ids_ = find_dead_block_ids();
            }
        }
        else {
            // Loaded data: a corrupted pool fails the open (CORRUPT_DATA).
            allocation_pool_.load(
                cp1_sb->allocation_pool_data(),
                HEADER_SIZE / BASIC_BLOCK_SIZE,
                cp1_sb->file_size() / BASIC_BLOCK_SIZE
            );

            if (main_sb->is_clean()) {
                read_block_counters(main_sb);
            }
            else {
                rebuild_block_counters();
            }
            dead_block_ids_ = find_dead_block_ids();
            dead_block_ids_added_last_ = 0;
        }
    }

public:
    // Cow (docs/cow-block-ids.md, B6): the IDs the head's BlockMap maps and
    // no live block has. In memory only: an open finds them again.
    const std::vector<BlockID>& dead_block_ids() const noexcept {
        return dead_block_ids_;
    }

    // How many the last commit added (B9: a sweep removes at least twice as many).
    size_t dead_block_ids_added_last() const noexcept {
        return dead_block_ids_added_last_;
    }

    // A commit: how many of the smallest dead IDs it removed, and the ones
    // its frees added. The list stays sorted (B9).
    void commit_dead_block_ids(size_t swept, std::vector<BlockID>&& freed)
    {
        dead_block_ids_.erase(dead_block_ids_.begin(), dead_block_ids_.begin() + static_cast<ptrdiff_t>(swept));
        std::sort(freed.begin(), freed.end());
        const auto mid = static_cast<ptrdiff_t>(dead_block_ids_.size());
        dead_block_ids_.insert(dead_block_ids_.end(), freed.begin(), freed.end());
        std::inplace_merge(dead_block_ids_.begin(), dead_block_ids_.begin() + mid, dead_block_ids_.end());
        dead_block_ids_added_last_ = freed.size();
    }

protected:
    // Sorted (B9).
    std::vector<BlockID> dead_block_ids_;
    size_t dead_block_ids_added_last_{};

    std::vector<BlockID> find_dead_block_ids()
    {
        std::vector<BlockID> dead;
        if (history_tree_.head()) {
            auto head = do_open_readonly(history_tree_.head());
            head->for_each_mapped_block_id([&](const BlockID& id) {
                if (!block_counters_.get(id)) {
                    dead.push_back(id);
                }
            });
        }
        std::sort(dead.begin(), dead.end());
        return dead;
    }

    // B6: the BlockMap maps the live blocks and the dead IDs the store keeps.
    void check_dead_block_ids(const CheckResultConsumerFn& consumer)
    {
        auto found = find_dead_block_ids();
        auto kept = dead_block_ids_;
        std::sort(found.begin(), found.end());
        std::sort(kept.begin(), kept.end());
        if (found != kept) {
            std::vector<BlockID> lost, extra;
            std::set_difference(found.begin(), found.end(), kept.begin(), kept.end(), std::back_inserter(lost));
            std::set_difference(kept.begin(), kept.end(), found.begin(), found.end(), std::back_inserter(extra));
            consumer(CheckSeverity::ERROR, format_u8(
                "The BlockMap has {} IDs of no live block the store does not know as dead, "
                "and the store keeps {} dead IDs the BlockMap does not have",
                lost.size(), extra.size()
            ));
        }
    }


    // Loaded data: a chain of counter (or eviction) blocks stays in its
    // slot's area, block-aligned, each block visited once at most, and holds
    // what its capacity allows (a damaged next position panicked on
    // alignment, looped, or read past the block).
    void check_chain_block(const SuperblockT* superblock, uint64_t slot, uint64_t pos, uint64_t visited,
                           uint64_t size, uint64_t capacity, const char* what)
    {
        // The area is in 4K blocks; a chain block is COUNTER_BLOCK_SIZE.
        const uint64_t area = counters_area_pos(superblock, slot);
        const uint64_t area_bytes = superblock->global_block_counters_blocks() / 2 * BASIC_BLOCK_SIZE;
        const uint64_t area_blocks = area_bytes / COUNTER_BLOCK_SIZE;
        if (pos < area || (pos - area) % COUNTER_BLOCK_SIZE != 0 || pos - area + COUNTER_BLOCK_SIZE > area_bytes ||
                pos + COUNTER_BLOCK_SIZE > buffer_size()) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "{} block at {} is outside of its area [{}, {} blocks)", what, pos, area, area_blocks));
        }
        if (visited >= area_blocks) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA, "{} blocks form a chain longer than their area", what));
        }
        if (size == 0 || size > capacity) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "{} block at {} has {} entries of {}", what, pos, size, capacity));
        }
    }

    // CR2: a chain is written forward through its area: a next block at or
    // before the current one is damage (a chain looping back to itself read
    // a block twice, and the count still matched).
    // A chain block of another consistency point (format 9; review M-R12):
    // its write was lost, the area kept an older one.
    static void check_chain_cp(const SuperblockT* header, uint64_t pos, uint64_t cp, const char* what)
    {
        if (MMA_UNLIKELY(cp != header->consistency_point_sequence_id())) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "{} block at {} is of consistency point {}, its header's is {}: a lost write",
                what, pos, cp, header->consistency_point_sequence_id()));
        }
    }

    static void check_chain_forward(uint64_t pos, uint64_t next, bool more, const char* what)
    {
        if (more && next <= pos) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "{} block at {} names {} as the next: a chain goes forward", what, pos, next));
        }
    }

    void read_block_counters(SharedSBPtr<SuperblockT> head_sb)
    {
        // The header of consistency point N is in slot N % 2.
        const uint64_t slot = head_sb->consistency_point_sequence_id() % 2;
        auto ctr_file_pos = counters_area_pos(head_sb.get(), slot);
        auto size = head_sb->global_block_counters_size();

        for (uint64_t cnt = 0, visited = 0; cnt < size; visited++)
        {
            check_chain_block(head_sb.get(), slot, ctr_file_pos, visited, 1, 1, "A counters");
            auto blk = get_counter_block(ctr_file_pos);
            check_chain_block(head_sb.get(), slot, ctr_file_pos, visited, blk->size(),
                              std::min<uint64_t>(blk->capacity(), CounterBlockT::capacity_for(COUNTER_BLOCK_SIZE)), "A counters");
            check_chain_cp(head_sb.get(), ctr_file_pos, blk->cp(), "A counters");
            if (blk->size() > size - cnt) {
                throw_error(make_error(ErrorCode::CORRUPT_DATA,
                    "A counters block at {} has {} counters, {} are left of {}", ctr_file_pos, blk->size(), size - cnt, size));
            }

            for (const auto& ctr_storage: blk->counters()) {
                block_counters_.set(ctr_storage.block_id, ctr_storage.counter);
            }

            cnt += blk->size();
            check_chain_forward(ctr_file_pos, blk->next_block_pos(), cnt < size, "A counters");
            ctr_file_pos = blk->next_block_pos();
        }
    }

    void rebuild_block_counters()
    {
        for (auto& descr: ordered_snapshot_descriptors()) {
            do_open_readonly(descr)->build_block_refcounters(block_counters_);
        }
    }



    void init_store()
    {
        // HS6, E23: an old store's slots are zeroed, durable, before either
        // new one is written: a create that crashed after its first slot
        // write opened the old store from the other slot (over a device
        // whose blocks the create may have discarded).
        invalidate_header_slot(0);
        invalidate_header_slot(1);

        auto sb0 = get_superblock(0);
        auto sb1 = get_superblock(BASIC_BLOCK_SIZE);

        sb0->init(0, buffer_size(), SnapshotID{}, BASIC_BLOCK_SIZE, 0, 0, store_params_);
        sb0->set_reclamation(reclamation_);
        sb0->build_superblock_description();

        sb1->init(BASIC_BLOCK_SIZE, buffer_size(), SnapshotID{}, BASIC_BLOCK_SIZE, 1, 1, store_params_);
        sb1->set_reclamation(reclamation_);
        sb1->build_superblock_description();

        // The slots are copies (block_swmr_store_base.hpp), written here
        // (FUA writes).
        store_superblock(sb0.get(), 0);
        store_superblock(sb1.get(), 1);

        auto snapshot_descriptor_ptr = history_tree_.new_snapshot_descriptor("main");

        writer_mutex_.lock();
        check_no_writers();

        auto ptr = do_create_writable_for_init(snapshot_descriptor_ptr);
        ptr->finish_store_initialization();
    }

private:
    CDescrPtr get_branch_head_read_sync(U8StringView name) const  {
        LockGuard lock(history_mutex_);
        return history_tree_.get_branch_head(name);
    }

    std::vector<CDescrPtr> get_last_snapshot_for_rollback_sync() const
    {
        LockGuard lock(history_mutex_);
        return history_tree_.get_rollback_span();
    }

    template <typename T1, typename T2>
    constexpr static T2 DivUp(T1 v, T2 d) {
        return v / d + (v % d > 0);
    }
};

}
