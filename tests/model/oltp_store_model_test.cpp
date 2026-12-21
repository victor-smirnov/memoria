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

// The OLTP store against a model of its content (docs/oltp-store-design.md,
// P8).
//
// The store has one head, the last commit; the model is its content, that of
// the snapshots readers hold open (which later commits don't change, and
// whose blocks the store must not reuse) and that of the last consistency
// point. Writers make the changes of store_model_support.hpp and commit or
// roll back; copy_to() copies the head with and without compaction.
// Asynchronous commits say whether they are consistency points
// (YES or NO: the thresholds of AUTO would make the model guess);
// synchronous ones are AUTO, a consistency point each. The store is closed
// and opened again, and its file is copied while it is open (a crash: the
// copy has the last consistency point). flush_head() makes the head a
// consistency point with and without a writer open (CC1,
// docs/msqld-concurrency-design.md), a crash copy taken under the writer.
//
// After each step the held readers and the head are read in full against
// the model; the store's check() runs every MEMORIA_STORE_CHECK_EVERY steps
// (default 8), and on every copy and reopen: every block the head's
// allocation map holds is reached by a live snapshot or waits in the
// eviction queue, and none is both reached and free.

#include "store_model_support.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <vector>

namespace memoria::tests::model {
namespace {

// MEMORIA_CACHE_KB: the block cache (256 MiB by default); a small one writes
// blocks back before a consistency point (tests/model/README.md).
SWMRParams cache_params(SWMRParams params) {
    if (uint64_t kb = env_u64("MEMORIA_CACHE_KB", 0)) {
        params.cache_size(kb << 10);
    }
    return params;
}


using OLTPStorePtr = SharedPtr<IOLTPStore<Profile>>;

std::string oltp_path(const std::string& test) {
    std::string name = test;
    for (char& c: name) {
        if (c == '/' || c == ' ' || c == '.') c = '_';
    }
    return (std::filesystem::temp_directory_path() / (name + "-" + std::to_string(::getpid()) + ".oltp")).string();
}

void remove_file(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

struct HeldReader {
    ROSnapshotPtr snp;
    std::string what;
    Content content;
};

void check_store(Trace& trace, const OLTPStorePtr& st, const std::string& when)
{
    std::string errors;
    st->check([&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR && errors.size() < 2000) {
            errors += msg.to_std_string() + "; ";
        }
    });
    trace.expect(errors.empty(), when + ": " + errors);
}

class OLTPModel {
    Trace& trace;
    Rng& rng;
    std::string path;
    OLTPStorePtr store;
    size_t step{};

    Content head;
    // The content of the last consistency point: what a crash keeps.
    Content durable;
    std::vector<HeldReader> held;
    bool async{true};
    uint64_t check_every;

public:
    OLTPModel(Trace& t, Rng& r, const std::string& test):
        trace(t), rng(r), path(oltp_path(test)),
        check_every(env_u64("MEMORIA_STORE_CHECK_EVERY", 8))
    {
        remove_file(path);
        store = create_oltp_store(path, cache_params(SWMRParams(env_u64("MEMORIA_STORE_MB", 256))));
    }

    ~OLTPModel()
    {
        held.clear();
        if (store) {
            store->close();
        }
        store.reset();
        remove_file(path);
        remove_file(path + ".copy");
    }

    void run(size_t steps)
    {
        for (size_t c = 0; c < steps; c++)
        {
            uint64_t r = rng(100);
            if (r < 66) write();
            else if (r < 78) hold();
            else if (r < 87) release();
            else if (r < 91) reopen();
            else if (r < 94) crash();
            else if (r < 96) copy_to();
            else if (r < 98) flush_head();
            else set_async();

            verify_held();
            verify(store->open(), head, "the head");
            if (check_every && step % check_every == 0) {
                check_store(trace, store, "the store check");
            }
        }
        reopen();

        // Without readers, two commits free every queued block but the
        // last commit's: the first makes a consistency point, the second
        // releases what was queued until then. The last one queues the
        // superblock it replaces and the allocation map nodes its release
        // copied (a path of the map: a few blocks).
        held.clear();
        for (int c = 0; c < 2; c++) {
            begin("an empty commit, a consistency point");
            value_or_throw(store->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
        }
        durable = head;
        trace.expect(store->eviction_queue_blocks() <= 8,
            format_u8("the eviction queue holds {} blocks with no reader", store->eviction_queue_blocks()).to_std_string());
        check_store(trace, store, "the store check at the end");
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
        bool cp = false;
        auto r = store->write([&](auto& snp) {
            size_t ops = rng.in(1, 8);
            for (size_t c = 0; c < ops; c++) {
                map_operation(trace, rng, snp, cur, [&](const std::string& what) { begin(what); });
                // CC1 (docs/msqld-concurrency-design.md): the head made a
                // consistency point while this writer is open (another
                // session's group commit), and a crash then: the copy
                // opens at the head, without this writer's changes.
                if (rng.coin(0.08)) {
                    begin("flush_head() under an open writer");
                    store->flush_head();
                    durable = head;
                    if (rng.coin(0.3)) {
                        crash();
                    }
                }
            }

            if (rng.coin(0.15)) {
                begin("roll back");
                rolled_back = true;
                snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
                return;
            }

            cp = !async || rng.coin(0.2);
            begin(format_u8("commit {}{}", snp.snapshot_id(), cp ? ", a consistency point" : "").to_std_string());
            snp.set_consistency_point(async ? (cp ? ConsistencyPoint::YES : ConsistencyPoint::NO) : ConsistencyPoint::AUTO);
        });
        if (rolled_back) {
            return;
        }
        value_or_throw(std::move(r));
        head = std::move(cur);
        if (cp) {
            durable = head;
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
        store->close();
        store.reset();
        store = open_oltp_store(path, cache_params(SWMRParams()));
        store->set_async(async);
        // close() makes a consistency point of the head.
        durable = head;
        check_store(trace, store, "the store check after the reopen");
    }

    // A copy of the file while the store has it open: the last consistency
    // point, its queue released by the first commit.
    void crash()
    {
        begin("a crash: open a copy of the file");
        std::string copy = path + ".copy";
        remove_file(copy);
        std::filesystem::copy_file(path, copy);
        {
            auto st = open_oltp_store(copy, cache_params(SWMRParams()));
            check_store(trace, st, "the crash copy: the store check");
            verify(st->open(), durable, "the crash copy: the head");

            value_or_throw(st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            check_store(trace, st, "the crash copy after a commit: the store check");
            verify(st->open(), durable, "the crash copy after a commit: the head");
            st->close();
        }
        remove_file(copy);
    }

    // copy_to(): the head, durable, in a new file; with compaction the
    // containers are laid anew, without it every block keeps its place.
    void copy_to()
    {
        bool compaction = rng.coin(0.5);
        begin(std::string("copy_to(), ") + (compaction ? "with" : "without") + " compaction");
        std::string copy = path + ".copy";
        remove_file(copy);
        store->copy_to(U8String(copy), compaction);
        {
            const std::string what = std::string("the copy_to() copy") + (compaction ? " with compaction" : "");
            auto st = open_oltp_store(copy, cache_params(SWMRParams()));
            check_store(trace, st, what + ": the store check");
            verify(st->open(), head, what + ": the head");

            value_or_throw(st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            value_or_throw(st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            check_store(trace, st, what + " after two commits: the store check");
            verify(st->open(), head, what + " after two commits: the head");
            st->close();
        }
        remove_file(copy);
    }

    // CC1: the head made a consistency point with no writer open.
    void flush_head()
    {
        begin("flush_head()");
        store->flush_head();
        durable = head;
    }

    void set_async()
    {
        async = !async;
        begin(std::string("set_async(") + (async ? "true" : "false") + ")");
        store->set_async(async);
        if (!async) {
            store->flush(true);
            durable = head;
        }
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
};

}

TEST_CASE("model.store.oltp") {
    run_seeds("model.store.oltp", 8301, [&](Trace& trace, Rng& rng) {
        OLTPModel m(trace, rng, "model.store.oltp");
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

// What the OLTP store refuses, in the user's terms.
TEST_CASE("model.store.oltp.unsupported")
{
    std::string path = oltp_path("oltp_unsupported");
    remove_file(path);
    {
        auto store = create_oltp_store(path, SWMRParams(64));
        store->close();
        CHECK(is_oltp_store(U8String(path)));

        // Opened as an SWMR store, it keeps its mode: one branch.
        auto swmr = open_lite_swmr_store(path);
        CHECK(!swmr->write("another", [](auto&) {}).has_value());
        swmr->close();
    }
    remove_file(path);

    {
        auto swmr = create_lite_swmr_store(path, SWMRParams(64));
        swmr->close();
        CHECK(!is_oltp_store(U8String(path)));
        CHECK_THROWS(open_oltp_store(path));
    }
    remove_file(path);
}

}

namespace memoria::tests::model {
namespace {

template <typename Snp>
void upsert_keys(Snp& snp, Content& content, uint64_t n, int64_t from, size_t len, int64_t salt = 0)
{
    auto&& ro = find_ops(snp);
    auto ctr = memoria::find<MapT>(ro, ctr_id(n));
    for (size_t c = 0; c < len; c++) {
        int64_t k = from + static_cast<int64_t>(c) * 7;
        ctr->upsert_key(k, k * 3 + salt);
        content[n][k] = k * 3 + salt;
    }
}

void expect_head(const SharedPtr<IOLTPStore<Profile>>& store, const Content& content, const std::string& what)
{
    std::string err = snapshot_differences(store->open(), content, what);
    if (!err.empty()) {
        FAIL(err);
    }
}

}

// The blocks commits replace return to the allocator: thousands of commits
// fit a file that holds a few hundred of their copies, while a reader keeps
// what it reaches and gives it back when it goes.
TEST_CASE("model.store.oltp.reclamation")
{
    std::string path = oltp_path("oltp_reclamation");
    remove_file(path);
    {
        // 16 MiB: 4096 blocks. 3000 commits of a 3-level path and a
        // superblock each would need ~12000 without reclamation. The store
        // must not grow (docs/swmr-file-growth-design.md, G2).
        auto store = create_oltp_store(path, SWMRParams(16).max_file_size(16));
        Content head;
        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                memoria::create(snp, MapT(), ctr_id(1));
                head[1] = {};
                upsert_keys(snp, head, 1, 0, 20000);
            }));
        }

        for (int c = 0; c < 3000; c++) {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point((c % 100 == 0) ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                upsert_keys(snp, head, 1, (c * 131) % 140000, 3, c);
            }));
        }
        expect_head(store, head, "after 3000 commits");

        // A held reader: what it reaches waits in the queue.
        Content held_content = head;
        auto reader = store->open();
        uint64_t before = store->eviction_queue_blocks();
        for (int c = 0; c < 200; c++) {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                upsert_keys(snp, head, 1, (c * 977) % 140000, 3, c + 5000);
            }));
        }
        CHECK(store->eviction_queue_blocks() > before + 200);
        {
            std::string err = snapshot_differences(reader, held_content, "the held reader");
            if (!err.empty()) {
                FAIL(err);
            }
        }

        reader.reset();
        for (int c = 0; c < 2; c++) {
            value_or_throw(store->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
        }
        CHECK(store->eviction_queue_blocks() <= 8);

        std::string errors;
        store->check([&](CheckSeverity sev, const U8String& msg) {
            if (sev == CheckSeverity::ERROR) errors += msg.to_std_string() + "; ";
        });
        CHECK(errors.empty());
        INFO(errors);

        store->close();
        store = open_oltp_store(path, cache_params(SWMRParams()));
        expect_head(store, head, "opened again");
        store->close();
    }
    remove_file(path);
}

// O7 (docs/oltp-store-design.md): a block born after the last consistency
// point and replaced before the next one is reached by no durable header; it
// waits for the readers and the head only. Commits without consistency points
// keep the queue short, a reader between the consistency point and the head
// keeps what it reaches, and a crash copy opens at the consistency point
// (the refusal of an older snapshot: trim_test.cpp, "QUEUE: young blocks").
TEST_CASE("model.store.oltp.young")
{
    std::string path = oltp_path("oltp_young");
    remove_file(path);
    {
        auto store = create_oltp_store(path, SWMRParams(64));
        Content head;
        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                memoria::create(snp, MapT(), ctr_id(1));
                head[1] = {};
                upsert_keys(snp, head, 1, 0, 20000);
            }));
        }
        const Content durable = head;

        // No consistency points. The blocks the consistency point reaches
        // wait for the next one; those born after it are free at the next
        // commit, so the queue holds the first and does not grow with the
        // commits.
        auto commits = [&](int from, int to) {
            for (int c = from; c < to; c++) {
                value_or_throw(store->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::NO);
                    upsert_keys(snp, head, 1, (c * 131) % 40000, 3, c);
                }));
            }
        };
        commits(0, 300);
        const uint64_t old_blocks = store->eviction_queue_blocks();
        commits(0, 300);
        CHECK(store->eviction_queue_blocks() < old_blocks + 64);
        expect_head(store, head, "after 600 commits");

        // A reader between the consistency point and the head.
        Content held_content = head;
        auto reader = store->open();
        for (int c = 0; c < 100; c++) {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::NO);
                upsert_keys(snp, head, 1, (c * 977) % 40000, 3, c + 5000);
            }));
        }
        CHECK(store->eviction_queue_blocks() > old_blocks + 100);
        {
            std::string err = snapshot_differences(reader, held_content, "the held reader");
            if (!err.empty()) {
                FAIL(err);
            }
        }
        // Released when it goes.
        const uint64_t held_blocks = store->eviction_queue_blocks();
        reader.reset();
        value_or_throw(store->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::NO); }));
        value_or_throw(store->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::NO); }));
        CHECK(store->eviction_queue_blocks() + 100 < held_blocks);

        std::string errors;
        store->check([&](CheckSeverity sev, const U8String& msg) {
            if (sev == CheckSeverity::ERROR) errors += msg.to_std_string() + "; ";
        });
        CHECK(errors.empty());
        INFO(errors);

        // A crash now: the copy opens at the consistency point, whose blocks
        // were never released.
        {
            std::string copy = path + ".copy";
            remove_file(copy);
            std::filesystem::copy_file(path, copy);
            auto cs = open_oltp_store(copy);
            std::string err = snapshot_differences(cs->open(), durable, "the crash copy");
            if (!err.empty()) {
                FAIL(err);
            }
            cs->close();
            remove_file(copy);
        }

        store->close();
        store = open_oltp_store(path, cache_params(SWMRParams()));
        expect_head(store, head, "opened again");
        store->close();
    }
    remove_file(path);
}

}

namespace memoria::tests::model {
namespace {

// How the head of a copy of the store's file, what a crash now keeps,
// differs from `expected`: empty when it doesn't.
std::string durable_differences(const std::string& path, const Content& expected)
{
    std::string copy = path + ".copy";
    remove_file(copy);
    std::filesystem::copy_file(path, copy);
    std::string err;
    {
        auto st = open_oltp_store(copy);
        err = snapshot_differences(st->open(), expected, "the copy's head");
        st->close();
    }
    remove_file(copy);
    return err;
}

template <typename Snp>
void upsert_one(Snp& snp, Content& content, int64_t k, int64_t v)
{
    auto&& ro = find_ops(snp);
    memoria::find<MapT>(ro, ctr_id(1))->upsert_key(k, v);
    content[1][k] = v;
}

}

// Asynchronous AUTO commits are consistency points by SWMR's thresholds:
// commits since the last one, blocks allocated, time; synchronous ones
// always.
TEST_CASE("model.store.oltp.thresholds")
{
    std::string path = oltp_path("oltp_thresholds");
    remove_file(path);
    {
        auto store = create_oltp_store(path, SWMRParams(64));
        Content head;
        value_or_throw(store->write([&](auto& snp) {
            memoria::create(snp, MapT(), ctr_id(1));
            head[1] = {};
            upsert_keys(snp, head, 1, 0, 1000);
        }));
        store->flush(true);

        store->set_cp_timeout(-1);
        store->set_cp_allocation_threshold(1ull << 40);
        store->set_cp_snapshot_threshold(4);

        SECTION("commits") {
            Content at_cp = head;
            for (int c = 1; c <= 10; c++) {
                value_or_throw(store->write([&](auto& snp) { upsert_one(snp, head, 1000000 + c, c); }));
                if (c % 4 == 0) {
                    at_cp = head;
                }
                INFO("after commit " << c);
                CHECK(durable_differences(path, at_cp) == "");
            }
        }

        SECTION("blocks") {
            store->set_cp_snapshot_threshold(1ull << 40);
            store->set_cp_allocation_threshold(200);
            Content at_cp = head;
            value_or_throw(store->write([&](auto& snp) { upsert_one(snp, head, 2000000, 1); }));
            CHECK(durable_differences(path, at_cp) == "");
            // 30,000 keys: far more than 200 blocks.
            value_or_throw(store->write([&](auto& snp) { upsert_keys(snp, head, 1, 3000000, 30000, 5); }));
            CHECK(durable_differences(path, head) == "");
        }

        SECTION("time") {
            store->set_cp_snapshot_threshold(1ull << 40);
            store->set_cp_timeout(0);
            value_or_throw(store->write([&](auto& snp) { upsert_one(snp, head, 4000000, 1); }));
            CHECK(durable_differences(path, head) == "");
        }

        SECTION("synchronous") {
            store->set_cp_snapshot_threshold(1ull << 40);
            store->set_async(false);
            CHECK_FALSE(store->is_async());
            for (int c = 1; c <= 3; c++) {
                value_or_throw(store->write([&](auto& snp) { upsert_one(snp, head, 5000000 + c, c); }));
                CHECK(durable_differences(path, head) == "");
            }
        }

        SECTION("write() rolls back on a throw") {
            Content before = head;
            CHECK_THROWS(value_or_throw(store->write([&](auto& snp) {
                Content scratch = head;
                upsert_one(snp, scratch, 6000000, 1);
                throw std::runtime_error("the update fails");
            })));
            std::string err = snapshot_differences(store->open(), before, "after the failed write()");
            CHECK(err.empty());
            INFO(err);
            value_or_throw(store->write([&](auto& snp) { upsert_one(snp, head, 6000001, 1); }));
            err = snapshot_differences(store->open(), head, "after the next write()");
            CHECK(err.empty());
        }

        store->close();
    }
    remove_file(path);
    remove_file(path + ".copy");
}

}
