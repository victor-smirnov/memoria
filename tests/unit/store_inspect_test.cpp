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

// Inspection open (docs/datascope-design.md, section 1): every store kind can
// be opened to read it as it is on disk, and the open leaves the store's
// files byte-identical.

#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/core/tools/sha256.hpp>
#include <memoria/memoria.hpp>

#include <catch2/catch_test_macros.hpp>

#include <lmdb.h>

#include <chrono>
#include <cstring>
#include <functional>
#include <atomic>
#include <thread>

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace memoria;

namespace fs = std::filesystem;

namespace {

using Profile    = CoreApiProfile;
using SetT       = Set<Varchar>;
using CtrID      = ApiProfileCtrID<Profile>;
using SnapshotID = ApiProfileSnapshotID<Profile>;
using SWMRStorePtr = SharedPtr<ISWMRStore<Profile>>;

constexpr uint64_t SWMR_STORE_MB = 32;
constexpr uint64_t LMDB_STORE_MB = 64;

void init_memoria()
{
    static bool done = [] {
        InitMemoriaExplicit();
        return true;
    }();
    (void)done;
}

// A fresh directory under the system temp directory, removed with its
// contents on destruction (write permission is restored first).
class TempDir {
    fs::path path_;
public:
    TempDir()
    {
        std::random_device rd;
        path_ = fs::temp_directory_path() / ("memoria-inspect-" + std::to_string(rd()) + std::to_string(::getpid()));
        fs::create_directories(path_);
    }

    ~TempDir() noexcept
    {
        std::error_code ec;
        fs::permissions(path_, fs::perms::owner_all, fs::perm_options::add, ec);
        for (const auto& entry : fs::directory_iterator(path_, ec)) {
            fs::permissions(entry.path(), fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::add, ec);
        }
        fs::remove_all(path_, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    fs::path operator/(const std::string& name) const { return path_ / name; }
    const fs::path& path() const { return path_; }
};

Sha256::Digest hash_file(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in);

    Sha256 sha;
    std::vector<char> buf(1 << 20);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        auto n = static_cast<std::size_t>(in.gcount());
        sha.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(buf.data()), n));
    }
    return sha.finish();
}

// Every file in the directory with its hash, so a file that appears (an LMDB
// lock file, say) also counts as a change.
std::map<std::string, Sha256::Digest> hash_dir(const fs::path& dir)
{
    std::map<std::string, Sha256::Digest> hashes;
    for (const auto& entry : fs::directory_iterator(dir)) {
        hashes[entry.path().filename().string()] = hash_file(entry.path());
    }
    return hashes;
}

void make_read_only(const fs::path& path) {
    fs::permissions(path, fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read);
}

template <typename SnpPtr>
void fill(SnpPtr& snp, const CtrID& ctr_id, const std::string& prefix, int from, int to, bool create_ctr)
{
    auto ctr = create_ctr ? create(snp, SetT(), ctr_id) : find<SetT>(snp, ctr_id);
    REQUIRE(ctr);
    for (int c = from; c < to; c++) {
        ctr->upsert(prefix + " :: entry " + std::to_string(c));
    }
}

// Reads every Set<Varchar> container of the snapshot entry by entry and
// returns container sizes by ID.
template <typename SnpPtr>
std::map<CtrID, uint64_t> read_snapshot(SnpPtr& snp)
{
    const U8String set_type = make_datatype_signature<SetT>().name();

    std::map<CtrID, uint64_t> sizes;
    for (const CtrID& ctr_id : snp->container_names())
    {
        auto type = snp->ctr_type_name_for(ctr_id);
        REQUIRE(type);
        if (*type != set_type) {
            continue;
        }

        auto ctr = find<SetT>(snp, ctr_id);
        REQUIRE(ctr);

        uint64_t entries = 0;
        std::string last;
        ctr->for_each([&](auto key) {
            std::string current(key);
            if (entries > 0) {
                CHECK(last < current);
            }
            last = std::move(current);
            entries++;
        });

        CHECK(entries == static_cast<uint64_t>(ctr->size()));
        sizes[ctr_id] = entries;
    }
    return sizes;
}

CheckResultConsumerFn fail_on_error()
{
    return [](CheckSeverity severity, const U8String& msg) {
        INFO(msg);
        CHECK(severity != CheckSeverity::ERROR);
    };
}


// ---------------------------------------------------------------- SWMR

struct SWMRKind {
    const char* name;
    SWMRStorePtr (*create)(U8StringView, const SWMRParams&);
    SWMRStorePtr (*open)(U8StringView, const SWMRParams&);
};

const std::vector<SWMRKind>& swmr_kinds()
{
    static const std::vector<SWMRKind> kinds{
        {"Cow",     create_swmr_store,      open_swmr_store},
        {"CowLite", create_lite_swmr_store, open_lite_swmr_store},
    };
    return kinds;
}

// What a test store holds: container sizes of every snapshot committed by
// the test, read back from the store right after the commit.
struct StoreContent {
    CtrID a{CtrID::make_random()};
    CtrID b{CtrID::make_random()};
    CtrID c{CtrID::make_random()};

    std::map<SnapshotID, std::map<CtrID, uint64_t>> snapshots;
};

// In a write transaction: committed with `cp`, persistent (SWMR snapshots
// are transient, evictable, unless made persistent). Returns its ID.
template <typename TxnCtxT>
SnapshotID commit_with(TxnCtxT& snp, ConsistencyPoint cp)
{
    snp.set_transient(false);
    snp.set_consistency_point(cp);
    return snp.snapshot_id();
}

// A committed snapshot's content, recorded.
template <typename StorePtr>
void record(StorePtr& store, const SnapshotID& id, StoreContent& content)
{
    auto ro = store->open(id);
    content.snapshots[id] = read_snapshot(ro);
}

// Several snapshots on main, a branch with two snapshots of its own, and a
// last commit without a consistency point, so close() makes a system
// snapshot. Container a gets enough entries for a multi-level tree.
template <typename StorePtr>
void fill_store(StorePtr& store, StoreContent& content)
{
    {
        record(store, value_or_throw(store->write([&](auto& snp) {
            fill(snp, content.a, "a", 0, 3000, true);
            fill(snp, content.b, "b", 0, 10, true);
            return commit_with(snp, ConsistencyPoint::YES);
        })), content);
    }
    {
        record(store, value_or_throw(store->write([&](auto& snp) {
            fill(snp, content.a, "a", 3000, 3500, false);
            return commit_with(snp, ConsistencyPoint::YES);
        })), content);
    }
    {
        record(store, value_or_throw(store->write_branch_from("main", "feature", [&](auto& snp) {
            fill(snp, content.c, "c", 0, 200, true);
            return commit_with(snp, ConsistencyPoint::YES);
        })), content);
    }
    {
        record(store, value_or_throw(store->write_branch_from("feature", "feature", [&](auto& snp) {
            fill(snp, content.c, "c", 200, 300, false);
            fill(snp, content.a, "a-feature", 0, 100, false);
            return commit_with(snp, ConsistencyPoint::YES);
        })), content);
    }
    {
        record(store, value_or_throw(store->write([&](auto& snp) {
            fill(snp, content.b, "b", 10, 50, false);
            return commit_with(snp, ConsistencyPoint::NO);
        })), content);
    }
}

StoreContent build_swmr_store(const SWMRKind& kind, const fs::path& file)
{
    StoreContent content;
    auto store = kind.create(file.string(), SWMRParams(SWMR_STORE_MB));
    fill_store(store, content);
    store->close();
    return content;
}

class BlockCollector: public SWMRStoreGraphVisitor<Profile> {
public:
    struct BlockRefs {
        AnyID id;
        uint64_t counter;
    };

    std::vector<BlockRefs> blocks;
    uint64_t snapshots{};

    void start_graph() override {}
    void end_graph() override {}
    void start_snapshot(const SnapshotID&, const SequenceID&) override { snapshots++; }
    void end_snapshot() override {}
    void start_ctr(CtrPtrT, bool, CtrType) override {}
    void end_ctr() override {}

    void start_block(BlockPtrT block, bool updated, uint64_t counter) override {
        if (!updated) {
            blocks.push_back(BlockRefs{block->block_id(), counter});
        }
    }

    void end_block() override {}
};

// Lists branches and snapshots, opens every snapshot and reads every
// container of it, walks every block and asks its reference count. The
// sizes of the snapshots the test committed must match what it recorded.
void read_swmr_store(SWMRStorePtr& store, const StoreContent* content)
{
    auto branches = store->branches();
    std::set<std::string> names;
    for (const auto& name : branches) {
        names.insert(name.to_std_string());
    }
    CHECK(names == std::set<std::string>{"main", "feature"});

    size_t opened = 0;
    std::set<SnapshotID> seen;
    for (const auto& name : branches)
    {
        auto ids = store->snapshots(name);
        REQUIRE(ids.has_value());
        CHECK(!ids->empty());
        for (const auto& id : *ids)
        {
            bool transient = store->is_transient(id).value();
            auto snp = store->open(id, transient);
            CHECK(snp->snapshot_id() == id);
            auto sizes = read_snapshot(snp);
            opened++;

            if (content && content->snapshots.count(id)) {
                CHECK(sizes == content->snapshots.at(id));
                seen.insert(id);
            }
        }
    }
    CHECK(opened >= 5);
    if (content) {
        CHECK(seen.size() == content->snapshots.size());
    }

    auto history = store->history_view();
    CHECK(history->branch_names().size() == branches.size());

    BlockCollector collector;
    store->traverse(collector);
    CHECK(collector.snapshots >= 5);
    REQUIRE(collector.blocks.size() > 10);

    if (store->has_block_counters())
    {
        for (const auto& blk : collector.blocks) {
            uint64_t refs = store->count_refs(blk.id);
            CHECK(refs >= 1);
            CHECK(refs == blk.counter);
        }
    }
    else {
        CHECK_THROWS(store->count_refs(collector.blocks.front().id));
    }

    // check() rebuilds the counters from the snapshots and, when the store
    // has them, compares them with the loaded ones.
    store->check(fail_on_error());
}

void inspect_swmr_store(const SWMRKind& kind, const fs::path& file, const StoreContent* content, bool expect_clean)
{
    auto store = kind.open(file.string(), SWMRParams().inspect());
    CHECK(store->needs_recovery() == !expect_clean);
    CHECK(store->has_block_counters() == expect_clean);

    read_swmr_store(store, content);

    CHECK_FALSE(store->write([](auto&) {}).has_value());
    CHECK_THROWS(store->flush());

    store->close();
}

// Runs fn in a forked child that exits without closing anything, as a
// writer that was killed. fn returns the store, which stays open until the
// child exits. Requires the child to exit with status 0.
template <typename Fn>
void in_child_without_close(Fn&& fn)
{
    pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0)
    {
        int status = 0;
        try {
            auto store = fn();
            std::_Exit(store ? 0 : 1);
        }
        catch (...) {
            status = 1;
        }
        std::_Exit(status);
    }

    int wstatus = 0;
    REQUIRE(::waitpid(pid, &wstatus, 0) == pid);
    REQUIRE(WIFEXITED(wstatus));
    REQUIRE(WEXITSTATUS(wstatus) == 0);
}

}


TEST_CASE("SWMR inspection open reads every snapshot and leaves the file unchanged", "[store][inspect]")
{
    init_memoria();

    for (const auto& kind : swmr_kinds())
    {
        DYNAMIC_SECTION(kind.name)
        {
            TempDir dir;
            auto file = dir / "store.mma";
            auto content = build_swmr_store(kind, file);

            auto before = hash_file(file);
            inspect_swmr_store(kind, file, &content, true);
            CHECK(hash_file(file) == before);

            // The destructor alone, without close(), writes nothing either.
            {
                auto store = kind.open(file.string(), SWMRParams().inspect());
                read_swmr_store(store, &content);
            }
            CHECK(hash_file(file) == before);

            // A shared lock is taken when asked; two inspectors share it.
            {
                auto s1 = kind.open(file.string(), SWMRParams().inspect(true));
                auto s2 = kind.open(file.string(), SWMRParams().inspect(true));
                CHECK(*s1->snapshots("main") == *s2->snapshots("main"));
            }
            CHECK(hash_file(file) == before);
        }
    }
}

TEST_CASE("SWMR inspection open works on a file without write permission", "[store][inspect]")
{
    init_memoria();

    for (const auto& kind : swmr_kinds())
    {
        DYNAMIC_SECTION(kind.name)
        {
            TempDir dir;
            auto file = dir / "store.mma";
            auto content = build_swmr_store(kind, file);

            make_read_only(file);
            auto before = hash_file(file);

            if (::geteuid() != 0) {
                CHECK_THROWS(kind.open(file.string(), SWMRParams()));
            }

            inspect_swmr_store(kind, file, &content, true);
            inspect_swmr_store(kind, file, &content, true);
            CHECK(hash_file(file) == before);
        }
    }
}

TEST_CASE("SWMR inspection open works beside a live writer", "[store][inspect]")
{
    init_memoria();

    for (const auto& kind : swmr_kinds())
    {
        DYNAMIC_SECTION(kind.name)
        {
            TempDir dir;
            auto file = dir / "store.mma";
            auto content = build_swmr_store(kind, file);

            auto writer = kind.open(file.string(), SWMRParams());

            auto head_sizes = [&](const SnapshotID& id) {
                auto snp = writer->open(id, true);
                return read_snapshot(snp);
            };

            auto head0 = writer->snapshots("main")->front();
            auto sizes0 = head_sizes(head0);

            // The writer has not committed yet: the file is as close() left it.
            auto early = kind.open(file.string(), SWMRParams().inspect());
            CHECK(early->snapshots("main")->front() == head0);
            CHECK_FALSE(early->needs_recovery());
            CHECK(early->has_block_counters());

            // A shared lock conflicts with the writer's exclusive one.
            CHECK_THROWS(kind.open(file.string(), SWMRParams().inspect(true)));

            CtrID d = CtrID::make_random();
            {
                record(writer, value_or_throw(writer->write([&](auto& snp) {
                    fill(snp, d, "d", 0, 100, true);
                    return commit_with(snp, ConsistencyPoint::YES);
                })), content);
            }
            auto head1 = writer->snapshots("main")->front();
            REQUIRE(head1 != head0);
            auto sizes1 = head_sizes(head1);
            CHECK(sizes1.at(d) == 100);

            // An inspector sees the history as it was when it was opened.
            CHECK(early->snapshots("main")->front() == head0);
            {
                auto snp = early->open(head0, true);
                CHECK(read_snapshot(snp) == sizes0);
            }

            // A new one sees the writer's last consistency point, which is
            // not clean while the writer has the store open.
            auto late = kind.open(file.string(), SWMRParams().inspect());
            CHECK(late->snapshots("main")->front() == head1);
            CHECK(late->needs_recovery());
            CHECK_FALSE(late->has_block_counters());
            {
                auto snp = late->open(head1);
                CHECK(read_snapshot(snp) == sizes1);
            }
            read_swmr_store(late, &content);

            early->close();
            late->close();
            writer->close();

            // After the writer's close() the store is clean again.
            inspect_swmr_store(kind, file, &content, true);
        }
    }
}

TEST_CASE("SWMR inspection open of an unclean store reports it and changes nothing", "[store][inspect]")
{
    init_memoria();

    for (const auto& kind : swmr_kinds())
    {
        DYNAMIC_SECTION(kind.name)
        {
            TempDir dir;
            auto file = dir / "store.mma";

            // The parent sees the container IDs (chosen before the fork),
            // not the sizes the child recorded.
            StoreContent content;
            in_child_without_close([&] {
                auto store = kind.create(file.string(), SWMRParams(SWMR_STORE_MB));
                fill_store(store, content);

                // A FULL consistency point stores the counters and marks its
                // snapshot clean; the next one must not inherit that mark.
                {
                    record(store, value_or_throw(store->write([&](auto& snp) {
                        fill(snp, content.b, "b", 50, 60, false);
                        return commit_with(snp, ConsistencyPoint::FULL);
                    })), content);
                }
                {
                    record(store, value_or_throw(store->write([&](auto& snp) {
                        fill(snp, content.b, "b", 60, 70, false);
                        return commit_with(snp, ConsistencyPoint::YES);
                    })), content);
                }
                return store;
            });

            auto before = hash_file(file);
            inspect_swmr_store(kind, file, nullptr, false);
            CHECK(hash_file(file) == before);

            {
                auto store = kind.open(file.string(), SWMRParams().inspect());
                auto snp = store->open("main");
                auto sizes = read_snapshot(snp);
                // Main does not see what was committed on feature.
                CHECK(sizes.at(content.a) == 3500);
                CHECK(sizes.at(content.b) == 70);
                CHECK(sizes.count(content.c) == 0);

                auto feature = store->open("feature");
                auto feature_sizes = read_snapshot(feature);
                CHECK(feature_sizes.at(content.a) == 3600);
                CHECK(feature_sizes.at(content.b) == 10);
                CHECK(feature_sizes.at(content.c) == 300);
            }
            CHECK(hash_file(file) == before);

            // A writable open recovers it; after its close() it is clean.
            {
                auto store = kind.open(file.string(), SWMRParams());
                CHECK(store->needs_recovery());
                CHECK(store->has_block_counters());
                store->check(fail_on_error());
                store->close();
            }
            inspect_swmr_store(kind, file, nullptr, true);
        }
    }
}

TEST_CASE("CowLite raw SWMR inspection leaves the buffer unchanged", "[store][inspect]")
{
    init_memoria();

    std::vector<uint8_t> buffer(SWMR_STORE_MB * 1024 * 1024);
    StoreContent content;
    {
        auto store = create_lite_raw_swmr_store(Span<uint8_t>(buffer.data(), buffer.size()));
        fill_store(store, content);
        store->close();
    }

    auto before = Sha256::hash(std::span<const uint8_t>(buffer.data(), buffer.size()));
    {
        auto store = inspect_lite_raw_swmr_store(Span<const uint8_t>(buffer.data(), buffer.size()));
        CHECK_FALSE(store->needs_recovery());
        CHECK(store->has_block_counters());
        read_swmr_store(store, &content);
        CHECK_FALSE(store->write([](auto&) {}).has_value());
        store->close();
    }
    CHECK(Sha256::hash(std::span<const uint8_t>(buffer.data(), buffer.size())) == before);
}


// ---------------------------------------------------------------- LMDB

TEST_CASE("LMDB inspection open reads the store and touches no file", "[store][inspect]")
{
    init_memoria();

    TempDir dir;
    auto file = dir / "store.lmdb";
    auto lock_file = fs::path(file.string() + "-lock");

    CtrID a = CtrID::make_random();
    CtrID b = CtrID::make_random();
    {
        auto store = create_lmdb_store(file.string(), LMDB_STORE_MB);
        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                fill(snp, a, "a", 0, 3000, true);
                fill(snp, b, "b", 0, 10, true);
            }));
        }
        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                fill(snp, a, "a", 3000, 3500, false);
            }));
        }
    }

    const std::map<CtrID, uint64_t> expected{{a, 3500}, {b, 10}};

    // Without the lock file and without write permission on the data file
    // and the directory, an inspection still opens the store and creates
    // nothing.
    fs::remove(lock_file);
    make_read_only(file);
    fs::permissions(dir.path(), fs::perms::owner_read | fs::perms::owner_exec);

    auto before = hash_dir(dir.path());
    {
        auto store = inspect_lmdb_store(file.string());
        auto snp = store->open();
        CHECK(read_snapshot(snp) == expected);
        CHECK_FALSE(store->write([](auto&) {}).has_value());
    }
    CHECK(hash_dir(dir.path()) == before);
    CHECK_FALSE(fs::exists(lock_file));

    // Beside a live writer.
    fs::permissions(dir.path(), fs::perms::owner_all);
    fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write);

    auto writer = open_lmdb_store(file.string());
    {
        value_or_throw(writer->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            fill(snp, b, "b", 10, 50, false);
        }));
    }
    {
        auto store = inspect_lmdb_store(file.string());
        auto snp = store->open();
        CHECK(read_snapshot(snp) == std::map<CtrID, uint64_t>{{a, 3500}, {b, 50}});
    }
}


// ---------------------------------------------------------------- Memory store

TEST_CASE("Memory store load reads every snapshot and leaves the file unchanged", "[store][inspect]")
{
    init_memoria();

    TempDir dir;
    auto file = dir / "store.mms";

    CtrID a = CtrID::make_random();
    CtrID b = CtrID::make_random();
    {
        auto store = create_memory_store();

        auto s1_id = value_or_throw(store->write([&](auto& s1) {
            fill(s1, a, "a", 0, 3000, true);
            fill(s1, b, "b", 0, 10, true);
            s1.set_as_master();
            return s1.snapshot_id();
        }));
        auto s1 = store->find(s1_id);

        value_or_throw(store->write([&](auto& s2) {
            fill(s2, a, "a", 3000, 3500, false);
            s2.set_as_master();
        }));

        value_or_throw(s1->write([&](auto& f1) {
            fill(f1, b, "b-feature", 0, 100, false);
            f1.set_as_branch("feature");
        }));

        store->store(file.string());
    }

    make_read_only(file);
    auto before = hash_file(file);

    {
        auto store = load_memory_store(file.string());

        std::set<std::string> names;
        for (const auto& name : store->branch_names()) {
            names.insert(name.to_std_string());
        }
        CHECK(names.count("feature") == 1);

        auto master = store->master();
        CHECK(read_snapshot(master) == std::map<CtrID, uint64_t>{{a, 3500}, {b, 10}});

        auto feature = store->find_branch("feature");
        REQUIRE(feature);
        CHECK(read_snapshot(feature) == std::map<CtrID, uint64_t>{{a, 3000}, {b, 110}});

        // Every snapshot of the history tree.
        size_t visited = 0;
        std::vector<SnapshotID> pending{store->root_shaphot_id()};
        while (!pending.empty())
        {
            auto id = pending.back();
            pending.pop_back();

            auto snp = store->find(id);
            REQUIRE(snp);
            read_snapshot(snp);
            visited++;

            for (const auto& child : store->children_of(id)) {
                pending.push_back(child);
            }
        }
        CHECK(visited >= 4);

        store->check(fail_on_error());
    }

    CHECK(hash_file(file) == before);
}


// ---------------------------------------------------------------- M-R9 (docs/memoria-review.md)

namespace {

// Every value of one of an LMDB store's databases, through LMDB's API: fn
// gets the value's bytes and may change them in place (written back).
void patch_lmdb(const fs::path& file, const char* db_name, const std::function<bool (std::vector<uint8_t>&)>& fn)
{
    MDB_env* env{};
    REQUIRE(mdb_env_create(&env) == 0);
    REQUIRE(mdb_env_set_maxdbs(env, 4) == 0);
    REQUIRE(mdb_env_set_mapsize(env, LMDB_STORE_MB * 1024 * 1024) == 0);
    REQUIRE(mdb_env_open(env, file.c_str(), MDB_NOSUBDIR, 0664) == 0);
    MDB_txn* txn{};
    REQUIRE(mdb_txn_begin(env, nullptr, 0, &txn) == 0);
    MDB_dbi dbi{};
    REQUIRE(mdb_dbi_open(txn, db_name, 0, &dbi) == 0);
    MDB_cursor* cursor{};
    REQUIRE(mdb_cursor_open(txn, dbi, &cursor) == 0);
    MDB_val key, val;
    for (int rc = mdb_cursor_get(cursor, &key, &val, MDB_FIRST); rc == 0; rc = mdb_cursor_get(cursor, &key, &val, MDB_NEXT)) {
        std::vector<uint8_t> bytes(static_cast<uint8_t*>(val.mv_data), static_cast<uint8_t*>(val.mv_data) + val.mv_size);
        if (fn(bytes)) {
            MDB_val nv{bytes.size(), bytes.data()};
            REQUIRE(mdb_cursor_put(cursor, &key, &nv, MDB_CURRENT) == 0);
        }
    }
    mdb_cursor_close(cursor);
    REQUIRE(mdb_txn_commit(txn) == 0);
    mdb_env_close(env);
}

}

TEST_CASE("M-R9: an LMDB store whose directory fails to load is destroyed once", "[store][memoria-review]")
{
    // begin()'s post_init() aborted the write transaction and the
    // snapshot's destructor aborted it again: LMDB freed the environment's
    // transaction, and mdb_env_close() used and freed it again.
    init_memoria();
    TempDir dir;
    auto file = dir / "store.lmdb";
    CtrID a = CtrID::make_random();
    {
        auto store = create_lmdb_store(file.string(), LMDB_STORE_MB);
        value_or_throw(store->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            fill(snp, a, "a", 0, 100, true);
        }));
    }
    fs::remove(fs::path(file.string() + "-lock"));
    patch_lmdb(file, "memoria_data", [](std::vector<uint8_t>& bytes) {
        std::fill(bytes.begin(), bytes.end(), uint8_t(0x5a));
        return true;
    });
    {
        auto store = open_lmdb_store(file.string());
        CHECK_FALSE(store->write([](auto&) {}).has_value());
        CHECK_THROWS(store->open());
    }
}

TEST_CASE("M-R9: an LMDB superblock of a damaged size is refused at open", "[store][memoria-review]")
{
    // Its size field was trusted: the first commit copied that many bytes
    // into the record's buffer of 4032.
    init_memoria();
    TempDir dir;
    auto file = dir / "store.lmdb";
    {
        auto store = create_lmdb_store(file.string(), LMDB_STORE_MB);
        value_or_throw(store->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            fill(snp, CtrID::make_random(), "a", 0, 10, true);
        }));
    }
    fs::remove(fs::path(file.string() + "-lock"));
    bool patched = false;
    patch_lmdb(file, "memoria_system", [&](std::vector<uint8_t>& bytes) {
        for (size_t at = 0; at + 8 <= std::min<size_t>(bytes.size(), 128); at += 8) {
            uint64_t v;
            std::memcpy(&v, bytes.data() + at, 8);
            if (v == bytes.size()) {
                v = 1 << 20;
                std::memcpy(bytes.data() + at, &v, 8);
                patched = true;
                return true;
            }
        }
        return false;
    });
    REQUIRE(patched);
    CHECK_THROWS(open_lmdb_store(file.string()));
}

TEST_CASE("M-R9: a memory store's snapshot removed by pack() is unknown, not freed", "[store][memoria-review]")
{
    // pack() deleted the history node and kept it in the snapshot map:
    // find() of its ID locked the freed node's mutex.
    init_memoria();
    auto store = create_memory_store();
    SnapshotID id;
    {
        id = value_or_throw(store->write([&](auto& s1) {
            fill(s1, CtrID::make_random(), "a", 0, 10, true);
            return s1.snapshot_id();
        }));
        store->find(id)->drop();
    }
    store->pack();
    std::string message;
    try {
        (void)store->find(id);
    }
    catch (const std::exception& ex) {
        message = ex.what();
    }
    catch (...) {
        message = "?";
    }
    INFO(message);
    CHECK(message.find("unknown") != std::string::npos);
}

TEST_CASE("M-R9: a snapshot's memory_stat() leaves the store's mutexes free", "[store][memoria-review]")
{
    // std::lock() without guards left both mutexes locked for good: another
    // thread's call to the store hung.
    init_memoria();
    auto store = create_memory_store();
    auto snp = store->master();
    (void)snp->memory_stat();
    std::atomic<bool> done{false};   // X-R10: a plain bool raced (TSan)
    std::thread other([&] {
        (void)store->branch_names();
        (void)store->master();
        done = true;
    });
    for (int c = 0; c < 200 && !done; c++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(done);
    if (done) {
        other.join();
    }
    else {
        other.detach();     // stuck for good
    }

}

TEST_CASE("M-R9: a sealed memory image whose format byte says unsealed is refused", "[store][memoria-review]")
{
    // verify_image_file() skipped the checksum for a format byte other than
    // the sealed one, and the stream loader ignores the trailer.
    init_memoria();
    TempDir dir;
    auto file = dir / "store.mms";
    {
        auto store = create_memory_store();
        value_or_throw(store->write([&](auto& s1) {
            fill(s1, CtrID::make_random(), "a", 0, 100, true);
            s1.set_as_master();
        }));
        store->store(file.string());
    }
    {
        std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
        char b;
        f.seekg(7);
        f.read(&b, 1);
        REQUIRE(b == 4);
        b = 3;
        f.seekp(7);
        f.write(&b, 1);
    }
    CHECK_THROWS(load_memory_store(file.string()));
}


TEST_CASE("M-R20: a memory image of a deep history loads without recursion", "[store][memoria-review]")
{
    // build_history_tree() recursed once per generation (M-R18's open item).
    init_memoria();
    TempDir dir;
    auto file = dir / "deep.mms";
    constexpr int DEPTH = 100'000;
    {
        auto store = create_memory_store();
        CtrID id = CtrID::make_random();
        value_or_throw(store->write([&](auto& s1) {
            fill(s1, id, "a", 0, 10, true);
            s1.set_as_master();
        }));
        for (int c = 0; c < DEPTH; c++) {
            value_or_throw(store->write([&](auto& snp) { snp.set_as_master(); }));
        }
        store->store(file.string());
    }
    auto loaded = load_memory_store(file.string());
    CHECK(loaded->master());
    // The history is as deep as written.
    size_t depth = 0;
    for (auto id = loaded->root_shaphot_id();;) {
        auto children = loaded->children_of(id);
        if (children.empty()) break;
        id = children.front();
        depth++;
    }
    CHECK(depth >= DEPTH);
}

// ---------------------------------------------------------------- M-R12 (docs/memoria-review.md)

TEST_CASE("M-R12: a container copied between a memory store's snapshots outlives its source", "[store][memoria-review]")
{
    // copy_new_ctr_from() put the source's root into the directory without a
    // reference: dropping the source freed the root the copy still named.
    init_memoria();
    auto store = create_memory_store();
    CtrID c = CtrID::make_random();
    SnapshotID base_id = store->master()->uuid();

    auto a_id = value_or_throw(store->write([&](auto& a) {
        fill(a, c, "a", 0, 3000, true);
        return a.snapshot_id();
    }));
    auto a = store->find(a_id);

    const auto b_id = value_or_throw(store->find(base_id)->write([&](auto& b) {
        b.copy_new_ctr_from(a, c);
        b.set_as_master();
        return b.snapshot_id();
    }));

    a->drop();
    a.reset();
    store->pack();

    std::vector<std::string> problems;
    store->check([&](CheckSeverity, const U8String& msg) { problems.push_back(msg.to_std_string()); });
    auto snp = store->find(b_id);
    CHECK(read_snapshot(snp) == std::map<CtrID, uint64_t>{{c, 3000}});
    CHECK(problems.empty());
}

// ------------------------------------------------ M-R17 (docs/memoria-review.md)

TEST_CASE("M-R17: the memory store's root map found by the null ID", "[store][memoria-review]")
{
    // The null ID is the root map's: find() handed the user the snapshot's
    // own handle, detached from it (it outlived the snapshot), writable on
    // an active one. Refused on an active snapshot; on a committed one an
    // instance of its own that keeps the snapshot.
    init_memoria();
    auto store = create_memory_store();
    std::string outcome = "accepted";
    auto id = value_or_throw(store->write([&](auto& snp) {
        fill(snp, CtrID::make_random(), "a", 0, 10, true);
        try { (void)snp.find(CtrID{}); }
        catch (const ErrorException& ex) {
            outcome = error_code(ex.error()) == ErrorCode::INVALID_ARGUMENT ? "refused" : ex.what();
        }
        return snp.snapshot_id();
    }));
    CHECK(outcome == "refused");

    CtrSharedPtr<CtrReferenceable<CoreApiProfile>> h;
    {
        auto r = store->find(id);
        h = r->find(CtrID{});
    }
    REQUIRE(h);
    CHECK(h->root_block());
    CHECK(!h->describe_datatype().to_std_string().empty());
}

TEST_CASE("M-R17: an active memory snapshot's block cursor outlives its changes", "[store][memoria-review]")
{
    // The cursor read blocks through their IDs, their addresses; the
    // snapshot's changes between two next() freed them.
    init_memoria();
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        CtrID a = CtrID::make_random();
        fill(snp, a, "a", 0, 5000, true);

        size_t expected = 0;
        {
            auto c = snp.inspect_blocks(Optional<CtrID>{});
            InspectBlockInfo<CoreApiProfile> blk;
            while (c->next(blk)) {
                expected++;
            }
        }
        auto c = snp.inspect_blocks(Optional<CtrID>{});
        InspectBlockInfo<CoreApiProfile> blk;
        REQUIRE(c->next(blk));
        size_t seen = 1;
        {
            auto ctr = find<SetT>(snp, a);
            for (int i = 0; i < 5000; i++) {
                ctr->remove("a :: entry " + std::to_string(i));
            }
        }
        while (c->next(blk)) {
            CHECK(blk.error.is_empty());
            seen++;
        }
        CHECK(seen == expected);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// ------------------------------------------------ M-R19 (docs/memoria-review.md)

namespace {

// Runs `fn` on a thread; false when it did not end within `ms` (the thread
// is left stuck).
template <typename Fn>
bool ends_within(int ms, Fn&& fn)
{
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread t([done, fn = std::forward<Fn>(fn)]() mutable { fn(); done->store(true); });
    for (int c = 0; c < ms / 10 && !done->load(); c++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (done->load()) {
        t.join();
        return true;
    }
    t.detach();
    return false;
}

}

TEST_CASE("M-R19: linear_history() leaves the store's mutexes free", "[store][memoria-review]")
{
    // std::lock() without guards left both mutexes locked for good.
    init_memoria();
    auto store = create_memory_store();
    auto s1 = value_or_throw(store->write([&](auto& snp) {
        fill(snp, CtrID::make_random(), "a", 0, 10, true);
        return snp.snapshot_id();
    }));
    auto s2 = value_or_throw(store->find(s1)->write([&](auto& snp) { return snp.snapshot_id(); }));
    (void)store->linear_history(s2, s1);
    CHECK(ends_within(2000, [store] { (void)store->master(); (void)store->branch_names(); }));
}

TEST_CASE("M-R19: store() waits for another thread's active snapshot to end", "[store][memoria-review]")
{
    // store() waited for no active snapshot holding mutex_, which the
    // snapshot's drop() takes to end: both threads hung for good.
    init_memoria();
    auto dir = std::filesystem::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / ("mr19-" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    auto file = (dir / "store.mms").string();

    auto store = create_memory_store();
    auto stored = std::make_shared<std::atomic<bool>>(false);
    std::thread storer;
    // The transaction ends with its commit; store() waits for it.
    CHECK(ends_within(5000, [&] {
        value_or_throw(store->write([&](auto& active) {
            fill(active, CtrID::make_random(), "a", 0, 10, true);
            storer = std::thread([store, file, stored] { store->store(file); stored->store(true); });
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            CHECK(!stored->load());
        }));
    }));
    for (int c = 0; c < 200 && !stored->load(); c++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(stored->load());
    if (stored->load()) {
        storer.join();
        std::filesystem::remove(file);
        std::filesystem::remove(dir);
    }
    else if (storer.joinable()) {
        storer.detach();
    }
}
