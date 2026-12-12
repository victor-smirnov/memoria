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

// Branch isolation in the SWMR stores (Cow and CowLite profiles). A writable
// snapshot starts from its parent snapshot's containers, whatever branch was
// committed last. Two branches are committed alternately; every branch head
// and every old snapshot must read back exactly what was committed to it,
// also after a reopen and after a writer was killed.

#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/memoria.hpp>

#include <catch2/catch_test_macros.hpp>

#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace memoria;

namespace fs = std::filesystem;

namespace {

using Profile      = CoreApiProfile;
using SetT         = Set<Varchar>;
using CtrID        = ApiProfileCtrID<Profile>;
using SnapshotID   = ApiProfileSnapshotID<Profile>;
using SWMRStorePtr = SharedPtr<ISWMRStore<Profile>>;

constexpr uint64_t STORE_MB = 64;

void init_memoria()
{
    static bool done = [] {
        InitMemoriaExplicit();
        return true;
    }();
    (void)done;
}

class TempDir {
    fs::path path_;
public:
    TempDir()
    {
        std::random_device rd;
        path_ = fs::temp_directory_path() / ("memoria-branching-" + std::to_string(rd()) + std::to_string(::getpid()));
        fs::create_directories(path_);
    }

    ~TempDir() noexcept
    {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    fs::path operator/(const std::string& name) const { return path_ / name; }
};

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

// The containers of a snapshot and their entries.
using Content = std::map<CtrID, std::set<std::string>>;

template <typename SnpPtr>
Content read_content(SnpPtr& snp)
{
    const U8String set_type = make_datatype_signature<SetT>().name();

    Content content;
    for (const CtrID& ctr_id : snp->container_names())
    {
        auto type = snp->ctr_type_name_for(ctr_id);
        REQUIRE(type);
        if (*type != set_type) {
            continue;
        }

        auto ctr = find<SetT>(snp, ctr_id);
        REQUIRE(ctr);

        auto& entries = content[ctr_id];
        ctr->for_each([&](auto key) {
            entries.insert(std::string(key));
        });

        CHECK(entries.size() == static_cast<size_t>(ctr->size()));
    }
    return content;
}

std::string summary(const Content& content)
{
    std::string str;
    for (const auto& [ctr_id, entries] : content) {
        str += fmt::format("{}", ctr_id) + ":" + std::to_string(entries.size()) + " ";
    }
    return str;
}

// Container IDs and sizes are reported on failure, not the entries.
void check_content(const Content& actual, const Content& expected)
{
    INFO("actual:   " << summary(actual));
    INFO("expected: " << summary(expected));
    bool same = actual == expected;
    CHECK(same);
}

CheckResultConsumerFn fail_on_error()
{
    return [](CheckSeverity severity, const U8String& msg) {
        INFO(msg);
        CHECK(severity != CheckSeverity::ERROR);
    };
}

// One commit: the branch it goes to, how the writable snapshot is started,
// and what it does to the containers.
struct Op {
    std::string branch;

    enum class Start {
        BEGIN,            // store->begin(branch)
        CONTINUE,         // store->branch_from(branch, branch)
        FROM_SNAPSHOT     // store->branch_from(snapshot of op `from_op`, branch)
    };
    Start start{Start::BEGIN};
    size_t from_op{};

    std::vector<std::pair<CtrID, int>> create;   // new container, entries
    std::vector<std::pair<CtrID, int>> append;   // existing container, entries
    std::optional<CtrID> drop;

    ConsistencyPoint cp{ConsistencyPoint::YES};
};

std::string entry_name(size_t op_idx, const CtrID& ctr_id, int c)
{
    // Long enough for multi-level trees with a few thousand entries.
    return "op" + std::to_string(op_idx) + " :: " + fmt::format("{}", ctr_id) + " :: entry " + std::to_string(c);
}

template <typename SnpPtr>
void fill_ctr(SnpPtr& snp, size_t op_idx, const CtrID& ctr_id, int entries, bool create_ctr)
{
    auto ctr = create_ctr ? create(snp, SetT(), ctr_id) : find<SetT>(snp, ctr_id);
    REQUIRE(ctr);
    for (int c = 0; c < entries; c++) {
        ctr->upsert(entry_name(op_idx, ctr_id, c));
    }
}

void apply_to_model(Content& model, size_t op_idx, const Op& op)
{
    for (const auto& [ctr_id, entries] : op.create) {
        auto& set = model[ctr_id];
        for (int c = 0; c < entries; c++) {
            set.insert(entry_name(op_idx, ctr_id, c));
        }
    }
    for (const auto& [ctr_id, entries] : op.append) {
        REQUIRE(model.count(ctr_id) == 1);
        auto& set = model[ctr_id];
        for (int c = 0; c < entries; c++) {
            set.insert(entry_name(op_idx, ctr_id, c));
        }
    }
    if (op.drop) {
        REQUIRE(model.erase(*op.drop) == 1);
    }
}

// The script: main gets containers A, B and C; feature branches from the
// first main snapshot, so it never sees C; then both branches are committed
// alternately, each changing A (shared from the branch point), its own
// containers and dropping one of them. Consistency points vary: a NO commit
// on one branch is made durable by the next YES commit on the other.
struct Script {
    CtrID a{CtrID::make_random()};
    CtrID b{CtrID::make_random()};
    CtrID c{CtrID::make_random()};
    CtrID f{CtrID::make_random()};
    std::vector<CtrID> m_ctrs;
    std::vector<CtrID> g_ctrs;

    std::vector<Op> ops;

    static constexpr int ROUNDS = 6;

    // Without branches, the feature ops go to main, as a control.
    std::string feature;

    explicit Script(bool branches = true):
        feature(branches ? "feature" : "main")
    {
        for (int r = 0; r < ROUNDS + 2; r++) {
            m_ctrs.push_back(CtrID::make_random());
            g_ctrs.push_back(CtrID::make_random());
        }

        ops.push_back(Op{"main", Op::Start::BEGIN, 0, {{a, 2500}, {b, 30}}, {}, {}, ConsistencyPoint::YES});
        ops.push_back(Op{"main", Op::Start::CONTINUE, 0, {{c, 50}}, {{a, 400}}, {}, ConsistencyPoint::YES});
        ops.push_back(Op{feature, branches ? Op::Start::FROM_SNAPSHOT : Op::Start::CONTINUE, 0, {{f, 100}}, {{a, 300}, {b, 5}}, {}, ConsistencyPoint::YES});

        const ConsistencyPoint main_cps[ROUNDS]    = {ConsistencyPoint::YES, ConsistencyPoint::NO, ConsistencyPoint::YES, ConsistencyPoint::FULL, ConsistencyPoint::NO, ConsistencyPoint::YES};
        const ConsistencyPoint feature_cps[ROUNDS] = {ConsistencyPoint::NO, ConsistencyPoint::YES, ConsistencyPoint::NO, ConsistencyPoint::YES, ConsistencyPoint::YES, ConsistencyPoint::NO};

        for (int r = 0; r < ROUNDS; r++)
        {
            Op::Start start = (r % 2) ? Op::Start::BEGIN : Op::Start::CONTINUE;

            Op m{"main", start, 0, {{m_ctrs[r], 20 + r}}, {{a, 150}, {c, 10}}, {}, main_cps[r]};
            if (r == 2) {
                m.drop = b;
            }
            ops.push_back(m);

            Op g{feature, start, 0, {{g_ctrs[r], 30 + r}}, {{a, 120}, {f, 15}}, {}, feature_cps[r]};
            if (r == 3) {
                g.drop = g_ctrs[1];
            }
            ops.push_back(g);
        }
    }

    // One round on each branch after a reopen.
    std::vector<Op> continuation(int round) const
    {
        return {
            Op{"main", Op::Start::BEGIN, 0, {{m_ctrs[ROUNDS + round], 7}}, {{a, 50}}, {}, ConsistencyPoint::YES},
            Op{feature, Op::Start::BEGIN, 0, {{g_ctrs[ROUNDS + round], 9}}, {{a, 60}, {f, 3}}, {}, ConsistencyPoint::NO},
        };
    }
};

// The expected state of a store: the content of every branch head and of
// every committed snapshot, and each branch's commits in order.
struct Model {
    std::map<std::string, Content> heads;
    std::map<SnapshotID, Content> snapshots;

    // Per branch, the content after each of its commits, from the branch
    // root: feature's lineage starts with main's commits up to the branch
    // point. Used where snapshot IDs are not known (the killed writer).
    std::map<std::string, std::vector<Content>> lineage;
    std::vector<std::pair<std::string, size_t>> op_lineage_pos;   // per op
};

void model_apply(Model& model, const Script& script, const std::vector<Op>& ops, size_t first_idx)
{
    for (size_t i = 0; i < ops.size(); i++)
    {
        const Op& op = ops[i];
        size_t idx = first_idx + i;

        Content parent;
        std::vector<Content> lineage;
        if (op.start == Op::Start::FROM_SNAPSHOT) {
            const auto& [br, pos] = model.op_lineage_pos.at(op.from_op);
            lineage.assign(model.lineage[br].begin(), model.lineage[br].begin() + pos + 1);
            parent = lineage.back();
        }
        else {
            parent = model.heads[op.branch];
            lineage = model.lineage[op.branch];
        }

        apply_to_model(parent, idx, op);
        lineage.push_back(parent);

        model.heads[op.branch] = parent;
        model.lineage[op.branch] = lineage;
        model.op_lineage_pos.push_back({op.branch, lineage.size() - 1});
    }
    (void)script;
}

// Runs the ops against the store. Before each change the writable snapshot
// must see exactly its parent's containers.
void run_ops(SWMRStorePtr& store, const std::vector<Op>& ops, size_t first_idx, Model& model, std::vector<SnapshotID>& op_ids)
{
    for (size_t i = 0; i < ops.size(); i++)
    {
        const Op& op = ops[i];
        size_t idx = first_idx + i;
        INFO("op " << idx << " on " << op.branch);

        Content expected_parent;
        Content expected;
        auto body = [&](auto& snp) {
            check_content(read_content(snp), expected_parent);

            for (const auto& [ctr_id, entries] : op.create) {
                fill_ctr(snp, idx, ctr_id, entries, true);
            }
            for (const auto& [ctr_id, entries] : op.append) {
                fill_ctr(snp, idx, ctr_id, entries, false);
            }
            if (op.drop) {
                CHECK(snp.drop_ctr(*op.drop));
            }

            expected = expected_parent;
            apply_to_model(expected, idx, op);
            check_content(read_content(snp), expected);

            snp.set_transient(false);
            snp.set_consistency_point(op.cp);
            return snp.snapshot_id();
        };
        SnapshotID id;
        switch (op.start) {
            case Op::Start::BEGIN:
                expected_parent = model.heads[op.branch];
                id = value_or_throw(store->write(U8String(op.branch), body));
                break;
            case Op::Start::CONTINUE:
                expected_parent = model.heads[op.branch];
                id = value_or_throw(store->write_branch_from(U8String(op.branch), U8String(op.branch), body));
                break;
            case Op::Start::FROM_SNAPSHOT:
                expected_parent = model.snapshots.at(op_ids.at(op.from_op));
                id = value_or_throw(store->write_branch_from(op_ids.at(op.from_op), U8String(op.branch), body));
                break;
        }

        op_ids.push_back(id);
        model.snapshots[id] = expected;
        model.heads[op.branch] = expected;
    }
}

void verify_heads(SWMRStorePtr& store, const Model& model)
{
    std::set<std::string> names;
    for (const auto& name : store->branches()) {
        names.insert(name.to_std_string());
    }
    std::set<std::string> expected_names;
    for (const auto& entry : model.heads) {
        expected_names.insert(entry.first);
    }
    CHECK(names == expected_names);

    for (const auto& [branch, content] : model.heads)
    {
        INFO("branch " << branch);
        auto snp = store->open(U8String(branch));
        check_content(read_content(snp), content);
    }
}

void verify_store(SWMRStorePtr& store, const Model& model)
{
    verify_heads(store, model);

    for (const auto& [id, content] : model.snapshots)
    {
        INFO("snapshot " << id);
        REQUIRE(store->is_transient(id).has_value());
        CHECK_FALSE(store->is_transient(id).value());
        auto snp = store->open(id);
        check_content(read_content(snp), content);
    }

    store->check(fail_on_error());
}

// Walks a branch from its head to the root and compares the snapshots, minus
// system snapshots (made by close(), with their parent's content) and the
// store's initial empty snapshot, with the branch lineage.
void verify_lineage(SWMRStorePtr& store, const std::string& branch, const std::vector<Content>& lineage)
{
    INFO("branch " << branch);
    auto ids = store->snapshots(U8String(branch));
    REQUIRE(ids.has_value());

    std::vector<Content> actual;
    for (auto ii = ids->rbegin(); ii != ids->rend(); ++ii)
    {
        if (store->is_system_snapshot(*ii).value()) {
            continue;
        }
        auto snp = store->open(*ii, true);
        auto content = read_content(snp);
        if (actual.empty() && content.empty()) {
            continue; // the store's initial snapshot
        }
        actual.push_back(std::move(content));
    }

    REQUIRE(actual.size() == lineage.size());
    for (size_t c = 0; c < actual.size(); c++) {
        INFO("lineage position " << c);
        check_content(actual[c], lineage[c]);
    }
}

// Runs fn in a forked child that exits without closing anything, as a
// writer that was killed.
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


TEST_CASE("SWMR branches are isolated across alternating commits, reopen and inspection", "[store][swmr][branching]")
{
    init_memoria();

    for (const auto& kind : swmr_kinds())
    {
        DYNAMIC_SECTION(kind.name)
        {
            TempDir dir;
            auto file = dir / "store.mma";

            Script script;
            Model model;
            std::vector<SnapshotID> op_ids;

            {
                auto store = kind.create(file.string(), SWMRParams(STORE_MB));
                run_ops(store, script.ops, 0, model, op_ids);
                verify_store(store, model);
                store->close();
            }

            {
                auto store = kind.open(file.string(), SWMRParams());
                CHECK_FALSE(store->needs_recovery());
                verify_store(store, model);

                // The writer goes on after the reopen.
                auto more = script.continuation(0);
                run_ops(store, more, op_ids.size(), model, op_ids);
                verify_store(store, model);
                store->close();
            }

            {
                auto store = kind.open(file.string(), SWMRParams().inspect());
                CHECK_FALSE(store->needs_recovery());
                CHECK(store->has_block_counters());
                verify_store(store, model);
                store->close();
            }

            {
                auto store = kind.open(file.string(), SWMRParams());
                verify_store(store, model);
                store->close();
            }
        }
    }
}

TEST_CASE("SWMR begin(branch) continues an existing branch and starts a new one from main", "[store][swmr][branching]")
{
    init_memoria();

    for (const auto& kind : swmr_kinds())
    {
        DYNAMIC_SECTION(kind.name)
        {
            TempDir dir;
            auto file = dir / "store.mma";

            CtrID a = CtrID::make_random();
            CtrID f = CtrID::make_random();

            auto store = kind.create(file.string(), SWMRParams(STORE_MB));
            {
                value_or_throw(store->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    fill_ctr(snp, 0, a, 10, true);
                }));
            }

            SnapshotID main_head = store->snapshots("main")->front();

            // A new branch name starts from main's head.
            SnapshotID feature1;
            feature1 = value_or_throw(store->write("feature", [&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                fill_ctr(snp, 1, f, 10, true);
                return snp.snapshot_id();
            }));
            CHECK(store->parent(feature1).value() == main_head);

            // An existing one continues from its own head.
            SnapshotID feature2;
            feature2 = value_or_throw(store->write("feature", [&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                CHECK(read_content(snp).count(f) == 1);
                fill_ctr(snp, 2, f, 10, false);
                return snp.snapshot_id();
            }));
            CHECK(store->parent(feature2).value() == feature1);
            CHECK(store->snapshots("feature")->front() == feature2);
            CHECK(store->snapshots("main")->front() == main_head);

            // branch_from() of a branch that does not exist fails and leaves
            // the store writable.
            CHECK(!store->write_branch_from("nothing", "other", [](auto&) {}).has_value());
            {
                value_or_throw(store->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    CHECK(read_content(snp).count(f) == 0);
                }));
            }

            store->check(fail_on_error());
            store->close();
        }
    }
}

// A writer runs the script in a forked child that exits without close();
// the store is then opened for inspection, recovered by a writable open,
// committed to again, and inspected after a clean close. With last_cp the
// script's last commit makes that kind of consistency point instead of none.
// kb-anchor: tests.swmr.killed_writer
void check_killed_writer(const SWMRKind& kind, bool branches, std::optional<ConsistencyPoint> last_cp = {})
{
    TempDir dir;
    auto file = dir / "store.mma";

    // The script is built before the fork, so both processes have the same
    // container IDs. The child's snapshot IDs are not known here; the parent
    // compares branch lineages instead.
    Script script(branches);
    if (last_cp) {
        script.ops.back().cp = *last_cp;
    }

    in_child_without_close([&] {
        // The child inherits the parent's random generator state, so both
        // would make the same snapshot and block IDs from here on. The child
        // moves far ahead in the sequence; the parent makes a few thousand
        // IDs after the fork.
        for (int c = 0; c < 1000000; c++) {
            (void)UID256::make_random();
        }

        auto store = kind.create(file.string(), SWMRParams(STORE_MB));
        Model model;
        std::vector<SnapshotID> op_ids;
        run_ops(store, script.ops, 0, model, op_ids);
        return store;
    });

    // A commit is durable when it or any later commit, on either branch,
    // made a consistency point. In the default script main's NO commit in
    // round 4 is made durable by feature's YES commit after it, and
    // feature's last NO commit is lost.
    std::vector<Op> durable = script.ops;
    while (!durable.empty() &&
           durable.back().cp != ConsistencyPoint::YES &&
           durable.back().cp != ConsistencyPoint::FULL)
    {
        durable.pop_back();
    }
    REQUIRE(durable.size() + (last_cp ? 0 : 1) == script.ops.size());

    // A FULL consistency point stores the block counters and leaves the
    // store clean.
    bool expect_clean = last_cp == ConsistencyPoint::FULL;

    Model model;
    model_apply(model, script, durable, 0);

    auto verify_recovered = [&](SWMRStorePtr& store) {
        verify_heads(store, model);
        for (const auto& [branch, lineage] : model.lineage) {
            verify_lineage(store, branch, lineage);
        }
        store->check(fail_on_error());
    };

    {
        auto store = kind.open(file.string(), SWMRParams().inspect());
        CHECK(store->needs_recovery() == !expect_clean);
        CHECK(store->has_block_counters() == expect_clean);
        verify_recovered(store);
        store->close();
    }

    {
        auto store = kind.open(file.string(), SWMRParams());
        CHECK(store->needs_recovery() == !expect_clean);
        CHECK(store->has_block_counters());
        verify_recovered(store);

        // The recovered writer commits on both branches again.
        auto more = script.continuation(0);
        Model scratch;
        scratch.heads = model.heads;
        std::vector<SnapshotID> more_ids;
        run_ops(store, more, durable.size(), scratch, more_ids);
        model_apply(model, script, more, durable.size());

        verify_recovered(store);
        store->close();
    }

    {
        auto store = kind.open(file.string(), SWMRParams().inspect());
        CHECK_FALSE(store->needs_recovery());
        verify_recovered(store);
        store->close();
    }
}

TEST_CASE("SWMR branches recover after a writer with interleaved branch commits was killed", "[store][swmr][branching]")
{
    init_memoria();

    for (const auto& kind : swmr_kinds())
    {
        DYNAMIC_SECTION(kind.name << " last commit lost") {
            check_killed_writer(kind, true);
        }
        DYNAMIC_SECTION(kind.name << " last commit YES") {
            check_killed_writer(kind, true, ConsistencyPoint::YES);
        }
        DYNAMIC_SECTION(kind.name << " last commit FULL") {
            check_killed_writer(kind, true, ConsistencyPoint::FULL);
        }
    }
}

TEST_CASE("SWMR main branch recovers after a killed writer", "[store][swmr][branching]")
{
    init_memoria();

    for (const auto& kind : swmr_kinds())
    {
        DYNAMIC_SECTION(kind.name << " last commit lost") {
            check_killed_writer(kind, false);
        }
        DYNAMIC_SECTION(kind.name << " last commit FULL") {
            check_killed_writer(kind, false, ConsistencyPoint::FULL);
        }
    }
}
