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

// A session's store (docs/session-store-design.md): its laws SS-L1 and SS-L2,
// the savepoint refusal, the file's life.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <chrono>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

// The first row's first column, "no rows", or the error's SQL state.
std::string run(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) return "error " + sqlstate(st.error());
    auto more = st->step();
    if (!more) return "error " + sqlstate(more.error());
    if (!*more) return "no rows";
    return format(st->column(0)).value_or("NULL");
}

// The session stores' files of this process in `dir`.
int own_files(const std::string& dir)
{
    const std::string prefix = std::format("msql-session-{}-", ::getpid());
    int n = 0;
    for (const auto& e: std::filesystem::directory_iterator(dir)) {
        if (e.path().filename().string().starts_with(prefix)) n++;
    }
    return n;
}

std::string test_dir(const char* what)
{
    const char* t = std::getenv("TMPDIR");
    auto dir = std::format("{}/memoria-session-store-{}-{}", t && *t ? t : "/tmp", what, ::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

}

TEST_CASE("session store SS-L1: a temporary write waits for no other session's writer", "[sql][session-store]")
{
    auto a = Database::open();
    REQUIRE(a);
    auto b = a->session();
    REQUIRE(run(*a, "CREATE TABLE d(k int PRIMARY KEY)") == "no rows");
    REQUIRE(run(b, "CREATE TEMP TABLE t(k int PRIMARY KEY)") == "no rows");
    // a holds the database's writer; b, a session of the same thread, would
    // wait for it forever: 40P01 for the database's table, none for its own.
    REQUIRE(run(*a, "BEGIN") == "no rows");
    REQUIRE(run(*a, "INSERT INTO d VALUES (1)") == "no rows");
    CHECK(run(b, "INSERT INTO d VALUES (2)") == "error 40P01");
    CHECK(run(b, "INSERT INTO t VALUES (1), (2)") == "no rows");
    CHECK(run(b, "UPDATE t SET k = k + 10") == "no rows");
    CHECK(run(b, "CREATE TEMP TABLE t2 AS SELECT k FROM t") == "no rows");
    CHECK(run(b, "CREATE INDEX ON t2(k)") == "no rows");
    CHECK(run(b, "DROP TABLE t2") == "no rows");
    CHECK(run(b, "BEGIN") == "no rows");
    CHECK(run(b, "DELETE FROM t WHERE k = 11") == "no rows");
    CHECK(run(b, "COMMIT") == "no rows");
    REQUIRE(run(*a, "COMMIT") == "no rows");
    CHECK(run(b, "SELECT string_agg(k::text, ',') FROM t") == "12");
    CHECK(run(b, "SELECT count(*) FROM d") == "1");
    // Not another session's: its schema is not seen, its name is refused.
    const auto schema = run(b, "SELECT nspname FROM pg_namespace WHERE oid = pg_my_temp_schema()");
    REQUIRE(schema.starts_with("pg_temp_"));
    CHECK(run(*a, std::format("SELECT count(*) FROM pg_namespace WHERE nspname = '{}'", schema)) == "0");
    CHECK(run(*a, std::format("SELECT * FROM {}.t", schema)) == "error 0A000");
    CHECK(run(*a, "SELECT count(*) FROM pg_class WHERE relpersistence = 't'") == "0");
    CHECK(run(b, "SELECT count(*) FROM pg_class WHERE relpersistence = 't'") == "2");   // t, its key's index
}

TEST_CASE("session store SS-L2: commits and rollbacks of both stores", "[sql][session-store]")
{
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(run(*db, "CREATE TABLE d(k int)") == "no rows");
    REQUIRE(run(*db, "CREATE TEMP TABLE t(k int)") == "no rows");
    REQUIRE(run(*db, "BEGIN") == "no rows");
    REQUIRE(run(*db, "INSERT INTO d VALUES (1)") == "no rows");
    REQUIRE(run(*db, "INSERT INTO t VALUES (1)") == "no rows");
    REQUIRE(run(*db, "CREATE TEMP TABLE u(k int)") == "no rows");
    REQUIRE(run(*db, "ROLLBACK") == "no rows");
    CHECK(run(*db, "SELECT count(*) FROM d") == "0");
    CHECK(run(*db, "SELECT count(*) FROM t") == "0");
    CHECK(run(*db, "SELECT count(*) FROM u") == "error 42P01");
    REQUIRE(run(*db, "BEGIN") == "no rows");
    REQUIRE(run(*db, "INSERT INTO d VALUES (2)") == "no rows");
    REQUIRE(run(*db, "INSERT INTO t SELECT k * 10 FROM d") == "no rows");
    REQUIRE(run(*db, "COMMIT") == "no rows");
    CHECK(run(*db, "SELECT sum(d.k + t.k) FROM d, t") == "22");
    // A temporary-only transaction: the database's catalog is not changed.
    REQUIRE(run(*db, "BEGIN") == "no rows");
    REQUIRE(run(*db, "CREATE TEMP SEQUENCE s") == "no rows");
    REQUIRE(run(*db, "CREATE TEMP VIEW v AS SELECT k FROM t") == "no rows");
    REQUIRE(run(*db, "COMMIT") == "no rows");
    CHECK(run(*db, "SELECT k FROM v") == "20");
    CHECK(run(*db, "SELECT nextval('s')") == "1");
}

// T-R1 (docs/session-store-review.md): the session's first temporary relation
// made in a transaction rolled back, then made again. The catalog read again at
// the ROLLBACK had an OID counter the database's object did not keep, and the
// next temporary-only statement wrote the counter to a database it had no
// writer of ("The container is read-only").
TEST_CASE("session store T-R1: a temporary relation made again after a ROLLBACK", "[sql][session-store]")
{
    for (const char* kind: {"memory", "oltp"}) {
        CAPTURE(kind);
        const std::string dir = test_dir("t-r1");
        auto db = std::string(kind) == "oltp" ? Database::open(dir + "/db.mdb", StoreKind::oltp) : Database::open();
        REQUIRE(db);
        REQUIRE(run(*db, "BEGIN") == "no rows");
        REQUIRE(run(*db, "CREATE TEMP TABLE a(k int PRIMARY KEY)") == "no rows");
        REQUIRE(run(*db, "INSERT INTO a VALUES (1)") == "no rows");
        REQUIRE(run(*db, "ROLLBACK") == "no rows");
        CHECK(run(*db, "CREATE TEMP TABLE a(k int PRIMARY KEY)") == "no rows");
        CHECK(run(*db, "INSERT INTO a VALUES (2)") == "no rows");
        CHECK(run(*db, "SELECT k FROM a") == "2");
        // The database's catalog is written by its own statements still.
        CHECK(run(*db, "CREATE TABLE d(k int PRIMARY KEY)") == "no rows");
        CHECK(run(*db, "SELECT count(*) FROM pg_class WHERE relname IN ('a', 'd', 'a_pkey', 'd_pkey')") == "4");
        REQUIRE(db->close());
        std::filesystem::remove_all(dir);
    }
}

TEST_CASE("session store SS-L2: a READ ONLY transaction writes temporary tables", "[sql][session-store]")
{
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(run(*db, "CREATE TABLE d(k int)") == "no rows");
    REQUIRE(run(*db, "CREATE TEMP TABLE t(k int)") == "no rows");
    REQUIRE(run(*db, "BEGIN READ ONLY") == "no rows");
    CHECK(run(*db, "INSERT INTO t VALUES (1)") == "no rows");
    CHECK(run(*db, "UPDATE t SET k = 2") == "no rows");
    CHECK(run(*db, "INSERT INTO d VALUES (1)") == "error 25006");
    REQUIRE(run(*db, "ROLLBACK") == "no rows");
    REQUIRE(run(*db, "BEGIN READ ONLY") == "no rows");
    // DDL is refused, as PostgreSQL's (a utility statement in a read-only transaction).
    CHECK(run(*db, "CREATE TEMP TABLE u(k int)") == "error 25006");
    REQUIRE(run(*db, "ROLLBACK") == "no rows");
    REQUIRE(run(*db, "BEGIN READ ONLY") == "no rows");
    CHECK(run(*db, "DELETE FROM t") == "no rows");
    CHECK(run(*db, "INSERT INTO t VALUES (7)") == "no rows");
    REQUIRE(run(*db, "COMMIT") == "no rows");
    CHECK(run(*db, "SELECT k FROM t") == "7");
}

TEST_CASE("session store: ROLLBACK TO past a temporary write is refused", "[sql][session-store]")
{
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(run(*db, "CREATE TABLE d(k int)") == "no rows");
    REQUIRE(run(*db, "CREATE TEMP TABLE t(k int)") == "no rows");
    REQUIRE(run(*db, "BEGIN") == "no rows");
    REQUIRE(run(*db, "INSERT INTO t VALUES (1)") == "no rows");
    // An OLTP database's savepoint is its undo log (F4): the same.
    REQUIRE(run(*db, "SAVEPOINT a") == "no rows");
    REQUIRE(run(*db, "INSERT INTO d VALUES (1)") == "no rows");
    // No temporary write since a: the database's rolled back, t's row kept.
    CHECK(run(*db, "ROLLBACK TO a") == "no rows");
    CHECK(run(*db, "SELECT count(*) FROM d") == "0");
    CHECK(run(*db, "SELECT count(*) FROM t") == "1");
    REQUIRE(run(*db, "INSERT INTO t VALUES (2)") == "no rows");
    auto r = db->exec("ROLLBACK TO a");
    REQUIRE(!r);
    CHECK(sqlstate(r.error()) == "0A000");
    CHECK(to_string(r.error()).find("rolling back temporary relations to a savepoint is not supported") != std::string::npos);
    REQUIRE(run(*db, "ROLLBACK") == "no rows");
    CHECK(run(*db, "SELECT count(*) FROM t") == "0");
}

TEST_CASE("session store SS-L1: its file, removed at the session's end and after a crash", "[sql][session-store]")
{
    const auto dir = test_dir("files");
    Database::set_temp_dir(dir);
    {
        auto db = Database::open(dir + "/db.mdb");
        REQUIRE(db);
        REQUIRE(run(*db, "CREATE TABLE d(k int)") == "no rows");
        CHECK(own_files(dir) == 0);   // made at the first temporary relation
        REQUIRE(run(*db, "CREATE TEMP TABLE t(k int)") == "no rows");
        CHECK(own_files(dir) == 1);
        auto s = db->session();
        REQUIRE(run(s, "CREATE TEMP TABLE t(k int)") == "no rows");
        CHECK(own_files(dir) == 2);
        s.drop_session_store();
        CHECK(own_files(dir) == 1);
        CHECK(run(s, "SELECT count(*) FROM t") == "error 42P01");
        REQUIRE(db->close());
        CHECK(own_files(dir) == 0);
    }
    {
        // The database's file has no temporary relation.
        auto db = Database::open(dir + "/db.mdb");
        REQUIRE(db);
        CHECK(run(*db, "SELECT count(*) FROM pg_namespace WHERE nspname LIKE 'pg_temp%'") == "0");
        CHECK(run(*db, "SELECT count(*) FROM d") == "0");
    }
    // A dead process's file (pid 4194300 is past the usual pid_max): removed; a live one's kept.
    const auto dead = dir + "/msql-session-4194300-0.mma";
    const auto live = std::format("{}/msql-session-{}-99.mma", dir, ::getppid());
    std::ofstream(dead) << "x";
    std::ofstream(live) << "x";
    CHECK(Database::remove_dead_session_files(dir) == 1);
    CHECK(!std::filesystem::exists(dead));
    CHECK(std::filesystem::exists(live));
    {
        // T-R8 (docs/session-store-review.md): a store's file is flock()ed
        // while open. A locked file under a pid not alive here (a process of
        // another pid namespace) is kept; an unlocked one of a live pid older
        // than 10 s (a dead process's pid taken by another) is removed.
        const auto foreign = dir + "/msql-session-4194301-0.mma";
        std::ofstream(foreign) << "x";
        const int fd = ::open(foreign.c_str(), O_RDONLY);
        REQUIRE(fd >= 0);
        REQUIRE(::flock(fd, LOCK_SH) == 0);
        const auto old = std::filesystem::last_write_time(live) - std::chrono::minutes(5);
        std::filesystem::last_write_time(live, old);
        std::filesystem::last_write_time(foreign, old);
        CHECK(Database::remove_dead_session_files(dir) == 1);
        CHECK(std::filesystem::exists(foreign));
        CHECK(!std::filesystem::exists(live));
        ::close(fd);
        CHECK(Database::remove_dead_session_files(dir) == 1);
        CHECK(!std::filesystem::exists(foreign));
    }
    Database::set_temp_dir({});
    std::filesystem::remove_all(dir);
}

// T-R8 (docs/session-store-review.md): a crashed process's files are removed by
// the next process's first spill there too, not only by its first temporary
// relation (a process that only spilled left them, 234 MB after a sort killed).
TEST_CASE("session store T-R8: a crashed process's files removed at a spill", "[sql][session-store]")
{
    const auto dir = std::format("{}/t-r8-{}", Database::temp_dir(), ::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto dead = dir + "/msql-session-4194302-0.results.mma";
    std::ofstream(dead) << "x";
    Database::set_temp_dir(dir);
    {
        auto db = Database::open();
        REQUIRE(db);
        REQUIRE(db->exec("SET work_mem = '64kB'"));
        CHECK(run(*db, "SELECT count(*) FROM (SELECT md5(g::text) m FROM generate_series(1, 30000) g ORDER BY m OFFSET 0) x") == "30000");
        CHECK(db->spills_made() > 0);
        CHECK(!std::filesystem::exists(dead));
    }
    Database::set_temp_dir({});
    std::filesystem::remove_all(dir);
}
