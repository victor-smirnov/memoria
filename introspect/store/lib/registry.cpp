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

#include <unordered_set>
#include <memoria/core/error_adapters.hpp>
#include <memoria/introspect/store/registry.hpp>

#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/memoria_app_init.hpp>
#include <memoria/profiles/query.hpp>
#include <memoria/core/tools/assert.hpp>

#include <algorithm>
#include <filesystem>
#include <stdexcept>

namespace memoria::introspect::store {

namespace fs = std::filesystem;

namespace {

std::string error_text(std::exception_ptr ep) {
    try {
        std::rethrow_exception(ep);
    }
    catch (const std::exception& e) {
        return e.what();
    }
    catch (...) {
        return "unknown exception";
    }
}

using SWMRSnapshotPtr = SharedPtr<ISWMRStoreReadOnlySnapshot<Profile>>;

// SWMR and LMDB snapshots: the same read-only snapshot interface. SWMR snapshots
// also have the system containers.
class SWMRSnapshot final: public Snapshot {
public:
    SWMRSnapshot(std::string id, SWMRSnapshotPtr snp, bool system_containers):
        Snapshot(std::move(id)), snp_(std::move(snp)), system_(system_containers) {}

    CtrRef find(const CtrID& ctr_id) override { return snp_->find(ctr_id); }

    SWMRSnapshotPtr swmr() const override { return system_ ? snp_ : SWMRSnapshotPtr{}; }

    std::vector<Finding> check() override {
        std::vector<Finding> out;
        std::optional<std::string> scope;
        try {
            snp_->check_scoped(
                [&](CheckSeverity, const U8String& msg) {
                    out.push_back(Finding{this->id(), scope, "ERROR", msg.to_std_string()});
                },
                [&](const Optional<CtrID>& ctr_id) {
                    if (ctr_id) scope = to_text(*ctr_id);
                    else scope.reset();
                });
        }
        catch (...) {
            out.push_back(Finding{this->id(), scope, "ERROR", "check failed: " + error_text(std::current_exception())});
        }
        return out;
    }

protected:
    std::vector<ContainerEntry> list_containers() override {
        std::vector<ContainerEntry> out;
        if (system_) {
            const std::pair<CtrID, const char*> sys[] = {
                {swmr::DirectoryCtrID, "directory"},
                {swmr::AllocationMapCtrID, "allocator"},
                {swmr::HistoryCtrID, "history"},
                {swmr::BlockMapCtrID, "blockmap"},
            };
            // A system container that does not load is listed: its row has
            // the error (Q-R20: a damaged allocation map failed every query
            // that lists the snapshot's containers).
            for (auto& [id, kind]: sys) {
                bool listed = true;
                try {
                    listed = static_cast<bool>(snp_->find(id));
                }
                catch (...) {
                }
                if (listed) out.push_back(ContainerEntry{id, to_text(id), std::string(kind)});
            }
        }
        // A directory that does not read lists no user containers; the
        // directory's own row (system_ only) has the error.
        try {
            for (auto& id: snp_->container_names()) out.push_back(ContainerEntry{id, to_text(id), std::nullopt});
        }
        catch (...) {
        }
        return out;
    }

private:
    SWMRSnapshotPtr snp_;
    bool system_;
};

class MemorySnapshot final: public Snapshot {
public:
    MemorySnapshot(std::string id, SnpSharedPtr<IMemorySnapshot<Profile>> snp):
        Snapshot(std::move(id)), snp_(std::move(snp)) {}

    CtrRef find(const CtrID& ctr_id) override { return snp_->find(ctr_id); }

    SnpSharedPtr<IMemorySnapshot<Profile>> memory() const override { return snp_; }

    // The memory store has no snapshot-wide checks: each container's own.
    std::vector<Finding> check() override {
        std::vector<Finding> out;
        for (auto& c: containers()) {
            try {
                auto ctr = snp_->find(c.ctr_id);
                if (!ctr) continue;
                ctr->check([&](CheckSeverity, const U8String& msg) {
                    out.push_back(Finding{this->id(), c.ctr_id_text, "ERROR", msg.to_std_string()});
                });
            }
            catch (...) {
                out.push_back(Finding{this->id(), c.ctr_id_text, "ERROR", "check failed: " + error_text(std::current_exception())});
            }
        }
        return out;
    }

protected:
    std::vector<ContainerEntry> list_containers() override {
        std::vector<ContainerEntry> out;
        for (auto& id: snp_->container_names()) out.push_back(ContainerEntry{id, to_text(id), std::nullopt});
        return out;
    }

private:
    SnpSharedPtr<IMemorySnapshot<Profile>> snp_;
};

std::int64_t i64(std::uint64_t v) { return static_cast<std::int64_t>(v); }

}

std::string_view to_string(StoreKind k) noexcept {
    switch (k) {
        case StoreKind::swmr_cow: return "swmr-cow";
        case StoreKind::swmr_cowlite: return "swmr-cowlite";
        case StoreKind::oltp: return "oltp";
        case StoreKind::lmdb: return "lmdb";
        case StoreKind::memory: return "memory";
    }
    return "unknown";
}

std::string to_text(const SnapshotUID& id) { return id.to_u8().to_std_string(); }
std::string to_text(const AnyID& id) { return id.to_u8().to_std_string(); }

void init_memoria() {
    static bool done = [] {
        InitMemoriaExplicit();
        return true;
    }();
    (void)done;
}

StoreKind detect_kind(const std::string& path) {
    std::error_code ec;
    auto st = fs::status(path, ec);
    if (ec || !fs::exists(st)) throw std::invalid_argument("open: no file " + path);
    if (!fs::is_regular_file(st)) throw std::invalid_argument("open: " + path + " is not a regular file (an LMDB store is opened by its data file)");

    init_memoria();
    U8String p(path);
    if (is_swmr_store(p)) return StoreKind::swmr_cow;
    if (is_oltp_store(p)) return StoreKind::oltp;
    if (is_lite_swmr_store(p)) return StoreKind::swmr_cowlite;
    if (is_lmdb_store(p)) return StoreKind::lmdb;
    try {
        if (is_memory_store(p)) return StoreKind::memory;
    }
    catch (...) {
        // A file shorter than the signature: none of the kinds.
    }
    throw std::invalid_argument("open: " + path + " is not a Memoria store: no SWMR superblock, LMDB meta page or memory store signature");
}


const std::vector<ContainerEntry>& Snapshot::containers() {
    if (!containers_) containers_ = list_containers();
    return *containers_;
}

const ContainerEntry* Snapshot::container(std::string_view ctr_id_text) {
    for (auto& c: containers())
        if (c.ctr_id_text == ctr_id_text) return &c;
    return nullptr;
}

std::shared_ptr<void> Snapshot::cached(const std::string& key, const std::function<std::shared_ptr<void>()>& make) {
    std::lock_guard lock(cache_mutex_);
    auto& slot = cache_[key];
    if (!slot) slot = make();
    return slot;
}


struct InspectedStore::Handles {
    SharedPtr<ISWMRStore<Profile>> swmr;
    SharedPtr<ILMDBStore<Profile>> lmdb;
    SharedPtr<IMemoryStore<Profile>> memory;
};

InspectedStore::InspectedStore(std::string name, std::string path, StoreKind kind, const OpenOptions& opts):
    name_(std::move(name)), path_(std::move(path)), kind_(kind), opts_(opts), handles_(std::make_unique<Handles>())
{
    init_memoria();
    std::error_code ec;
    auto size = fs::file_size(path_, ec);
    if (!ec) file_size_ = i64(size);

    switch (kind_) {
        case StoreKind::swmr_cow:
        case StoreKind::swmr_cowlite:
        case StoreKind::oltp: load_swmr(); break;
        case StoreKind::lmdb: load_lmdb(); break;
        case StoreKind::memory: load_memory(); break;
    }
    index();
}

InspectedStore::~InspectedStore() {
    lru_.clear();
    if (handles_ && handles_->swmr) {
        try {
            handles_->swmr->close();   // an inspection close writes nothing
        }
        catch (...) {
        }
    }
}

void InspectedStore::load_swmr() {
    auto params = SWMRParams().inspect(opts_.shared_lock);
    auto& s = handles_->swmr;
    s = kind_ == StoreKind::swmr_cow ? open_swmr_store(path_, params) : open_lite_swmr_store(path_, params);

    // The name in the profile's description (memoria/profiles/defs).
    profile_ = s->profile_name().to_std_string();
    block_size_ = i64(s->basic_block_size());
    needs_recovery_ = s->needs_recovery();
    clean_ = !s->needs_recovery();
    has_block_counters_ = s->has_block_counters();

    for (auto& h: s->history_info()) {
        SnapshotRecord r;
        r.snapshot_id = to_text(h.snapshot_id);
        if (h.parent_id) r.parent_id = to_text(*h.parent_id);
        if (!h.branch.is_empty()) r.branch = h.branch.to_std_string();
        r.sequence_id = i64(h.sequence_id);
        r.cp_sequence_id = i64(h.cp_sequence_id);
        r.superblock_pos = i64(h.superblock_pos);
        r.transient = h.transient;
        r.system = h.system;
        if (h.has_metadata) {
            r.timestamp = i64(h.timestamp);
            r.flags = i64(h.flags);
            if (h.ttl) r.ttl = i64(*h.ttl);
        }
        snapshots_.push_back(std::move(r));
    }

    for (auto& name: s->branches()) {
        auto ids = s->snapshots(name);
        if (ids && !ids->empty()) branches_.push_back(BranchRecord{name.to_std_string(), to_text(ids->front())});
    }

    auto bs = s->basic_block_size();
    for (std::uint64_t pos: {std::uint64_t{0}, bs})
        if (auto info = s->superblock_info(pos)) superblocks_.push_back(SuperblockRecord{"header", std::move(*info)});
    std::vector<std::int64_t> seen;
    for (auto& r: snapshots_) {
        auto pos = *r.superblock_pos;
        if (pos == 0 || pos == i64(bs) || std::find(seen.begin(), seen.end(), pos) != seen.end()) continue;
        seen.push_back(pos);
        if (auto info = s->superblock_info(static_cast<std::uint64_t>(pos)))
            superblocks_.push_back(SuperblockRecord{"snapshot", std::move(*info)});
    }
}

void InspectedStore::load_lmdb() {
    auto& s = handles_->lmdb;
    s = inspect_lmdb_store(path_);
    profile_ = std::string(profiles::profile_name<NoCowProfile>);   // the LMDB store's profile

    // One snapshot: the last committed transaction.
    auto snp = s->open();
    SnapshotRecord r;
    r.snapshot_id = to_text(snp->snapshot_id());
    r.is_head = true;
    snapshots_.push_back(std::move(r));

    std::lock_guard lock(mutex_);
    opens_++;
    lru_.push_front(std::make_shared<SWMRSnapshot>(snapshots_.back().snapshot_id, snp, false));
}

void InspectedStore::load_memory() {
    auto& s = handles_->memory;
    s = load_memory_store(U8String(path_));
    profile_ = std::string(profiles::profile_name<CowProfile>);     // the in-memory store's profile

    // A snapshot once (M-R20, M-R10's open item: no visited set; the loader
    // refuses a dump with a cycle since M-R18, this does not rely on it).
    std::unordered_set<std::string> seen;
    std::vector<std::pair<SnapshotUID, std::optional<std::string>>> pending{{s->root_shaphot_id(), std::nullopt}};
    while (!pending.empty()) {
        auto [id, parent] = pending.back();
        pending.pop_back();
        if (!seen.insert(to_text(id)).second) continue;
        SnapshotRecord r;
        r.snapshot_id = to_text(id);
        r.parent_id = parent;
        r.flags = s->snapshot_status(id);
        snapshots_.push_back(std::move(r));
        for (auto& c: s->children_of(id)) pending.emplace_back(c, to_text(id));
    }

    bool has_master = false;
    for (auto& name: s->branch_names()) {
        auto head = s->branch_head(name);
        if (name == "master") has_master = true;
        branches_.push_back(BranchRecord{name.to_std_string(), to_text(head)});
    }
    if (!has_master)
        if (auto m = s->master()) branches_.insert(branches_.begin(), BranchRecord{"master", to_text(m->uuid())});
}

void index_snapshot_tree(std::vector<SnapshotRecord>& snapshots, std::vector<std::size_t>& roots) {
    std::vector<SnapshotRecord> in = std::move(snapshots);
    snapshots.clear();
    roots.clear();
    std::unordered_map<std::string, std::size_t> pos;
    for (std::size_t i = 0; i < in.size(); i++) pos[in[i].snapshot_id] = i;
    std::vector<std::vector<std::size_t>> kids(in.size());
    std::vector<std::size_t> parent(in.size(), in.size());
    std::vector<std::size_t> rts;
    for (std::size_t i = 0; i < in.size(); i++) {
        auto p = in[i].parent_id ? pos.find(*in[i].parent_id) : pos.end();
        if (p == pos.end()) rts.push_back(i);
        else {
            kids[p->second].push_back(i);
            parent[i] = p->second;
        }
    }
    auto less = [&](std::size_t a, std::size_t b) {
        auto sa = in[a].sequence_id.value_or(0), sb = in[b].sequence_id.value_or(0);
        if (sa != sb) return sa < sb;
        return in[a].snapshot_id < in[b].snapshot_id;
    };

    // What the roots reach; the rest sits on cycles of parent links (or
    // hangs from one). Each cycle is cut at its least member, which becomes a
    // root (M-R10: they were indexed at 0, overwriting snapshot 0's children,
    // or out of bounds when every snapshot was on a cycle).
    std::vector<bool> reached(in.size());
    auto reach = [&](std::size_t from) {
        std::vector<std::size_t> st{from};
        while (!st.empty()) {
            auto i = st.back();
            st.pop_back();
            if (reached[i]) continue;
            reached[i] = true;
            for (auto c: kids[i]) st.push_back(c);
        }
    };
    for (auto r: rts) reach(r);
    for (;;) {
        std::size_t cut = in.size();
        for (std::size_t i = 0; i < in.size(); i++) {
            if (!reached[i] && (cut == in.size() || less(i, cut))) cut = i;
        }
        if (cut == in.size()) break;
        // The least unreached snapshot, whose parent chain leads into a
        // cycle: walk up to the cycle and cut it at its least member.
        std::vector<bool> seen(in.size());
        std::size_t at = cut;
        while (!seen[at]) { seen[at] = true; at = parent[at]; }
        std::size_t least = at;
        for (std::size_t i = parent[at]; i != at; i = parent[i]) if (less(i, least)) least = i;
        auto& sib = kids[parent[least]];
        sib.erase(std::find(sib.begin(), sib.end(), least));
        parent[least] = in.size();
        rts.push_back(least);
        reach(least);
    }

    std::sort(rts.begin(), rts.end(), less);
    for (auto& k: kids) std::sort(k.begin(), k.end(), less);

    std::vector<std::size_t> new_index(in.size());
    std::vector<std::pair<std::size_t, std::int64_t>> stack;
    for (std::size_t k = rts.size(); k-- > 0;) stack.emplace_back(rts[k], static_cast<std::int64_t>(k));
    while (!stack.empty()) {
        auto [i, idx] = stack.back();
        stack.pop_back();
        new_index[i] = snapshots.size();
        in[i].child_idx = idx;
        snapshots.push_back(std::move(in[i]));
        auto& ch = kids[i];
        for (std::size_t k = ch.size(); k-- > 0;) stack.emplace_back(ch[k], static_cast<std::int64_t>(k));
    }
    for (std::size_t i = 0; i < in.size(); i++) {
        auto& r = snapshots[new_index[i]];
        r.children.clear();
        for (auto c: kids[i]) r.children.push_back(new_index[c]);
    }
    for (auto r: rts) roots.push_back(new_index[r]);
}

void InspectedStore::index() {
    // Heads: every branch head, and for LMDB the one snapshot.
    for (auto& b: branches_)
        for (auto& r: snapshots_)
            if (r.snapshot_id == b.head_snapshot_id) {
                r.is_head = true;
                if (!r.branch) r.branch = b.name;
            }

    index_snapshot_tree(snapshots_, roots_);
    for (std::size_t i = 0; i < snapshots_.size(); i++) by_id_[snapshots_[i].snapshot_id] = i;
}

const SnapshotRecord* InspectedStore::snapshot(std::string_view id) const noexcept {
    auto it = by_id_.find(std::string(id));
    return it == by_id_.end() ? nullptr : &snapshots_[it->second];
}

const BranchRecord* InspectedStore::branch(std::string_view name) const noexcept {
    for (auto& b: branches_)
        if (b.name == name) return &b;
    return nullptr;
}

const SuperblockRecord* InspectedStore::superblock(std::int64_t file_pos) const noexcept {
    for (auto& s: superblocks_)
        if (i64(s.info.file_pos) == file_pos) return &s;
    return nullptr;
}

SnapshotPtr InspectedStore::open_snapshot(std::string_view id) {
    std::lock_guard lock(mutex_);
    for (auto it = lru_.begin(); it != lru_.end(); ++it)
        if ((*it)->id() == id) {
            auto p = *it;
            lru_.splice(lru_.begin(), lru_, it);
            return p;
        }
    auto* rec = snapshot(id);
    if (!rec) throw std::invalid_argument("store " + name_ + " has no snapshot " + std::string(id));
    auto p = do_open_snapshot(*rec);
    opens_++;
    lru_.push_front(p);
    while (lru_.size() > std::max<std::size_t>(opts_.snapshot_cache, 1)) lru_.pop_back();
    return p;
}

SnapshotPtr InspectedStore::do_open_snapshot(const SnapshotRecord& rec) {
    switch (kind_) {
        case StoreKind::swmr_cow:
        case StoreKind::swmr_cowlite:
        case StoreKind::oltp:
            return std::make_shared<SWMRSnapshot>(rec.snapshot_id, handles_->swmr->open(value_or_throw(SnapshotUID::parse(rec.snapshot_id)), true), true);
        case StoreKind::lmdb:
            return std::make_shared<SWMRSnapshot>(rec.snapshot_id, handles_->lmdb->open(), false);
        case StoreKind::memory: {
            auto snp = handles_->memory->find(value_or_throw(SnapshotUID::parse(rec.snapshot_id)));
            if (!snp) throw std::runtime_error("memory store " + name_ + ": snapshot " + rec.snapshot_id + " is not found");
            return std::make_shared<MemorySnapshot>(rec.snapshot_id, snp);
        }
    }
    throw std::logic_error("unknown store kind");
}

std::vector<Finding> InspectedStore::check() {
    std::vector<Finding> out;
    if (is_swmr()) {
        std::optional<std::string> snp, ctr;
        try {
            handles_->swmr->check_scoped(
                [&](CheckSeverity, const U8String& msg) {
                    out.push_back(Finding{snp, ctr, "ERROR", msg.to_std_string()});
                },
                [&](const Optional<SnapshotUID>& s, const Optional<CtrID>& c) {
                    if (s) snp = to_text(*s); else snp.reset();
                    if (c) ctr = to_text(*c); else ctr.reset();
                });
        }
        catch (...) {
            out.push_back(Finding{snp, ctr, "ERROR", "check failed: " + error_text(std::current_exception())});
        }
        return out;
    }
    for (auto& r: snapshots_) {
        try {
            auto f = open_snapshot(r.snapshot_id)->check();
            out.insert(out.end(), f.begin(), f.end());
        }
        catch (...) {
            out.push_back(Finding{r.snapshot_id, std::nullopt, "ERROR", "cannot open the snapshot: " + error_text(std::current_exception())});
        }
    }
    return out;
}

SharedPtr<ISWMRStore<Profile>> InspectedStore::swmr_store() const noexcept {
    return handles_->swmr;
}

std::shared_ptr<void> InspectedStore::cached(const std::string& key, const std::function<std::shared_ptr<void>()>& make) {
    std::lock_guard lock(cache_mutex_);
    auto& slot = cache_[key];
    if (!slot) slot = make();
    return slot;
}

std::optional<std::uint64_t> InspectedStore::block_refcount(const AnyID& block_id) {
    if (!is_swmr() || !has_block_counters_.value_or(false)) return std::nullopt;
    try {
        return handles_->swmr->count_refs(block_id);
    }
    catch (...) {
        return std::nullopt;
    }
}

std::uint64_t InspectedStore::snapshot_opens() const noexcept {
    std::lock_guard lock(mutex_);
    return opens_;
}


StorePtr Registry::open(std::string_view name, std::string_view path, const OpenOptions& opts) {
    if (name.empty()) throw std::invalid_argument("open: a store needs a name");
    for (char c: name)
        if (c == '=' || c == ' ' || c == '\t' || c == '/')
            throw std::invalid_argument("open: a store name may not contain '=', '/' or spaces: " + std::string(name));
    if (path.empty()) throw std::invalid_argument("open: a store needs a path");
    {
        std::lock_guard lock(mutex_);
        for (auto& s: stores_)
            if (s->name() == name) throw std::invalid_argument("open: a store named " + std::string(name) + " is already open");
    }
    std::string p(path);
    AssertionScope scope;   // a corrupt store fails to open, it does not terminate
    auto kind = detect_kind(p);
    auto st = std::make_shared<InspectedStore>(std::string(name), p, kind, opts);
    std::lock_guard lock(mutex_);
    for (auto& s: stores_)
        if (s->name() == name) throw std::invalid_argument("open: a store named " + std::string(name) + " is already open");
    stores_.push_back(st);
    return st;
}

void Registry::close(std::string_view name) {
    std::lock_guard lock(mutex_);
    for (auto it = stores_.begin(); it != stores_.end(); ++it)
        if ((*it)->name() == name) {
            stores_.erase(it);
            return;
        }
    throw std::invalid_argument("close: no store named " + std::string(name));
}

StorePtr Registry::find(std::string_view name) const {
    std::lock_guard lock(mutex_);
    for (auto& s: stores_)
        if (s->name() == name) return s;
    return nullptr;
}

std::vector<StorePtr> Registry::list() const {
    std::lock_guard lock(mutex_);
    return stores_;
}

}
