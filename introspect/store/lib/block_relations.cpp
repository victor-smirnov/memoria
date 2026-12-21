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

// The block-level relations (docs/datascope-design.md, step 5): blocks, block_map,
// allocation_map, allocation_pool, block_counters, raw_bytes.

#include <memoria/introspect/row_relation.hpp>
#include <memoria/introspect/store/relations.hpp>

#include <memoria/api/allocation_map/allocation_map_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>

#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <unordered_map>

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

struct Opened {
    SnapshotPtr snapshot;
    std::string error;
};

Opened try_open(InspectedStore& st, const SnapshotRecord* r) {
    try {
        return Opened{st.open_snapshot(r->snapshot_id), {}};
    }
    catch (...) {
        return Opened{nullptr, error_text(std::current_exception())};
    }
}

std::int64_t i64(std::uint64_t v) { return static_cast<std::int64_t>(v); }

std::optional<std::string> nonempty(const U8String& s) {
    if (s.is_empty()) return std::nullopt;
    return s.to_std_string();
}

std::optional<Identifier> nonempty_id(const U8String& s) {
    if (s.is_empty()) return std::nullopt;
    return Identifier{s.to_std_string()};
}

bool has_blocks(const InspectedStore& st) { return st.is_swmr() || st.kind() == StoreKind::memory; }


// ---------------------------------------------------------------- blocks

struct BlockRow {
    std::string store_id;
    Identifier snapshot_id;
    std::optional<Identifier> block_id;
    std::optional<std::int64_t> file_pos;
    std::optional<std::int64_t> alloc_level;
    std::optional<std::int64_t> size;
    std::optional<Identifier> ctr_id;
    std::optional<std::string> system_kind;
    std::optional<std::string> ctr_type_hash;
    std::optional<std::string> block_type_hash;
    std::optional<Identifier> header_snapshot_id;
    std::optional<std::int64_t> refcount;
    std::optional<std::string> error;
    std::optional<Identifier> block_uid;
};

BlockRow block_row(const InspectedStore& st, const std::string& snapshot_id, const InspectBlockInfo<Profile>& b) {
    BlockRow r{st.name(), Identifier{snapshot_id}, nonempty_id(b.block_id), {}, {}, {}, nonempty_id(b.ctr_id),
               nonempty(b.system_kind), {}, {}, {}, {}, nonempty(b.error), nonempty_id(b.block_uid)};
    if (b.file_pos) r.file_pos = i64(*b.file_pos);
    if (b.alloc_level) r.alloc_level = i64(*b.alloc_level);
    if (b.refcount) r.refcount = i64(*b.refcount);
    // A block that could not be resolved has no header fields.
    if (b.size || b.ctr_type_hash || b.block_type_hash) {
        r.size = i64(b.size);
        r.ctr_type_hash = std::to_string(b.ctr_type_hash);
        r.block_type_hash = std::to_string(b.block_type_hash);
    }
    if (b.header_snapshot_id.is_set()) r.header_snapshot_id = Identifier{to_text(b.header_snapshot_id)};
    return r;
}

BlockRow snapshot_error_row(const InspectedStore& st, const std::string& snapshot_id, const std::string& error) {
    BlockRow r{st.name(), Identifier{snapshot_id}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, error};
    return r;
}

// The blocks cursor of an open snapshot; null for a store kind without blocks.
InspectCursorPtr<InspectBlockInfo<Profile>> open_blocks(Snapshot& snp, const Optional<CtrID>& ctr) {
    if (auto s = snp.swmr()) return s->inspect_blocks(ctr);
    if (auto m = snp.memory()) return m->inspect_blocks(ctr);
    return nullptr;
}

// The blocks of a snapshot by id, built by one walk on the first point lookup and
// kept while the snapshot stays open.
struct BlockIndex {
    std::unordered_map<std::string, BlockRow> rows;
    std::unordered_multimap<std::string, std::string> by_uid;   // block_uid -> block_id
    std::optional<std::string> error;   // the walk could not start
};

std::shared_ptr<BlockIndex> block_index(InspectedStore& st, Snapshot& snp) {
    return std::static_pointer_cast<BlockIndex>(snp.cached("blocks.index", [&]() -> std::shared_ptr<void> {
        auto idx = std::make_shared<BlockIndex>();
        try {
            auto cur = open_blocks(snp, Optional<CtrID>{});
            InspectBlockInfo<Profile> info;
            while (cur && cur->next(info))
                if (!info.block_id.is_empty()) {
                    idx->rows.emplace(info.block_id.to_std_string(), block_row(st, snp.id(), info));
                    if (!info.block_uid.is_empty()) idx->by_uid.emplace(info.block_uid.to_std_string(), info.block_id.to_std_string());
                }
        }
        catch (...) {
            idx->error = error_text(std::current_exception());
        }
        return idx;
    }));
}

std::generator<BlockRow> block_rows(std::shared_ptr<const Registry> reg, const Bindings& b) {
    auto snp_id = bound(b, 1);
    auto blk_id = bound(b, 2);
    auto ctr_id = bound(b, 6);
    auto blk_uid = bound(b, 13);
    for (auto& st: select_stores(*reg, b)) {
        if (!has_blocks(*st)) continue;
        for (auto* r: select_snapshots(*st, snp_id)) {
            auto o = try_open(*st, r);
            if (!o.snapshot) {
                co_yield snapshot_error_row(*st, r->snapshot_id, "cannot open the snapshot: " + o.error);
                continue;
            }

            // block_id IS NULL selects error rows: a whole walk the cursor filters.
            if (blk_id.bound && blk_id.text) {
                auto idx = block_index(*st, *o.snapshot);
                if (idx->error) {
                    co_yield snapshot_error_row(*st, r->snapshot_id, *idx->error);
                    continue;
                }
                if (auto it = idx->rows.find(*blk_id.text); it != idx->rows.end()) co_yield it->second;
                continue;
            }
            if (blk_uid.bound) {
                if (!blk_uid.text) continue;
                auto idx = block_index(*st, *o.snapshot);
                if (idx->error) {
                    co_yield snapshot_error_row(*st, r->snapshot_id, *idx->error);
                    continue;
                }
                std::vector<BlockRow> rows;
                auto [ub, ue] = idx->by_uid.equal_range(*blk_uid.text);
                for (auto it = ub; it != ue; ++it) rows.push_back(idx->rows.at(it->second));
                for (auto& row: rows) co_yield row;
                continue;
            }

            // ctr_id IS NULL: the memory store's root map, found by a whole walk the
            // cursor filters.
            Optional<CtrID> ctr;
            if (ctr_id.bound && ctr_id.text) {
                const ContainerEntry* e = ctr_id.text ? o.snapshot->container(*ctr_id.text) : nullptr;
                if (!e) continue;
                ctr = e->ctr_id;
            }

            InspectCursorPtr<InspectBlockInfo<Profile>> cur;
            std::string error;
            try {
                cur = open_blocks(*o.snapshot, ctr);
            }
            catch (...) {
                error = error_text(std::current_exception());
            }
            if (!error.empty()) {
                co_yield snapshot_error_row(*st, r->snapshot_id, error);
                continue;
            }
            if (!cur) continue;

            InspectBlockInfo<Profile> info;
            while (true) {
                bool more = false;
                try {
                    more = cur->next(info);
                }
                catch (...) {
                    error = error_text(std::current_exception());
                }
                if (!error.empty()) {
                    co_yield snapshot_error_row(*st, r->snapshot_id, "the block walk stopped: " + error);
                    break;
                }
                if (!more) break;
                co_yield block_row(*st, r->snapshot_id, info);
            }
        }
    }
}


// ---------------------------------------------------------------- block_map

struct BlockMapRow {
    std::string store_id;
    Identifier snapshot_id;
    std::optional<Identifier> block_id;
    std::optional<std::int64_t> file_pos;
    std::optional<std::int64_t> alloc_level;
    std::optional<std::string> error;
};


// ---------------------------------------------------------------- allocation_map

struct AllocationRow {
    std::string store_id;
    Identifier snapshot_id;
    std::optional<std::int64_t> level;
    std::optional<std::int64_t> position;
    std::optional<std::int64_t> size;
    std::optional<std::string> status;
    std::optional<std::int64_t> file_pos;
    std::optional<std::int64_t> bytes;
    std::optional<std::string> error;
};

AllocationRow allocation_row(const InspectedStore& st, const std::string& snapshot_id, const SWMRAllocationRun& run) {
    auto bs = static_cast<std::uint64_t>(st.block_size().value_or(4096));
    return AllocationRow{st.name(), Identifier{snapshot_id}, i64(run.level), i64(run.position), i64(run.size),
                         std::string(run.allocated ? "allocated" : "free"), i64(run.position * bs), i64(run.size * bs), {}};
}

AllocationRow allocation_error_row(const InspectedStore& st, const std::string& snapshot_id, const std::string& error) {
    return AllocationRow{st.name(), Identifier{snapshot_id}, {}, {}, {}, {}, {}, {}, error};
}

struct PoolRow {
    std::string store_id;
    Identifier snapshot_id;
    std::optional<std::int64_t> position;
    std::optional<std::int64_t> size;
    std::optional<std::int64_t> level;
    std::optional<std::int64_t> file_pos;
    std::optional<std::int64_t> bytes;
    std::optional<std::string> error;
};


// ---------------------------------------------------------------- block_counters

struct CounterRow {
    std::string store_id;
    Identifier block_id;
    std::int64_t refcount;
};

struct CounterIndex {
    std::unordered_map<std::string, std::int64_t> counts;
};

std::shared_ptr<CounterIndex> counter_index(InspectedStore& st) {
    return std::static_pointer_cast<CounterIndex>(st.cached("block_counters.index", [&]() -> std::shared_ptr<void> {
        auto idx = std::make_shared<CounterIndex>();
        auto cur = st.swmr_store()->inspect_block_counters();
        SWMRBlockCounter c;
        while (cur->next(c)) idx->counts.emplace(c.block_id.to_std_string(), i64(c.refcount));
        return idx;
    }));
}

bool counters_available(const InspectedStore& st) { return st.is_swmr() && st.has_block_counters().value_or(false); }


// ---------------------------------------------------------------- raw_bytes

constexpr std::int64_t raw_row_width = 16;
constexpr std::int64_t raw_max_length = 16 << 20;

struct RawRow {
    std::string store_id;
    std::int64_t file_pos;
    std::int64_t length;
    std::optional<std::int64_t> offset;
    std::optional<std::string> hex;
    std::optional<Bytes> bytes;
    std::optional<std::string> ascii;
    std::optional<std::string> error;
};

std::string hex_of(std::span<const std::uint8_t> b) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    for (std::size_t i = 0; i < b.size(); i++) {
        if (i) s += ' ';
        s += digits[b[i] >> 4];
        s += digits[b[i] & 15];
    }
    return s;
}

std::string ascii_of(std::span<const std::uint8_t> b) {
    std::string s;
    for (auto c: b) s += (c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : '.';
    return s;
}

std::int64_t file_size_of(const InspectedStore& st) {
    if (auto s = st.swmr_store()) return i64(s->inspect_buffer_size());
    return st.file_size().value_or(0);
}

// The bytes [pos, pos + len) of the store: SWMR from the store's mapping, other
// kinds from the file itself (opened read-only).
std::vector<std::uint8_t> read_range(const InspectedStore& st, std::int64_t pos, std::int64_t len) {
    if (auto s = st.swmr_store()) return s->read_bytes(static_cast<std::uint64_t>(pos), static_cast<std::uint64_t>(len));
    std::ifstream in(st.path(), std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + st.path() + " for reading");
    in.seekg(pos);
    std::vector<std::uint8_t> out(static_cast<std::size_t>(len));
    in.read(reinterpret_cast<char*>(out.data()), len);
    if (in.gcount() != len) throw std::runtime_error("short read from " + st.path());
    return out;
}

std::generator<RawRow> raw_rows(std::shared_ptr<const Registry> reg, const Bindings& b) {
    auto pos_v = bound(b, 1).integer;
    auto len_v = bound(b, 2).integer;
    if (!pos_v || !len_v) co_return;   // bound to a non-integer: nothing equals it
    auto pos = *pos_v, len = *len_v;
    for (auto& st: select_stores(*reg, b)) {
        auto err = [&](std::string e) { return RawRow{st->name(), pos, len, {}, {}, {}, {}, std::move(e)}; };
        auto size = file_size_of(*st);
        if (pos < 0 || len < 0) {
            co_yield err("file_pos and length must not be negative");
            continue;
        }
        if (len > raw_max_length) {
            co_yield err("length exceeds the limit of " + std::to_string(raw_max_length) + " bytes");
            continue;
        }
        if (pos > size) {
            co_yield err("file_pos " + std::to_string(pos) + " is past the end of the file (" + std::to_string(size) + " bytes)");
            continue;
        }
        auto avail = std::min(len, size - pos);
        std::vector<std::uint8_t> data;
        std::string error;
        try {
            data = read_range(*st, pos, avail);
        }
        catch (...) {
            error = error_text(std::current_exception());
        }
        if (!error.empty()) {
            co_yield err(error);
            continue;
        }
        for (std::int64_t off = 0; off < avail; off += raw_row_width) {
            auto n = std::min(raw_row_width, avail - off);
            std::span<const std::uint8_t> row(data.data() + off, static_cast<std::size_t>(n));
            co_yield RawRow{st->name(), pos, len, off, hex_of(row), Bytes(row.begin(), row.end()), ascii_of(row), {}};
        }
        if (avail < len)
            co_yield err("the range ends past the end of the file (" + std::to_string(size) + " bytes) after " +
                         std::to_string(avail) + " bytes");
    }
}

}


void add_block_relations(Catalog& c, RegistryPtr registry) {
    auto reg = std::shared_ptr<const Registry>(registry);

    c.add(RowRelation<BlockRow>("blocks",
            "Every block reachable in a snapshot, system containers included (SWMR: directory, allocator, history, "
            "blockmap; memory store: the root map), from the block's header and where the store keeps it. SWMR and "
            "memory stores; no rows for LMDB. A snapshot that cannot be walked gives a row with block_id NULL and "
            "the error. Binding block_id walks the snapshot once and keeps an index while it stays open.")
        .column("store_id", &BlockRow::store_id, "Store name.")
        .column("snapshot_id", &BlockRow::snapshot_id, "Snapshot id.")
        .column("block_id", &BlockRow::block_id, "Block id (nodes.block_id, containers.root_block_id).")
        .column("file_pos", &BlockRow::file_pos, "SWMR: file position in bytes; NULL for the memory store.")
        .column("alloc_level", &BlockRow::alloc_level, "SWMR: allocation level, the block takes 2^alloc_level basic blocks.")
        .column("size", &BlockRow::size, "Block size in bytes, from the header.")
        .column("ctr_id", &BlockRow::ctr_id, "The container whose tree holds the block; NULL for the memory store's root map.")
        .column("system_kind", &BlockRow::system_kind, "directory, allocator, history or blockmap for a system container; NULL for data.")
        .column("ctr_type_hash", &BlockRow::ctr_type_hash, "Container type hash from the header, decimal u64 (containers.type_hash).")
        .column("block_type_hash", &BlockRow::block_type_hash, "Block (node) type hash from the header, decimal u64.")
        .column("header_snapshot_id", &BlockRow::header_snapshot_id, "The snapshot that wrote the block, from the header.")
        .column("refcount", &BlockRow::refcount, "SWMR: the store's block counter (NULL without counters); memory: the block's references.")
        .column("error", &BlockRow::error, "Why the block or the snapshot can't be read; NULL when it can.")
        .column("block_uid", &BlockRow::block_uid, "The UID in the block's header (nodes.block_uid): memory store, unique per "
                                                   "block version and stable across loads of a dump; SWMR, shared by a block's "
                                                   "copy-on-write versions.")
        .pattern({"store_id", "snapshot_id", "block_id"}, 3, 1)
        .pattern({"store_id", "snapshot_id", "block_uid"}, 4, 1)
        .pattern({"store_id", "block_uid"}, 3000, 3)
        .pattern({"store_id", "snapshot_id", "ctr_id"}, 300, 100)
        .pattern({"store_id", "snapshot_id"}, 3000, 1000)
        .pattern({"store_id"}, 30000, 10000)
        .pattern({}, 90000, 30000)
        .build([reg](const Bindings& b) { return block_rows(reg, b); }));

    c.add(RowRelation<BlockMapRow>("block_map",
            "Cow profile: the block map of a snapshot, a block id to its file position. Blocks whose id holds the "
            "position (the block map's own blocks) are not in it. No rows for CowLite (a block id is its position, "
            "blocks.file_pos has it) and other kinds.")
        .column("store_id", &BlockMapRow::store_id, "Store name.")
        .column("snapshot_id", &BlockMapRow::snapshot_id, "Snapshot id.")
        .column("block_id", &BlockMapRow::block_id, "Block id; NULL in an error row.")
        .column("file_pos", &BlockMapRow::file_pos, "File position in bytes.")
        .column("alloc_level", &BlockMapRow::alloc_level, "Allocation level.")
        .column("error", &BlockMapRow::error, "Why the block map can't be read; NULL when it can.")
        .pattern({"store_id", "snapshot_id"}, 2000, 1000)
        .pattern({"store_id"}, 20000, 10000)
        .pattern({}, 60000, 30000)
        .build([reg](const Bindings& b) -> std::generator<BlockMapRow> {
            auto snp_id = bound(b, 1);
            for (auto& st: select_stores(*reg, b)) {
                if (st->kind() != StoreKind::swmr_cow) continue;
                auto bs = st->block_size().value_or(4096);
                for (auto* r: select_snapshots(*st, snp_id)) {
                    auto err = [&](std::string e) { return BlockMapRow{st->name(), Identifier{r->snapshot_id}, {}, {}, {}, std::move(e)}; };
                    auto o = try_open(*st, r);
                    if (!o.snapshot) {
                        co_yield err("cannot open the snapshot: " + o.error);
                        continue;
                    }
                    std::string error;
                    std::vector<SWMRBlockMapEntry> entries;
                    try {
                        auto cur = o.snapshot->swmr()->inspect_block_map();
                        SWMRBlockMapEntry e;
                        while (cur->next(e)) entries.push_back(e);
                    }
                    catch (...) {
                        error = error_text(std::current_exception());
                    }
                    for (auto& e: entries)
                        co_yield BlockMapRow{st->name(), Identifier{r->snapshot_id}, Identifier{e.block_id.to_std_string()},
                                             i64(e.position) * bs, i64(e.level), {}};
                    if (!error.empty()) co_yield err(error);
                }
            }
        }));

    c.add(RowRelation<AllocationRow>("allocation_map",
            "SWMR: the allocation map of a snapshot as maximal runs of one status at each level 0..8. At level 0 "
            "the runs partition the map (allocated + free = the map's size, the file's size in basic blocks); at "
            "level L a unit is 2^L blocks and is allocated when any of its blocks is. Bind level to read one level.")
        .column("store_id", &AllocationRow::store_id, "Store name.")
        .column("snapshot_id", &AllocationRow::snapshot_id, "Snapshot id.")
        .column("level", &AllocationRow::level, "Allocation level, 0..8.")
        .column("position", &AllocationRow::position, "First basic block of the run.")
        .column("size", &AllocationRow::size, "Basic blocks in the run.")
        .column("status", &AllocationRow::status, "allocated or free.")
        .column("file_pos", &AllocationRow::file_pos, "position in bytes.")
        .column("bytes", &AllocationRow::bytes, "size in bytes.")
        .column("error", &AllocationRow::error, "Why the map can't be read; NULL when it can.")
        .pattern({"store_id", "snapshot_id", "level"}, 200, 50)
        .pattern({"store_id", "snapshot_id"}, 2000, 400)
        .pattern({"store_id"}, 20000, 4000)
        .pattern({}, 60000, 12000)
        .build([reg](const Bindings& b) -> std::generator<AllocationRow> {
            auto snp_id = bound(b, 1);
            auto level = bound(b, 2);
            std::uint64_t from = 0, to = ICtrApi<AllocationMap, Profile>::LEVELS;
            if (level.bound) {
                if (!level.integer || *level.integer < 0 || *level.integer >= static_cast<std::int64_t>(to)) co_return;
                from = static_cast<std::uint64_t>(*level.integer);
                to = from + 1;
            }
            for (auto& st: select_stores(*reg, b)) {
                if (!st->is_swmr()) continue;
                for (auto* r: select_snapshots(*st, snp_id)) {
                    auto o = try_open(*st, r);
                    if (!o.snapshot) {
                        co_yield allocation_error_row(*st, r->snapshot_id, "cannot open the snapshot: " + o.error);
                        continue;
                    }
                    InspectCursorPtr<SWMRAllocationRun> cur;
                    std::string error;
                    try {
                        cur = o.snapshot->swmr()->inspect_allocation_map(from, to);
                    }
                    catch (...) {
                        error = error_text(std::current_exception());
                    }
                    SWMRAllocationRun run;
                    while (cur && error.empty()) {
                        bool more = false;
                        try {
                            more = cur->next(run);
                        }
                        catch (...) {
                            error = error_text(std::current_exception());
                        }
                        if (!more) break;
                        co_yield allocation_row(*st, r->snapshot_id, run);
                    }
                    if (!error.empty()) co_yield allocation_error_row(*st, r->snapshot_id, error);
                }
            }
        }));

    c.add(RowRelation<PoolRow>("allocation_pool",
            "SWMR: the allocation pool in a snapshot's superblock: space the writer took from the allocation map "
            "(allocated there) and had not used for blocks when the snapshot was committed.")
        .column("store_id", &PoolRow::store_id, "Store name.")
        .column("snapshot_id", &PoolRow::snapshot_id, "Snapshot id.")
        .column("position", &PoolRow::position, "First basic block.")
        .column("size", &PoolRow::size, "Basic blocks.")
        .column("level", &PoolRow::level, "The pool level the extent is kept at: units of 2^level blocks.")
        .column("file_pos", &PoolRow::file_pos, "position in bytes.")
        .column("bytes", &PoolRow::bytes, "size in bytes.")
        .column("error", &PoolRow::error, "Why the pool can't be read; NULL when it can.")
        .pattern({"store_id", "snapshot_id"}, 20, 10)
        .pattern({"store_id"}, 200, 100)
        .pattern({}, 600, 300)
        .build([reg](const Bindings& b) -> std::generator<PoolRow> {
            auto snp_id = bound(b, 1);
            for (auto& st: select_stores(*reg, b)) {
                if (!st->is_swmr()) continue;
                auto bs = st->block_size().value_or(4096);
                for (auto* r: select_snapshots(*st, snp_id)) {
                    auto err = [&](std::string e) { return PoolRow{st->name(), Identifier{r->snapshot_id}, {}, {}, {}, {}, {}, std::move(e)}; };
                    auto o = try_open(*st, r);
                    if (!o.snapshot) {
                        co_yield err("cannot open the snapshot: " + o.error);
                        continue;
                    }
                    std::vector<SWMRAllocationRun> pool;
                    std::string error;
                    try {
                        pool = o.snapshot->swmr()->inspect_allocation_pool();
                    }
                    catch (...) {
                        error = error_text(std::current_exception());
                    }
                    for (auto& p: pool)
                        co_yield PoolRow{st->name(), Identifier{r->snapshot_id}, i64(p.position), i64(p.size), i64(p.level),
                                         i64(p.position) * bs, i64(p.size) * bs, {}};
                    if (!error.empty()) co_yield err(error);
                }
            }
        }));

    c.add(RowRelation<CounterRow>("block_counters",
            "SWMR: the store's block reference counters, read from the on-disk counter area at open. Only a clean "
            "store has them (stores.has_block_counters); no rows otherwise, and for other kinds. A block's counter "
            "is the number of references to it: from parent blocks (each once) and from snapshots it is a root in.")
        .column("store_id", &CounterRow::store_id, "Store name.")
        .column("block_id", &CounterRow::block_id, "Block id.")
        .column("refcount", &CounterRow::refcount, "The counter.")
        .pattern({"store_id", "block_id"}, 2, 1)
        .pattern({"store_id"}, 10000, 10000)
        .pattern({}, 30000, 30000)
        .build([reg](const Bindings& b) -> std::generator<CounterRow> {
            auto blk = bound(b, 1);
            for (auto& st: select_stores(*reg, b)) {
                if (!counters_available(*st)) continue;
                if (blk.bound) {
                    if (!blk.text) continue;
                    auto idx = counter_index(*st);
                    if (auto it = idx->counts.find(*blk.text); it != idx->counts.end())
                        co_yield CounterRow{st->name(), Identifier{it->first}, it->second};
                    continue;
                }
                auto cur = st->swmr_store()->inspect_block_counters();
                SWMRBlockCounter c;
                while (cur->next(c)) co_yield CounterRow{st->name(), Identifier{c.block_id.to_std_string()}, i64(c.refcount)};
            }
        }));

    c.add(RowRelation<RawRow>("raw_bytes",
            "Bytes of a store file, 16 per row: file_pos and length must be bound (at most 16 MiB). SWMR stores are "
            "read through their mapping, other kinds from the file. A range past the end of the file gives the "
            "bytes up to the end and a row with the error.")
        .column("store_id", &RawRow::store_id, "Store name.")
        .column("file_pos", &RawRow::file_pos, "First byte of the range (bound).")
        .column("length", &RawRow::length, "Bytes in the range (bound).")
        .column("offset", &RawRow::offset, "Offset of the row's first byte from file_pos; NULL in an error row.")
        .column("hex", &RawRow::hex, "The row's bytes in hex, space separated.")
        .column("bytes", &RawRow::bytes, "The row's bytes.")
        .column("ascii", &RawRow::ascii, "The row's bytes as ASCII, '.' for the rest.")
        .column("error", &RawRow::error, "Why the range can't be read; NULL when it can.")
        .pattern({"store_id", "file_pos", "length"}, 10, 256)
        .pattern({"file_pos", "length"}, 30, 768)
        .build([reg](const Bindings& b) { return raw_rows(reg, b); }));
}

}
