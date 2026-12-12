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

// The stores a datascope session inspects (docs/datascope-design.md, step 3).
//
// A Registry holds stores by name (the store_id of every store relation). Each is
// opened for inspection, so nothing writes to its files: SWMR stores with
// SWMRParams::inspect(), LMDB with inspect_lmdb_store(), the memory store loaded
// from its file into memory. What the store relations read again and again (the
// history, the branches, the superblocks) is read once at open; snapshots are
// opened on demand, read-only, and kept in a bounded cache per store, so a join
// over containers does not reopen a snapshot per row.
//
// Ids are text in Memoria's canonical form (UID256 as "{1|...}", block ids as
// their own to_u8()).

#include <memoria/profiles/core_api/core_api_profile.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/core/container/ctr_referenceable.hpp>

#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace memoria {
template <typename> class IMemorySnapshot;
}

namespace memoria::introspect::store {

using Profile = CoreApiProfile;
using CtrID = ApiProfileCtrID<Profile>;
using SnapshotUID = ApiProfileSnapshotID<Profile>;
using CtrRef = CtrSharedPtr<CtrReferenceable<Profile>>;

// oltp: an SWMR store of CowLite with QUEUE reclamation (docs/oltp-store-design.md).
enum class StoreKind { swmr_cow, swmr_cowlite, lmdb, memory, oltp };

// "swmr-cow", "swmr-cowlite", "lmdb", "memory".
std::string_view to_string(StoreKind k) noexcept;

// The kind of the store file at `path`, from its first blocks:
//   swmr-cow, swmr-cowlite  both SWMR superblock magic numbers at offset 0 and the
//                           profile hash of CowProfile or CowLiteProfile after them
//   lmdb                    the LMDB meta page magic 0xBEEFC0DE after the page
//                           header (offset 16 in LMDB 0.9, 24 in 1.0: that of the
//                           library Memoria is built with) of a file of at least
//                           two 4 KiB pages (a no-subdir LMDB data file; its lock
//                           file is not needed)
//   memory                  the "MEMORIA" signature and the CowProfile hash of a
//                           memory store dump
// Throws std::invalid_argument naming the reason when the file is missing, not a
// regular file, or matches none of these.
StoreKind detect_kind(const std::string& path);

// Initializes Memoria's profile metadata once (InitMemoriaExplicit).
void init_memoria();

// A finding of a check, and the scope it belongs to.
struct Finding {
    std::optional<std::string> snapshot_id;   // none: the store as a whole
    std::optional<std::string> ctr_id;        // none: the snapshot as a whole
    std::string severity;                     // ERROR
    std::string message;
};

std::string to_text(const SnapshotUID& id);
std::string to_text(const AnyID& id);

struct ContainerEntry {
    CtrID ctr_id;
    std::string ctr_id_text;
    std::optional<std::string> system_kind;   // directory, allocator, history, blockmap
};

// One snapshot opened read-only.
class Snapshot {
public:
    virtual ~Snapshot() = default;

    const std::string& id() const noexcept { return id_; }

    // The containers: system containers first (SWMR: directory, allocator, history,
    // blockmap, those whose root is set), then the data containers in directory
    // order. Computed once.
    const std::vector<ContainerEntry>& containers();
    const ContainerEntry* container(std::string_view ctr_id_text);

    // The container; null when the snapshot has no such container. Throws when it
    // cannot be read.
    virtual CtrRef find(const CtrID& ctr_id) = 0;

    // Checks the snapshot. Findings carry the container they belong to, or none for
    // the snapshot as a whole (SWMR: the allocation pool).
    virtual std::vector<Finding> check() = 0;

    // The store's own snapshot, for the block relations: SWMR snapshots and
    // memory store snapshots; null for other kinds.
    virtual SharedPtr<ISWMRStoreReadOnlySnapshot<Profile>> swmr() const { return {}; }
    virtual SnpSharedPtr<IMemorySnapshot<Profile>> memory() const { return {}; }

    // Data a relation derives from the snapshot and keeps while the snapshot is
    // open (an index): made by `make` on the first call with the key.
    std::shared_ptr<void> cached(const std::string& key, const std::function<std::shared_ptr<void>()>& make);

protected:
    explicit Snapshot(std::string id): id_(std::move(id)) {}
    virtual std::vector<ContainerEntry> list_containers() = 0;

private:
    std::string id_;
    std::optional<std::vector<ContainerEntry>> containers_;
    std::mutex cache_mutex_;
    std::map<std::string, std::shared_ptr<void>> cache_;
};

using SnapshotPtr = std::shared_ptr<Snapshot>;

struct SnapshotRecord {
    std::string snapshot_id;
    std::optional<std::string> parent_id;
    std::optional<std::string> branch;
    std::optional<std::int64_t> sequence_id;
    std::optional<std::int64_t> cp_sequence_id;
    std::optional<std::int64_t> superblock_pos;
    bool transient = false;
    bool system = false;
    std::optional<std::int64_t> timestamp;
    std::optional<std::int64_t> ttl;
    std::optional<std::int64_t> flags;
    bool is_head = false;
    std::int64_t child_idx = 0;            // position among the parent's children (among the roots for a root)
    std::vector<std::size_t> children;     // indices into InspectedStore::snapshots()
};

// Orders `snapshots` in preorder of their parent links, children by sequence
// id (by id where there is none), and sets their `children` and `child_idx`;
// `roots` gets the roots' indices. Snapshots whose parent links form a cycle
// (a damaged store) are each made a root where the cycle is cut, at the least
// of them: none is lost and the result is a forest (M-R10).
void index_snapshot_tree(std::vector<SnapshotRecord>& snapshots, std::vector<std::size_t>& roots);

struct BranchRecord {
    std::string name;
    std::string head_snapshot_id;
};

struct SuperblockRecord {
    std::string role;                      // header (the two slots at 0 and one block) or snapshot
    SWMRSuperblockInfo<Profile> info;
};

struct OpenOptions {
    bool shared_lock = false;              // SWMR: flock(LOCK_SH), fails beside a writer
    std::size_t snapshot_cache = 32;       // open snapshots kept per store
};

class InspectedStore {
public:
    InspectedStore(std::string name, std::string path, StoreKind kind, const OpenOptions& opts);
    ~InspectedStore();

    InspectedStore(const InspectedStore&) = delete;
    InspectedStore& operator=(const InspectedStore&) = delete;

    const std::string& name() const noexcept { return name_; }
    const std::string& path() const noexcept { return path_; }
    StoreKind kind() const noexcept { return kind_; }
    bool is_swmr() const noexcept { return kind_ == StoreKind::swmr_cow || kind_ == StoreKind::swmr_cowlite || kind_ == StoreKind::oltp; }
    const std::string& profile() const noexcept { return profile_; }
    bool shared_lock() const noexcept { return opts_.shared_lock; }

    std::optional<std::int64_t> file_size() const noexcept { return file_size_; }
    std::optional<std::int64_t> block_size() const noexcept { return block_size_; }
    std::optional<bool> clean() const noexcept { return clean_; }
    std::optional<bool> needs_recovery() const noexcept { return needs_recovery_; }
    std::optional<bool> has_block_counters() const noexcept { return has_block_counters_; }

    // The history in preorder (roots first, children by sequence id).
    const std::vector<SnapshotRecord>& snapshots() const noexcept { return snapshots_; }
    const SnapshotRecord* snapshot(std::string_view id) const noexcept;
    const std::vector<std::size_t>& roots() const noexcept { return roots_; }

    const std::vector<BranchRecord>& branches() const noexcept { return branches_; }
    const BranchRecord* branch(std::string_view name) const noexcept;

    // SWMR: the two header slots, then each snapshot's own superblock.
    const std::vector<SuperblockRecord>& superblocks() const noexcept { return superblocks_; }
    const SuperblockRecord* superblock(std::int64_t file_pos) const noexcept;

    // The snapshot, from the cache or opened now. Throws when it is not in the
    // history or cannot be opened.
    SnapshotPtr open_snapshot(std::string_view id);

    // Store-wide check, findings attributed (SWMR: StoreCheckScopeFn; other kinds:
    // every snapshot's check()). An exception ends the check and becomes a finding
    // of the scope it happened in.
    std::vector<Finding> check();

    // The block's reference count from the block counters: SWMR stores whose
    // counters were loaded (has_block_counters()); nothing otherwise.
    std::optional<std::uint64_t> block_refcount(const AnyID& block_id);

    // How many snapshots were opened (cache misses), for tests.
    std::uint64_t snapshot_opens() const noexcept;

    // The SWMR store; null for other kinds.
    SharedPtr<ISWMRStore<Profile>> swmr_store() const noexcept;

    // Data a relation derives from the store and keeps while it is open (an
    // index): made by `make` on the first call with the key.
    std::shared_ptr<void> cached(const std::string& key, const std::function<std::shared_ptr<void>()>& make);

private:
    SnapshotPtr do_open_snapshot(const SnapshotRecord& rec);
    void load_swmr();
    void load_lmdb();
    void load_memory();
    void index();

    std::string name_;
    std::string path_;
    StoreKind kind_;
    OpenOptions opts_;
    std::string profile_;

    std::optional<std::int64_t> file_size_;
    std::optional<std::int64_t> block_size_;
    std::optional<bool> clean_;
    std::optional<bool> needs_recovery_;
    std::optional<bool> has_block_counters_;

    std::vector<SnapshotRecord> snapshots_;
    std::unordered_map<std::string, std::size_t> by_id_;
    std::vector<std::size_t> roots_;
    std::vector<BranchRecord> branches_;
    std::vector<SuperblockRecord> superblocks_;

    struct Handles;
    std::unique_ptr<Handles> handles_;

    mutable std::mutex mutex_;
    std::list<SnapshotPtr> lru_;           // most recently used first
    std::uint64_t opens_ = 0;

    std::mutex cache_mutex_;
    std::map<std::string, std::shared_ptr<void>> cache_;
};

using StorePtr = std::shared_ptr<InspectedStore>;

// Stores by name, in the order they were opened. Thread-safe.
class Registry {
public:
    // Detects the kind and opens the store for inspection. Throws
    // std::invalid_argument for a bad or duplicate name or an unknown file, and
    // what the store throws when it cannot be opened.
    StorePtr open(std::string_view name, std::string_view path, const OpenOptions& opts = {});

    // Throws std::invalid_argument when no store has that name. Cursors that are
    // still reading the store keep it alive until they end.
    void close(std::string_view name);

    StorePtr find(std::string_view name) const;
    std::vector<StorePtr> list() const;

private:
    mutable std::mutex mutex_;
    std::vector<StorePtr> stores_;
};

using RegistryPtr = std::shared_ptr<Registry>;

}
