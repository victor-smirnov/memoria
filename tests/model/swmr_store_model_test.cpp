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

#include "store_model_support.hpp"

#include <memoria/api/map/map_api.hpp>
#include <memoria/core/error_adapters.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <memoria/fibers/fibers.hpp>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace memoria::tests::model {
namespace {

using StorePtr = SharedPtr<ISWMRStore<Profile>>;
using SnapshotID = ApiProfileSnapshotID<Profile>;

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

// MEMORIA_CACHE_KB: the file stores' block cache (256 MiB by default). A
// small one writes blocks back before a consistency point, so a crash copy
// has the writes of commits after it.
SWMRParams store_params(uint64_t mb) {
    SWMRParams params = mb ? SWMRParams(mb) : SWMRParams();
    if (uint64_t kb = env_u64("MEMORIA_CACHE_KB", 0)) {
        params.cache_size(kb << 10);
    }
    return params;
}

StorePtr create_store(Kind k, const std::string& path, uint64_t mb) {
    switch (k) {
        case Kind::cow: return create_swmr_store(path, store_params(mb));
        case Kind::cowlite: return create_lite_swmr_store(path, store_params(mb));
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
        case Kind::cow: return open_swmr_store(path, store_params(0));
        case Kind::cowlite: return open_lite_swmr_store(path, store_params(0));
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

// What reader fibers may open during concurrent(), and what they read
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

    template <typename Snp>
    void operation(Snp& snp, Content& cur)
    {
        map_operation(trace, rng, snp, cur, [&](const std::string& what) { begin(what); });
    }

    // How a transaction ends, decided in it.
    struct Finish {
        bool commit{false};
        SnapshotID id{};
        bool keep{false};
        ConsistencyPoint cp{ConsistencyPoint::AUTO};
        bool new_branch{false};
    };

    // In the transaction: a rollback (an abort), or the commit's
    // consistency point and persistence.
    template <typename Snp>
    Finish decide(Snp& snp, const std::string& branch, Content& cur, bool may_roll_back)
    {
        uint64_t r = rng(100);
        if (may_roll_back && r < 15) {
            begin("roll back");
            snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
            return {};
        }

        Finish f;
        f.commit = true;
        f.cp = r < 55 ? ConsistencyPoint::NO : r < 85 ? ConsistencyPoint::YES : ConsistencyPoint::FULL;
        f.keep = rng.coin(0.3);
        f.id = snp.snapshot_id();
        begin(std::string("commit ") + text(f.id) + " on " + branch + ", cp " +
              (f.cp == ConsistencyPoint::NO ? "NO" : f.cp == ConsistencyPoint::YES ? "YES" : "FULL") +
              (f.keep ? ", persistent" : ""));
        if (f.keep) {
            snp.set_transient(false);
        }
        if (readers_shared) {
            // Before the commit: a reader may open it as the head as soon as
            // it is one.
            readers_shared->add(f.id, cur, false);
        }
        f.new_branch = !heads.count(branch);
        snp.set_consistency_point(f.cp);
        return f;
    }

    // body(snp) in the write transaction `call` runs, then the commit or the
    // rollback decide() chooses. Returns the snapshot's id when it is
    // committed.
    template <typename Call, typename Body>
    Optional<SnapshotID> transact(Call&& call, const std::string& branch, Content& cur, bool may_roll_back, Body&& body)
    {
        Finish f;
        auto r = call([&](auto& snp) {
            body(snp);
            f = decide(snp, branch, cur, may_roll_back);
        });
        if (!f.commit) {
            return {};
        }
        value_or_throw(std::move(r));
        if (readers_shared) {
            // After it: before, they are not in the store yet.
            std::lock_guard<std::mutex> lock(readers_shared->mutex);
            if (f.keep) readers_shared->ids.push_back(f.id);
            if (f.new_branch) readers_shared->branches.push_back(branch);
        }
        made_cp = made_cp || f.cp != ConsistencyPoint::NO;
        heads[branch] = cur;
        if (f.keep) {
            persistent.push_back(Kept{f.id, branch, cur});
        }
        return f.id;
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
        Content cur = heads[branch];
        transact([&](auto&& fn) { return store->write(branch, fn); }, branch, cur, true, [&](auto& snp) {
            size_t ops = rng.in(1, 8);
            for (size_t c = 0; c < ops; c++) {
                operation(snp, cur);
            }
        });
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
        Content cur = heads["main"];
        auto id = transact([&](auto&& fn) { return store->write(fn); }, "main", cur, false, [&](auto& snp) {
            bool removed = snp.remove_snapshot(k.id);
            trace.expect(removed, "remove_snapshot(" + text(k.id) + ") returns false");
            if (rng.coin(0.5)) {
                operation(snp, cur);
            }
        });
        if (id) {
            persistent.erase(persistent.begin() + static_cast<ptrdiff_t>(i));
        }
    }

    void branch()
    {
        if (heads.size() >= 4) return;
        std::string name = "b" + std::to_string(next_branch++);
        Content cur;
        auto body = [&](auto& snp) {
            size_t ops = rng.in(0, 4);
            for (size_t c = 0; c < ops; c++) {
                operation(snp, cur);
            }
        };
        if (!persistent.empty() && rng.coin(0.5)) {
            const Kept k = persistent[rng(persistent.size())];
            begin("branch " + name + " from " + text(k.id));
            cur = k.content;
            transact([&](auto&& fn) { return store->write_branch_from(k.id, name, fn); }, name, cur, false, body);
        }
        else {
            std::string from = some_branch();
            begin("branch " + name + " from the head of " + from);
            cur = heads[from];
            transact([&](auto&& fn) { return store->write_branch_from(from, name, fn); }, name, cur, false, body);
        }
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
        Content cur = heads["main"];
        auto id = transact([&](auto&& fn) { return store->write(fn); }, "main", cur, false, [&](auto& snp) {
            trace.expect(snp.remove_branch(name), "remove_branch(" + name + ") returns false");
        });
        if (id) {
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

    // Reader fibers open snapshots, persistent ones by id and the heads of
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
        std::vector<fibers::fiber> readers;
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
                    fibers::this_fiber::yield();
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
                fibers::this_fiber::yield();
            }
        }
        catch (...) {
            writer_error = std::current_exception();
        }
        readers_shared = nullptr;

        // The readers read on a little after the last commit too.
        while (reads.load() < 3 && writer_error == nullptr) {
            fibers::this_fiber::yield();
        }
        stop = true;
        for (auto& th: readers) (void)th.join();

        if (writer_error) std::rethrow_exception(writer_error);
        if (!error.empty()) trace.fail(error);
    }

    // One read of a reader fiber: empty, or what is wrong.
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
    static std::string differences(const ROSnapshotPtr& snp, const Content& content, const std::string& what) {
        return snapshot_differences(snp, content, what);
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

// Writers in several fibers of one thread (docs/swmr-aio-design.md, S5 D0),
// each on its own branch: the store lets one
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

        trace.begin(1, "a nested write() in the writer's fiber");
        {
            (void)(store->write([&](auto& snp) {
                auto nested = store->write([](auto&) {});
                trace.expect(!nested.has_value(), "a nested write() in the writer's fiber is not refused");
                snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
            }));
        }

        trace.begin(2, "branches");
        for (size_t t = 0; t < Writers; t++) {
            std::string b = "w" + std::to_string(t);
            value_or_throw(store->write_branch_from("main", b, [&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::NO);
                contents[snp.snapshot_id()] = {};
            }));
            branches.push_back(b);
        }

        trace.begin(3, std::to_string(Writers) + " writers of " + std::to_string(txns) + " snapshots, 2 readers");
        std::atomic<bool> stop{false};
        std::atomic<size_t> writers_left{Writers};
        std::vector<Content> last(Writers);
        std::vector<fibers::fiber> fibers_;

        for (size_t t = 0; t < Writers; t++) {
            uint64_t seed = rng(1ull << 62);
            fibers_.emplace_back([&, t, seed] {
                Rng r(seed);
                std::string branch = branches[t];
                Content cur;
                try {
                    for (size_t c = 0; c < txns && error.empty(); c++) {
                        Content next = cur;
                        bool rolled_back = false;
                        auto res = store->write(branch, [&](auto& snp) {
                            uint64_t n = t * 4 + r(4);
                            if (!next.count(n)) {
                                memoria::create(snp, MapT(), ctr_id(n));
                                next[n] = {};
                            }
                            else if (r.coin(0.05)) {
                                snp.drop_ctr(ctr_id(n));
                                next.erase(n);
                            }
                            else {
                                auto ctr = memoria::find<MapT>(snp, ctr_id(n));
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
                                rolled_back = true;
                                snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
                                return;
                            }
                            {
                                std::lock_guard<std::mutex> lock(mutex);
                                contents[snp.snapshot_id()] = next;
                            }
                            uint64_t cp = r(3);
                            snp.set_consistency_point(cp == 0 ? ConsistencyPoint::NO : cp == 1 ? ConsistencyPoint::YES : ConsistencyPoint::FULL);
                        });
                        if (rolled_back) {
                            fibers::this_fiber::yield();
                            continue;
                        }
                        value_or_throw(std::move(res));
                        cur = std::move(next);
                        fibers::this_fiber::yield();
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
            fibers_.emplace_back([&, seed] {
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
                        fibers::this_fiber::yield();
                    }
                    catch (const std::exception& ex) {
                        fail("a reader: the head of " + branch + ": " + ex.what());
                        return;
                    }
                }
            });
        }

        while (writers_left.load() > 0 && error.empty()) {
            fibers::this_fiber::yield();
        }
        stop = true;
        for (auto& th: fibers_) (void)th.join();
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
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(cp);
        auto& w = snp;
        auto& ro = snp;
        auto names = snp.container_names();
        bool exists = std::find(names.begin(), names.end(), ctr_id(n)) != names.end();
        auto ctr = exists ? memoria::find<MapT>(ro, ctr_id(n)) : memoria::create(w, MapT(), ctr_id(n));
        ctr->upsert_key(k, k);
    }));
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
            value_or_throw(store->write_branch_from("main", "b1", [](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::NO); }));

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
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto& w = snp;
                auto& ro = snp;
                REQUIRE(snp.drop_ctr(ctr_id(1)));
                memoria::create(w, MapT(), ctr_id(1))->upsert_key(7, 7);
            }));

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
                value_or_throw(store->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    p = snp.snapshot_id();
                    snp.set_transient(false);
                }));
            }
            value_or_throw(store->write_branch_from("main", "b1", [](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            {
                value_or_throw(store->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    REQUIRE(snp.remove_branch("b1"));
                }));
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
            value_or_throw(store->write_branch_from("main", "b1", [](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            commit_map(store, 1, 2, ConsistencyPoint::YES);
            {
                value_or_throw(store->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    REQUIRE(snp.remove_branch("b1"));
                }));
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
                value_or_throw(store->write_branch_from("main", "b1", [&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    snp.set_transient(false);
                }));
            }
            value_or_throw(store->write_branch_from("b1", "b2", [](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            value_or_throw(store->write("b1", [](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            {
                value_or_throw(store->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    REQUIRE(snp.remove_branch("b1"));
                }));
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
// them in their own fibers while the writer commits:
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
                value_or_throw(store->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::NO);
                    snp.set_transient(false);
                    ids.push_back(snp.snapshot_id());
                }));
            }

            std::atomic<bool> stop{false};
            std::atomic<uint64_t> errors{0};
            std::vector<fibers::fiber> readers;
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
                            fibers::this_fiber::yield();
                        }
                        catch (...) {
                            errors++;
                        }
                    }
                });
            }
            for (int64_t c = 0; c < 2000; c++) {
                commit_map(store, 1, c, c % 50 == 0 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                fibers::this_fiber::yield();
            }
            stop = true;
            for (auto& th: readers) (void)th.join();
            REQUIRE(errors.load() == 0);

            // A miscounted descriptor is evicted while still referenced, or
            // never: the persistent ones become transient and go now.
            {
                value_or_throw(store->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    for (auto& id: ids) REQUIRE(snp.remove_snapshot(id));
                }));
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
            value_or_throw(store->write_branch_from("main", "b1", [](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::FULL); }));
            store->close();
            store = open_store(kind, path);

            auto ctr = memoria::find<MapT>(memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(store->open("main")), ctr_id(1));
            REQUIRE(ctr->size() == 2);
            store->open("b1");
        });
    }
}

}

