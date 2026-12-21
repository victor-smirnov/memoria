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

#include <memoria/introspect/row_relation.hpp>
#include <memoria/introspect/store/relations.hpp>
#include <memoria/introspect/store/nodes.hpp>

#include <algorithm>
#include <stdexcept>

namespace memoria::introspect::store {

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

// A column constraint as the sources see it: free, bound to a value, or bound to
// NULL (`col IS NULL`, or a value of a type the column can't hold).
struct Bound {
    bool bound = false;
    std::optional<std::string> text;
    std::optional<std::int64_t> integer;
};

Bound bound(const Bindings& b, std::size_t col) {
    Bound r;
    if (auto* v = b.eq(col)) {
        r.bound = true;
        if (auto t = v->as_text()) r.text = std::string(*t);
        r.integer = v->as_integer();
    }
    return r;
}

std::vector<StorePtr> select_stores(const Registry& reg, const Bindings& b, std::size_t col = 0) {
    auto s = bound(b, col);
    if (!s.bound) return reg.list();
    if (!s.text) return {};
    if (auto st = reg.find(*s.text)) return {st};
    return {};
}

std::optional<Identifier> ident(const std::string& s) {
    if (s.empty()) return std::nullopt;
    return Identifier{s};
}

std::string snapshot_label(const SnapshotRecord& r) {
    std::string s = r.branch ? *r.branch : std::string("-");
    if (r.sequence_id) s += " #" + std::to_string(*r.sequence_id);
    if (r.is_head) s += " head";
    if (r.system) s += " system";
    if (r.transient) s += " transient";
    return s;
}


// ---------------------------------------------------------------- rows

struct StoreRow {
    std::string store_id;
    std::string path;
    std::string kind;
    std::string profile;
    std::optional<std::int64_t> file_size;
    std::optional<std::int64_t> block_size;
    std::optional<bool> clean;
    std::optional<bool> needs_recovery;
    std::optional<bool> has_block_counters;
    bool shared_lock;
};

StoreRow store_row(const InspectedStore& s) {
    return StoreRow{s.name(), s.path(), std::string(to_string(s.kind())), s.profile(), s.file_size(), s.block_size(),
                    s.clean(), s.needs_recovery(), s.has_block_counters(), s.shared_lock()};
}

struct SuperblockRow {
    std::string store_id;
    std::int64_t file_pos;
    std::optional<Identifier> snapshot_id;
    std::int64_t sequence_id;
    std::int64_t cp_sequence_id;
    std::string status;
    std::int64_t version;
    std::string profile_hash;
    std::optional<Identifier> history_root;
    std::optional<Identifier> directory_root;
    std::optional<Identifier> allocator_root;
    std::optional<Identifier> blockmap_root;
    std::int64_t counters_pos;
    std::int64_t counters_size;
    std::optional<std::string> metadata;
    std::string role;
    bool valid;
    std::int64_t file_size;
    std::int64_t superblock_size;
    std::int64_t counters_blocks;
    std::string reclamation;
    std::int64_t eviction_queue_pos;
    std::int64_t eviction_queue_size;
    std::int64_t retired_counters_pos;
    std::int64_t retired_counters_blocks;
    std::int64_t retired_counters_cp;
    std::int64_t retired_counters2_pos;
    std::int64_t retired_counters2_blocks;
    std::int64_t retired_counters2_cp;
    std::string description;
    std::optional<std::string> error;
};

SuperblockRow superblock_row(const InspectedStore& s, const SuperblockRecord& r) {
    auto& i = r.info;
    auto i64 = [](std::uint64_t v) { return static_cast<std::int64_t>(v); };
    SuperblockRow row{
        s.name(), i64(i.file_pos),
        i.snapshot_id.is_set() ? std::optional<Identifier>(Identifier{to_text(i.snapshot_id)}) : std::nullopt,
        i64(i.sequence_id), i64(i.cp_sequence_id), i.clean ? "CLEAN" : "UNCLEAN", i64(i.version),
        std::to_string(i.profile_hash),
        ident(i.history_root.to_std_string()), ident(i.directory_root.to_std_string()),
        ident(i.allocator_root.to_std_string()), ident(i.blockmap_root.to_std_string()),
        i64(i.counters_pos), i64(i.counters_size),
        i.metadata ? std::optional<std::string>(i.metadata->to_std_string()) : std::nullopt,
        r.role, i.magic_ok && i.profile_ok, i64(i.file_size), i64(i.superblock_size), i64(i.counters_blocks),
        i.reclamation.to_std_string(), i64(i.eviction_queue_pos), i64(i.eviction_queue_size),
        i64(i.retired_counters_pos), i64(i.retired_counters_blocks), i64(i.retired_counters_cp),
        i64(i.retired_counters2_pos), i64(i.retired_counters2_blocks), i64(i.retired_counters2_cp),
        i.description.to_std_string(),
        i.metadata_error.is_empty() ? std::nullopt : std::optional<std::string>(i.metadata_error.to_std_string()),
    };
    return row;
}

struct BranchRow {
    std::string store_id;
    std::string name;
    Identifier head_snapshot_id;
};

struct SnapshotRow {
    std::string store_id;
    Identifier snapshot_id;
    std::optional<Identifier> parent_id;
    std::optional<std::string> branch;
    std::optional<std::int64_t> sequence_id;
    std::optional<std::int64_t> superblock_pos;
    bool transient;
    bool system;
    std::optional<std::int64_t> timestamp;
    std::optional<std::int64_t> ttl;
    std::optional<std::int64_t> flags;
    bool is_head;
    std::int64_t child_idx;
    std::optional<std::int64_t> cp_sequence_id;
};

SnapshotRow snapshot_row(const InspectedStore& s, const SnapshotRecord& r) {
    return SnapshotRow{
        s.name(), Identifier{r.snapshot_id},
        r.parent_id ? std::optional<Identifier>(Identifier{*r.parent_id}) : std::nullopt,
        r.branch, r.sequence_id, r.superblock_pos, r.transient, r.system, r.timestamp, r.ttl, r.flags,
        r.is_head, r.child_idx, r.cp_sequence_id,
    };
}

// Node counts walk the whole tree, so they are computed on the first read of one
// of those columns, once per row.
struct NodeCounts {
    CtrRef ctr;
    SnapshotPtr snapshot;   // keeps the container's snapshot open
    bool done = false;
    std::optional<CtrStats> stats;

    const CtrStats* get() {
        if (!done) {
            done = true;
            if (ctr) {
                try {
                    stats = ctr->stats(true);
                }
                catch (...) {
                    stats.reset();
                }
            }
        }
        return stats ? &*stats : nullptr;
    }
};

struct ContainerRow {
    std::string store_id;
    Identifier snapshot_id;
    std::optional<Identifier> ctr_id;
    std::optional<std::string> system_kind;
    std::optional<std::string> type_name;
    std::optional<std::string> datatype;
    std::optional<std::string> type_hash;
    std::optional<Identifier> root_block_id;
    std::optional<std::int64_t> height;
    std::optional<std::int64_t> size;
    std::shared_ptr<NodeCounts> counts;
    std::optional<std::string> error;
};

ContainerRow container_row(const InspectedStore& s, const SnapshotPtr& snp, const ContainerEntry& e) {
    ContainerRow row{s.name(), Identifier{snp->id()}, Identifier{e.ctr_id_text}, e.system_kind,
                     {}, {}, {}, {}, {}, {}, std::make_shared<NodeCounts>(), {}};
    try {
        auto ctr = snp->find(e.ctr_id);
        if (!ctr) {
            row.error = "the container is listed but not found";
            return row;
        }
        row.type_name = ctr->describe_type().to_std_string();
        row.datatype = ctr->describe_datatype().to_std_string();
        row.type_hash = std::to_string(ctr->type_hash());
        auto st = ctr->stats(false);
        row.root_block_id = Identifier{to_text(st.root_id)};
        row.height = static_cast<std::int64_t>(st.height);
        row.size = static_cast<std::int64_t>(st.size);
        row.counts->ctr = std::move(ctr);
        row.counts->snapshot = snp;
    }
    catch (...) {
        row.error = error_text(std::current_exception());
    }
    return row;
}

// The row of a snapshot that cannot be opened: no container, the error.
ContainerRow snapshot_error_row(const InspectedStore& s, const std::string& snapshot_id, const std::string& error) {
    return ContainerRow{s.name(), Identifier{snapshot_id}, {}, {}, {}, {}, {}, {}, {}, {}, std::make_shared<NodeCounts>(),
                        "cannot open the snapshot: " + error};
}

struct PropertyRow {
    std::string store_id;
    Identifier snapshot_id;
    Identifier ctr_id;
    std::string key;
    std::string value;
};

struct ReferenceRow {
    std::string store_id;
    Identifier snapshot_id;
    Identifier ctr_id;
    std::string key;
    Identifier ref_ctr_id;
};

struct CheckRow {
    std::string store_id;
    std::optional<Identifier> snapshot_id;
    std::optional<Identifier> ctr_id;
    std::optional<Identifier> block_id;
    std::string severity;
    std::string message;
};

CheckRow check_row(const InspectedStore& s, const Finding& f) {
    return CheckRow{
        s.name(),
        f.snapshot_id ? std::optional<Identifier>(Identifier{*f.snapshot_id}) : std::nullopt,
        f.ctr_id ? std::optional<Identifier>(Identifier{*f.ctr_id}) : std::nullopt,
        std::nullopt, f.severity, f.message,
    };
}

// The snapshots a {store_id, snapshot_id?} read selects in one store, opened;
// each is the snapshot or the error that kept it from opening.
struct Opened {
    const SnapshotRecord* record;
    SnapshotPtr snapshot;
    std::string error;
};

std::vector<const SnapshotRecord*> select_snapshots(const InspectedStore& st, const Bound& snapshot_id) {
    std::vector<const SnapshotRecord*> out;
    if (snapshot_id.bound) {
        if (snapshot_id.text)
            if (auto* r = st.snapshot(*snapshot_id.text)) out.push_back(r);
        return out;
    }
    for (auto& r: st.snapshots()) out.push_back(&r);
    return out;
}

Opened try_open(InspectedStore& st, const SnapshotRecord* r) {
    try {
        return Opened{r, st.open_snapshot(r->snapshot_id), {}};
    }
    catch (...) {
        return Opened{r, nullptr, error_text(std::current_exception())};
    }
}

// The containers a {ctr_id?} binding selects in an open snapshot.
std::vector<const ContainerEntry*> select_containers(Snapshot& snp, const Bound& ctr_id) {
    std::vector<const ContainerEntry*> out;
    if (ctr_id.bound) {
        if (ctr_id.text)
            if (auto* c = snp.container(*ctr_id.text)) out.push_back(c);
        return out;
    }
    for (auto& c: snp.containers()) out.push_back(&c);
    return out;
}


// The readable containers a {store_id, snapshot_id?, ctr_id?} read selects
// (columns 0, 1, 2); the containers relation reports the rest.
struct CtrVisit {
    StorePtr st;
    SnapshotPtr snp;
    const ContainerEntry* e;
    CtrRef ctr;
};

std::generator<CtrVisit> visit_containers(std::shared_ptr<const Registry> reg, const Bindings& b) {
    auto snp_id = bound(b, 1);
    auto ctr_id = bound(b, 2);
    for (auto& st: select_stores(*reg, b))
        for (auto* r: select_snapshots(*st, snp_id)) {
            auto o = try_open(*st, r);
            if (!o.snapshot) continue;
            for (auto* e: select_containers(*o.snapshot, ctr_id)) {
                CtrRef ctr;
                try {
                    ctr = o.snapshot->find(e->ctr_id);
                }
                catch (...) {
                }
                if (ctr) co_yield CtrVisit{st, o.snapshot, e, std::move(ctr)};
            }
        }
}


// ---------------------------------------------------------------- levels

class StoreObjects final: public ObjectLevel {
public:
    std::string_view kind() const override { return "store"; }
    std::generator<ObjectRow> all(StorePtr st) const override {
        co_yield ObjectRow{st->name(), "store", Identifier{st->name()}, std::string(to_string(st->kind())) + " " + st->path()};
    }
    std::generator<ObjectRow> lookup(StorePtr st, std::string id) const override {
        if (id == st->name()) co_yield ObjectRow{st->name(), "store", Identifier{st->name()}, std::string(to_string(st->kind())) + " " + st->path()};
    }
};

class SnapshotObjects final: public ObjectLevel {
public:
    std::string_view kind() const override { return "snapshot"; }
    std::generator<ObjectRow> all(StorePtr st) const override {
        for (auto& r: st->snapshots()) co_yield ObjectRow{st->name(), "snapshot", Identifier{r.snapshot_id}, snapshot_label(r)};
    }
    std::generator<ObjectRow> lookup(StorePtr st, std::string id) const override {
        if (auto* r = st->snapshot(id)) co_yield ObjectRow{st->name(), "snapshot", Identifier{r->snapshot_id}, snapshot_label(*r)};
    }
};

class ContainerObjects final: public ObjectLevel {
    static std::optional<std::string> label(Snapshot& snp, const ContainerEntry& e) {
        if (e.system_kind) return e.system_kind;
        try {
            if (auto ctr = snp.find(e.ctr_id)) return ctr->describe_datatype().to_std_string();
        }
        catch (...) {
        }
        return std::nullopt;
    }

public:
    std::string_view kind() const override { return "container"; }
    std::generator<ObjectRow> all(StorePtr st) const override {
        for (auto& r: st->snapshots()) {
            auto o = try_open(*st, &r);
            if (!o.snapshot) continue;
            for (auto& e: o.snapshot->containers())
                co_yield ObjectRow{st->name(), "container", Identifier{container_object_id(r.snapshot_id, e.ctr_id_text)}, label(*o.snapshot, e)};
        }
    }
    std::generator<ObjectRow> lookup(StorePtr st, std::string id) const override {
        auto parts = parse_container_object_id(id);
        if (!parts) co_return;
        auto* r = st->snapshot(parts->first);
        if (!r) co_return;
        auto o = try_open(*st, r);
        if (!o.snapshot) co_return;
        if (auto* e = o.snapshot->container(parts->second))
            co_yield ObjectRow{st->name(), "container", Identifier{id}, label(*o.snapshot, *e)};
    }
};

class StoreToSnapshot final: public EdgeLevel {
public:
    std::string_view parent_kind() const override { return "store"; }
    std::string_view child_kind() const override { return "snapshot"; }
    std::generator<EdgeRow> all(StorePtr st) const override {
        for (auto i: st->roots()) {
            auto& r = st->snapshots()[i];
            co_yield EdgeRow{st->name(), "store", Identifier{st->name()}, "snapshot", Identifier{r.snapshot_id}, r.child_idx};
        }
    }
    std::generator<EdgeRow> children(StorePtr st, std::string parent_id) const override {
        if (parent_id != st->name()) co_return;
        for (auto i: st->roots()) {
            auto& r = st->snapshots()[i];
            co_yield EdgeRow{st->name(), "store", Identifier{st->name()}, "snapshot", Identifier{r.snapshot_id}, r.child_idx};
        }
    }
    std::generator<EdgeRow> parents(StorePtr st, std::string child_id) const override {
        if (auto* r = st->snapshot(child_id); r && !r->parent_id)
            co_yield EdgeRow{st->name(), "store", Identifier{st->name()}, "snapshot", Identifier{r->snapshot_id}, r->child_idx};
    }
};

class SnapshotToSnapshot final: public EdgeLevel {
public:
    std::string_view parent_kind() const override { return "snapshot"; }
    std::string_view child_kind() const override { return "snapshot"; }
    std::generator<EdgeRow> all(StorePtr st) const override {
        for (auto& r: st->snapshots())
            if (r.parent_id) co_yield edge(*st, r);
    }
    std::generator<EdgeRow> children(StorePtr st, std::string parent_id) const override {
        if (auto* p = st->snapshot(parent_id))
            for (auto c: p->children) co_yield edge(*st, st->snapshots()[c]);
    }
    std::generator<EdgeRow> parents(StorePtr st, std::string child_id) const override {
        if (auto* r = st->snapshot(child_id); r && r->parent_id) co_yield edge(*st, *r);
    }

private:
    static EdgeRow edge(const InspectedStore& st, const SnapshotRecord& r) {
        return EdgeRow{st.name(), "snapshot", Identifier{*r.parent_id}, "snapshot", Identifier{r.snapshot_id}, r.child_idx};
    }
};

class SnapshotToContainer final: public EdgeLevel {
public:
    std::string_view parent_kind() const override { return "snapshot"; }
    std::string_view child_kind() const override { return "container"; }
    std::generator<EdgeRow> all(StorePtr st) const override {
        for (auto& r: st->snapshots())
            for (auto& e: edges_of(*st, r.snapshot_id)) co_yield e;
    }
    std::generator<EdgeRow> children(StorePtr st, std::string parent_id) const override {
        if (st->snapshot(parent_id))
            for (auto& e: edges_of(*st, parent_id)) co_yield e;
    }
    std::generator<EdgeRow> parents(StorePtr st, std::string child_id) const override {
        auto parts = parse_container_object_id(child_id);
        if (!parts || !st->snapshot(parts->first)) co_return;
        for (auto& e: edges_of(*st, parts->first))
            if (e.child_id.text == child_id) co_yield e;
    }

private:
    static std::vector<EdgeRow> edges_of(InspectedStore& st, const std::string& snapshot_id) {
        std::vector<EdgeRow> out;
        auto o = try_open(st, st.snapshot(snapshot_id));
        if (!o.snapshot) return out;   // the containers relation has the error
        std::int64_t ord = 0;
        for (auto& c: o.snapshot->containers())
            out.push_back(EdgeRow{st.name(), "snapshot", Identifier{snapshot_id}, "container",
                                  Identifier{container_object_id(snapshot_id, c.ctr_id_text)}, ord++});
        return out;
    }
};

}

Levels default_levels() {
    Levels l;
    l.add_object(std::make_shared<StoreObjects>());
    l.add_object(std::make_shared<SnapshotObjects>());
    l.add_object(std::make_shared<ContainerObjects>());
    l.add_edge(std::make_shared<StoreToSnapshot>());
    l.add_edge(std::make_shared<SnapshotToSnapshot>());
    l.add_edge(std::make_shared<SnapshotToContainer>());
    add_node_levels(l);
    return l;
}

std::string container_object_id(std::string_view snapshot_id, std::string_view ctr_id) {
    std::string s(snapshot_id);
    s += '/';
    s += ctr_id;
    return s;
}

std::optional<std::pair<std::string, std::string>> parse_container_object_id(std::string_view id) {
    auto slash = id.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 == id.size()) return std::nullopt;
    return std::pair{std::string(id.substr(0, slash)), std::string(id.substr(slash + 1))};
}

Catalog make_store_catalog(RegistryPtr registry, Levels levels) {
    if (!registry) throw std::invalid_argument("make_store_catalog: no registry");
    auto reg = std::shared_ptr<const Registry>(registry);
    auto lv = std::make_shared<const Levels>(std::move(levels));
    Catalog c;

    c.add(RowRelation<StoreRow>("stores", "The stores open for inspection, one row each.")
        .column("store_id", &StoreRow::store_id, "The name the store was opened under.")
        .column("path", &StoreRow::path, "The store file.")
        .column("kind", &StoreRow::kind, "swmr-cow, swmr-cowlite, lmdb or memory, detected from the file.")
        .column("profile", &StoreRow::profile, "The profile's type name: CowProfile, CowLiteProfile, NoCowProfile.")
        .column("file_size", &StoreRow::file_size, "Size of the file in bytes.")
        .column("block_size", &StoreRow::block_size, "SWMR: the basic block size; NULL for other kinds.")
        .column("clean", &StoreRow::clean, "SWMR: 1 when the store was closed cleanly; NULL for other kinds.")
        .column("needs_recovery", &StoreRow::needs_recovery, "SWMR: 1 when a writable open would recover it; NULL for other kinds.")
        .column("has_block_counters", &StoreRow::has_block_counters, "SWMR: 1 when the on-disk block counters were loaded (a clean store).")
        .column("shared_lock", &StoreRow::shared_lock, "1 when the open took a shared lock (--lock).")
        .pattern({"store_id"}, 1, 1)
        .pattern({}, 10, 4)
        .build([reg](const Bindings& b) -> std::generator<StoreRow> {
            for (auto& st: select_stores(*reg, b)) co_yield store_row(*st);
        }));

    c.add(RowRelation<SuperblockRow>("superblocks",
            "SWMR superblocks: the two header slots (role header, at 0 and one block) and the superblock of each "
            "snapshot in the history (role snapshot). Read at open; other kinds have none.")
        .column("store_id", &SuperblockRow::store_id, "Store name.")
        .column("file_pos", &SuperblockRow::file_pos, "File position of the superblock in bytes.")
        .column("snapshot_id", &SuperblockRow::snapshot_id, "The snapshot it describes; NULL when not set.")
        .column("sequence_id", &SuperblockRow::sequence_id, "Snapshot sequence id.")
        .column("cp_sequence_id", &SuperblockRow::cp_sequence_id, "Consistency point sequence id; the header slot with the larger one is current.")
        .column("status", &SuperblockRow::status, "CLEAN or UNCLEAN.")
        .column("version", &SuperblockRow::version, "Superblock format version.")
        .column("profile_hash", &SuperblockRow::profile_hash, "Profile type hash, decimal u64.")
        .column("history_root", &SuperblockRow::history_root, "Root block of the history container.")
        .column("directory_root", &SuperblockRow::directory_root, "Root block of the directory container.")
        .column("allocator_root", &SuperblockRow::allocator_root, "Root block of the allocation map.")
        .column("blockmap_root", &SuperblockRow::blockmap_root, "Root block of the block map (Cow profile); NULL when not set.")
        .column("counters_pos", &SuperblockRow::counters_pos, "File position of the block counters.")
        .column("counters_size", &SuperblockRow::counters_size, "Number of stored block counters.")
        .column("metadata", &SuperblockRow::metadata, "The metadata document as SDN text; NULL when unreadable (see error).")
        .column("role", &SuperblockRow::role, "header or snapshot.")
        .column("valid", &SuperblockRow::valid, "1 when the magic numbers and the profile hash match.")
        .column("file_size", &SuperblockRow::file_size, "The store's size as this snapshot sees it, the bytes its allocation map covers; the file may be larger.")
        .column("superblock_size", &SuperblockRow::superblock_size, "Superblock size in bytes.")
        .column("counters_blocks", &SuperblockRow::counters_blocks, "Basic blocks the counters take.")
        .column("reclamation", &SuperblockRow::reclamation, "COUNTERS (SWMR's block counters) or QUEUE (an OLTP store's eviction queue).")
        .column("eviction_queue_pos", &SuperblockRow::eviction_queue_pos, "QUEUE: file position of the eviction queue the consistency point left.")
        .column("eviction_queue_size", &SuperblockRow::eviction_queue_size, "QUEUE: the number of its entries, blocks the first commit after an open frees.")
        .column("retired_counters_pos", &SuperblockRow::retired_counters_pos, "File position of the counters run a growth retired; see retired_counters_blocks.")
        .column("retired_counters_blocks", &SuperblockRow::retired_counters_blocks, "Basic blocks of the retired counters run, 0 when there is none.")
        .column("retired_counters_cp", &SuperblockRow::retired_counters_cp, "The consistency point whose prepare frees the retired counters run.")
        .column("retired_counters2_pos", &SuperblockRow::retired_counters2_pos, "The second retired run (format 10): one retired since the last consistency point while the first waits; its file position.")
        .column("retired_counters2_blocks", &SuperblockRow::retired_counters2_blocks, "Basic blocks of the second retired counters run, 0 when there is none.")
        .column("retired_counters2_cp", &SuperblockRow::retired_counters2_cp, "The consistency point whose prepare frees the second retired counters run.")
        .column("description", &SuperblockRow::description, "The text the store writes at the start of the superblock.")
        .column("error", &SuperblockRow::error, "Why the metadata could not be read; NULL when it could.")
        .pattern({"store_id", "file_pos"}, 2, 1)
        .pattern({"store_id"}, 20, 10)
        .pattern({}, 60, 30)
        .build([reg](const Bindings& b) -> std::generator<SuperblockRow> {
            auto pos = bound(b, 1);
            for (auto& st: select_stores(*reg, b)) {
                if (pos.bound) {
                    if (pos.integer)
                        if (auto* r = st->superblock(*pos.integer)) co_yield superblock_row(*st, *r);
                    continue;
                }
                for (auto& r: st->superblocks()) co_yield superblock_row(*st, r);
            }
        }));

    c.add(RowRelation<BranchRow>("branches", "Named branches and their head snapshots.")
        .column("store_id", &BranchRow::store_id, "Store name.")
        .column("name", &BranchRow::name, "Branch name.")
        .column("head_snapshot_id", &BranchRow::head_snapshot_id, "The branch's head snapshot.")
        .pattern({"store_id", "name"}, 2, 1)
        .pattern({"store_id"}, 5, 3)
        .pattern({}, 15, 10)
        .build([reg](const Bindings& b) -> std::generator<BranchRow> {
            auto name = bound(b, 1);
            for (auto& st: select_stores(*reg, b)) {
                for (auto& br: st->branches()) {
                    if (name.bound && (!name.text || *name.text != br.name)) continue;
                    co_yield BranchRow{st->name(), br.name, Identifier{br.head_snapshot_id}};
                }
            }
        }));

    c.add(RowRelation<SnapshotRow>("snapshots",
            "The snapshot history, a tree by parent_id: bind parent_id (IS NULL for the roots) or snapshot_id "
            "with store_id for point lookups in WITH RECURSIVE.")
        .column("store_id", &SnapshotRow::store_id, "Store name.")
        .column("snapshot_id", &SnapshotRow::snapshot_id, "Snapshot id.")
        .column("parent_id", &SnapshotRow::parent_id, "Parent snapshot; NULL for the root.")
        .column("branch", &SnapshotRow::branch, "Branch it was committed to (memory store: the branch it heads).")
        .column("sequence_id", &SnapshotRow::sequence_id, "SWMR sequence id; NULL for other kinds.")
        .column("superblock_pos", &SnapshotRow::superblock_pos, "SWMR: file position of its superblock (superblocks.file_pos).")
        .column("transient", &SnapshotRow::transient, "1 for a transient (evictable) snapshot.")
        .column("system", &SnapshotRow::system, "1 for a system snapshot (made by close or flush).")
        .column("timestamp", &SnapshotRow::timestamp, "SWMR history entry timestamp; NULL when the entry is not written yet.")
        .column("ttl", &SnapshotRow::ttl, "Time to live, when the entry has one.")
        .column("flags", &SnapshotRow::flags, "SWMR history entry flags; memory store: the snapshot status.")
        .column("is_head", &SnapshotRow::is_head, "1 when it is the head of a branch.")
        .column("child_idx", &SnapshotRow::child_idx, "Position among the parent's children, by sequence id.")
        .column("cp_sequence_id", &SnapshotRow::cp_sequence_id, "SWMR consistency point sequence id.")
        .pattern({"store_id", "snapshot_id"}, 2, 1)
        .pattern({"store_id", "parent_id"}, 4, 2)
        .pattern({"store_id"}, 100, 100)
        .pattern({}, 300, 300)
        .build([reg](const Bindings& b) -> std::generator<SnapshotRow> {
            auto id = bound(b, 1);
            auto parent = bound(b, 2);
            for (auto& st: select_stores(*reg, b)) {
                if (id.bound) {
                    if (id.text)
                        if (auto* r = st->snapshot(*id.text)) co_yield snapshot_row(*st, *r);
                }
                else if (parent.bound) {
                    if (!parent.text) {
                        for (auto i: st->roots()) co_yield snapshot_row(*st, st->snapshots()[i]);
                    }
                    else if (auto* p = st->snapshot(*parent.text)) {
                        for (auto i: p->children) co_yield snapshot_row(*st, st->snapshots()[i]);
                    }
                }
                else {
                    for (auto& r: st->snapshots()) co_yield snapshot_row(*st, r);
                }
            }
        }));

    using CR = ContainerRow;
    auto counted = [](auto field) {
        return [field](const CR& r) -> std::optional<std::int64_t> {
            if (auto* s = r.counts->get()) return static_cast<std::int64_t>(s->*field);
            return std::nullopt;
        };
    };
    c.add(RowRelation<ContainerRow>("containers",
            "Containers of each snapshot, the system containers (directory, allocator, history, blockmap) first. "
            "A snapshot that cannot be opened gives one row with ctr_id NULL and the error.")
        .column("store_id", &CR::store_id, "Store name.")
        .column("snapshot_id", &CR::snapshot_id, "Snapshot id.")
        .column("ctr_id", &CR::ctr_id, "Container id; NULL in a snapshot error row.")
        .column("system_kind", &CR::system_kind, "directory, allocator, history or blockmap; NULL for a data container.")
        .column("type_name", &CR::type_name, "The container's type.")
        .column("datatype", &CR::datatype, "The container's datatype signature, e.g. Set<Varchar>.")
        .column("type_hash", &CR::type_hash, "Container type hash, decimal u64.")
        .column("root_block_id", &CR::root_block_id, "Root block id (nodes.block_id).")
        .column("height", &CR::height, "Tree levels, 1 for a single leaf.")
        .column("size", &CR::size, "Entries in the container's first stream.")
        .column("branch_nodes", ValueType::integer, counted(&CtrStats::branch_nodes), "Branch nodes; walks the tree when read.")
        .column("leaf_nodes", ValueType::integer, counted(&CtrStats::leaf_nodes), "Leaf nodes; walks the tree when read.")
        .column("bytes", ValueType::integer, counted(&CtrStats::bytes), "Sum of the nodes' block sizes; walks the tree when read.")
        .column("error", &CR::error, "Why the container or its snapshot could not be read; NULL when it could.")
        .pattern({"store_id", "snapshot_id", "ctr_id"}, 10, 1)
        .pattern({"store_id", "snapshot_id"}, 50, 8)
        .pattern({"store_id"}, 5000, 800)
        .pattern({}, 15000, 2400)
        .build([reg](const Bindings& b) -> std::generator<ContainerRow> {
            auto snp_id = bound(b, 1);
            auto ctr_id = bound(b, 2);
            for (auto& st: select_stores(*reg, b)) {
                for (auto* r: select_snapshots(*st, snp_id)) {
                    auto o = try_open(*st, r);
                    if (!o.snapshot) {
                        co_yield snapshot_error_row(*st, r->snapshot_id, o.error);
                        continue;
                    }
                    for (auto* e: select_containers(*o.snapshot, ctr_id)) co_yield container_row(*st, o.snapshot, *e);
                }
            }
        }));

    c.add(RowRelation<PropertyRow>("ctr_properties", "Container properties: string key and value pairs.")
        .column("store_id", &PropertyRow::store_id, "Store name.")
        .column("snapshot_id", &PropertyRow::snapshot_id, "Snapshot id.")
        .column("ctr_id", &PropertyRow::ctr_id, "Container id.")
        .column("key", &PropertyRow::key, "Property key.")
        .column("value", &PropertyRow::value, "Property value.")
        .pattern({"store_id", "snapshot_id", "ctr_id"}, 10, 2)
        .pattern({"store_id", "snapshot_id"}, 60, 10)
        .pattern({"store_id"}, 6000, 1000)
        .pattern({}, 18000, 3000)
        .build([reg](const Bindings& b) -> std::generator<PropertyRow> {
            for (auto&& v: visit_containers(reg, b)) {
                std::vector<PropertyRow> rows;
                try {
                    v.ctr->for_each_ctr_property([&](U8StringView k, U8StringView val) {
                        rows.push_back(PropertyRow{v.st->name(), Identifier{v.snp->id()}, Identifier{v.e->ctr_id_text},
                                                   std::string(k.data(), k.size()), std::string(val.data(), val.size())});
                    });
                }
                catch (...) {
                    // The containers relation reports it.
                }
                for (auto& r: rows) co_yield r;
            }
        }));

    c.add(RowRelation<ReferenceRow>("ctr_references", "Container references: a key naming another container.")
        .column("store_id", &ReferenceRow::store_id, "Store name.")
        .column("snapshot_id", &ReferenceRow::snapshot_id, "Snapshot id.")
        .column("ctr_id", &ReferenceRow::ctr_id, "Container id.")
        .column("key", &ReferenceRow::key, "Reference key.")
        .column("ref_ctr_id", &ReferenceRow::ref_ctr_id, "The container it names.")
        .pattern({"store_id", "snapshot_id", "ctr_id"}, 10, 2)
        .pattern({"store_id", "snapshot_id"}, 60, 10)
        .pattern({"store_id"}, 6000, 1000)
        .pattern({}, 18000, 3000)
        .build([reg](const Bindings& b) -> std::generator<ReferenceRow> {
            for (auto&& v: visit_containers(reg, b)) {
                std::vector<ReferenceRow> rows;
                try {
                    v.ctr->for_each_ctr_reference([&](U8StringView k, const CtrID& ref) {
                        rows.push_back(ReferenceRow{v.st->name(), Identifier{v.snp->id()}, Identifier{v.e->ctr_id_text},
                                                    std::string(k.data(), k.size()), Identifier{to_text(ref)}});
                    });
                }
                catch (...) {
                }
                for (auto& r: rows) co_yield r;
            }
        }));

    c.add(RowRelation<CheckRow>("checks",
            "Findings of the store's consistency checks, each in its scope: a container (ctr_id), a snapshot as a "
            "whole (ctr_id NULL), the store as a whole (snapshot_id NULL: block counters, allocation map). "
            "No rows: nothing found. Binding store_id runs the store-wide check, snapshot_id one snapshot's, "
            "ctr_id one container's.")
        .column("store_id", &CheckRow::store_id, "Store name.")
        .column("snapshot_id", &CheckRow::snapshot_id, "Snapshot checked; NULL for store-wide checks.")
        .column("ctr_id", &CheckRow::ctr_id, "Container checked; NULL for the snapshot or the store as a whole.")
        .column("block_id", &CheckRow::block_id, "The block, where the check names one (not yet: always NULL).")
        .column("severity", &CheckRow::severity, "ERROR.")
        .column("message", &CheckRow::message, "What the check found.")
        .pattern({"store_id", "snapshot_id", "ctr_id"}, 1000, 1)
        .pattern({"store_id", "snapshot_id"}, 10000, 2)
        .pattern({"store_id"}, 1000000, 10)
        .pattern({}, 3000000, 30)
        .build([reg](const Bindings& b) {
            std::vector<CheckRow> rows;
            auto snp_id = bound(b, 1);
            auto ctr_id = bound(b, 2);
            for (auto& st: select_stores(*reg, b)) {
                if (!snp_id.bound) {
                    for (auto& f: st->check()) rows.push_back(check_row(*st, f));
                    continue;
                }
                for (auto* r: select_snapshots(*st, snp_id)) {
                    auto o = try_open(*st, r);
                    if (!o.snapshot) {
                        rows.push_back(check_row(*st, Finding{r->snapshot_id, std::nullopt, "ERROR", "cannot open the snapshot: " + o.error}));
                        continue;
                    }
                    if (!ctr_id.bound) {
                        for (auto& f: o.snapshot->check()) rows.push_back(check_row(*st, f));
                        continue;
                    }
                    for (auto* e: select_containers(*o.snapshot, ctr_id)) {
                        try {
                            auto ctr = o.snapshot->find(e->ctr_id);
                            if (!ctr) continue;
                            ctr->check([&](CheckSeverity, const U8String& msg) {
                                rows.push_back(check_row(*st, Finding{r->snapshot_id, e->ctr_id_text, "ERROR", msg.to_std_string()}));
                            });
                        }
                        catch (...) {
                            rows.push_back(check_row(*st, Finding{r->snapshot_id, e->ctr_id_text, "ERROR",
                                                                  "check failed: " + error_text(std::current_exception())}));
                        }
                    }
                }
            }
            return rows;
        }));

    add_node_relations(c, reg);

    c.add(RowRelation<EdgeRow>("edges",
            "Every object linked to its children across levels: store -> snapshot (history roots), snapshot -> "
            "snapshot (history), snapshot -> container, container -> node, node -> node, node -> packed_struct, "
            "node, packed_struct and field -> field. Bind parent_id (and parent_kind) to walk down, child_id "
            "to walk up; ids as in objects.")
        .column("store_id", &EdgeRow::store_id, "Store name.")
        .column("parent_kind", &EdgeRow::parent_kind, "Kind of the parent object: store, snapshot, container, node, packed_struct, field.")
        .column("parent_id", &EdgeRow::parent_id, "Parent object id.")
        .column("child_kind", &EdgeRow::child_kind, "Kind of the child object: snapshot, container, node, packed_struct, field.")
        .column("child_id", &EdgeRow::child_id, "Child object id.")
        .column("ord", &EdgeRow::ord, "Position among the parent's children of this kind.")
        .pattern({"store_id", "parent_kind", "parent_id"}, 8, 8)
        .pattern({"store_id", "parent_id"}, 12, 8)
        .pattern({"store_id", "child_kind", "child_id"}, 4, 1)
        .pattern({"store_id", "child_id"}, 8, 1)
        .pattern({"store_id"}, 2000, 1000)
        .pattern({}, 6000, 3000)
        .build([reg, lv](const Bindings& b) -> std::generator<EdgeRow> {
            auto pk = bound(b, 1);
            auto pid = bound(b, 2);
            auto ck = bound(b, 3);
            auto cid = bound(b, 4);
            auto kind_ok = [](const Bound& k, std::string_view kind) { return !k.bound || (k.text && *k.text == kind); };
            for (auto& st: select_stores(*reg, b)) {
                for (auto& level: lv->edges()) {
                    if (!kind_ok(pk, level->parent_kind()) || !kind_ok(ck, level->child_kind())) continue;
                    if (pid.bound) {
                        if (pid.text)
                            for (auto&& e: level->children(st, *pid.text)) co_yield e;
                    }
                    else if (cid.bound) {
                        if (cid.text)
                            for (auto&& e: level->parents(st, *cid.text)) co_yield e;
                    }
                    else {
                        for (auto&& e: level->all(st)) co_yield e;
                    }
                }
            }
        }));

    c.add(RowRelation<ObjectRow>("objects", "Every object of every level with a display label; the ids edges uses.")
        .column("store_id", &ObjectRow::store_id, "Store name.")
        .column("kind", &ObjectRow::kind, "store, snapshot, container, node, packed_struct or field.")
        .column("id", &ObjectRow::id, "Object id: the store name, a snapshot id, <snapshot_id>/<ctr_id>, <snapshot_id>/<block_id>, "
                                    "<snapshot_id>/<block_id>/<slot>, <snapshot_id>/<block_id>/<seq>.")
        .column("label", &ObjectRow::label, "Display label.")
        .pattern({"store_id", "kind", "id"}, 3, 1)
        .pattern({"store_id", "id"}, 6, 1)
        .pattern({"store_id", "kind"}, 1000, 300)
        .pattern({"store_id"}, 2000, 1000)
        .pattern({}, 6000, 3000)
        .build([reg, lv](const Bindings& b) -> std::generator<ObjectRow> {
            auto kind = bound(b, 1);
            auto id = bound(b, 2);
            for (auto& st: select_stores(*reg, b)) {
                for (auto& level: lv->objects()) {
                    if (kind.bound && (!kind.text || *kind.text != level->kind())) continue;
                    if (id.bound) {
                        if (id.text)
                            for (auto&& o: level->lookup(st, *id.text)) co_yield o;
                    }
                    else {
                        for (auto&& o: level->all(st)) co_yield o;
                    }
                }
            }
        }));

    add_block_relations(c, registry);
    return c;
}

}
