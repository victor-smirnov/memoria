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

// The allocation pool of the SWMR stores under stress (docs/allocation-pool.md).
//
// The store's refill limit (ISWMRStore::set_pool_refill_limit()) keeps the
// pool near its minimum, so the store refills it all the time, and the
// budgets of its own allocations are tight: a bound that is wrong runs the
// pool out in the middle of an allocation map update (the snapshot fails
// with "reserve is exhausted"), or exceeds a budget window (an assertion in
// SWMRStoreWritableSnapshotBase). Vectors with nodes of 4 KiB to 128 KiB make
// the store allocate at levels 0 to 5. Snapshots commit with every kind of
// consistency point, persistent or transient, or roll back; the store is
// closed and opened again now and then.
//
// After each commit the allocation map of the head, its pool and the blocks
// of every snapshot agree (check_accounting()): the pool is allocated in the
// map and used by no block, and after a consistency point the map's
// allocated blocks are exactly the blocks, the superblocks, the counters, the
// header and the pool. The store's own check() runs too. A crash test kills
// a writer and checks the same after the reopen.
//
// Seeds and scale as in model_support.hpp (MEMORIA_MODEL_SEED, _RUNS,
// _SCALE). MEMORIA_POOL_CHECK_EVERY: commits between two store check() runs
// (default 4; accounting runs after every commit). MEMORIA_POOL_STORE_MB: the
// store's size (256).

#include "model_support.hpp"

#include <memoria/api/vector/vector_api.hpp>
#include <memoria/core/error_adapters.hpp>

#include <catch2/catch_test_macros.hpp>

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace memoria::tests::model {
namespace {

using VectorT = Vector<UTinyInt>;
using StorePtr = SharedPtr<ISWMRStore<Profile>>;
using SnapshotID = ApiProfileSnapshotID<Profile>;
using Extents = std::vector<std::pair<uint64_t, uint64_t>>;   // [from, to) in 4 KiB blocks

constexpr uint64_t BLOCK = 4096;

enum class Kind { cow, cowlite };

const char* kind_name(Kind k) {
    return k == Kind::cow ? "cow" : "cowlite";
}

// The stress runs a store near full: it does not grow past its size
// (docs/swmr-file-growth-design.md, G2). The bound is not kept in the file,
// so every open of the run's stores gives it again.
uint64_t g_store_mb = 0;

StorePtr create_store(Kind k, const std::string& path, uint64_t mb) {
    g_store_mb = mb;
    auto params = SWMRParams(mb).max_file_size(mb);
    return k == Kind::cow ? create_swmr_store(path, params) : create_lite_swmr_store(path, params);
}

StorePtr open_store(Kind k, const std::string& path, bool inspect = false) {
    SWMRParams params;
    params.max_file_size(g_store_mb);
    if (inspect) {
        params.inspect();
    }
    return k == Kind::cow ? open_swmr_store(path, params) : open_lite_swmr_store(path, params);
}

std::string temp_path(const std::string& test) {
    std::string name = test;
    for (char& c: name) {
        if (c == '/' || c == ' ' || c == '.') c = '_';
    }
    return (std::filesystem::temp_directory_path() / (name + "-" + std::to_string(::getpid()) + ".mma")).string();
}

// ----------------------------------------------------------------- extents

Extents merged(Extents v)
{
    std::sort(v.begin(), v.end());
    Extents out;
    for (auto& e: v) {
        if (!out.empty() && e.first <= out.back().second) {
            out.back().second = std::max(out.back().second, e.second);
        }
        else {
            out.push_back(e);
        }
    }
    return out;
}

// `m` is merged.
bool covered(const Extents& m, uint64_t from, uint64_t to)
{
    auto ii = std::upper_bound(m.begin(), m.end(), std::make_pair(from, ~uint64_t{0}));
    if (ii == m.begin()) return false;
    --ii;
    return ii->first <= from && to <= ii->second;
}

bool overlaps(const Extents& m, uint64_t from, uint64_t to)
{
    auto ii = std::lower_bound(m.begin(), m.end(), std::make_pair(to, uint64_t{0}));
    if (ii == m.begin()) return false;
    --ii;
    return ii->second > from;
}

uint64_t total(const Extents& m)
{
    uint64_t sum = 0;
    for (auto& e: m) sum += e.second - e.first;
    return sum;
}

std::string str(const Extents& m, size_t max = 8)
{
    std::string s;
    for (size_t c = 0; c < m.size() && c < max; c++) {
        s += "[" + std::to_string(m[c].first) + ", " + std::to_string(m[c].second) + ") ";
    }
    if (m.size() > max) s += "...";
    return s;
}

Extents difference(const Extents& a, const Extents& b)   // both merged
{
    Extents out;
    size_t j = 0;
    for (auto [from, to]: a) {
        uint64_t pos = from;
        while (j < b.size() && b[j].second <= pos) j++;
        size_t k = j;
        while (pos < to) {
            if (k < b.size() && b[k].first < to) {
                if (b[k].first > pos) out.emplace_back(pos, b[k].first);
                pos = std::max(pos, b[k].second);
                k++;
            }
            else {
                out.emplace_back(pos, to);
                pos = to;
            }
        }
    }
    return out;
}

// --------------------------------------------------------------- accounting

// The allocation map of the head against the pool and the blocks of every
// snapshot; `strict` after a consistency point, when no free is deferred.
void check_accounting(const Trace& trace, const StorePtr& store, bool strict, const std::string& when)
{
    auto fail = [&](const std::string& what) {
        trace.fail(when + ": " + what);
    };

    uint64_t file_blocks = store->inspect_buffer_size() / BLOCK;
    auto head = store->open();
    auto head_id = head->snapshot_id();

    Extents alloc;
    {
        auto runs = head->inspect_allocation_map(0, 1);
        SWMRAllocationRun run;
        uint64_t pos = 0;
        while (runs->next(run)) {
            if (run.position != pos) fail("allocation map runs are not contiguous at " + std::to_string(pos));
            pos += run.size;
            if (run.allocated) alloc.emplace_back(run.position, run.position + run.size);
        }
        if (pos != file_blocks) fail("allocation map covers " + std::to_string(pos) + " of " + std::to_string(file_blocks) + " blocks");
    }
    alloc = merged(alloc);

    Extents pool_raw;
    for (auto& run: head->inspect_allocation_pool())
    {
        uint64_t unit = uint64_t{1} << run.level;
        if (run.size == 0 || run.position % unit != 0 || run.size % unit != 0) {
            fail("pool extent at " + std::to_string(run.position) + " of " + std::to_string(run.size) +
                 " blocks is not aligned to level " + std::to_string(run.level));
        }
        pool_raw.emplace_back(run.position, run.position + run.size);
    }
    std::sort(pool_raw.begin(), pool_raw.end());
    for (size_t c = 1; c < pool_raw.size(); c++) {
        if (pool_raw[c].first < pool_raw[c - 1].second) fail("pool extents overlap: " + str(pool_raw));
    }
    Extents pool = merged(pool_raw);
    if (pool.empty()) fail("the pool is empty");

    Extents used{{0, 2}};
    Extents blocks;
    auto history = store->history_info();
    for (auto& info: history)
    {
        used.emplace_back(info.superblock_pos / BLOCK, info.superblock_pos / BLOCK + 1);

        if (info.snapshot_id == head_id) {
            auto sb = store->superblock_info(info.superblock_pos);
            if (!sb) fail("no superblock for the head");
            if (sb->counters_blocks > 0) {
                used.emplace_back(sb->counters_pos / BLOCK, sb->counters_pos / BLOCK + sb->counters_blocks);
            }
        }

        auto snp = store->open(info.snapshot_id, true);
        auto cur = snp->inspect_blocks(Optional<CtrID>{});
        InspectBlockInfo<Profile> blk;
        while (cur->next(blk))
        {
            if (!blk.error.is_empty()) fail("block " + blk.block_id.to_std_string() + ": " + blk.error.to_std_string());
            uint64_t pos = blk.file_pos.value() / BLOCK;
            blocks.emplace_back(pos, pos + (uint64_t{1} << blk.alloc_level.value()));
            if (store->has_block_counters() && (!blk.refcount || blk.refcount.value() == 0)) {
                fail("block " + blk.block_id.to_std_string() + " has no counter");
            }
        }
    }
    for (auto& b: blocks) used.push_back(b);
    used = merged(used);

    for (auto& e: pool) {
        if (!covered(alloc, e.first, e.second)) fail("pool extent [" + std::to_string(e.first) + ", " + std::to_string(e.second) + ") is free in the map");
        if (overlaps(used, e.first, e.second)) fail("pool extent [" + std::to_string(e.first) + ", " + std::to_string(e.second) + ") is in use");
    }
    for (auto& e: used) {
        if (!covered(alloc, e.first, e.second)) fail("used blocks [" + std::to_string(e.first) + ", " + std::to_string(e.second) + ") are free in the map");
    }

    if (strict)
    {
        Extents all = used;
        for (auto& e: pool) all.push_back(e);
        all = merged(all);
        if (all != alloc) {
            Extents leaked = difference(alloc, all);
            fail("the map allocates " + std::to_string(total(alloc)) + " blocks, blocks, superblocks, counters and pool are " +
                 std::to_string(total(all)) + "; allocated but unused: " + str(leaked));
        }
    }
}

// The allocated extents of the head's allocation map.
Extents map_allocated(const StorePtr& store)
{
    Extents alloc;
    auto runs = store->open()->inspect_allocation_map(0, 1);
    SWMRAllocationRun run;
    while (runs->next(run)) {
        if (run.allocated) alloc.emplace_back(run.position, run.position + run.size);
    }
    return alloc;
}

// The extents of the head's pool.
Extents pool_extents(const StorePtr& store)
{
    Extents pool;
    for (auto& run: store->open()->inspect_allocation_pool()) {
        pool.emplace_back(run.position, run.position + run.size);
    }
    return pool;
}

// The blocks of every snapshot in the store's history.
Extents snapshot_blocks(const Trace& trace, const StorePtr& store, const std::string& when)
{
    Extents blocks;
    for (auto& info: store->history_info())
    {
        auto snp = store->open(info.snapshot_id, true);
        auto cur = snp->inspect_blocks(Optional<CtrID>{});
        InspectBlockInfo<Profile> blk;
        while (cur->next(blk))
        {
            if (!blk.error.is_empty()) trace.fail(when + ": block " + blk.block_id.to_std_string() + ": " + blk.error.to_std_string());
            uint64_t pos = blk.file_pos.value() / BLOCK;
            blocks.emplace_back(pos, pos + (uint64_t{1} << blk.alloc_level.value()));
        }
    }
    return blocks;
}

// Free units of every level in the head's allocation map, for reports.
std::string free_units(const StorePtr& store)
{
    std::string out = "free units per level in the head's map:";
    auto head = store->open();
    for (uint64_t level = 0; level < 9; level++) {
        auto runs = head->inspect_allocation_map(level, level + 1);
        SWMRAllocationRun run;
        uint64_t units = 0;
        while (runs->next(run)) {
            if (!run.allocated) units += run.size >> level;
        }
        out += " " + std::to_string(units);
    }
    return out;
}

void check_store(const Trace& trace, const StorePtr& store, const std::string& when)
{
    std::string errors;
    store->check([&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR && errors.size() < 2000) {
            errors += msg.to_std_string() + "; ";
        }
    });
    if (!errors.empty()) trace.fail(when + ": the store check failed: " + errors);
}

// ------------------------------------------------------------------- model

struct CtrModel {
    int32_t block_size{};
    std::vector<uint8_t> data;
};

using Content = std::map<uint64_t, CtrModel>;   // by ctr_id(n)

void save_content(const std::string& path, const Content& content)
{
    std::ofstream out(path + ".tmp", std::ios::binary | std::ios::trunc);
    uint64_t n = content.size();
    out.write(reinterpret_cast<const char*>(&n), sizeof(n));
    for (auto& [id, m]: content) {
        uint64_t size = m.data.size();
        out.write(reinterpret_cast<const char*>(&id), sizeof(id));
        out.write(reinterpret_cast<const char*>(&m.block_size), sizeof(m.block_size));
        out.write(reinterpret_cast<const char*>(&size), sizeof(size));
        out.write(reinterpret_cast<const char*>(m.data.data()), static_cast<std::streamsize>(size));
    }
    out.close();
    std::filesystem::rename(path + ".tmp", path);
}

Content load_content(const std::string& path)
{
    Content content;
    std::ifstream in(path, std::ios::binary);
    uint64_t n = 0;
    in.read(reinterpret_cast<char*>(&n), sizeof(n));
    for (uint64_t c = 0; c < n; c++) {
        uint64_t id = 0, size = 0;
        CtrModel m;
        in.read(reinterpret_cast<char*>(&id), sizeof(id));
        in.read(reinterpret_cast<char*>(&m.block_size), sizeof(m.block_size));
        in.read(reinterpret_cast<char*>(&size), sizeof(size));
        m.data.resize(size);
        in.read(reinterpret_cast<char*>(m.data.data()), static_cast<std::streamsize>(size));
        content[id] = std::move(m);
    }
    return content;
}

template <typename SnpPtr>
CtrPtr<VectorT> find_vector(SnpPtr& snp, uint64_t id)
{
    if constexpr (requires { snp.is_aborted(); }) {
        return memoria::find<VectorT>(snp, ctr_id(id));    // a write transaction's
    }
    else {
        auto ro = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(snp);
        return memoria::find<VectorT>(ro, ctr_id(id));
    }
}

// The containers of a snapshot against the model: sizes, and the content in
// full or in a few windows.
template <typename SnpPtr>
void check_content(const Trace& trace, Rng& rng, SnpPtr snp, const Content& content, bool full, const std::string& when)
{
    for (auto& [id, m]: content)
    {
        auto ctr = find_vector(snp, id);
        trace.expect(static_cast<bool>(ctr), when + ": container " + std::to_string(id) + " is missing");
        trace.expect_eq(static_cast<size_t>(ctr->size()), m.data.size(), when + ": size of container " + std::to_string(id));

        auto window = [&](size_t start, size_t len) {
            BatchDTBuffer<UTinyInt> buf;
            ctr->read_to(buf, start, len);
            size_t expected = std::min(len, m.data.size() - start);
            trace.expect_eq(static_cast<size_t>(buf.size()), expected, when + ": read_to size");
            for (size_t c = 0; c < expected; c++) {
                if (buf.get(c) != m.data[start + c]) {
                    trace.fail(when + ": container " + std::to_string(id) + ", element " + std::to_string(start + c) + " differs");
                }
            }
        };

        if (full) {
            window(0, m.data.size());
        }
        else {
            for (int c = 0; c < 3; c++) {
                window(rng(m.data.size() + 1), rng(5000));
            }
        }
    }
}

// `copy` is a copy of the live writer's file, what a crash leaves on disk.
// The writer may not reuse a block of its last consistency point's
// snapshots: the head's map has them allocated, and its pool doesn't hold
// them.
void check_cp_blocks_reserved(const Trace& trace, Kind kind, const StorePtr& live, const std::string& copy)
{
    auto st = open_store(kind, copy, true);
    Extents cp_blocks = merged(snapshot_blocks(trace, st, "the crash copy"));
    st->close();

    Extents alloc = merged(map_allocated(live));
    Extents pool = merged(pool_extents(live));
    Extents freed = difference(cp_blocks, alloc);
    if (!freed.empty()) {
        trace.fail("blocks of the last consistency point are free in the writer's map: " + str(freed));
    }
    for (auto& e: cp_blocks) {
        if (overlaps(pool, e.first, e.second)) {
            trace.fail("blocks [" + std::to_string(e.first) + ", " + std::to_string(e.second) +
                       ") of the last consistency point are in the writer's pool");
        }
    }
}

// --------------------------------------------------------------- the driver

constexpr int32_t BLOCK_SIZES[] = {4096, 8192, 16384, 32768, 131072};

// The store's size: 256 MiB has several allocation map leaves, a tree of
// two levels. MEMORIA_POOL_STORE_MB sets another.
uint64_t store_mb() {
    return env_u64("MEMORIA_POOL_STORE_MB", 256);
}

struct Driver {
    Trace& trace;
    Rng& rng;
    Kind kind;
    std::string path;
    uint64_t store_mb;
    // The refill limit: blocks over what an allocation needs.
    uint64_t refill_extra;
    // OUT_OF_SPACE is a failure while the data stays below this many bytes.
    uint64_t data_limit;

    StorePtr store;
    Content committed;
    uint64_t next_id{1};
    size_t snapshots{};
    size_t commits_since_check{};
    size_t strict_commits{};
    size_t next_store_check{1};
    std::vector<SnapshotID> persistent;
    size_t out_of_space{};

    uint64_t data_size(const Content& c) const {
        uint64_t sum = 0;
        for (auto& [id, m]: c) sum += m.data.size();
        return sum;
    }

    std::vector<uint8_t> bytes(size_t n) {
        std::vector<uint8_t> v(n);
        for (auto& b: v) b = static_cast<uint8_t>(rng(256));
        return v;
    }

    void create() {
        store = create_store(kind, path, store_mb);
        store->set_pool_refill_limit(refill_extra);
    }

    void reopen(const std::string& why)
    {
        trace.begin(trace.step(), "close and reopen (" + why + ")");
        store->close();
        store.reset();
        store = open_store(kind, path);
        store->set_pool_refill_limit(refill_extra);
        check_after_commit(true, true, "after reopen");
        check_content(trace, rng, store->open(), committed, true, "after reopen");
    }

    // Accounting after every commit; the store's check() after the strict
    // commits 1, 2, 4, 8, ... (or every MEMORIA_POOL_CHECK_EVERY), and when
    // forced (a reopen, a recovery).
    void check_after_commit(bool strict, bool force_check, const std::string& when)
    {
        check_accounting(trace, store, strict, when);
        static const uint64_t every = env_u64("MEMORIA_POOL_CHECK_EVERY", 0);
        bool due = false;
        if (strict) {
            commits_since_check++;
            strict_commits++;
            due = every ? commits_since_check >= every : strict_commits == next_store_check;
            if (!every && due) {
                next_store_check *= 2;
            }
        }
        if (force_check || due) {
            commits_since_check = 0;
            check_store(trace, store, when);
        }
    }

    // One random operation on the snapshot's containers, mirrored on `cur`.
    template <typename SnpPtr>
    void operation(SnpPtr& snp, Content& cur, size_t step)
    {
        uint64_t op = rng(100);
        uint64_t size = data_size(cur);
        bool over = size > data_limit;

        if (cur.empty() || (op < 6 && cur.size() < 6)) {
            uint64_t id = next_id++;
            int32_t bs = BLOCK_SIZES[rng(std::size(BLOCK_SIZES))];
            trace.begin(step, "create vector " + std::to_string(id) + " with " + std::to_string(bs / 1024) + "K nodes");
            auto ctr = memoria::create(snp, VectorT(), ctr_id(id));
            ctr->set_new_block_size(bs);
            cur[id] = CtrModel{bs, {}};
            return;
        }

        auto ii = cur.begin();
        std::advance(ii, rng(cur.size()));
        uint64_t id = ii->first;
        CtrModel& m = ii->second;

        if (op < 10 && cur.size() > 1) {
            trace.begin(step, "drop vector " + std::to_string(id));
            snp->drop_ctr(ctr_id(id));
            cur.erase(ii);
            return;
        }

        auto ctr = find_vector(snp, id);
        size_t n = m.data.size();
        size_t chunk = static_cast<size_t>(m.block_size) * (rng.coin(0.7) ? 4 : 32);

        if (over || op < 35) {
            size_t from = rng(n + 1);
            size_t to = std::min(n, from + rng(over ? n + 1 : chunk * 2));
            trace.begin(step, "remove(" + std::to_string(from) + ", " + std::to_string(to) + ") from vector " + std::to_string(id));
            ctr->remove(from, to);
            m.data.erase(m.data.begin() + from, m.data.begin() + to);
        }
        else {
            auto v = bytes(rng.in(1, chunk));
            std::vector<DTTViewType<UTinyInt>> views(v.begin(), v.end());
            if (op < 75) {
                trace.begin(step, "append " + std::to_string(v.size()) + " to vector " + std::to_string(id));
                ctr->append(Span<const DTTViewType<UTinyInt>>(views.data(), views.size()));
                m.data.insert(m.data.end(), v.begin(), v.end());
            }
            else {
                size_t at = rng(n + 1);
                trace.begin(step, "insert " + std::to_string(v.size()) + " at " + std::to_string(at) + " to vector " + std::to_string(id));
                ctr->insert(at, Span<const DTTViewType<UTinyInt>>(views.data(), views.size()));
                m.data.insert(m.data.begin() + at, v.begin(), v.end());
            }
        }
    }

    // One snapshot: a few operations, then a commit or a rollback. Returns
    // the consistency point of the commit, none for a rollback.
    Optional<ConsistencyPoint> snapshot(size_t& step, bool expect_space, Optional<ConsistencyPoint> force_cp = {})
    {
        Content cur = committed;
        size_t ops = rng.in(1, 10);

        Optional<SnapshotID> removed;
        Optional<SnapshotID> sid;
        bool rolled_back = false;
        ConsistencyPoint cp_out{};
        auto not_committed = [&] {
            if (removed) {
                persistent.insert(persistent.begin(), *removed);
            }
        };
        // write() has rolled the snapshot back.
        auto failed = [&](const auto& error) -> Optional<ConsistencyPoint> {
            std::string msg = to_string(error);
            if (msg.find("reserve is exhausted") != std::string::npos) {
                trace.fail("the pool ran out in the middle of an update: " + msg);
            }
            if (!(error_code(error) == ErrorCode::OUT_OF_SPACE)) {
                trace.fail("unexpected error: " + msg);
            }
            if (expect_space) {
                trace.fail("out of space with " + std::to_string(data_size(cur)) + " bytes of data in a store of " +
                           std::to_string(store_mb) + " MiB: " + msg + "; " + free_units(store));
            }
            out_of_space++;
            // A failed reservation leaves the snapshot usable, a failed
            // mutation does not; the model may be ahead of it by the failed
            // operation either way, so it is rolled back.
            trace.begin(step, "rolled back after out of space");
            if (sid && !persistent.empty() && persistent.back() == *sid) {
                persistent.pop_back();
            }
            not_committed();
            return {};
        };

        try {
            auto r = store->write([&](auto& snp) {
                sid = snp.snapshot_id();
                // Removed persistent snapshots free their blocks at the next commits.
                if (persistent.size() > 3) {
                    trace.begin(step, "remove a persistent snapshot");
                    removed = persistent.front();
                    snp.remove_snapshot(persistent.front());
                    persistent.erase(persistent.begin());
                }

                for (size_t c = 0; c < ops; c++) {
                    operation(snp, cur, ++step);
                }

                uint64_t r = force_cp ? 50 : rng(100);
                if (r < 15) {
                    trace.begin(++step, "rollback");
                    rolled_back = true;
                    snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
                    return;
                }

                ConsistencyPoint cp = force_cp ? *force_cp :
                                      r < 55 ? ConsistencyPoint::NO : r < 85 ? ConsistencyPoint::YES : ConsistencyPoint::FULL;
                bool keep = rng.coin(0.15);
                trace.begin(++step, std::string("commit, cp ") + (cp == ConsistencyPoint::NO ? "NO" : cp == ConsistencyPoint::YES ? "YES" : "FULL") +
                                    (keep ? ", persistent" : ""));
                if (keep) {
                    snp.set_transient(false);
                    persistent.push_back(*sid);
                }
                snp.set_consistency_point(cp);
                cp_out = cp;
            });
            if (rolled_back) {
                not_committed();
                return {};
            }
            if (!r) {
                return failed(r.error());
            }
            committed = std::move(cur);
            return cp_out;
        }
        catch (const ErrorException& ex) {
            return failed(ex.error());
        }
    }
};

void stress_test(Kind kind, const std::string& test, uint64_t seed0)
{
    run_seeds(test, seed0, [&](Trace& trace, Rng& rng) {
        std::string path = temp_path(test);
        std::filesystem::remove(path);

        uint64_t mb = store_mb();
        // Data up to a sixteenth of the store: the allocation map covers the
        // whole file, its leaves and levels do not need more.
        Driver d{trace, rng, kind, path, mb, rng(6), mb * 1024 * 1024 / 16};
        std::cout << test << ": refill limit " << d.refill_extra << std::endl;
        d.create();

        size_t snapshots = scaled(300);
        size_t step = 0;
        bool after_cp = false;
        size_t evicting = 0, next_crash_check = 1;
        for (size_t s = 0; s < snapshots; s++)
        {
            auto cp = d.snapshot(step, true);
            if (cp) {
                bool strict = *cp != ConsistencyPoint::NO;
                d.check_after_commit(strict, false, "after commit");

                // The first commit without a consistency point after one
                // evicts the transient snapshots of before it, which the
                // consistency point's history still lists: what a crash
                // would leave must stay allocated (commits 1, 2, 4, ... of
                // this kind).
                if (!strict && after_cp && ++evicting == next_crash_check) {
                    next_crash_check *= 2;
                    trace.begin(step, "the blocks of the last consistency point after an evicting commit");
                    std::filesystem::copy_file(path, path + ".crash", std::filesystem::copy_options::overwrite_existing);
                    check_cp_blocks_reserved(trace, kind, d.store, path + ".crash");
                    std::filesystem::remove(path + ".crash");
                }
                after_cp = strict;
            }
            else {
                d.check_after_commit(false, false, "after rollback");
            }

            // Every refill limit from 0 to 5 in turn, the pool at its
            // minimum and just above it.
            if (s % 50 == 49) {
                d.refill_extra = (d.refill_extra + 1) % 6;
                d.reopen("periodic, refill limit " + std::to_string(d.refill_extra));
            }
        }

        trace.begin(step + 1, "final check");
        std::cout << test << ": " << snapshots << " snapshots, " << step << " steps, " << d.committed.size() << " vectors, "
                  << d.data_size(d.committed) << " bytes" << std::endl;
        d.reopen("final");
        d.store->close();
        d.store.reset();
        std::filesystem::remove(path);
    });
}

}

// A writer in a child process commits like stress_test(), then makes
// commits without a consistency point, starts one more snapshot and exits
// without closing the store. Reopened, for inspection and then for writing,
// the store has the content of the last consistency point, and its map and
// pool agree with the blocks of the snapshots. The recovered writer goes on.
void crash_test(Kind kind, const std::string& test, uint64_t seed0)
{
    run_seeds(test, seed0, [&](Trace& trace, Rng& rng) {
        std::string path = temp_path(test);
        std::string model_path = path + ".model";
        std::filesystem::remove(path);
        uint64_t extra = rng(6);
        uint64_t mb = store_mb();
        uint64_t limit = mb * 1024 * 1024 / 4;
        uint64_t child_seed = rng(~uint64_t{0});

        pid_t pid = ::fork();
        if (pid < 0) {
            trace.fail("fork() failed");
        }
        if (pid == 0)
        {
            int status = 0;
            try {
                // The child inherits the parent's random generator state; it
                // moves far ahead, so that the IDs it makes after the last
                // consistency point are not the ones the parent makes.
                for (int c = 0; c < 1000000; c++) {
                    (void)UID256::make_random();
                }

                Rng crng(child_seed);
                Trace ctrace(test + " (writer)", trace.seed());
                Driver d{ctrace, crng, kind, path, mb, extra, limit};
                d.create();
                save_content(model_path, d.committed);

                size_t step = 0;
                size_t snapshots = scaled(80);
                for (size_t s = 0; s < snapshots; s++) {
                    auto cp = d.snapshot(step, true);
                    if (cp && *cp != ConsistencyPoint::NO) {
                        save_content(model_path, d.committed);
                    }
                }

                // Lost: commits without a consistency point, and an open
                // snapshot with changes.
                size_t lost = crng.in(0, 3);
                for (size_t c = 0; c < lost; c++) {
                    d.snapshot(step, true, ConsistencyPoint::NO);
                }
                (void)(d.store->write([&](auto& snp) {
                    Content cur = d.committed;
                    for (size_t c = 0; c < 4; c++) {
                        d.operation(snp, cur, ++step);
                    }

                    // What the crash leaves: no block of the last consistency
                    // point's history may be free in the writer's map.
                    ctrace.begin(++step, "the blocks of the last consistency point at the crash");
                    std::filesystem::copy_file(path, path + ".crash", std::filesystem::copy_options::overwrite_existing);
                    check_cp_blocks_reserved(ctrace, kind, d.store, path + ".crash");
                    std::filesystem::remove(path + ".crash");
                    std::cout.flush();
                    std::_Exit(0);
                    snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
                }));
            }
            catch (const std::exception& ex) {
                std::cerr << ex.what() << std::endl;
                status = 1;
            }
            catch (...) {
                status = 1;
            }
            std::_Exit(status);
        }

        int wstatus = 0;
        trace.expect(::waitpid(pid, &wstatus, 0) == pid, "waitpid() failed");
        trace.expect(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0, "the writer failed, see its output");

        Content durable = load_content(model_path);
        uint64_t next_id = 1;
        for (auto& [id, m]: durable) {
            next_id = std::max(next_id, id + 1);
        }

        trace.begin(1, "inspection open after the crash");
        {
            auto st = open_store(kind, path, true);
            // A FULL consistency point leaves the header clean, the
            // commits after it don't write the header.
            check_accounting(trace, st, true, "inspection after the crash");
            check_content(trace, rng, st->open(), durable, true, "inspection after the crash");
            st->close();
        }

        trace.begin(2, "writable open after the crash");
        Driver d{trace, rng, kind, path, mb, extra, limit};
        d.store = open_store(kind, path);
        d.store->set_pool_refill_limit(extra);
        d.committed = durable;
        d.next_id = next_id;
        d.check_after_commit(true, true, "after recovery");
        check_content(trace, rng, d.store->open(), durable, true, "after recovery");

        size_t step = 2;
        size_t snapshots = scaled(40);
        for (size_t s = 0; s < snapshots; s++) {
            auto cp = d.snapshot(step, true);
            d.check_after_commit(cp && *cp != ConsistencyPoint::NO, false, "after a commit of the recovered writer");
        }

        trace.begin(step + 1, "final check");
        d.reopen("final");
        d.store->close();
        d.store.reset();

        {
            auto st = open_store(kind, path, true);
            trace.expect(!st->needs_recovery(), "the store needs recovery after close()");
            check_accounting(trace, st, true, "inspection after close");
            st->close();
        }

        std::filesystem::remove(path);
        std::filesystem::remove(model_path);
    });
}

// Snapshots that free nothing: persistent commits of appends only. Nothing
// is evicted and nothing is deallocated, so prepare() updates no allocation
// map leaf. The pool at its minimum must still hold what the next snapshot
// needs before its first refill: its superblock and the first leaf of the
// refill.
void quiet_commits_test(Kind kind, const std::string& test, uint64_t seed0)
{
    run_seeds(test, seed0, [&](Trace& trace, Rng& rng) {
        std::string path = temp_path(test);
        std::filesystem::remove(path);
        uint64_t mb = store_mb();
        for (uint64_t extra: {uint64_t{0}, uint64_t{1}, uint64_t{2}})
        {
            Driver d{trace, rng, kind, path, mb, extra, mb * 1024 * 1024 / 4};
            d.create();
            size_t step = 0;
            for (size_t s = 0; s < 40; s++)
            {
                Content cur = d.committed;
                try {
                    auto r = d.store->write([&](auto& snp) {
                        if (cur.empty()) {
                            trace.begin(++step, "create vector 1, refill limit " + std::to_string(extra));
                            memoria::create(snp, VectorT(), ctr_id(1));
                            cur[1] = CtrModel{4096, {}};
                        }
                        auto ctr = find_vector(snp, 1);
                        auto v = d.bytes(rng.in(1, 3000));
                        std::vector<DTTViewType<UTinyInt>> views(v.begin(), v.end());
                        trace.begin(++step, "append " + std::to_string(v.size()) + ", refill limit " + std::to_string(extra));
                        ctr->append(Span<const DTTViewType<UTinyInt>>(views.data(), views.size()));
                        cur[1].data.insert(cur[1].data.end(), v.begin(), v.end());

                        trace.begin(++step, "persistent commit, cp NO");
                        snp.set_transient(false);
                        snp.set_consistency_point(ConsistencyPoint::NO);
                    });
                    if (!r) {
                        trace.fail("snapshot " + std::to_string(s) + ": " + to_string(r.error()) + "; " + free_units(d.store));
                    }
                }
                catch (const ErrorException& ex) {
                    trace.fail("snapshot " + std::to_string(s) + ": " + to_string(ex.error()) + "; " + free_units(d.store));
                }
                d.committed = std::move(cur);
                d.check_after_commit(false, false, "after commit");
            }
            d.reopen("final");
            d.store->close();
            d.store.reset();
            std::filesystem::remove(path);
        }
    });
}

// A snapshot after a commit without a consistency point frees blocks that
// both the head and the consistency point have allocated: blocks of the
// pool it takes and frees again. Their deallocation is deferred to the next
// consistency point, in the head's list. A rollback of the snapshot must
// drop them from the list: the pool has them again, and clearing their bits
// at the next consistency point would hand them out twice.
void rollback_deferred_test(Kind kind, const std::string& test, uint64_t seed0)
{
    run_seeds(test, seed0, [&](Trace& trace, Rng& rng) {
        std::string path = temp_path(test);
        std::filesystem::remove(path);
        uint64_t mb = store_mb();
        Driver d{trace, rng, kind, path, mb, ISWMRStore<Profile>::NO_POOL_REFILL_LIMIT, mb * 1024 * 1024 / 4};
        d.create();

        auto append = [&](auto& snp, uint64_t id, size_t n) {
            auto ctr = find_vector(snp, id);
            auto v = d.bytes(n);
            std::vector<DTTViewType<UTinyInt>> views(v.begin(), v.end());
            ctr->append(Span<const DTTViewType<UTinyInt>>(views.data(), views.size()));
            d.committed[id].data.insert(d.committed[id].data.end(), v.begin(), v.end());
        };

        trace.begin(1, "a vector, commit YES");
        {
            value_or_throw(d.store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                memoria::create(snp, VectorT(), ctr_id(1));
                d.committed[1] = CtrModel{4096, {}};
                append(snp, 1, 20000);
            }));
        }

        trace.begin(2, "append, commit NO");
        {
            value_or_throw(d.store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::NO);
                append(snp, 1, 5000);
            }));
        }

        for (size_t round = 0; round < 3; round++)
        {
            trace.begin(3 + round * 2, "a vector of pool blocks created and dropped, rollback");
            {
                (void)(d.store->write([&](auto& snp) {
                    memoria::create(snp, VectorT(), ctr_id(2));
                    auto ctr = find_vector(snp, 2);
                    auto v = d.bytes(200000);
                    std::vector<DTTViewType<UTinyInt>> views(v.begin(), v.end());
                    ctr->append(Span<const DTTViewType<UTinyInt>>(views.data(), views.size()));
                    ctr.reset();
                    snp.drop_ctr(ctr_id(2));
                    snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
                }));
            }

            trace.begin(4 + round * 2, "append, commit " + std::string(round == 2 ? "YES" : "NO"));
            {
                value_or_throw(d.store->write([&](auto& snp) {
                    snp.set_consistency_point(round == 2 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                    append(snp, 1, 3000);
                }));
            }
            d.check_after_commit(round == 2, round == 2, "after the commit");
        }

        d.reopen("final");
        d.store->close();
        d.store.reset();
        std::filesystem::remove(path);
    });
}

// The writer's file copied while the writer has it open is what a crash
// leaves on disk: the store maps the file shared, so the copy has every
// write so far. The copy, reopened, must have the content of its last
// consistency point, and every snapshot of that consistency point's history
// must be readable: a writable open walks them all to rebuild the counters.
void check_crash_copy(Trace& trace, Rng& rng, Kind kind, const StorePtr& live, const std::string& path,
                      const std::string& copy, const Content& durable)
{
    std::filesystem::copy_file(path, copy, std::filesystem::copy_options::overwrite_existing);
    try {
        trace.begin(trace.step() + 1, "the blocks of the crash copy's history in the writer's map");
        check_cp_blocks_reserved(trace, kind, live, copy);

        trace.begin(trace.step() + 1, "inspection open of the crash copy");
        {
            auto st = open_store(kind, copy, true);
            check_accounting(trace, st, true, "inspection of the crash copy");
            check_store(trace, st, "inspection of the crash copy");
            check_content(trace, rng, st->open(), durable, true, "inspection of the crash copy");
            st->close();
        }

        trace.begin(trace.step() + 1, "writable open of the crash copy");
        {
            auto st = open_store(kind, copy);
            check_store(trace, st, "writable open of the crash copy");
            check_content(trace, rng, st->open(), durable, true, "writable open of the crash copy");
            st->close();
        }
    }
    catch (const ErrorException& ex) {
        trace.fail("the crash copy: " + to_string(ex.error()));
    }
    std::filesystem::remove(copy);
}

// A transient snapshot before a consistency point stays in its history.
// When a commit after the consistency point evicts it, the blocks only it
// had are still blocks of that history: a commit without a consistency point
// must not clear their bits. Otherwise the next snapshot reuses them, and a
// crash restores a history with a snapshot of overwritten nodes, which the
// reopened store walks to rebuild the counters and evicts again.
void crash_evicted_test(Kind kind, const std::string& test, uint64_t seed0)
{
    run_seeds(test, seed0, [&](Trace& trace, Rng& rng) {
        std::string path = temp_path(test);
        std::string copy = path + ".crash";
        std::filesystem::remove(path);
        // A small store, which the commits below fill by half.
        uint64_t mb = 32;
        Driver d{trace, rng, kind, path, mb, 0, mb * 1024 * 1024 / 2};
        d.create();

        auto append = [&](auto& snp, Content& c, uint64_t id, size_t n) {
            auto ctr = find_vector(snp, id);
            auto v = d.bytes(n);
            std::vector<DTTViewType<UTinyInt>> views(v.begin(), v.end());
            ctr->append(Span<const DTTViewType<UTinyInt>>(views.data(), views.size()));
            c[id].data.insert(c[id].data.end(), v.begin(), v.end());
        };
        auto create = [&](auto& snp, Content& c, uint64_t id) {
            memoria::create(snp, VectorT(), ctr_id(id));
            c[id] = CtrModel{4096, {}};
        };
        auto remove_front = [&](auto& snp, Content& c, uint64_t id, size_t n) {
            auto ctr = find_vector(snp, id);
            ctr->remove(0, n);
            c[id].data.erase(c[id].data.begin(), c[id].data.begin() + n);
        };

        trace.begin(1, "a vector, commit YES");
        {
            value_or_throw(d.store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                create(snp, d.committed, 1);
                append(snp, d.committed, 1, 200000);
            }));
        }

        trace.begin(2, "rewrite the vector, transient commit NO");
        {
            value_or_throw(d.store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::NO);
                remove_front(snp, d.committed, 1, 200000);
                append(snp, d.committed, 1, 200000);
            }));
        }

        trace.begin(3, "rewrite the vector, commit YES");
        {
            value_or_throw(d.store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                remove_front(snp, d.committed, 1, 200000);
                append(snp, d.committed, 1, 200000);
            }));
        }
        Content durable = d.committed;

        trace.begin(4, "append, commit NO: evicts the snapshot of step 2");
        {
            value_or_throw(d.store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::NO);
                append(snp, d.committed, 1, 1000);
            }));
        }

        // The writer's map is checked directly against the copy's history;
        // these commits also give the pool a chance to reuse a freed block,
        // which the reopened copy would show.
        for (size_t c = 0; c < 16; c++)
        {
            trace.begin(5 + c, "append 1 MiB to another vector, commit NO");
            value_or_throw(d.store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::NO);
                if (c == 0) {
                    create(snp, d.committed, 2);
                }
                append(snp, d.committed, 2, 1024 * 1024);
            }));
        }

        (void)(d.store->write([&](auto& snp) {
            Content cur = d.committed;
            append(snp, cur, 2, 300000);
            check_crash_copy(trace, rng, kind, d.store, path, copy, durable);

            snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
        }));
        d.store->close();
        d.store.reset();
        std::filesystem::remove(path);
    });
}

TEST_CASE("model.pool.crash_evicted.cowlite") {
    crash_evicted_test(Kind::cowlite, "model.pool.crash_evicted.cowlite", 7501);
}

TEST_CASE("model.pool.crash_evicted.cow") {
    crash_evicted_test(Kind::cow, "model.pool.crash_evicted.cow", 7502);
}

TEST_CASE("model.pool.rollback_deferred.cowlite") {
    rollback_deferred_test(Kind::cowlite, "model.pool.rollback_deferred.cowlite", 7301);
}

TEST_CASE("model.pool.rollback_deferred.cow") {
    rollback_deferred_test(Kind::cow, "model.pool.rollback_deferred.cow", 7302);
}

TEST_CASE("model.pool.quiet_commits.cowlite") {
    quiet_commits_test(Kind::cowlite, "model.pool.quiet_commits.cowlite", 7201);
}

TEST_CASE("model.pool.quiet_commits.cow") {
    quiet_commits_test(Kind::cow, "model.pool.quiet_commits.cow", 7202);
}

TEST_CASE("model.pool.stress.cowlite") {
    stress_test(Kind::cowlite, "model.pool.stress.cowlite", 7001);
}

TEST_CASE("model.pool.stress.cow") {
    stress_test(Kind::cow, "model.pool.stress.cow", 7002);
}

TEST_CASE("model.pool.crash.cowlite") {
    crash_test(Kind::cowlite, "model.pool.crash.cowlite", 7101);
}

TEST_CASE("model.pool.crash.cow") {
    crash_test(Kind::cow, "model.pool.crash.cow", 7102);
}

}
