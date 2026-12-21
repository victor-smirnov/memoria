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

// The LMDB store against a model of its content.
//
// The store has one head: the last commit. The model is its content and
// that of the snapshots readers hold open, which later commits don't
// change. Writers make the changes of store_model_support.hpp and commit or
// roll back. The store is closed and opened again, copied while open (a
// crash: the copy has every commit, synchronous or not, since a copy reads
// the pages the commits wrote), copied by copy_to() with and without
// compaction, and switched between synchronous and asynchronous commits.
// Reader threads open the head and read it while the writer commits.
//
// After each step the held readers and the head are read in full against
// the model; the store's check() runs every MEMORIA_STORE_CHECK_EVERY steps
// (default 8) and on every copy and reopen.

#include <memoria/store/internal/writer.hpp>
#include "store_model_support.hpp"

#include <memoria/core/error_adapters.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace memoria::tests::model {
namespace {

using LMDBStorePtr = SharedPtr<ILMDBStore<Profile>>;
using SnapshotID = ApiProfileSnapshotID<Profile>;

std::string lmdb_path(const std::string& test) {
    std::string name = test;
    for (char& c: name) {
        if (c == '/' || c == ' ' || c == '.') c = '_';
    }
    return (std::filesystem::temp_directory_path() / (name + "-" + std::to_string(::getpid()) + ".lmdb")).string();
}

void remove_lmdb(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(path + "-lock", ec);
}

struct HeldReader {
    ROSnapshotPtr snp;
    std::string what;
    Content content;
};

class LMDBModel {
    Trace& trace;
    Rng& rng;
    std::string path;
    LMDBStorePtr store;
    size_t step{};

    Content head;
    std::vector<HeldReader> held;
    bool async{};
    uint64_t check_every;

    // During concurrent(): what the readers may see, by snapshot id.
    std::mutex* readers_mutex{};
    std::map<SnapshotID, Content>* readers_contents{};

public:
    LMDBModel(Trace& t, Rng& r, const std::string& test):
        trace(t), rng(r), path(lmdb_path(test)),
        check_every(env_u64("MEMORIA_STORE_CHECK_EVERY", 8))
    {
        remove_lmdb(path);
        store = create_lmdb_store(path, env_u64("MEMORIA_STORE_MB", 512));
    }

    ~LMDBModel()
    {
        held.clear();
        store.reset();   // the destructor closes the environment
        remove_lmdb(path);
        remove_lmdb(path + ".copy");
    }

    void run(size_t steps)
    {
        for (size_t c = 0; c < steps; c++)
        {
            uint64_t r = rng(100);
            if (r < 62) write();
            else if (r < 72) hold();
            else if (r < 80) release();
            else if (r < 84) reopen();
            else if (r < 88) crash();
            else if (r < 92) copy_to();
            else if (r < 95) set_async();
            else concurrent();

            verify_held();
            verify(store->open(), head, "the head");
            if (check_every && step % check_every == 0) {
                check_store(store, "the store check");
            }
        }
        reopen();
    }

private:
    void begin(const std::string& what) {
        trace.begin(++step, what);
    }

    void write()
    {
        begin("begin");
        Content cur = head;
        bool rolled_back = false;
        auto r = store->write([&](auto& snp) {
            size_t ops = rng.in(1, 8);
            for (size_t c = 0; c < ops; c++) {
                map_operation(trace, rng, snp, cur, [&](const std::string& what) { begin(what); });
            }

            if (rng.coin(0.15)) {
                begin("roll back");
                rolled_back = true;
                snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
                return;
            }

            SnapshotID id = snp.snapshot_id();
            begin(format_u8("commit {}", id).to_std_string());
            if (readers_contents) {
                std::lock_guard<std::mutex> lock(*readers_mutex);
                (*readers_contents)[id] = cur;
            }
        });
        if (!rolled_back) {
            value_or_throw(std::move(r));
            head = std::move(cur);
        }
    }

    void hold()
    {
        if (held.size() >= 6) {
            release();
        }
        begin("hold the head");
        auto snp = store->open();
        held.push_back(HeldReader{snp, format_u8("held {}", snp->snapshot_id()).to_std_string(), head});
    }

    void release()
    {
        if (held.empty()) return;
        size_t i = rng(held.size());
        begin("release " + held[i].what);
        held.erase(held.begin() + static_cast<ptrdiff_t>(i));
    }

    void reopen()
    {
        begin("close and open the store");
        held.clear();
        store.reset();
        store = open_lmdb_store(path);
        if (async) {
            store->set_async(true);
        }
        check_store(store, "the store check after the reopen");
    }

    // A copy of the file while the store has it open.
    void crash()
    {
        begin(std::string("a crash: open a copy of the file") + (async ? " (asynchronous commits)" : ""));
        std::string copy = path + ".copy";
        remove_lmdb(copy);
        std::filesystem::copy_file(path, copy);
        open_copy(copy, "the crash copy");
    }

    void copy_to()
    {
        bool compaction = rng.coin(0.5);
        begin(std::string("copy_to(), ") + (compaction ? "with" : "without") + " compaction");
        std::string copy = path + ".copy";
        remove_lmdb(copy);
        store->copy_to(U8String(copy), compaction);
        open_copy(copy, std::string("the copy_to() copy") + (compaction ? " with compaction" : ""));
    }

    void open_copy(const std::string& copy, const std::string& what)
    {
        {
            auto st = open_lmdb_store(copy);
            check_store(st, what + ": the store check");
            verify(st->open(), head, what + ": the head");
        }
        remove_lmdb(copy);
    }

    void set_async()
    {
        async = !async;
        begin(std::string("set_async(") + (async ? "true" : "false") + ")");
        store->set_async(async);
        if (!async) {
            store->flush(true);
        }
    }

    // Reader threads open the head and read it while this thread writes:
    // each sees a commit the writer made, whole.
    void concurrent()
    {
        std::mutex mutex;
        std::map<SnapshotID, Content> contents;
        contents[store->open()->snapshot_id()] = head;

        size_t writes = rng.in(5, 20);
        begin("concurrent: 3 readers, " + std::to_string(writes) + " writes");

        std::atomic<bool> stop{false};
        std::atomic<uint64_t> reads{0};
        std::string error;
        std::vector<std::thread> readers;
        const size_t n_readers = 3;
        for (size_t t = 0; t < n_readers; t++) {
            readers.emplace_back([&] {
                while (!stop.load()) {
                    std::string err;
                    try {
                        auto snp = store->open();
                        SnapshotID id = snp->snapshot_id();
                        Content content;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            auto ii = contents.find(id);
                            if (ii == contents.end()) {
                                err = format_u8("a reader: the head is {}, which the writer did not commit", id).to_std_string();
                            }
                            else {
                                content = ii->second;
                            }
                        }
                        if (err.empty()) {
                            err = snapshot_differences(snp, content, format_u8("a reader: the head {}", id).to_std_string());
                        }
                    }
                    catch (const std::exception& ex) {
                        err = std::string("a reader: ") + ex.what();
                    }
                    reads++;
                    if (!err.empty()) {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (error.empty()) error = err;
                        return;
                    }
                }
            });
        }

        readers_mutex = &mutex;
        readers_contents = &contents;
        std::exception_ptr writer_error;
        try {
            for (size_t c = 0; c < writes; c++) {
                write();
            }
        }
        catch (...) {
            writer_error = std::current_exception();
        }
        readers_mutex = nullptr;
        readers_contents = nullptr;

        while (reads.load() < n_readers && writer_error == nullptr) {
            std::this_thread::yield();
        }
        stop = true;
        for (auto& th: readers) th.join();

        if (writer_error) std::rethrow_exception(writer_error);
        if (!error.empty()) trace.fail(error);
    }

    void verify_held()
    {
        for (auto& h: held) {
            verify(h.snp, h.content, h.what);
        }
    }

    void verify(const ROSnapshotPtr& snp, const Content& content, const std::string& what)
    {
        std::string err = snapshot_differences(snp, content, what);
        if (!err.empty()) {
            trace.fail(err);
        }
    }

    void check_store(const LMDBStorePtr& st, const std::string& when)
    {
        std::string errors;
        st->check([&](CheckSeverity sev, const U8String& msg) {
            if (sev == CheckSeverity::ERROR && errors.size() < 2000) {
                errors += msg.to_std_string() + "; ";
            }
        });
        trace.expect(errors.empty(), when + ": " + errors);
    }
};

}

TEST_CASE("model.store.lmdb") {
    run_seeds("model.store.lmdb", 8201, [&](Trace& trace, Rng& rng) {
        LMDBModel m(trace, rng, "model.store.lmdb");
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


// Regressions: each one a bug the model found, the smallest case of it.

namespace {

// Appends `len` keys after the map's last one, in the model too.
template <typename Snp>
void append_keys(Snp& snp, Content& content, uint64_t n, size_t len)
{
    auto&& ro = find_ops(snp);
    auto ctr = memoria::find<MapT>(ro, ctr_id(n));
    Entries& m = content[n];
    int64_t k = m.empty() ? 1000 : m.rbegin()->first;
    std::vector<std::pair<int64_t, int64_t>> kv;
    for (size_t c = 0; c < len; c++) {
        k += 1 + static_cast<int64_t>(c % 3);
        kv.emplace_back(k, k * 7);
    }
    ctr->append([&, done = size_t{0}](auto& buf) mutable {
        size_t batch = std::min<size_t>(kv.size() - done, 1000);
        for (size_t c = 0; c < batch; c++) {
            buf.keys().append(kv[done + c].first);
            buf.values().append(kv[done + c].second);
        }
        done += batch;
        return done >= kv.size();
    });
    for (auto& [key, value]: kv) {
        m[key] = value;
    }
}

template <typename Snp>
void create_map(Snp& snp, Content& content, uint64_t n)
{
    auto&& ops = create_ops(snp);
    memoria::create(ops, MapT(), ctr_id(n));
    content[n] = {};
}

void expect_content(const LMDBStorePtr& store, const Content& content, const std::string& what)
{
    std::string err = snapshot_differences(store->open(), content, what);
    if (!err.empty()) {
        FAIL(err);
    }
}

}

// A new store had no containers' directory until the first commit made
// one: a snapshot opened before it crashed in container_names() (a null
// directory).
TEST_CASE("model.store.lmdb.regressions.new_store_has_a_directory")
{
    std::string path = lmdb_path("lmdb_new_store_has_a_directory");
    remove_lmdb(path);
    {
        auto store = create_lmdb_store(path, 64);
        expect_content(store, Content{}, "a new store");
        store.reset();

        store = open_lmdb_store(path);
        expect_content(store, Content{}, "a new store, opened again");
    }
    remove_lmdb(path);
}

// rollback() threw "not yet implemented". It aborts the transaction; the
// store's superblock, which the writer changed in place (the directory's
// root, the block id counter), was left pointing at what the abort threw
// away. A snapshot dropped without a commit did the same.
TEST_CASE("model.store.lmdb.regressions.rollback_keeps_the_superblock")
{
    std::string path = lmdb_path("lmdb_rollback_keeps_the_superblock");
    remove_lmdb(path);
    {
        auto store = create_lmdb_store(path, 256);
        Content head;
        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                create_map(snp, head, 1);
                append_keys(snp, head, 1, 3000);
            }));
        }

        // A writer dropped without a commit: the internal writer handle
        // (docs/write-transactions.md); a rollback: an aborted write().
        for (bool dropped: {false, true}) {
            Content cur = head;
            if (dropped) {
                auto snp = ::memoria::store::internal::begin(*store);
                create_map(snp, cur, 2);
                append_keys(snp, cur, 2, 3000);
                append_keys(snp, cur, 1, 3000);
                snp.reset();
            }
            else {
                (void)store->write([&](auto& snp) {
                    create_map(snp, cur, 2);
                    append_keys(snp, cur, 2, 3000);
                    append_keys(snp, cur, 1, 3000);
                    snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
                });
            }
            expect_content(store, head, dropped ? "after a dropped snapshot" : "after a rollback");
        }

        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                create_map(snp, head, 3);
                append_keys(snp, head, 3, 3000);
                append_keys(snp, head, 1, 100);
            }));
        }
        expect_content(store, head, "a commit after them");

        store.reset();
        store = open_lmdb_store(path);
        expect_content(store, head, "the store opened again");
    }
    remove_lmdb(path);
}

// A batch insertion gave a branch node new children with no
// ctr_update_block_guard(): with CoW the node is a clone already, but
// NoCowProfile changes it in place, and the LMDB writer writes only the
// blocks marked updated. When the last leaf had no room for the batch's
// first keys, nothing else marked its parent, read from the database in
// this transaction: the commit lost the new leaves. (A two-level tree of
// 28343 keys, then 201 more.)
TEST_CASE("model.store.lmdb.regressions.batch_insertion_updates_the_branch_node")
{
    std::string path = lmdb_path("lmdb_batch_insertion_updates_the_branch_node");
    remove_lmdb(path);
    {
        auto store = create_lmdb_store(path, 512);
        Content head;
        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                create_map(snp, head, 1);
                append_keys(snp, head, 1, 28343);
            }));
        }
        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                append_keys(snp, head, 1, 201);
            }));
        }
        expect_content(store, head, "after the second append");
    }
    remove_lmdb(path);
}

}
