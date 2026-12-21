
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

#include <memoria/api/store/store_api_common.hpp>
#include <memoria/api/store/store_inspect_api.hpp>
#include <memoria/api/store/txn_ctx.hpp>
#include <memoria/core/strings/string.hpp>
#include <memoria/core/tools/checks.hpp>
#include <memoria/core/tools/any_id.hpp>
#include <memoria/core/tools/uid_256.hpp>


#include <functional>

namespace memoria {

// Discards of free space (docs/raw-device-design.md, R3). AUTO: on a raw
// partition, not in a file (a hole in a file on ext4 makes the next write
// there convert an extent again).
enum class SWMRTrimMode: uint8_t { AUTO, ON, OFF };

struct SWMRTrimPolicy {
    SWMRTrimMode mode{SWMRTrimMode::AUTO};
    // A pass discards the free runs of at least this many bytes...
    uint64_t min_run{1ull << 20};
    // ...at the end of a consistency point's commit, once this many bytes
    // were freed since the last pass. 0: at every consistency point.
    uint64_t after{64ull << 20};
};


// The system containers of an SWMR snapshot, by their ids. Their roots are in
// the snapshot's superblock, not in the directory. A namespace of their own:
// the LMDB store has a DirectoryCtrID of its own in namespace memoria.
namespace swmr {

// {1|942dcb76868c1d3cada1947784ca9146995aa486d7965fddc153a57846a6cf}
constexpr UID256 DirectoryCtrID = UID256(14110279458271056457ull, 7212985705449462490ull, 15993805639017735577ull, 143106268169123100ull);

// {1|4b9352517f5be15025dcd68b7d490ed14a55d1675218d872b489a6c5a4c82f}
constexpr UID256 AllocationMapCtrID = UID256(368932292307270068ull, 2152884276116180306ull, 2850076137090799012ull, 140328789407864907ull);

// {1|cd18ea71da4c4ff035824a9fabcf3cd9f028eeacb6226b765411158ad17f55}
constexpr UID256 HistoryCtrID = UID256(1149760052592017884ull, 11368207764395665491ull, 7473198478029390351ull, 96254673808331077ull);

// {1|30e0ee4a7012fde4fc983c6d4d8aeb95bf63183fa51816298b582da10c0803}
constexpr UID256 BlockMapCtrID = UID256(5683297571480407555ull, 6466791747040283087ull, 10547854029910783739ull, 85709955492119992ull);

}

template <typename Profile>
struct ISWMRStoreSnapshotBase: virtual IROStoreSnapshotCtrOps<Profile> {
    using SnapshotID = ApiProfileSnapshotID<Profile>;

    virtual SnapshotID snapshot_id() = 0;
    virtual void describe_to_cout() = 0;

    virtual bool is_transient() = 0;
    virtual bool is_system_snapshot() = 0;
    // Its place in the store's history (a SWMR store's; 0: none): a
    // point's name in SQL (docs/sql-branches-design.md, BR3).
    virtual uint64_t sequence_id() { return 0; }
    // Its superblock's position in the file (a SWMR store's; 0: none): a
    // read context opens it there (X2, IOLTPReadContext::open_at).
    virtual uint64_t superblock_position() { return 0; }
};

template <typename Profile>
struct ISWMRStoreWritableSnapshot: virtual ISWMRStoreSnapshotBase<Profile>, virtual IROStoreWritableSnapshotCtrOps<Profile> {
    using SnapshotID = ApiProfileSnapshotID<Profile>;

    virtual void set_transient(bool transient) = 0;

    // The writer's end is write()'s (docs/write-transactions.md).
    void prepare(ConsistencyPoint cp = ConsistencyPoint::AUTO) = delete(MEMORIA_WRITE_TXN_END_MSG);
    void rollback() = delete(MEMORIA_WRITE_TXN_END_MSG);

    virtual bool remove_snapshot(const SnapshotID& snapshot_id) = 0;
    virtual bool remove_branch(U8StringView branch_name)  = 0;

protected:
    friend struct WriterAccess;
    virtual void prepare_writer(ConsistencyPoint cp) = 0;
    virtual void rollback_writer() = 0;
    // CL2 (docs/msqld-cluster-design.md): a prepare that is a consistency
    // point over the last one, its header marked with the transaction: the
    // store reopens it in doubt until resolved (SWMRParams::resolve_in_doubt()).
    virtual void prepare_writer_two_phase(const UUID& mark) {
        (void)mark;
        MEMORIA_MAKE_GENERIC_ERROR("This store has no two-phase prepare").do_throw();
    }
};

// Called by a scoped check before the checks of each part of what is checked:
// the container's id, or no id before checks of the snapshot as a whole. Every
// finding the consumer gets belongs to the last scope announced.
template <typename Profile>
using SnapshotCheckScopeFn = std::function<void (const Optional<ApiProfileCtrID<Profile>>&)>;

template <typename Profile>
struct ISWMRStoreReadOnlySnapshot: virtual ISWMRStoreSnapshotBase<Profile> {
    using CtrID = ApiProfileCtrID<Profile>;

    virtual void drop() = 0;

    // check() with every finding attributed (SnapshotCheckScopeFn): the system
    // containers (directory, history, allocation map, block map) and the data
    // containers by id, the allocation pool as the snapshot itself.
    virtual void check_scoped(const CheckResultConsumerFn& consumer, const SnapshotCheckScopeFn<Profile>& scope) = 0;

    // Inspection, SWMR stores only; LMDB throws.
    //
    // Every block reachable in the snapshot, each once, in preorder per
    // container: the directory, the allocation map, the history and the block
    // map (Cow), then the data containers in directory order. With ctr_id, the
    // blocks of that container only (none when the snapshot has no such
    // container). A block that can't be read is a record with the error, and
    // its children are not walked.
    virtual InspectCursorPtr<InspectBlockInfo<Profile>> inspect_blocks(const Optional<CtrID>& ctr_id) {
        MEMORIA_MAKE_GENERIC_ERROR("Block inspection is not supported by this store").do_throw();
    }

    // The block map's entries in key order; none when the snapshot has no block
    // map (CowLite: a block id is its position).
    virtual InspectCursorPtr<SWMRBlockMapEntry> inspect_block_map() {
        MEMORIA_MAKE_GENERIC_ERROR("Block map inspection is not supported by this store").do_throw();
    }

    // The allocation map as maximal runs of one status, level by level from
    // `level` to `level_end` - 1, each level in position order and covering the
    // whole map.
    virtual InspectCursorPtr<SWMRAllocationRun> inspect_allocation_map(uint64_t level, uint64_t level_end) {
        MEMORIA_MAKE_GENERIC_ERROR("Allocation map inspection is not supported by this store").do_throw();
    }

    // The allocation pool stored in the snapshot's superblock: space the writer
    // took from the allocation map (marked allocated there) and has not used
    // yet. allocated is true in every record.
    virtual std::vector<SWMRAllocationRun> inspect_allocation_pool() {
        MEMORIA_MAKE_GENERIC_ERROR("Allocation pool inspection is not supported by this store").do_throw();
    }
};

template <typename Profile>
struct ISWMRStoreHistoryView {
    using SnapshotID = ApiProfileSnapshotID<Profile>;
    using ReadOnlySnapshotPtr = SharedPtr<ISWMRStoreReadOnlySnapshot<Profile>>;

    virtual ~ISWMRStoreHistoryView() noexcept = default;

    virtual Optional<bool> is_transient(const SnapshotID& snapshot_id) = 0;
    virtual Optional<bool> is_system_snapshot(const SnapshotID& snapshot_id) = 0;

    virtual Optional<SnapshotID> parent(const SnapshotID& snapshot_id) = 0;
    virtual Optional<std::vector<SnapshotID>> children(const SnapshotID& snapshot_id) = 0;
    virtual Optional<std::vector<SnapshotID>> snapshots(U8StringView branch) = 0;
    virtual Optional<SnapshotID> branch_head(U8StringView name) = 0;
    virtual std::vector<U8String> branch_names() = 0;
};



template <typename Profile>
struct SWMRStoreGraphVisitor {

    enum class CtrType {
        ALLOCATOR, HISTORY, BLOCKMAP, DIRECTORY, DATA
    };

    using SnapshotID   = ApiProfileSnapshotID<Profile>;
    using SequenceID = uint64_t;

    using CtrPtrT   = CtrSharedPtr<CtrReferenceable<Profile>>;
    using BlockPtrT = CtrBlockPtr<Profile>;

    virtual ~SWMRStoreGraphVisitor() noexcept = default;

    virtual void start_graph() = 0;
    virtual void end_graph() = 0;

    virtual void start_snapshot(const SnapshotID&, const SequenceID&) = 0;
    virtual void end_snapshot() = 0;

    virtual void start_ctr(CtrPtrT, bool updated, CtrType ctr_type) = 0;
    virtual void end_ctr()   = 0;

    virtual void start_block(BlockPtrT, bool updated, uint64_t counters) = 0;
    virtual void end_block() = 0;
};

template <typename Profile>
struct IBasicSWMRStore {

    using ProfileT = Profile;

    using ReadOnlySnapshotPtr = SharedPtr<ISWMRStoreReadOnlySnapshot<Profile>>;
    using WritableSnapshotPtr = SharedPtr<ISWMRStoreWritableSnapshot<Profile>>;

    using SequenceID = uint64_t;

    virtual ~IBasicSWMRStore() noexcept = default;

    virtual ReadOnlySnapshotPtr open()  = 0;
    WritableSnapshotPtr begin() = delete(MEMORIA_WRITE_TXN_BEGIN_MSG);

    // kb-anchor: store.swmr.write
    // A write transaction on the main branch (docs/write-transactions.md):
    // fn(TxnCtx&) runs on the calling fiber; the transaction commits when fn
    // returns a value, rolls back when fn returns an error, aborts or throws
    // (the exception is rethrown). Returns Expected of fn's value.
    template <typename Fn>
    auto write(Fn&& fn) {
        return detail::run_write<Profile>([&] { return WriterAccess::begin(*this); }, std::forward<Fn>(fn));
    }

    virtual Optional<SequenceID> check(const CheckResultConsumerFn& consumer) = 0;

    virtual U8String describe() const = 0;

protected:
    friend struct WriterAccess;
    virtual WritableSnapshotPtr begin_writer() = 0;
};


enum class FlushType {
    DEFAULT, FULL = DEFAULT
};


// The block cache of a store on a device (docs/io-stack-design.md, Q8).
struct SWMRCacheStats {
    uint64_t hits{};
    uint64_t misses{};
    uint64_t evictions{};
    uint64_t write_backs{};     // by eviction
    uint64_t write_back_batches{}; // their plugs (docs/io-stack-design.md, W3)
    uint64_t flushed{};         // by consistency points
    uint64_t background{};      // by the write-back controller
    uint64_t prefetches{};      // readahead loads started
    uint64_t prefetch_hits{};   // readahead blocks used
    uint64_t resident_bytes{};
    uint64_t dirty_bytes{};
    // The device queue's: read transfers, the requests merged into others'
    // transfers, the bytes read.
    uint64_t read_transfers{};
    uint64_t merged{};
    uint64_t bytes_read{};
    // The commits' sealing (docs/merkle-design.md 2.5), totals since the
    // open: the blocks M1 sealed in the cache, the blocks it read again (M2).
    uint64_t m1_sealed{};
    uint64_t m2_rereads{};
    // A read context's misses its domain's cache served (P3.3).
    uint64_t domain_hits{};
    // The cache's bound (docs/msqld-cache-budget-design.md: a server's may change it).
    uint64_t bound{};
};

// Inspection of an SWMR store's own structures (docs/datascope-design.md,
// "Store inspector"). Plain values; block ids are in their canonical text form,
// empty when the id is not set.
template <typename Profile>
struct SWMRSuperblockInfo {
    using SnapshotID = ApiProfileSnapshotID<Profile>;

    uint64_t file_pos{};
    bool magic_ok{};          // both magic numbers match
    bool profile_ok{};        // the profile hash is this store's
    SnapshotID snapshot_id{};
    uint64_t sequence_id{};
    uint64_t cp_sequence_id{};
    bool clean{};
    uint64_t version{};
    uint64_t profile_hash{};
    uint64_t file_size{};
    uint64_t superblock_size{};
    U8String history_root;
    U8String directory_root;
    U8String allocator_root;
    U8String blockmap_root;
    uint64_t counters_pos{};
    uint64_t counters_size{};   // number of counters
    uint64_t counters_blocks{};
    // COUNTERS or QUEUE (docs/oltp-store-design.md); QUEUE: the eviction
    // queue a consistency point left, its position and number of entries.
    U8String reclamation;
    uint64_t eviction_queue_pos{};
    uint64_t eviction_queue_size{};
    // The counters run a growth retired, freed at consistency point
    // retired_counters_cp (docs/swmr-file-growth-design.md, G4); 0 blocks: none.
    uint64_t retired_counters_pos{};
    uint64_t retired_counters_blocks{};
    uint64_t retired_counters_cp{};
    // The second slot (format 10): a run retired since the last consistency
    // point while the first waits for the next one.
    uint64_t retired_counters2_pos{};
    uint64_t retired_counters2_blocks{};
    uint64_t retired_counters2_cp{};
    Optional<U8String> metadata;  // the metadata document as SDN text
    U8String metadata_error;      // why it could not be read, when metadata is empty
    U8String description;         // the text the store writes at the start of the block
};

// One snapshot of the history as the store loaded it on open.
template <typename Profile>
struct SWMRSnapshotInfo {
    using SnapshotID = ApiProfileSnapshotID<Profile>;

    SnapshotID snapshot_id{};
    Optional<SnapshotID> parent_id;
    U8String branch;              // the branch it was committed to
    uint64_t sequence_id{};
    uint64_t cp_sequence_id{};
    uint64_t superblock_pos{};    // file position of its superblock
    bool transient{};
    bool system{};
    // From the entry in the head's history container (a snapshot's entry is
    // written when it is prepared).
    bool has_metadata{};
    uint64_t flags{};
    uint64_t timestamp{};
    Optional<uint64_t> ttl;
};

// A store-wide scoped check announces each snapshot's containers as in
// SnapshotCheckScopeFn, with the snapshot id, and no ids at all before the
// checks of the store as a whole (block counters, allocation map).
template <typename Profile>
using StoreCheckScopeFn = std::function<void (
    const Optional<ApiProfileSnapshotID<Profile>>&,
    const Optional<ApiProfileCtrID<Profile>>&
)>;

// What an OLTP store shares with its read contexts on other threads
// (stores/include/memoria/store/swmr/common/oltp_reader_hub.hpp).
class OLTPReaderHub;

// An OLTP store's cache bounds, in bytes (docs/msqld-cache-budget-design.md):
// its own block cache, each domain's second level of its read contexts, and
// each read context's first level. 0: unchanged.
struct OLTPCacheBounds {
    uint64_t writer{};
    uint64_t domain{};
    uint64_t reader{};
};

template <typename Profile>
struct ISWMRStore: IBasicSWMRStore<Profile> {
    using Base = IBasicSWMRStore<Profile>;

    using ProfileT = Profile;

    using typename Base::WritableSnapshotPtr;
    using typename Base::ReadOnlySnapshotPtr;

    using HistoryPtr = SharedPtr<ISWMRStoreHistoryView<Profile>>;

    using SnapshotID = ApiProfileSnapshotID<Profile>;
    using SequenceID = uint64_t;

    virtual Optional<std::vector<SnapshotID>> snapshots(U8StringView branch) = 0;

    virtual uint64_t cp_allocation_threshold() const = 0;
    virtual uint64_t set_cp_allocation_threshold(uint64_t value) = 0;

    virtual uint64_t cp_snapshot_threshold() const  = 0;
    virtual uint64_t set_cp_snapshot_threshold(uint64_t value) = 0;

    virtual int64_t cp_timeout() const = 0;
    virtual int64_t set_cp_timeout(int64_t value) = 0;

    // For tests of the allocation pool (docs/allocation-pool.md). A refill of
    // the pool stops once the pool holds what the allocation that started it
    // needs plus `extra_blocks` 4 KiB blocks, so that the pool stays near its
    // minimum and the store refills it often. NO_POOL_REFILL_LIMIT (the
    // default) lets a refill fill the pool's slots. Not persistent.
    static constexpr uint64_t NO_POOL_REFILL_LIMIT = ~uint64_t{0};
    virtual void set_pool_refill_limit(uint64_t extra_blocks) = 0;

    // Discards of free space (docs/raw-device-design.md, R3). set_trim()
    // replaces the policy the store was opened with; trim() is a pass now,
    // over the free runs of at least `min_run` bytes (0: the policy's), even
    // when the policy is OFF, and returns the bytes discarded. A writer must
    // not be active. Not persistent.
    virtual void set_trim(const SWMRTrimPolicy& policy) = 0;
    virtual uint64_t trim(uint64_t min_run = 0) = 0;

    virtual Optional<SnapshotID> parent(const SnapshotID& snapshot_id) = 0;
    virtual Optional<std::vector<SnapshotID>> children(const SnapshotID& snapshot_id) = 0;
    virtual Optional<bool> is_transient(const SnapshotID& snapshot_id) = 0;
    virtual Optional<bool> is_system_snapshot(const SnapshotID& snapshot_id) = 0;

    using Base::open;
    using Base::begin;
    using Base::write;

    // A write transaction continuing `branch` (a new branch starts from
    // main's head), and one starting `new_branch` from `source`, a branch
    // or a snapshot (docs/write-transactions.md).
    template <typename Fn>
    auto write(U8StringView branch, Fn&& fn) {
        return detail::run_write<Profile>([&] { return WriterAccess::begin(*this, branch); }, std::forward<Fn>(fn));
    }

    template <typename Fn>
    auto write_branch_from(U8StringView source, U8StringView new_branch, Fn&& fn) {
        return detail::run_write<Profile>([&] { return WriterAccess::branch_from(*this, source, new_branch); }, std::forward<Fn>(fn));
    }

    template <typename Fn>
    auto write_branch_from(const SnapshotID& source, U8StringView new_branch, Fn&& fn) {
        return detail::run_write<Profile>([&] { return WriterAccess::branch_from(*this, source, new_branch); }, std::forward<Fn>(fn));
    }

    virtual ReadOnlySnapshotPtr flush(FlushType ft = FlushType::DEFAULT) = 0;

    virtual std::vector<U8String> branches() = 0;
    virtual ReadOnlySnapshotPtr open(U8StringView branch)  = 0;
    virtual ReadOnlySnapshotPtr open(const SnapshotID& snapshot_id, bool open_transient_snapshots = false) = 0;

    WritableSnapshotPtr begin(U8StringView branch) = delete(MEMORIA_WRITE_TXN_BEGIN_MSG);

    // A new branch is a write transaction too: write_branch_from().
    WritableSnapshotPtr branch_from(U8StringView source, U8StringView branch_name) = delete(MEMORIA_WRITE_TXN_BEGIN_MSG);
    WritableSnapshotPtr branch_from(const SnapshotID& snapshot_id, U8StringView branch_name) = delete(MEMORIA_WRITE_TXN_BEGIN_MSG);

    virtual int64_t count_volatile_snapshots() = 0;

    virtual Optional<SequenceID> check(const CheckResultConsumerFn& consumer) = 0;

    virtual HistoryPtr history_view() = 0;

    virtual void close() = 0;

    // Throws when block counters are unavailable, see has_block_counters().
    virtual uint64_t count_refs(const AnyID& block_id) = 0;
    virtual void traverse(SWMRStoreGraphVisitor<Profile>& visitor) = 0;

    // True when the store file was not closed cleanly before this open: the
    // block counters stored on disk are stale. A writable open rebuilds them
    // in memory and writes them out on close; an inspection open leaves the
    // file as it is.
    // kb-anchor: store.swmr.needs_recovery
    virtual bool needs_recovery() const = 0;

    // False only for an inspection open of a store that needs recovery.
    virtual bool has_block_counters() const = 0;

    // Inspection. The block size superblocks and allocations are counted in,
    // and the profile's type name.
    virtual uint64_t basic_block_size() const = 0;
    virtual U8String profile_name() const = 0;

    // The superblock at a file position: the header slots are at 0 and at
    // basic_block_size(), each snapshot has its own (SWMRSnapshotInfo). Empty
    // when the position is not block-aligned or not inside the file. Reads the
    // block as it is; a block that is no superblock gives magic_ok == false.
    virtual Optional<SWMRSuperblockInfo<Profile>> superblock_info(uint64_t file_pos) = 0;

    // The snapshot history in preorder, the root first.
    virtual std::vector<SWMRSnapshotInfo<Profile>> history_info() = 0;

    // Retention (docs/sql-branches-design.md, BR3): the persistent
    // snapshots committed before `before_us` (microseconds since the epoch),
    // oldest first, at most `max`: not the root, not a branch's head (what a
    // writer's remove_snapshot() takes).
    virtual std::vector<SnapshotID> expired_snapshots(uint64_t before_us, size_t max) {
        (void)before_us; (void)max;
        return {};
    }

    // The block cache's counters; empty for a store without one (memory).
    virtual Optional<SWMRCacheStats> cache_stats() { return {}; }

    // A store of branches as an OLTP store (docs/sql-branches-design.md 5.0):
    // its read contexts on other threads (IOLTPStore::reader_hub()), its
    // caches' bounds, its device reads and resident bytes (IOLTPStore's).
    // A writable file store's; the others refuse.
    virtual std::shared_ptr<OLTPReaderHub> reader_hub() {
        MEMORIA_MAKE_GENERIC_ERROR("Read contexts are not supported by this store").do_throw();
    }
    virtual void set_cache_bounds(const OLTPCacheBounds& bounds) {
        MEMORIA_MAKE_GENERIC_ERROR("Cache bounds are not supported by this store").do_throw();
    }
    virtual uint64_t device_reads() { return 0; }
    virtual uint64_t cache_resident_bytes() { return 0; }

    // check() with every finding attributed, see StoreCheckScopeFn.
    virtual Optional<SequenceID> check_scoped(const CheckResultConsumerFn& consumer, const StoreCheckScopeFn<Profile>& scope) = 0;

    // Inspection: the size of the store's buffer (the file) in bytes, and
    // `length` bytes of it from `file_pos`. Throws when the range is not
    // inside the buffer.
    virtual uint64_t inspect_buffer_size() = 0;
    virtual std::vector<uint8_t> read_bytes(uint64_t file_pos, uint64_t length) = 0;

    // The block counters the store has (see has_block_counters(); throws
    // without them), in no particular order.
    virtual InspectCursorPtr<SWMRBlockCounter> inspect_block_counters() = 0;

protected:
    friend struct WriterAccess;
    using Base::begin_writer;
    virtual WritableSnapshotPtr begin_writer(U8StringView branch) = 0;
    virtual WritableSnapshotPtr branch_from_writer(U8StringView source, U8StringView branch_name) = 0;
    virtual WritableSnapshotPtr branch_from_writer(const SnapshotID& snapshot_id, U8StringView branch_name) = 0;
};


// How a store returns the blocks its commits no longer reach
// (docs/oltp-store-design.md, P1). COUNTERS: SWMR's block counters, over a
// branching history. QUEUE: the OLTP store's eviction queue, over one linear
// branch, no counters; a store is created in one mode and keeps it.
enum class SWMRReclamation: uint64_t {
    COUNTERS = 0, QUEUE = 1
};

class SWMRParams {
    Optional<uint64_t> file_size_; // in MB
    uint64_t cache_size_{256ull << 20};
    uint64_t domain_cache_size_{0};
    bool inspect_{false};
    bool shared_lock_{false};
    bool read_context_{false};
    SWMRReclamation reclamation_{SWMRReclamation::COUNTERS};
    uint64_t max_file_size_{};  // in MB, 0: no bound
    SWMRTrimPolicy trim_{};
    bool no_sync_{false};
public:
    SWMRParams(uint64_t file_size) noexcept :
        file_size_(file_size)
    {}

    SWMRParams() noexcept :
        file_size_()
    {}

    // Inspection open: reads the store as it is on disk and never writes to
    // it. The file is opened O_RDONLY, the store is never initialized,
    // recovered or flushed, and close() writes nothing. Writable snapshots
    // can't be started.
    //
    // By default no lock is taken, so a live writer is not disturbed; the
    // inspector then sees the writer's last consistency point at the time of
    // the open (what the writer has written to the file: its cache is its
    // own, docs/swmr-aio-design.md A10). Blocks of that consistency point may be reused by the writer
    // later, so a long inspection of a live store can read inconsistent data.
    // With shared_lock, the open takes flock(LOCK_SH) and fails while a
    // writer holds the store.
    SWMRParams& inspect(bool shared_lock = false) noexcept {
        inspect_ = true;
        shared_lock_ = shared_lock;
        return *this;
    }

    // An inspection that is an OLTP store's read context (P3.1): it follows
    // the live writer's published heads and frees nothing, so it does not
    // load the writer's eviction queue (whose chain a later consistency
    // point rewrites under it). An inspection made for checks loads it.
    SWMRParams& read_context() noexcept {
        inspect_ = true;
        read_context_ = true;
        return *this;
    }

    bool is_read_context() const noexcept {
        return read_context_;
    }

    const Optional<uint64_t>& file_size() const noexcept {
        return file_size_;
    }

    // The bound of the store's block cache, in bytes (docs/swmr-aio-design.md
    // A3): blocks not pinned past it are evicted. 256 MiB by default; the
    // environment variable MEMORIA_SWMR_CACHE_BOUND overrides it.
    SWMRParams& cache_size(uint64_t bytes) noexcept {
        cache_size_ = bytes;
        return *this;
    }

    uint64_t cache_size() const noexcept {
        return cache_size_;
    }

    // A read context's (docs/msqld-parallelism-design.md, P3.3): the bound of
    // its domain's cache, in bytes, the second level its own cache misses go
    // to, shared by the contexts of the store on the same NUMA node (the
    // first context that asks makes it with this bound). 0 (the default):
    // none.
    SWMRParams& domain_cache_size(uint64_t bytes) noexcept {
        domain_cache_size_ = bytes;
        return *this;
    }

    uint64_t domain_cache_size() const noexcept {
        return domain_cache_size_;
    }

    // The reclamation mode of a store being created; an open takes the
    // store's own.
    SWMRParams& reclamation(SWMRReclamation mode) noexcept {
        reclamation_ = mode;
        return *this;
    }

    SWMRReclamation reclamation() const noexcept {
        return reclamation_;
    }

    // A file store starts at file_size() and grows when it runs out of
    // space, up to this bound in MB; 0, the default, is no bound
    // (docs/swmr-file-growth-design.md, G2). Not kept in the file: an open
    // gives it again.
    SWMRParams& max_file_size(uint64_t mb) noexcept {
        max_file_size_ = mb;
        return *this;
    }

    uint64_t max_file_size() const noexcept {
        return max_file_size_;
    }

    // The store's discards of free space (docs/raw-device-design.md, R3).
    // Not kept in the file: an open gives it again.
    SWMRParams& trim(const SWMRTrimPolicy& policy) noexcept {
        trim_ = policy;
        return *this;
    }

    const SWMRTrimPolicy& trim() const noexcept {
        return trim_;
    }

    bool is_inspection() const noexcept {
        return inspect_;
    }

    // A store created to be thrown away (a SQL session's, docs/session-store-design.md,
    // SS-1): its file device makes no barriers (no fdatasync, no FUA, its
    // directory not synced), so nothing of it survives a crash, and it is
    // never opened again. Not kept in the file.
    SWMRParams& no_sync(bool on = true) noexcept {
        no_sync_ = on;
        return *this;
    }

    bool is_no_sync() const noexcept {
        return no_sync_;
    }

    bool is_shared_lock() const noexcept {
        return shared_lock_;
    }

    // CL2 (docs/msqld-cluster-design.md): a writable open drops the last
    // consistency point and opens the one before it (its header slot made
    // invalid, durably), as if the last one's header had never been
    // written. CONFLICT when there is no previous one (a single sound slot).
    SWMRParams& rollback_last_consistency_point(bool on = true) noexcept {
        rollback_last_cp_ = on;
        return *this;
    }

    bool is_rollback_last_consistency_point() const noexcept {
        return rollback_last_cp_;
    }

    // CL2: the decision on a head a two-phase prepare left (its mark: the
    // transaction's ID): true keeps it, false drops it as
    // rollback_last_consistency_point() does. A writable open of such a head
    // without one fails (CONFLICT, "in doubt"); an inspection reads the
    // consistency point before it (an abort presumed).
    using InDoubtResolver = std::function<bool (const UUID& mark)>;

    SWMRParams& resolve_in_doubt(InDoubtResolver fn) {
        in_doubt_ = std::move(fn);
        return *this;
    }

    const InDoubtResolver& in_doubt_resolver() const noexcept {
        return in_doubt_;
    }

private:
    bool rollback_last_cp_{false};
    InDoubtResolver in_doubt_;
};

std::unique_ptr<SWMRStoreGraphVisitor<CoreApiProfile>> create_graphviz_dot_visitor(U8StringView path);



// kb-anchor: store.swmr.open
SharedPtr<ISWMRStore<CoreApiProfile>> open_swmr_store(U8StringView path, const SWMRParams& params = SWMRParams());
// kb-anchor: store.swmr.create
SharedPtr<ISWMRStore<CoreApiProfile>> create_swmr_store(U8StringView path, const SWMRParams& params);
bool is_swmr_store(U8StringView path);

SharedPtr<ISWMRStore<CoreApiProfile>> open_lite_swmr_store(U8StringView path, const SWMRParams& params = SWMRParams());
SharedPtr<ISWMRStore<CoreApiProfile>> create_lite_swmr_store(U8StringView path, const SWMRParams& params);
bool is_lite_swmr_store(U8StringView path);

SharedPtr<ISWMRStore<CoreApiProfile>> open_lite_raw_swmr_store(Span<uint8_t> buffer);
// Inspection open of a raw buffer, see SWMRParams::inspect(). The buffer is
// not written to.
SharedPtr<ISWMRStore<CoreApiProfile>> inspect_lite_raw_swmr_store(Span<const uint8_t> buffer);
SharedPtr<ISWMRStore<CoreApiProfile>> create_lite_raw_swmr_store(Span<uint8_t> buffer);
bool is_lite_raw_swmr_store(Span<uint8_t> buffer);


template <typename Profile>
struct ILMDBStore: IBasicSWMRStore<Profile> {
    using Base = IBasicSWMRStore<Profile>;

    using SnapshotID = int64_t;

    using typename Base::WritableSnapshotPtr;
    using typename Base::ReadOnlySnapshotPtr;

    virtual void set_async(bool is_async) = 0;
    virtual void copy_to(U8String path, bool with_compaction = true) = 0;
    virtual void flush(bool force = true) = 0;
};

SharedPtr<ILMDBStore<CoreApiProfile>> open_lmdb_store(U8StringView path);
SharedPtr<ILMDBStore<CoreApiProfile>> open_lmdb_store_readonly(U8StringView path);
// Inspection open: MDB_RDONLY | MDB_NOLOCK. The lock file is neither created
// nor touched, so a file without write permission and a directory the caller
// can't write to both work. Without the lock a live writer may reuse pages a
// long-running reader still reads.
SharedPtr<ILMDBStore<CoreApiProfile>> inspect_lmdb_store(U8StringView path);
SharedPtr<ILMDBStore<CoreApiProfile>> create_lmdb_store(U8StringView path, uint64_t store_size_mb);

bool is_lmdb_store(U8StringView path);



// A read context (docs/msqld-parallelism-design.md, P3.1): an OLTP store's
// reads on another thread. Opened on its thread (open_oltp_read_context())
// and used there only: its cache, its IO ring and its fibers are that
// thread's, as the store's are its own thread's. It reads the consistency
// points the store published (durable ones), never the store's cache.
// A published consistency point (an OLTP store's head, a store of branches'
// branch head at one): what a read context opens (X2,
// docs/sql-fts-extensions-design.md 8).
struct OLTPPoint {
    uint64_t sequence{};
    uint64_t superblock_pos{};   // bytes
    uint64_t file_size{};        // bytes, at least what the point reaches
};

template <typename Profile>
struct IOLTPReadContext {
    using ReadOnlySnapshotPtr = SharedPtr<ISWMRStoreReadOnlySnapshot<Profile>>;

    virtual ~IOLTPReadContext() noexcept = default;

    // The last consistency point published. Its blocks, and those of the
    // context's snapshots still open, are not reused by the writer while
    // they are open.
    virtual ReadOnlySnapshotPtr open() = 0;

    // Of a store of branches (docs/sql-branches-design.md 5.0): the branch's
    // head at the last consistency point published.
    virtual ReadOnlySnapshotPtr open(U8StringView branch) = 0;

    // X2: a point published before, older than the head perhaps, that the
    // caller keeps pinned (OLTPReaderHub::pin) until the call returns: the
    // snapshot read on this context's thread (another thread's context
    // opened it first). The next open() returns to the head.
    virtual ReadOnlySnapshotPtr open_at(const OLTPPoint& point) = 0;

    // The point the last open() or open_at() read.
    virtual OLTPPoint opened() const = 0;

    // The context's snapshots that were closed let the writer reuse what
    // only they reached (called between statements; open() does it too).
    virtual void release() = 0;

    // The sequence of the head it follows.
    virtual uint64_t sequence() const = 0;

    // The cache's hits and misses, as the store's (ISWMRStore::cache_stats()).
    virtual Optional<SWMRCacheStats> cache_stats() = 0;

    // The store's bounds for its contexts (IOLTPStore::set_cache_bounds())
    // applied to this one's cache, if they changed, and its reads from the
    // device reported to the store. open() does it too; a context that opens
    // nothing new (no commits) calls it between statements.
    virtual void apply_cache_bounds() = 0;
};

// The OLTP store (docs/oltp-store-design.md): SWMRStore's code on one linear
// branch with QUEUE reclamation, no block counters. open() reads the head,
// begin() starts the writer.
template <typename Profile>
struct IOLTPStore: IBasicSWMRStore<Profile> {
    using Base = IBasicSWMRStore<Profile>;

    using typename Base::WritableSnapshotPtr;
    using typename Base::ReadOnlySnapshotPtr;

    // Asynchronous (the default): a commit is durable at the next
    // consistency point, made by the thresholds. Synchronous: every commit
    // with ConsistencyPoint::AUTO is one.
    virtual void set_async(bool is_async) = 0;
    virtual bool is_async() const = 0;

    virtual void copy_to(U8String path, bool with_compaction = true) = 0;

    // A consistency point, if the head is not one.
    virtual void flush(bool force = true) = 0;

    // CC1 (docs/msqld-concurrency-design.md): the head made a consistency
    // point without the writer's lock: an open writer stays open, and the
    // call waits only for its own I/O (and for a writer between its prepare
    // and its commit). False: the head was one already.
    virtual bool flush_head() = 0;

    // modify(fn) is gone: write(fn) is the writer as a function
    // (docs/write-transactions.md).

    // The thresholds of an asynchronous ConsistencyPoint::AUTO commit
    // (SWMR's): it is a consistency point once, since the last one, this
    // many commits were made, this many 4 KiB blocks were allocated, or this
    // many milliseconds passed (negative: never). Each returns the old value.
    virtual uint64_t set_cp_snapshot_threshold(uint64_t commits) = 0;
    virtual uint64_t set_cp_allocation_threshold(uint64_t blocks) = 0;
    virtual int64_t set_cp_timeout(int64_t ms) = 0;

    // As ISWMRStore's (docs/raw-device-design.md, R3).
    virtual void set_trim(const SWMRTrimPolicy& policy) = 0;
    virtual uint64_t trim(uint64_t min_run = 0) = 0;

    virtual void close() = 0;

    // The blocks commits no longer reach and a live snapshot (a reader's,
    // the head's, the last consistency point's) may still reach.
    virtual uint64_t eviction_queue_blocks() = 0;

    // P3.1: what its read contexts on other threads open with. Asked on
    // the store's thread; the result may go to any thread.
    virtual std::shared_ptr<OLTPReaderHub> reader_hub() = 0;

    // Its caches' bounds (docs/msqld-cache-budget-design.md, C2), on the
    // store's thread: its own cache evicts down to `writer` at once (dirty
    // blocks written back), the domains' at once, each read context's at
    // its next apply_cache_bounds().
    virtual void set_cache_bounds(const OLTPCacheBounds& bounds) = 0;

    // The blocks read from the device, by the store and its read contexts
    // (C3: what a server divides its budget by), on the store's thread.
    virtual uint64_t device_reads() = 0;
    // The bytes its caches hold: its own, its domains', its contexts' (as
    // each last reported at apply_cache_bounds()); on the store's thread.
    virtual uint64_t cache_resident_bytes() = 0;
    // Its own cache's statistics (not its read contexts'); none: closed.
    virtual Optional<SWMRCacheStats> cache_stats() = 0;
};

// A read context of the store behind `hub`, on the calling thread (P3.1).
// params: its cache's size (cache_size()); the rest is the store's.
SharedPtr<IOLTPReadContext<CoreApiProfile>> open_oltp_read_context(std::shared_ptr<OLTPReaderHub> hub,
                                                                   const SWMRParams& params = SWMRParams());

SharedPtr<IOLTPStore<CoreApiProfile>> create_oltp_store(U8StringView path, const SWMRParams& params);
SharedPtr<IOLTPStore<CoreApiProfile>> open_oltp_store(U8StringView path, const SWMRParams& params = SWMRParams());
bool is_oltp_store(U8StringView path);




template <typename CtrName, typename Profile>
CtrSharedPtr<ICtrApi<CtrName, Profile>> create(
        SnpSharedPtr<ISWMRStoreWritableSnapshot<Profile>> alloc,
        const CtrName& ctr_type_name,
        const ApiProfileCtrID<Profile>& ctr_id
){
    auto ptr = memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<Profile>>(alloc);
    return create(ptr, ctr_type_name, ctr_id);
}

template <typename CtrName, typename Profile>
CtrSharedPtr<ICtrApi<CtrName, Profile>> create(
        SnpSharedPtr<ISWMRStoreWritableSnapshot<Profile>> alloc,
        const CtrName& ctr_type_name
){
    auto ptr = memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<Profile>>(alloc);
    return create(ptr, ctr_type_name);
}


template <typename CtrName, typename Profile>
CtrSharedPtr<ICtrApi<CtrName, Profile>> find_or_create(
        SnpSharedPtr<ISWMRStoreWritableSnapshot<Profile>> alloc,
        const CtrName& ctr_type_name,
        const ApiProfileCtrID<Profile>& ctr_id
){
    auto ptr = memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<Profile>>(alloc);
    return find_or_create(ptr, ctr_type_name, ctr_id);
}

// A container of a read-only snapshot is const: its queries are the
// interface's const functions, a mutation does not compile
// (docs/ctr-api-design.md, section 9).
template <typename CtrName, typename Profile>
CtrSharedPtr<const ICtrApi<CtrName, Profile>> find(
        SnpSharedPtr<ISWMRStoreReadOnlySnapshot<Profile>> alloc,
        const ApiProfileCtrID<Profile>& ctr_id
){
    auto ptr = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(alloc);
    return find<CtrName>(ptr, ctr_id);
}

template <typename CtrName, typename Profile>
CtrSharedPtr<ICtrApi<CtrName, Profile>> find(
        SnpSharedPtr<ISWMRStoreWritableSnapshot<Profile>> alloc,
        const ApiProfileCtrID<Profile>& ctr_id
){
    auto ptr = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(alloc);
    return find<CtrName>(ptr, ctr_id);
}

}
