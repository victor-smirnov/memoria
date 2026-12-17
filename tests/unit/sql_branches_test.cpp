// Branches of a store of branches (docs/sql-branches-design.md, BR2): the
// laws BR-L2 (isolation), BR-L4 (fork), BR-L6 (protection), BR-L7 (one
// writer), and the functions' errors.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/store/internal/writer.hpp>

#include "test_partition.hpp"

#include <linux/fs.h>
#include <sys/ioctl.h>
#include <fcntl.h>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
}

std::string state_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    return r ? "none" : sqlstate(r.error());
}

std::vector<std::string> rows(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(std::string(text) + ": " + to_string(st.error()));
    std::vector<std::string> out;
    while (true) {
        auto r = st->step();
        if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
        if (!*r) break;
        std::string line;
        for (size_t i = 0; i < st->column_count(); i++) {
            if (i) line += "|";
            line += format(st->column(i)).value_or("NULL");
        }
        out.push_back(line);
    }
    return out;
}

using V = std::vector<std::string>;

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-branches-{}-{}.swmr", tag, ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    ~TempFile()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

Database open_swmr(const TempFile& f)
{
    auto db = Database::open(f.path.string(), StoreKind::swmr);
    if (!db) FAIL(to_string(db.error()));
    return std::move(*db);
}

}

TEST_CASE("A branch forks its source's head and is isolated from it (BR-L2, BR-L4)", "[sql][branches]")
{
    TempFile f("fork");
    auto db = open_swmr(f);
    REQUIRE(db.has_branches());
    CHECK(db.branch_name() == "main");
    exec(db, "CREATE TABLE t (k int PRIMARY KEY, v text)");
    exec(db, "INSERT INTO t VALUES (1, 'a'), (2, 'b')");
    exec(db, "SELECT memoria_branch('feature')");

    auto fb = db.branch("feature");
    REQUIRE(fb);
    CHECK(fb->branch_name() == "feature");
    CHECK(rows(*fb, "SELECT memoria_active_branch()") == V{"feature"});
    CHECK(rows(db, "SELECT memoria_active_branch()") == V{"main"});
    // BR-L4: the fork reads as its source's head.
    CHECK(rows(*fb, "SELECT k, v FROM t ORDER BY k") == V{"1|a", "2|b"});

    // BR-L2: each branch sees its own writes only, rows and DDL.
    exec(db, "INSERT INTO t VALUES (3, 'main')");
    exec(*fb, "INSERT INTO t VALUES (10, 'feature')");
    exec(*fb, "UPDATE t SET v = 'changed' WHERE k = 1");
    exec(*fb, "CREATE TABLE only_feature (x int)");
    exec(*fb, "INSERT INTO only_feature VALUES (7)");
    CHECK(rows(db, "SELECT k, v FROM t ORDER BY k") == V{"1|a", "2|b", "3|main"});
    CHECK(rows(*fb, "SELECT k, v FROM t ORDER BY k") == V{"1|changed", "2|b", "10|feature"});
    CHECK(state_of(db, "SELECT * FROM only_feature") == "42P01");
    CHECK(rows(*fb, "SELECT x FROM only_feature") == V{"7"});

    // A session of a branch is of its branch; a branch opened again is joined.
    auto fs = fb->session();
    CHECK(rows(fs, "SELECT count(*) FROM t") == V{"3"});
    auto again = db.branch("feature");
    REQUIRE(again);
    CHECK(rows(*again, "SELECT x FROM only_feature") == V{"7"});

    // A branch of a branch.
    exec(*fb, "SELECT memoria_branch('sub')");
    auto sub = db.branch("sub");
    REQUIRE(sub);
    CHECK(rows(*sub, "SELECT k FROM t ORDER BY k") == V{"1", "2", "10"});
    exec(db, "SELECT memoria_branch('from_main', 'main')");
    auto fm = db.branch("from_main");
    REQUIRE(fm);
    CHECK(rows(*fm, "SELECT k FROM t ORDER BY k") == V{"1", "2", "3"});

    CHECK(rows(db, "SELECT name, made_from, head_sequence > 0 FROM memoria_branches ORDER BY name")
          == V{"feature|main|t", "from_main|main|t", "main|NULL|t", "sub|feature|t"});
}

TEST_CASE("Branches outlive a reopen of their store", "[sql][branches]")
{
    TempFile f("reopen");
    {
        auto db = open_swmr(f);
        exec(db, "CREATE TABLE t (k int)");
        exec(db, "INSERT INTO t VALUES (1)");
        exec(db, "SELECT memoria_branch('b')");
        auto b = db.branch("b");
        REQUIRE(b);
        exec(*b, "INSERT INTO t VALUES (2)");
        REQUIRE(b->close());
        REQUIRE(db.close());
    }
    auto db = open_swmr(f);
    auto b = db.branch("b");
    REQUIRE(b);
    CHECK(rows(db, "SELECT k FROM t ORDER BY k") == V{"1"});
    CHECK(rows(*b, "SELECT k FROM t ORDER BY k") == V{"1", "2"});
}

TEST_CASE("Branch functions refuse what they cannot do (BR-L6)", "[sql][branches]")
{
    TempFile f("errors");
    auto db = open_swmr(f);
    exec(db, "CREATE TABLE t (k int)");
    exec(db, "SELECT memoria_branch('b')");
    CHECK(state_of(db, "SELECT memoria_branch('b')") == "42710");
    CHECK(state_of(db, "SELECT memoria_branch('c', 'nowhere')") == "22023");
    CHECK(state_of(db, "SELECT memoria_branch('a/b')") == "22023");
    CHECK(state_of(db, "SELECT memoria_branch('')") == "22023");
    CHECK(state_of(db, "SELECT memoria_branch(NULL)") == "22004");
    {
        auto none = db.branch("nowhere");
        REQUIRE(!none);
        CHECK(sqlstate(none.error()) == "3D000");
    }
    // In a transaction block: refused, the transaction goes on.
    exec(db, "BEGIN");
    CHECK(state_of(db, "SELECT memoria_branch('c')") == "25001");
    exec(db, "ROLLBACK");
    exec(db, "BEGIN");
    CHECK(state_of(db, "SELECT memoria_branch_delete('b')") == "25001");
    exec(db, "ROLLBACK");

    // BR-L6: main, the current branch, a branch with sessions.
    CHECK(state_of(db, "SELECT memoria_branch_delete('main')") == "0A000");
    {
        auto b = db.branch("b");
        REQUIRE(b);
        CHECK(state_of(*b, "SELECT memoria_branch_delete('b')") == "55006");
        CHECK(state_of(db, "SELECT memoria_branch_delete('b')") == "55006");
    }
    CHECK(state_of(db, "SELECT memoria_branch_delete('nowhere')") == "22023");
    exec(db, "SELECT memoria_branch_delete('b')");
    CHECK(rows(db, "SELECT name FROM memoria_branches") == V{"main"});
    CHECK(!db.branch("b"));
    // The name is free again: a new branch of it is the head's now.
    exec(db, "INSERT INTO t VALUES (5)");
    exec(db, "SELECT memoria_branch('b')");
    auto b = db.branch("b");
    REQUIRE(b);
    CHECK(rows(*b, "SELECT k FROM t") == V{"5"});

    // An embedded session's branch is its Database's.
    CHECK(state_of(db, "SELECT memoria_checkout('b')") == "0A000");
}

TEST_CASE("Branches share one writer (BR-L7)", "[sql][branches]")
{
    TempFile f("writer");
    auto db = open_swmr(f);
    exec(db, "CREATE TABLE t (k int)");
    exec(db, "SELECT memoria_branch('b')");
    auto b = db.branch("b");
    REQUIRE(b);
    exec(db, "BEGIN");
    exec(db, "INSERT INTO t VALUES (1)");
    // Another branch's write waits for the store's writer (here: refused
    // at once, a thread's session would wait for itself).
    exec(*b, "SET lock_timeout = '50ms'");
    const auto st = state_of(*b, "INSERT INTO t VALUES (2)");
    CHECK((st == "55P03" || st == "40P01"));
    // A branch is a commit of the store: it waits for the writer too.
    CHECK(state_of(*b, "SELECT memoria_branch('c')") != "none");
    exec(db, "COMMIT");
    exec(*b, "INSERT INTO t VALUES (2)");
    exec(*b, "SELECT memoria_branch('c')");
    CHECK(rows(db, "SELECT k FROM t") == V{"1"});
    CHECK(rows(*b, "SELECT k FROM t") == V{"2"});
}

TEST_CASE("A store without branches has none", "[sql][branches]")
{
    auto db = Database::open();
    REQUIRE(db);
    // MEMORIA_SQL_STORE=swmr (swmr.sql): every database has branches.
    if (db->store_kind() == StoreKind::swmr) SKIP("the default store has branches here");
    CHECK(!db->has_branches());
    CHECK(rows(*db, "SELECT memoria_active_branch()") == V{"main"});
    CHECK(state_of(*db, "SELECT memoria_branch('b')") == "0A000");
    CHECK(rows(*db, "SELECT count(*) FROM memoria_branches") == V{"0"});
    auto b = db->branch("main");
    REQUIRE(!b);
    CHECK(sqlstate(b.error()) == "0A000");
}

// ---- History (docs/sql-branches-design.md, BR3)

namespace {

std::string one(Database& db, std::string_view text)
{
    auto r = rows(db, text);
    if (r.size() != 1) FAIL(std::string(text) + ": " + std::to_string(r.size()) + " rows");
    return r[0];
}

int count_of(Database& db, std::string_view text) { return std::stoi(one(db, text)); }

}

TEST_CASE("Every committed transaction that wrote is a point (BR-L1)", "[sql][branches][history]")
{
    TempFile f("points");
    auto db = open_swmr(f);
    exec(db, "CREATE TABLE t (k int)");
    const int before = count_of(db, "SELECT count(*) FROM memoria_log");
    exec(db, "INSERT INTO t VALUES (1)");
    exec(db, "INSERT INTO t VALUES (2)");
    exec(db, "BEGIN");
    exec(db, "INSERT INTO t VALUES (3)");
    exec(db, "INSERT INTO t VALUES (4)");
    exec(db, "COMMIT");
    CHECK(count_of(db, "SELECT count(*) FROM memoria_log") == before + 3);
    // A read, a rolled back transaction: no point.
    exec(db, "SELECT * FROM t");
    exec(db, "BEGIN");
    exec(db, "INSERT INTO t VALUES (5)");
    exec(db, "ROLLBACK");
    CHECK(count_of(db, "SELECT count(*) FROM memoria_log") == before + 3);
    // The log is newest first, each one's parent the next; the head is memoria_snapshot().
    CHECK(one(db, "SELECT point FROM memoria_log LIMIT 1") == one(db, "SELECT memoria_snapshot()"));
    // Each one's parent is the next (the last's: none listed).
    CHECK(count_of(db, "SELECT count(*) FROM (SELECT parent, lead(point) OVER (ORDER BY point DESC) AS next "
                       "FROM memoria_log) x WHERE next IS NOT NULL AND parent IS DISTINCT FROM next") == 0);
    CHECK(count_of(db, "SELECT count(DISTINCT branch) FROM memoria_log") == 1);
    // G-R3: points order as numbers (as text, '9' came after '16').
    for (int i = 0; i < 12; i++) exec(db, "INSERT INTO t VALUES (100)");
    CHECK(one(db, "SELECT point FROM memoria_log ORDER BY point DESC LIMIT 1") == one(db, "SELECT memoria_snapshot()"));
    CHECK(count_of(db, "SELECT count(*) FROM (SELECT point, lag(point) OVER (ORDER BY point) AS prev FROM memoria_log) x "
                       "WHERE prev IS NOT NULL AND prev >= point") == 0);
    CHECK(count_of(db, "SELECT count(*) FROM memoria_log WHERE committed_at IS NULL OR committed_at > now()") == 0);
}

TEST_CASE("A point reads the same rows whatever is committed after (BR-L3)", "[sql][branches][history]")
{
    TempFile f("pinned");
    auto db = open_swmr(f);
    exec(db, "CREATE TABLE t (k int)");
    exec(db, "INSERT INTO t VALUES (1)");
    const auto p1 = one(db, "SELECT memoria_snapshot()");
    exec(db, "INSERT INTO t VALUES (2)");
    exec(db, "ALTER TABLE t ADD COLUMN v text DEFAULT 'x'");
    exec(db, "CREATE TABLE later (x int)");
    exec(db, "DELETE FROM t WHERE k = 1");

    auto at = db.at(p1);
    REQUIRE(at);
    CHECK(at->pinned());
    // Its catalog is the point's: no v, no table later.
    CHECK(rows(*at, "SELECT * FROM t") == V{"1"});
    CHECK(state_of(*at, "SELECT * FROM later") == "42P01");
    CHECK(one(*at, "SELECT memoria_snapshot()") == p1);
    // Read only.
    CHECK(state_of(*at, "INSERT INTO t VALUES (9)") == "25006");
    CHECK(state_of(*at, "CREATE TABLE z (x int)") == "25006");
    // The same again after more commits (BR-L3).
    exec(db, "INSERT INTO t VALUES (3)");
    CHECK(rows(*at, "SELECT * FROM t") == V{"1"});
    auto again = db.at(p1);
    REQUIRE(again);
    CHECK(rows(*again, "SELECT * FROM t") == V{"1"});
    // Its log starts at it.
    CHECK(one(*at, "SELECT point FROM memoria_log LIMIT 1") == p1);

    // A branch made at the point is written (BR-L4 at a point).
    exec(db, std::format("SELECT memoria_branch('fix', '{}')", p1));
    auto fix = db.branch("fix");
    REQUIRE(fix);
    CHECK(rows(*fix, "SELECT * FROM t") == V{"1"});
    exec(*fix, "INSERT INTO t VALUES (10)");
    CHECK(rows(*fix, "SELECT k FROM t ORDER BY k") == V{"1", "10"});
    // From a pinned session: at its point.
    exec(*at, "SELECT memoria_branch('fix2')");
    auto fix2 = db.branch("fix2");
    REQUIRE(fix2);
    CHECK(rows(*fix2, "SELECT * FROM t") == V{"1"});

    // At a time: the newest point at or before it.
    const auto t1 = one(db, std::format("SELECT committed_at FROM memoria_points WHERE point = '{}'", p1));
    auto by_time = db.at(t1);
    REQUIRE(by_time);
    CHECK(one(*by_time, "SELECT memoria_snapshot()") == p1);
    auto none = db.at("1999-01-01 00:00:00+00");
    REQUIRE(!none);
    CHECK(sqlstate(none.error()) == "22023");
    auto bad = db.at("nonsense");
    REQUIRE(!bad);
    CHECK(sqlstate(bad.error()) == "22023");
}

TEST_CASE("Points outlive a reopen; a reset branch goes back to a point", "[sql][branches][history]")
{
    TempFile f("reopen-points");
    std::string p1;
    {
        auto db = open_swmr(f);
        exec(db, "CREATE TABLE t (k int)");
        exec(db, "INSERT INTO t VALUES (1)");
        exec(db, "SELECT memoria_branch('b')");
        auto b = db.branch("b");
        REQUIRE(b);
        exec(*b, "INSERT INTO t VALUES (2)");
        p1 = one(*b, "SELECT memoria_snapshot()");
        exec(*b, "INSERT INTO t VALUES (3)");
        REQUIRE(b->close());
        REQUIRE(db.close());
    }
    auto db = open_swmr(f);
    auto at = db.at(p1);
    REQUIRE(at);
    CHECK(rows(*at, "SELECT k FROM t ORDER BY k") == V{"1", "2"});
    CHECK(count_of(db, std::format("SELECT count(*) FROM memoria_points WHERE point = '{}' AND branch = 'b'", p1)) == 1);
    CHECK(one(db, "SELECT head_time IS NOT NULL FROM memoria_branches WHERE name = 'b'") == "t");

    // Reset: refused in use, for main, then made again at p1.
    {
        auto b = db.branch("b");
        REQUIRE(b);
        CHECK(state_of(db, std::format("SELECT memoria_branch_reset('b', '{}')", p1)) == "55006");
    }
    CHECK(state_of(db, "SELECT memoria_branch_reset('main', 'b')") == "0A000");
    exec(db, std::format("SELECT memoria_branch_reset('b', '{}')", p1));
    CHECK(count_of(db, "SELECT count(*) FROM memoria_points WHERE branch LIKE E'\\x01%'") == 0);
    auto b = db.branch("b");
    REQUIRE(b);
    CHECK(rows(*b, "SELECT k FROM t ORDER BY k") == V{"1", "2"});
    exec(*b, "INSERT INTO t VALUES (4)");
    CHECK(rows(*b, "SELECT k FROM t ORDER BY k") == V{"1", "2", "4"});
}

TEST_CASE("Points past the retention are removed (BR-L5)", "[sql][branches][history]")
{
    TempFile f("retention");
    auto db = open_swmr(f);
    db.set_history_retention(std::chrono::seconds(1));
    exec(db, "CREATE TABLE t (k int)");
    exec(db, "INSERT INTO t VALUES (1)");
    const auto old = one(db, "SELECT memoria_snapshot()");
    exec(db, "INSERT INTO t VALUES (2)");
    REQUIRE(db.at(old));
    ::usleep(2'200'000);
    // A commit after the retention removes them (its writer); a later one's eviction frees them.
    exec(db, "INSERT INTO t VALUES (3)");
    exec(db, "INSERT INTO t VALUES (4)");
    auto gone = db.at(old);
    REQUIRE(!gone);
    CHECK(sqlstate(gone.error()) == "22023");
    // The heads stay; the young points too.
    CHECK(count_of(db, "SELECT count(*) FROM memoria_log") >= 2);
    CHECK(rows(db, "SELECT count(*) FROM t") == V{"4"});

    // No history: commits are not kept.
    db.set_history_retention(std::chrono::seconds(0));
    exec(db, "INSERT INTO t VALUES (5)");
    const auto p = one(db, "SELECT memoria_snapshot()");
    exec(db, "INSERT INTO t VALUES (6)");
    exec(db, "INSERT INTO t VALUES (7)");
    CHECK(count_of(db, std::format("SELECT count(*) FROM memoria_points WHERE point = '{}'", p)) == 0);
}

TEST_CASE("G-R1: a branch's functions in functions, procedures and writing statements", "[sql][branches][review]")
{
    TempFile f("g-r1");
    auto db = open_swmr(f);
    exec(db, "CREATE TABLE p (v text)");
    exec(db, "CREATE FUNCTION mk(n text) RETURNS int LANGUAGE sql AS $$ SELECT memoria_branch(n) $$");
    exec(db, "SELECT mk('g')");
    CHECK(rows(db, "SELECT name FROM memoria_branches ORDER BY name") == V{"g", "main"});
    // In a statement that writes: the store's writer is its transaction's
    // (was XX000 "A write transaction of this store is already running").
    CHECK(state_of(db, "INSERT INTO p SELECT 'z' || memoria_branch('j')") == "25001");
    exec(db, "CREATE PROCEDURE pr() LANGUAGE plpgsql AS $$ BEGIN PERFORM memoria_branch('h'); END $$");
    CHECK(state_of(db, "CALL pr()") == "25001");
    CHECK(state_of(db, "DO $$ BEGIN PERFORM memoria_branch_delete('g'); END $$") == "25001");
    CHECK(rows(db, "SELECT name FROM memoria_branches ORDER BY name") == V{"g", "main"});
    CHECK(rows(db, "SELECT count(*) FROM p") == V{"0"});
}

TEST_CASE("G-R5: a reset a crash broke off is finished at the open", "[sql][branches][review]")
{
    TempFile f("g-r5");
    {
        auto db = open_swmr(f);
        exec(db, "CREATE TABLE t (k int)");
        exec(db, "INSERT INTO t VALUES (1)");
        exec(db, "SELECT memoria_branch('b')");
        exec(db, "SELECT memoria_branch('c')");
        auto b = db.branch("b");
        REQUIRE(b);
        exec(*b, "INSERT INTO t VALUES (2)");
    }
    // A reset's first two commits as a crash leaves them: its holding branch
    // made at b's head, b removed; and a holding branch beside c (the crash
    // after c was made again).
    {
        auto st = open_lite_swmr_store(U8String(f.path.string()));
        for (const char* src: {"b", "c"}) {
            auto w = store::internal::branch_from(*st, U8StringView(src), U8StringView(std::string("\x01reset ") + src));
            store::internal::commit(w, ConsistencyPoint::YES);
        }
        auto w = store::internal::begin(*st, U8StringView("main"));
        w->remove_branch(U8StringView("b"));
        store::internal::commit(w, ConsistencyPoint::YES);
        st->close();
    }
    auto db = open_swmr(f);
    // Was: b gone and the holding branches left for ever (no user can name them).
    CHECK(rows(db, "SELECT name FROM memoria_branches ORDER BY name") == V{"b", "c", "main"});
    CHECK(count_of(db, "SELECT count(*) FROM memoria_points WHERE branch LIKE E'\\x01%'") == 0);
    auto b = db.branch("b");
    REQUIRE(b);
    CHECK(rows(*b, "SELECT k FROM t ORDER BY k") == V{"1", "2"});
}

TEST_CASE("A database of branches on a raw partition: made, reopened", "[sql][branches][partition]")
{
    const auto dev = tests::test_partition();
    if (dev.empty()) SKIP("no MEMORIA_TEST_PARTITION");
    tests::PartitionLease lease;
    {
        // No store on it: its first blocks discarded (no writes).
        const int fd = ::open(dev.c_str(), O_RDWR | O_CLOEXEC);
        REQUIRE(fd >= 0);
        uint64_t range[2] = {0, 16u << 20};
        REQUIRE(::ioctl(fd, BLKDISCARD, &range) == 0);
        ::close(fd);
    }
    {
        // Was: "cannot get file size" (a block device has none).
        auto db = Database::open(dev, StoreKind::swmr);
        REQUIRE(db);
        exec(*db, "CREATE TABLE t (k int)");
        exec(*db, "INSERT INTO t VALUES (1)");
        exec(*db, "SELECT memoria_branch('b')");
    }
    auto db = Database::open(dev, StoreKind::swmr);
    REQUIRE(db);
    CHECK(rows(*db, "SELECT k FROM t") == V{"1"});
    CHECK(rows(*db, "SELECT name FROM memoria_branches ORDER BY name") == V{"b", "main"});
}
