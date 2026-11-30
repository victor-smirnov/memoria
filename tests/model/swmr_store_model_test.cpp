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

// The SWMR stores' snapshots against a model of their contents.
//
// The model is the content of every snapshot the store must still have:
// the head of each branch, the persistent snapshots not removed, and the
// snapshots a reader holds open (transient or removed ones too: a held
// snapshot is not evicted). A content is a few Maps by container id. Writers
// create and drop containers (clone_ctr() is not implemented for the
// containers yet), upsert and remove keys, append runs that
// make trees of a few levels, then commit with every kind of consistency
// point, persistent or transient, or roll back. Snapshots are removed,
// branches made from heads and persistent snapshots and removed, and the
// store is closed and opened again. A crash is a copy of the file while the
// store has it open: opened, it has the branches, heads and persistent
// snapshots of the last consistency point.
//
// After each step the held readers, a branch head and a persistent snapshot
// are read in full against the model: the container names, then every
// entry of every Map. After a reopen, every snapshot is. The store's check()
// runs every MEMORIA_STORE_CHECK_EVERY steps (default 8) and after reopens.
//
// Seeds and scale as in model_support.hpp (MEMORIA_MODEL_SEED, _RUNS,
// _SCALE). A failure names the step and the operations before it.

#include "model_support.hpp"

#include <memoria/api/map/map_api.hpp>
#include <memoria/core/error_adapters.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace memoria::tests::model {
namespace {

using MapT = Map<BigInt, BigInt>;
using StorePtr = SharedPtr<ISWMRStore<Profile>>;
using ROSnapshotPtr = SharedPtr<ISWMRStoreReadOnlySnapshot<Profile>>;
using WSnapshotPtr = SharedPtr<ISWMRStoreWritableSnapshot<Profile>>;
using SnapshotID = ApiProfileSnapshotID<Profile>;

using Entries = std::map<int64_t, int64_t>;
using Content = std::map<uint64_t, Entries>;   // container number -> entries

constexpr uint64_t MaxCtrs = 6;
constexpr uint64_t CtrNumbers = 32;

// raw: the lite store in a memory buffer (create_lite_raw_swmr_store()).
// Its buffers stand for files: kept here by the path a file would have.
enum class Kind { cow, cowlite, raw };

std::mutex raw_buffers_mutex;
std::map<std::string, std::vector<uint8_t>> raw_buffers;

Span<uint8_t> raw_buffer(const std::string& path)
{
    std::lock_guard<std::mutex> lock(raw_buffers_mutex);
    auto ii = raw_buffers.find(path);
    if (ii == raw_buffers.end()) {
        throw std::runtime_error("no raw store buffer " + path);
    }
    return Span<uint8_t>(ii->second.data(), ii->second.size());
}

StorePtr create_store(Kind k, const std::string& path, uint64_t mb) {
    switch (k) {
        case Kind::cow: return create_swmr_store(path, SWMRParams(mb));
        case Kind::cowlite: return create_lite_swmr_store(path, SWMRParams(mb));
        case Kind::raw: {
            {
                std::lock_guard<std::mutex> lock(raw_buffers_mutex);
                raw_buffers[path].assign(mb * 1024 * 1024, 0);
            }
            return create_lite_raw_swmr_store(raw_buffer(path));
        }
    }
    throw std::logic_error("store kind");
}

StorePtr open_store(Kind k, const std::string& path) {
    switch (k) {
        case Kind::cow: return open_swmr_store(path);
        case Kind::cowlite: return open_lite_swmr_store(path);
        case Kind::raw: return open_lite_raw_swmr_store(raw_buffer(path));
    }
    throw std::logic_error("store kind");
}

// What a crash leaves: the file (the buffer) as it is while the store has it
// open.
void copy_store(Kind k, const std::string& from, const std::string& to) {
    if (k == Kind::raw) {
        std::lock_guard<std::mutex> lock(raw_buffers_mutex);
        raw_buffers[to] = raw_buffers.at(from);
    }
    else {
        std::filesystem::copy_file(from, to, std::filesystem::copy_options::overwrite_existing);
    }
}

void remove_store(Kind k, const std::string& path) {
    if (k == Kind::raw) {
        std::lock_guard<std::mutex> lock(raw_buffers_mutex);
        raw_buffers.erase(path);
    }
    else {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
}

std::string temp_path(const std::string& test) {
    std::string name = test;
    for (char& c: name) {
        if (c == '/' || c == ' ' || c == '.') c = '_';
    }
    return (std::filesystem::temp_directory_path() / (name + "-" + std::to_string(::getpid()) + ".mma")).string();
}

std::string text(const SnapshotID& id) {
    return format_u8("{}", id).to_std_string();
}

struct Kept {
    SnapshotID id;
    std::string branch;
    Content content;
};

struct Held {
    ROSnapshotPtr snp;
    std::string what;
    Content content;
};

// What reader threads may open during concurrent(), and what they read
// there: every snapshot the writer commits is here before its commit.
struct ReaderShared {
    std::mutex mutex;
    std::map<SnapshotID, Content> contents;
    std::vector<SnapshotID> ids;               // persistent ones, to open by id
    std::vector<std::string> branches;
    std::set<SnapshotID> removing;             // removal begun: may be gone
    std::set<std::string> removing_branches;

    void add(const SnapshotID& id, const Content& content, bool by_id)
    {
        std::lock_guard<std::mutex> lock(mutex);
        contents[id] = content;
        if (by_id) ids.push_back(id);
    }
};

class StoreModel {
    Trace& trace;
    Rng& rng;
    Kind kind;
    std::string path;
    StorePtr store;
    size_t step{};

    std::map<std::string, Content> heads;      // branch -> its head's content
    std::vector<Kept> persistent;              // persistent snapshots not removed
    std::vector<Held> held;
    uint64_t next_branch{};

    // What a crash keeps: the state at the last consistency point (or the
    // last reopen). `made_cp` marks a step whose commit made one.
    std::map<std::string, Content> durable_heads;
    std::vector<Kept> durable_persistent;
    bool made_cp{};
    uint64_t check_every;

    ReaderShared* readers_shared{};            // during concurrent()

public:
    StoreModel(Trace& t, Rng& r, Kind k, const std::string& test):
        trace(t), rng(r), kind(k), path(temp_path(test)),
        check_every(env_u64("MEMORIA_STORE_CHECK_EVERY", 8))
    {
        remove_store(kind, path);
        store = create_store(kind, path, env_u64("MEMORIA_STORE_MB", 512));
        heads["main"] = {};
        durable_heads = heads;
    }

    ~StoreModel()
    {
        held.clear();
        try {
            if (store) store->close();
        }
        catch (...) {}
        store.reset();
        remove_store(kind, path);
        remove_store(kind, path + ".crash");
    }

    void run(size_t steps)
    {
        for (size_t c = 0; c < steps; c++)
        {
            uint64_t r = rng(100);
            if (r < 60) write();
            else if (r < 70) hold();
            else if (r < 78) release();
            else if (r < 84) remove_snapshot();
            else if (r < 89) branch();
            else if (r < 91) remove_branch();
            else if (r < 93) reopen();
            else if (r < 96) crash();
            else if (r < 98) concurrent();
            else verify_some();

            check_branches(store, heads, "after the step");
            capture_durable();

            verify_some();
            if (check_every && step % check_every == 0) {
                check_store("the store check");
            }
        }
        reopen();
    }

private:
    void begin(const std::string& what) {
        trace.begin(++step, what);
    }

    // ------------------------------------------------------------ writes

    static CtrID id_of(uint64_t n) { return ctr_id(n); }

    CtrPtr<MapT> find_map(const WSnapshotPtr& snp, uint64_t n)
    {
        auto ro = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(snp);
        auto ctr = memoria::find<MapT>(ro, id_of(n));
        trace.expect(static_cast<bool>(ctr), "container " + std::to_string(n) + " is not found in the writer");
        return ctr;
    }

    uint64_t free_number(const Content& cur)
    {
        for (int c = 0; c < 100; c++) {
            uint64_t n = rng(CtrNumbers);
            if (!cur.count(n)) return n;
        }
        for (uint64_t n = 0; n < CtrNumbers; n++) {
            if (!cur.count(n)) return n;
        }
        return CtrNumbers;
    }

    uint64_t some_number(const Content& cur)
    {
        auto ii = cur.begin();
        std::advance(ii, static_cast<ptrdiff_t>(rng(cur.size())));
        return ii->first;
    }

    void operation(const WSnapshotPtr& snp, Content& cur)
    {
        uint64_t r = rng(100);
        if (cur.empty() || (r < 8 && cur.size() < MaxCtrs)) {
            uint64_t n = free_number(cur);
            begin("create map " + std::to_string(n));
            auto ctr = memoria::create(memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<Profile>>(snp), MapT(), id_of(n));
            (void)ctr;
            cur[n] = {};
            return;
        }

        uint64_t n = some_number(cur);
        Entries& m = cur[n];

        if (r < 12) {
            begin("drop map " + std::to_string(n));
            trace.expect(snp->drop_ctr(id_of(n)), "drop_ctr() returns false");
            cur.erase(n);
        }
        else if (r < 40) {
            // A run after the last key: trees of a few levels.
            int64_t k = m.empty() ? 1000 : m.rbegin()->first;
            size_t len = rng.coin(0.2) ? rng.in(2000, 20000) : rng.in(1, 500);
            begin("append " + std::to_string(len) + " to map " + std::to_string(n));
            std::vector<std::pair<int64_t, int64_t>> kv;
            for (size_t c = 0; c < len; c++) {
                k += 1 + static_cast<int64_t>(rng(4));
                kv.emplace_back(k, static_cast<int64_t>(rng(1000000)));
            }
            auto ctr = find_map(snp, n);
            ctr->append([&, done = size_t{0}](auto& buf) mutable {
                size_t batch = std::min<size_t>(kv.size() - done, 1000);
                for (size_t c = 0; c < batch; c++) {
                    buf.keys().append(kv[done + c].first);
                    buf.values().append(kv[done + c].second);
                }
                done += batch;
                return done >= kv.size();
            });
            for (auto& [kk, vv]: kv) m[kk] = vv;
        }
        else if (r < 70) {
            size_t len = rng.in(1, 50);
            begin("upsert " + std::to_string(len) + " keys in map " + std::to_string(n));
            auto ctr = find_map(snp, n);
            int64_t hi = m.empty() ? 2000 : m.rbegin()->first + 100;
            for (size_t c = 0; c < len; c++) {
                int64_t k = static_cast<int64_t>(rng(static_cast<uint64_t>(hi)));
                int64_t v = static_cast<int64_t>(rng(1000000));
                bool updated = ctr->upsert_key(k, v);
                trace.expect_eq(updated, m.count(k) > 0, "upsert_key(" + std::to_string(k) + ")'s result");
                m[k] = v;
            }
        }
        else if (r < 85) {
            size_t len = rng.in(1, 50);
            begin("remove " + std::to_string(len) + " keys from map " + std::to_string(n));
            auto ctr = find_map(snp, n);
            for (size_t c = 0; c < len && !m.empty(); c++) {
                int64_t k;
                if (rng.coin(0.7)) {
                    auto ii = m.begin();
                    std::advance(ii, static_cast<ptrdiff_t>(rng(m.size())));
                    k = ii->first;
                }
                else {
                    k = static_cast<int64_t>(rng(static_cast<uint64_t>(m.rbegin()->first + 10)));
                }
                bool removed = ctr->remove_key(k);
                trace.expect_eq(removed, m.erase(k) > 0, "remove_key(" + std::to_string(k) + ")'s result");
            }
        }
        else {
            size_t size = m.size();
            size_t from = size ? rng(size) : 0;
            size_t to = std::min(size, from + (rng.coin(0.2) ? rng.in(1, size + 1) : rng.in(1, 300)));
            begin("remove [" + std::to_string(from) + ", " + std::to_string(to) + ") of map " + std::to_string(n));
            auto ctr = find_map(snp, n);
            ctr->remove(from, to);
            auto a = m.begin();
            std::advance(a, static_cast<ptrdiff_t>(from));
            auto b = a;
            std::advance(b, static_cast<ptrdiff_t>(to - from));
            m.erase(a, b);
        }
    }

    // Commits `snp` with `cur`, or rolls it back. Returns the snapshot's id
    // when it is committed.
    Optional<SnapshotID> finish(const WSnapshotPtr& snp, const std::string& branch, Content& cur, bool may_roll_back)
    {
        uint64_t r = rng(100);
        if (may_roll_back && r < 15) {
            begin("roll back");
            snp->rollback();
            return {};
        }

        ConsistencyPoint cp = r < 55 ? ConsistencyPoint::NO : r < 85 ? ConsistencyPoint::YES : ConsistencyPoint::FULL;
        bool keep = rng.coin(0.3);
        SnapshotID id = snp->snapshot_id();
        begin(std::string("commit ") + text(id) + " on " + branch + ", cp " +
              (cp == ConsistencyPoint::NO ? "NO" : cp == ConsistencyPoint::YES ? "YES" : "FULL") +
              (keep ? ", persistent" : ""));
        if (keep) {
            snp->set_transient(false);
        }
        if (readers_shared) {
            // Before the commit: a reader may open it as the head as soon as
            // it is one.
            readers_shared->add(id, cur, false);
        }
        bool new_branch = !heads.count(branch);
        snp->commit(cp);
        if (readers_shared) {
            // After it: before, they are not in the store yet.
            std::lock_guard<std::mutex> lock(readers_shared->mutex);
            if (keep) readers_shared->ids.push_back(id);
            if (new_branch) readers_shared->branches.push_back(branch);
        }
        made_cp = made_cp || cp != ConsistencyPoint::NO;
        heads[branch] = cur;
        if (keep) {
            persistent.push_back(Kept{id, branch, cur});
        }
        return id;
    }

    std::string some_branch()
    {
        if (heads.size() == 1 || rng.coin(0.6)) return "main";
        auto ii = heads.begin();
        std::advance(ii, static_cast<ptrdiff_t>(rng(heads.size())));
        return ii->first;
    }

    void write()
    {
        std::string branch = some_branch();
        begin("begin on " + branch);
        auto snp = store->begin(branch);
        Content cur = heads[branch];
        size_t ops = rng.in(1, 8);
        for (size_t c = 0; c < ops; c++) {
            operation(snp, cur);
        }
        finish(snp, branch, cur, true);
    }

    // ------------------------------------------------------------ history

    void hold()
    {
        if (held.size() >= 6) {
            release();
        }
        if (!persistent.empty() && rng.coin(0.5)) {
            const Kept& k = persistent[rng(persistent.size())];
            begin("hold " + text(k.id));
            held.push_back(Held{store->open(k.id), "held " + text(k.id), k.content});
        }
        else {
            std::string branch = some_branch();
            begin("hold the head of " + branch);
            auto snp = store->open(branch);
            held.push_back(Held{snp, "held head " + text(snp->snapshot_id()) + " of " + branch, heads[branch]});
        }
    }

    void release()
    {
        if (held.empty()) return;
        size_t i = rng(held.size());
        begin("release " + held[i].what);
        held.erase(held.begin() + static_cast<ptrdiff_t>(i));
    }

    bool is_head(const SnapshotID& id)
    {
        for (auto& b: store->branches()) {
            auto h = store->history_view()->branch_head(b);
            if (h && *h == id) return true;
        }
        return false;
    }

    void remove_snapshot()
    {
        if (persistent.empty()) return;
        size_t i = rng(persistent.size());
        Kept k = persistent[i];
        if (is_head(k.id)) return;

        begin("begin on main to remove " + text(k.id));
        if (readers_shared) {
            std::lock_guard<std::mutex> lock(readers_shared->mutex);
            readers_shared->removing.insert(k.id);
        }
        auto snp = store->begin();
        Content cur = heads["main"];
        bool removed = snp->remove_snapshot(k.id);
        trace.expect(removed, "remove_snapshot(" + text(k.id) + ") returns false");
        if (rng.coin(0.5)) {
            operation(snp, cur);
        }
        if (finish(snp, "main", cur, false)) {
            persistent.erase(persistent.begin() + static_cast<ptrdiff_t>(i));
        }
    }

    void branch()
    {
        if (heads.size() >= 4) return;
        std::string name = "b" + std::to_string(next_branch++);
        WSnapshotPtr snp;
        Content cur;
        if (!persistent.empty() && rng.coin(0.5)) {
            const Kept& k = persistent[rng(persistent.size())];
            begin("branch " + name + " from " + text(k.id));
            snp = store->branch_from(k.id, name);
            cur = k.content;
        }
        else {
            std::string from = some_branch();
            begin("branch " + name + " from the head of " + from);
            snp = store->branch_from(from, name);
            cur = heads[from];
        }
        size_t ops = rng.in(0, 4);
        for (size_t c = 0; c < ops; c++) {
            operation(snp, cur);
        }
        finish(snp, name, cur, false);
    }

    void remove_branch()
    {
        if (heads.size() <= 1) return;
        std::string name;
        do {
            name = some_branch();
        } while (name == "main");

        begin("begin on main to remove branch " + name);
        if (readers_shared) {
            std::lock_guard<std::mutex> lock(readers_shared->mutex);
            readers_shared->removing_branches.insert(name);
            for (auto& k: persistent) {
                if (k.branch == name) readers_shared->removing.insert(k.id);
            }
        }
        auto snp = store->begin();
        Content cur = heads["main"];
        trace.expect(snp->remove_branch(name), "remove_branch(" + name + ") returns false");
        if (finish(snp, "main", cur, false)) {
            heads.erase(name);
            std::erase_if(persistent, [&](const Kept& k) { return k.branch == name; });
        }
    }

    void reopen()
    {
        begin("close and open the store");
        held.clear();
        store->close();
        store.reset();
        store = open_store(kind, path);
        check_store("the store check after the reopen");
        verify_all("after the reopen");
        durable_heads = heads;
        durable_persistent = persistent;
    }

    // After an operation with one commit, or after each commit of one with
    // several: the state a crash keeps, if the commit made a consistency
    // point.
    void capture_durable()
    {
        if (made_cp) {
            durable_heads = heads;
            durable_persistent = persistent;
            made_cp = false;
        }
    }

    // Reader threads open snapshots, persistent ones by id and the heads of
    // branches, and read them while this thread writes, removes snapshots
    // and branches, branches and holds: commits, evictions and the
    // history's updates race with the readers' opens, reads and releases.
    // An open fails only for what the writer has begun to remove.
    void concurrent()
    {
        ReaderShared shared;
        for (auto& k: persistent) {
            shared.contents[k.id] = k.content;
            shared.ids.push_back(k.id);
        }
        auto view = store->history_view();
        for (auto& [b, c]: heads) {
            auto h = view->branch_head(b);
            trace.expect(static_cast<bool>(h), "concurrent: no head for " + b);
            shared.contents[*h] = c;
            shared.branches.push_back(b);
        }
        view.reset();

        size_t steps = rng.in(5, 30);
        begin("concurrent: 3 readers, " + std::to_string(steps) + " steps of the writer");

        std::atomic<bool> stop{false};
        std::string error;
        std::atomic<uint64_t> reads{0};
        std::vector<std::thread> readers;
        for (uint64_t t = 0; t < 3; t++) {
            uint64_t seed = rng(1ull << 62);
            readers.emplace_back([&, seed] {
                Rng r(seed);
                while (!stop.load()) {
                    std::string err = read_once(shared, r);
                    reads++;
                    if (!err.empty()) {
                        std::lock_guard<std::mutex> lock(shared.mutex);
                        if (error.empty()) error = err;
                        return;
                    }
                }
            });
        }

        readers_shared = &shared;
        std::exception_ptr writer_error;
        try {
            for (size_t c = 0; c < steps; c++) {
                uint64_t r = rng(100);
                if (r < 65) write();
                else if (r < 73) hold();
                else if (r < 80) release();
                else if (r < 88) remove_snapshot();
                else if (r < 95) branch();
                else remove_branch();
                capture_durable();
            }
        }
        catch (...) {
            writer_error = std::current_exception();
        }
        readers_shared = nullptr;

        // The readers read on a little after the last commit too.
        while (reads.load() < 3 && writer_error == nullptr) {
            std::this_thread::yield();
        }
        stop = true;
        for (auto& th: readers) th.join();

        if (writer_error) std::rethrow_exception(writer_error);
        if (!error.empty()) trace.fail(error);
    }

    // One read of a reader thread: empty, or what is wrong.
    std::string read_once(ReaderShared& shared, Rng& r)
    {
        bool by_id;
        SnapshotID id;
        std::string branch;
        {
            std::lock_guard<std::mutex> lock(shared.mutex);
            by_id = !shared.ids.empty() && r.coin(0.5);
            if (by_id) {
                id = shared.ids[r(shared.ids.size())];
            }
            else {
                branch = shared.branches[r(shared.branches.size())];
            }
        }

        std::string what = by_id ? "a reader: persistent " + text(id) : "a reader: the head of " + branch;
        ROSnapshotPtr snp;
        try {
            snp = by_id ? store->open(id) : store->open(branch);
        }
        catch (const std::exception& ex) {
            std::lock_guard<std::mutex> lock(shared.mutex);
            bool may_fail = by_id ? shared.removing.count(id) > 0 : shared.removing_branches.count(branch) > 0;
            return may_fail ? std::string{} : what + ": open(): " + ex.what();
        }

        Content content;
        {
            std::lock_guard<std::mutex> lock(shared.mutex);
            SnapshotID sid = snp->snapshot_id();
            auto ii = shared.contents.find(sid);
            if (ii == shared.contents.end()) {
                return what + ": opened " + text(sid) + ", which the model does not know";
            }
            content = ii->second;
            what += " (" + text(sid) + ")";
        }

        try {
            return differences(snp, content, what);
        }
        catch (const std::exception& ex) {
            return what + ": read: " + ex.what();
        }
    }

    // A copy of the file while the store has it open is what a crash leaves
    // (the store maps it shared). Opened, it has the state of the last
    // consistency point: its branches, their heads, its persistent
    // snapshots, whatever was committed, removed or branched after it.
    void crash()
    {
        begin("a crash: open a copy of the file");
        std::string copy = path + ".crash";
        copy_store(kind, path, copy);
        {
            StorePtr st = open_store(kind, copy);
            check_store(st, "the store check of the crash copy");

            check_branches(st, durable_heads, "the crash copy (the model: its last consistency point)");

            for (auto& [b, c]: durable_heads) {
                verify(st->open(b), c, "the crash copy: the head of " + b);
            }
            for (auto& k: durable_persistent) {
                ROSnapshotPtr snp;
                try {
                    snp = st->open(k.id);
                }
                catch (const std::exception& ex) {
                    trace.fail("the crash copy: open(persistent " + text(k.id) + " of " + k.branch + "): " + ex.what());
                }
                verify(snp, k.content, "the crash copy: persistent " + text(k.id) + " of " + k.branch);
            }
            st->close();
        }
        remove_store(kind, copy);
    }

    // ------------------------------------------------------------ checks

    void check_store(const std::string& when) {
        check_store(store, when);
    }

    void check_store(const StorePtr& st, const std::string& when)
    {
        std::string errors;
        st->check([&](CheckSeverity sev, const U8String& msg) {
            if (sev == CheckSeverity::ERROR && errors.size() < 2000) {
                errors += msg.to_std_string() + "; ";
            }
        });
        trace.expect(errors.empty(), when + ": " + errors);
    }

    void verify(const ROSnapshotPtr& snp, const Content& content, const std::string& what)
    {
        std::string err = differences(snp, content, what);
        if (!err.empty()) {
            trace.fail(err);
        }
    }

public:
    // The first difference of the snapshot from `content`; empty if none.
    // Touches nothing of the model: reader threads call it.
    static std::string differences(const ROSnapshotPtr& snp, const Content& content, const std::string& what)
    {
        std::set<uint64_t> names;
        for (const auto& name: snp->container_names()) {
            for (uint64_t n = 0; n < CtrNumbers; n++) {
                if (name == id_of(n)) names.insert(n);
            }
        }
        std::set<uint64_t> expected;
        for (auto& [n, m]: content) expected.insert(n);
        if (names != expected) {
            std::string s = what + ": the snapshot has maps";
            for (auto n: names) s += " " + std::to_string(n);
            s += ", the model";
            for (auto n: expected) s += " " + std::to_string(n);
            return s;
        }

        auto ro = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(snp);
        for (auto& [n, m]: content)
        {
            std::string w = what + ", map " + std::to_string(n);
            auto ctr = memoria::find<MapT>(ro, id_of(n));
            if (!ctr) return w + ": not found";
            if (static_cast<size_t>(ctr->size()) != m.size()) {
                return w + ": size() is " + std::to_string(ctr->size()) + ", the model has " + std::to_string(m.size());
            }

            auto ii = m.begin();
            size_t offset = 0;
            auto chunk = ctr->first_entry();
            while (is_valid_chunk(chunk))
            {
                auto keys = chunk->keys();
                auto values = chunk->values();
                for (size_t c = 0; c < chunk->chunk_size(); c++, ++ii, ++offset) {
                    if (ii == m.end()) return w + ": more entries than the model's " + std::to_string(m.size());
                    int64_t k = keys[c].value_t();
                    int64_t v = values[c].value_t();
                    if (k != ii->first || v != ii->second) {
                        return w + ": entry " + std::to_string(offset) + " is (" + std::to_string(k) + ", " +
                               std::to_string(v) + "), the model has (" + std::to_string(ii->first) + ", " +
                               std::to_string(ii->second) + ")";
                    }
                }
                chunk = chunk->next_chunk();
            }
            if (ii != m.end()) {
                return w + ": " + std::to_string(offset) + " entries, the model has " + std::to_string(m.size());
            }
        }
        return {};
    }

private:

    void verify_some()
    {
        for (auto& h: held) {
            verify(h.snp, h.content, h.what);
        }
        std::string branch = some_branch();
        verify(store->open(branch), heads[branch], "the head of " + branch);
        if (!persistent.empty()) {
            const Kept& k = persistent[rng(persistent.size())];
            verify(open_kept(k), k.content, "persistent " + text(k.id) + " of " + k.branch);
        }
    }

    ROSnapshotPtr open_kept(const Kept& k)
    {
        try {
            return store->open(k.id);
        }
        catch (const std::exception& ex) {
            trace.fail("open(persistent " + text(k.id) + " of " + k.branch + "): " + ex.what());
        }
    }

    void check_branches(const StorePtr& st, const std::map<std::string, Content>& expected_heads, const std::string& when)
    {
        std::set<std::string> branches;
        for (auto& b: st->branches()) branches.insert(b.to_std_string());
        std::set<std::string> expected;
        for (auto& [b, c]: expected_heads) expected.insert(b);
        if (branches != expected) {
            std::string m = when + ": the store has branches";
            for (auto& b: branches) m += " " + b;
            m += ", the model";
            for (auto& b: expected) m += " " + b;
            trace.fail(m);
        }
    }

    void verify_all(const std::string& when)
    {
        check_branches(store, heads, when);
        for (auto& [b, c]: heads) {
            verify(store->open(b), c, when + ": the head of " + b);
        }
        for (auto& k: persistent) {
            verify(open_kept(k), k.content, when + ": persistent " + text(k.id) + " of " + k.branch);
        }
    }
};

void store_test(Kind kind, const std::string& test, uint64_t seed0)
{
    run_seeds(test, seed0, [&](Trace& trace, Rng& rng) {
        StoreModel m(trace, rng, kind, test);
        try {
            m.run(scaled(300));
        }
        catch (const ModelFailure&) {
            throw;
        }
        catch (const std::exception& ex) {
            trace.fail(std::string("an exception: ") + ex.what());
        }
    });
}

// Writers in several threads, each on its own branch: the store lets one
// writable snapshot be open at a time, so begin() waits for the other
// writer's commit or rollback. Readers open the branches' heads meanwhile.
// At the end every head has what its writer committed last, and the store
// checks clean.
void writers_test(Kind kind, const std::string& test, uint64_t seed0)
{
    run_seeds(test, seed0, [&](Trace& trace, Rng& rng) {
        std::string path = temp_path(test);
        remove_store(kind, path);
        StorePtr store = create_store(kind, path, env_u64("MEMORIA_STORE_MB", 512));

        constexpr size_t Writers = 3;
        const size_t txns = scaled(60);

        std::mutex mutex;
        std::map<SnapshotID, Content> contents;
        std::vector<std::string> branches;
        std::string error;
        auto fail = [&](const std::string& err) {
            std::lock_guard<std::mutex> lock(mutex);
            if (error.empty()) error = err;
        };

        trace.begin(1, "a second begin() in the writer's thread");
        {
            auto snp = store->begin();
            bool threw = false;
            try {
                auto snp2 = store->begin();
            }
            catch (const std::exception&) {
                threw = true;
            }
            trace.expect(threw, "a second begin() in the writer's thread does not throw");
            snp->rollback();
        }

        trace.begin(2, "branches");
        for (size_t t = 0; t < Writers; t++) {
            std::string b = "w" + std::to_string(t);
            auto snp = store->branch_from("main", b);
            contents[snp->snapshot_id()] = {};
            snp->commit(ConsistencyPoint::NO);
            branches.push_back(b);
        }

        trace.begin(3, std::to_string(Writers) + " writers of " + std::to_string(txns) + " snapshots, 2 readers");
        std::atomic<bool> stop{false};
        std::atomic<size_t> writers_left{Writers};
        std::vector<Content> last(Writers);
        std::vector<std::thread> threads;

        for (size_t t = 0; t < Writers; t++) {
            uint64_t seed = rng(1ull << 62);
            threads.emplace_back([&, t, seed] {
                Rng r(seed);
                std::string branch = branches[t];
                Content cur;
                try {
                    for (size_t c = 0; c < txns && error.empty(); c++) {
                        auto snp = store->begin(branch);
                        Content next = cur;
                        auto w = memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<Profile>>(snp);
                        auto ro = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(snp);
                        uint64_t n = t * 4 + r(4);
                        if (!next.count(n)) {
                            memoria::create(w, MapT(), ctr_id(n));
                            next[n] = {};
                        }
                        else if (r.coin(0.05)) {
                            snp->drop_ctr(ctr_id(n));
                            next.erase(n);
                        }
                        else {
                            auto ctr = memoria::find<MapT>(ro, ctr_id(n));
                            Entries& m = next[n];
                            size_t len = r.in(1, 200);
                            for (size_t k = 0; k < len; k++) {
                                int64_t key = static_cast<int64_t>(r(5000));
                                if (r.coin(0.7)) {
                                    int64_t v = static_cast<int64_t>(r(1000000));
                                    ctr->upsert_key(key, v);
                                    m[key] = v;
                                }
                                else {
                                    ctr->remove_key(key);
                                    m.erase(key);
                                }
                            }
                        }

                        if (r.coin(0.15)) {
                            snp->rollback();
                            continue;
                        }
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            contents[snp->snapshot_id()] = next;
                        }
                        uint64_t cp = r(3);
                        snp->commit(cp == 0 ? ConsistencyPoint::NO : cp == 1 ? ConsistencyPoint::YES : ConsistencyPoint::FULL);
                        cur = std::move(next);
                    }
                }
                catch (const std::exception& ex) {
                    fail("writer " + branch + ": " + ex.what());
                }
                last[t] = cur;
                writers_left--;
            });
        }

        for (size_t t = 0; t < 2; t++) {
            uint64_t seed = rng(1ull << 62);
            threads.emplace_back([&, seed] {
                Rng r(seed);
                while (!stop.load() && error.empty()) {
                    std::string branch = branches[r(branches.size())];
                    try {
                        auto snp = store->open(branch);
                        Content content;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            auto ii = contents.find(snp->snapshot_id());
                            if (ii == contents.end()) {
                                fail("a reader: the head of " + branch + " is " + text(snp->snapshot_id()) +
                                     ", which no writer committed");
                                return;
                            }
                            content = ii->second;
                        }
                        std::string err = StoreModel::differences(snp, content, "a reader: the head of " + branch);
                        if (!err.empty()) {
                            fail(err);
                            return;
                        }
                    }
                    catch (const std::exception& ex) {
                        fail("a reader: the head of " + branch + ": " + ex.what());
                        return;
                    }
                }
            });
        }

        while (writers_left.load() > 0 && error.empty()) {
            std::this_thread::yield();
        }
        stop = true;
        for (auto& th: threads) th.join();
        if (!error.empty()) {
            store.reset();
            remove_store(kind, path);
            trace.fail(error);
        }

        trace.begin(4, "the heads and the store check");
        std::string problems;
        for (size_t t = 0; t < Writers; t++) {
            std::string err = StoreModel::differences(store->open(branches[t]), last[t], "the head of " + branches[t]);
            if (!err.empty()) problems += err + "; ";
        }
        store->check([&](CheckSeverity sev, const U8String& msg) {
            if (sev == CheckSeverity::ERROR && problems.size() < 2000) problems += msg.to_std_string() + "; ";
        });
        store->close();
        store = open_store(kind, path);
        for (size_t t = 0; t < Writers; t++) {
            std::string err = StoreModel::differences(store->open(branches[t]), last[t], "after a reopen: the head of " + branches[t]);
            if (!err.empty()) problems += err + "; ";
        }
        store->close();
        store.reset();
        remove_store(kind, path);
        trace.expect(problems.empty(), problems);
    });
}

}

TEST_CASE("model.store.swmr.writers") {
    for (Kind kind: {Kind::cow, Kind::cowlite, Kind::raw}) {
        writers_test(kind, std::string("model.store.swmr.writers.") +
                     (kind == Kind::cow ? "cow" : kind == Kind::cowlite ? "cowlite" : "raw"), 8104);
    }
}

TEST_CASE("model.store.swmr.cow") {
    store_test(Kind::cow, "model.store.swmr.cow", 8101);
}

TEST_CASE("model.store.swmr.cowlite") {
    store_test(Kind::cowlite, "model.store.swmr.cowlite", 8102);
}

TEST_CASE("model.store.swmr.raw") {
    store_test(Kind::raw, "model.store.swmr.raw", 8103);
}

}

namespace memoria::tests::model {
namespace {

// Minimal scenarios of the store, each in a fresh store.
void store_scenario(Kind kind, const std::string& name, const std::function<void (StorePtr&, const std::string&)>& fn)
{
    std::string path = temp_path(name);
    remove_store(kind, path);
    {
        StorePtr store = create_store(kind, path, 64);
        fn(store, path);
        if (store) store->close();
    }
    remove_store(kind, path);
}

void commit_map(StorePtr& store, uint64_t n, int64_t k, ConsistencyPoint cp)
{
    auto snp = store->begin();
    auto w = memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<Profile>>(snp);
    auto ro = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(snp);
    auto names = snp->container_names();
    bool exists = std::find(names.begin(), names.end(), ctr_id(n)) != names.end();
    auto ctr = exists ? memoria::find<MapT>(ro, ctr_id(n)) : memoria::create(w, MapT(), ctr_id(n));
    ctr->upsert_key(k, k);
    snp->commit(cp);
}

}

// The history view lists every snapshot: after a commit without a
// consistency point it read the history of the last consistency point,
// which lacks the branch heads committed since, and threw "Can't find
// snapshot id ... for branch".
TEST_CASE("model.regress.swmr_history_view_without_cp") {
    for (Kind kind: {Kind::cow, Kind::cowlite, Kind::raw}) {
        store_scenario(kind, "model.regress.swmr_history_view_without_cp", [&](StorePtr& store, const std::string&) {
            commit_map(store, 1, 1, ConsistencyPoint::YES);
            commit_map(store, 1, 2, ConsistencyPoint::NO);
            store->branch_from("main", "b1")->commit(ConsistencyPoint::NO);

            auto view = store->history_view();
            REQUIRE(view->branch_names().size() == 2);
            REQUIRE(view->snapshots("main").value().size() == 3);
            REQUIRE(view->snapshots("b1").value().size() == 4);
        });
    }
}

// A container dropped and created again with its id in one snapshot: the
// dropped instance went back to the instance pool when its last reference
// was released, and the create threw "Container instance ... is already
// registered".
TEST_CASE("model.regress.ctr_drop_then_create") {
    for (Kind kind: {Kind::cow, Kind::cowlite, Kind::raw}) {
        store_scenario(kind, "model.regress.ctr_drop_then_create", [&](StorePtr& store, const std::string&) {
            commit_map(store, 1, 1, ConsistencyPoint::YES);
            auto snp = store->begin();
            auto w = memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<Profile>>(snp);
            auto ro = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(snp);
            REQUIRE(snp->drop_ctr(ctr_id(1)));
            memoria::create(w, MapT(), ctr_id(1))->upsert_key(7, 7);
            snp->commit(ConsistencyPoint::YES);

            auto ctr = memoria::find<MapT>(memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(store->open()), ctr_id(1));
            REQUIRE(ctr->size() == 1);
        });
    }
}

// remove_branch() of a branch started from a head that has not moved on
// since: the walk from the branch's head went on past where the branch
// started and made the other branch's persistent snapshots and head
// transient ("Requested snapshot ... is not persistent"), and past the root
// it dereferenced null.
TEST_CASE("model.regress.swmr_remove_branch_stops_at_fork") {
    for (Kind kind: {Kind::cow, Kind::cowlite, Kind::raw}) {
        store_scenario(kind, "model.regress.swmr_remove_branch_stops_at_fork", [&](StorePtr& store, const std::string&) {
            commit_map(store, 1, 1, ConsistencyPoint::YES);
            SnapshotID p;
            {
                auto snp = store->begin();
                p = snp->snapshot_id();
                snp->set_transient(false);
                snp->commit(ConsistencyPoint::YES);
            }
            store->branch_from("main", "b1")->commit(ConsistencyPoint::YES);
            {
                auto snp = store->begin();
                REQUIRE(snp->remove_branch("b1"));
                snp->commit(ConsistencyPoint::YES);
            }
            REQUIRE(!store->is_transient(p).value());
            store->open(p);
        });
    }
}

// A crash right after the commit that removed a branch: the history of
// that consistency point still lists the branch's snapshots (the next
// commit evicts them), and the reopen made its head a head again. They are
// marked as of a removed branch now, and the reopen skips them.
TEST_CASE("model.regress.swmr_removed_branch_after_crash") {
    for (Kind kind: {Kind::cow, Kind::cowlite, Kind::raw}) {
        store_scenario(kind, "model.regress.swmr_removed_branch_after_crash", [&](StorePtr& store, const std::string& path) {
            commit_map(store, 1, 1, ConsistencyPoint::YES);
            store->branch_from("main", "b1")->commit(ConsistencyPoint::YES);
            commit_map(store, 1, 2, ConsistencyPoint::YES);
            {
                auto snp = store->begin();
                REQUIRE(snp->remove_branch("b1"));
                snp->commit(ConsistencyPoint::YES);
            }
            REQUIRE(store->branches().size() == 1);

            std::string copy = path + ".crash";
            copy_store(kind, path, copy);
            {
                auto st = open_store(kind, copy);
                REQUIRE(st->branches().size() == 1);
                REQUIRE(st->history_view()->branch_names().size() == 1);
                st->close();
            }
            remove_store(kind, copy);
        });
    }
}

// A branch removed after another branch started from its persistent
// snapshot: the removal's walk stops there, and the snapshot stays for the
// other branch. After the next commits evicted the rest of the removed
// branch, it was the removed branch's head again on a reopen.
TEST_CASE("model.regress.swmr_removed_branch_with_a_fork") {
    for (Kind kind: {Kind::cow, Kind::cowlite, Kind::raw}) {
        store_scenario(kind, "model.regress.swmr_removed_branch_with_a_fork", [&](StorePtr& store, const std::string& path) {
            commit_map(store, 1, 1, ConsistencyPoint::YES);
            {
                // Persistent: the eviction keeps it, for b2.
                auto snp = store->branch_from("main", "b1");
                snp->set_transient(false);
                snp->commit(ConsistencyPoint::YES);
            }
            store->branch_from("b1", "b2")->commit(ConsistencyPoint::YES);
            store->begin("b1")->commit(ConsistencyPoint::YES);
            {
                auto snp = store->begin();
                REQUIRE(snp->remove_branch("b1"));
                snp->commit(ConsistencyPoint::YES);
            }
            commit_map(store, 1, 2, ConsistencyPoint::YES);
            commit_map(store, 1, 3, ConsistencyPoint::YES);
            REQUIRE(store->branches().size() == 2);

            store->close();
            store = open_store(kind, path);
            REQUIRE(store->branches().size() == 2);
            store->open("b2");
        });
    }
}

// Readers open snapshots (persistent ones, and the head of main) and drop
// them in their own threads while the writer commits:
// - a descriptor's reference count was not atomic, and the release that
//   queues or unlinks it for eviction raced with the writer's eviction
//   (SIGSEGV in unlink_from_eviction_queue(), "Zero refcounter for attached
//   snapshot descriptor"); counted under the history mutex now;
// - a reader's release queued a snapshot between a commit's prepare of the
//   eviction and its cleanup, and the cleanup dropped it from the history
//   with its blocks never released (check(): "mismatched number of
//   counters", allocation map mismatches); a commit evicts what its prepare
//   took now.
TEST_CASE("model.regress.swmr_reader_descriptor_refs") {
    for (Kind kind: {Kind::cow, Kind::cowlite, Kind::raw}) {
        store_scenario(kind, "model.regress.swmr_reader_descriptor_refs", [&](StorePtr& store, const std::string&) {
            std::vector<SnapshotID> ids;
            for (int64_t c = 0; c < 8; c++) {
                auto snp = store->begin();
                snp->set_transient(false);
                ids.push_back(snp->snapshot_id());
                snp->commit(ConsistencyPoint::NO);
            }

            std::atomic<bool> stop{false};
            std::atomic<uint64_t> errors{0};
            std::vector<std::thread> readers;
            for (size_t t = 0; t < 4; t++) {
                readers.emplace_back([&, t] {
                    size_t i = t;
                    while (!stop.load()) {
                        try {
                            if (i % 2) {
                                auto snp = store->open(ids[i % ids.size()]);
                            }
                            else {
                                auto snp = store->open();
                            }
                            i++;
                        }
                        catch (...) {
                            errors++;
                        }
                    }
                });
            }
            for (int64_t c = 0; c < 2000; c++) {
                commit_map(store, 1, c, c % 50 == 0 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
            }
            stop = true;
            for (auto& th: readers) th.join();
            REQUIRE(errors.load() == 0);

            // A miscounted descriptor is evicted while still referenced, or
            // never: the persistent ones become transient and go now.
            {
                auto snp = store->begin();
                for (auto& id: ids) REQUIRE(snp->remove_snapshot(id));
                snp->commit(ConsistencyPoint::YES);
            }
            for (int64_t c = 0; c < 4; c++) {
                commit_map(store, 1, c, ConsistencyPoint::YES);
            }
            REQUIRE(store->count_volatile_snapshots() <= 2);

            std::string check_errors;
            store->check([&](CheckSeverity sev, const U8String& msg) {
                if (sev == CheckSeverity::ERROR) check_errors += msg.to_std_string() + "; ";
            });
            REQUIRE(check_errors == "");
        });
    }
}

// The raw lite store refused to open a transient snapshot's descriptor
// with no other references, and its open reads the history from the last
// consistency point's: after a transient commit (the default) it could not
// open its own buffer ("Snapshot ... is transient.").
TEST_CASE("model.regress.swmr_raw_reopen_after_transient_commit") {
    store_scenario(Kind::raw, "model.regress.swmr_raw_reopen_after_transient_commit", [&](StorePtr& store, const std::string& path) {
        commit_map(store, 1, 1, ConsistencyPoint::YES);
        store->close();
        store = open_store(Kind::raw, path);
        REQUIRE(store->branches().size() == 1);
    });
}

// A reopen finds the head of a branch other branches started from: the
// heads were the leaves of the history, so a head with children was lost
// ("Branch 'main' is not found") and, when transient, evicted.
TEST_CASE("model.regress.swmr_reopen_forked_head") {
    for (Kind kind: {Kind::cow, Kind::cowlite, Kind::raw}) {
        store_scenario(kind, "model.regress.swmr_reopen_forked_head", [&](StorePtr& store, const std::string& path) {
            commit_map(store, 1, 1, ConsistencyPoint::YES);
            commit_map(store, 1, 2, ConsistencyPoint::FULL);
            store->branch_from("main", "b1")->commit(ConsistencyPoint::FULL);
            store->close();
            store = open_store(kind, path);

            auto ctr = memoria::find<MapT>(memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(store->open("main")), ctr_id(1));
            REQUIRE(ctr->size() == 2);
            store->open("b1");
        });
    }
}

}

