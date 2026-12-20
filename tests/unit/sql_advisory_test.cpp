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

// G13 (docs/sql-pg-gaps-design.md): advisory locks between sessions, their
// laws; EXPLAIN EXECUTE and CREATE TABLE AS EXECUTE.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>
#include <memoria/fibers/fiber.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

Database open_db()
{
    auto db = Database::open();
    REQUIRE(db);
    return std::move(*db);
}

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
}

std::string one(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(std::string(text) + ": " + to_string(st.error()));
    auto more = st->step();
    if (!more) FAIL(std::string(text) + ": " + to_string(more.error()));
    REQUIRE(*more);
    std::string line;
    for (size_t c = 0; c < st->column_count(); c++) line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
    return line;
}

std::string state_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    return r ? std::string("none") : sqlstate(r.error());
}

}

TEST_CASE("G13: an exclusive advisory hold excludes other sessions until released", "[sql][advisory]")
{
    auto db = open_db();
    auto other = db.session();
    CHECK(one(db, "SELECT pg_try_advisory_lock(10)") == "t");
    CHECK(one(other, "SELECT pg_try_advisory_lock(10), pg_try_advisory_lock_shared(10)") == "f|f");
    // A session's own holds never conflict; n locks need n unlocks.
    CHECK(one(db, "SELECT pg_try_advisory_lock(10), pg_try_advisory_lock_shared(10)") == "t|t");
    CHECK(one(db, "SELECT pg_advisory_unlock(10), pg_advisory_unlock_shared(10)") == "t|t");
    CHECK(one(other, "SELECT pg_try_advisory_lock(10)") == "f");
    CHECK(one(db, "SELECT pg_advisory_unlock(10), pg_advisory_unlock(10)") == "t|f");
    CHECK(one(other, "SELECT pg_try_advisory_lock(10)") == "t");
    // The bigint key and the (int4, int4) one are apart.
    CHECK(one(db, "SELECT pg_try_advisory_lock(0, 10)") == "t");
}

TEST_CASE("G13: shared advisory holds coexist, an exclusive one waits for them", "[sql][advisory]")
{
    auto db = open_db();
    auto other = db.session();
    CHECK(one(db, "SELECT pg_try_advisory_lock_shared(1, 2)") == "t");
    CHECK(one(other, "SELECT pg_try_advisory_lock_shared(1, 2), pg_try_advisory_lock(1, 2)") == "t|f");
    CHECK(one(db, "SELECT count(*), bool_and(granted), min(mode) FROM pg_locks WHERE locktype = 'advisory' AND objid = 2") == "2|t|ShareLock");
}

TEST_CASE("G13: a transaction's advisory lock is its writer (CC4), a session's hold ends with the session", "[sql][advisory]")
{
    auto db = open_db();
    auto other = db.session();
    exec(db, "CREATE TABLE w(x int)");
    // CC4 (docs/msqld-concurrency-design.md): pg_advisory_xact_lock and
    // pg_try_advisory_xact_lock take the branch's writer and hold no advisory
    // lock; another session's write waits for the transaction's end.
    for (const char* f: {"pg_advisory_xact_lock(3)", "pg_try_advisory_xact_lock(3)", "pg_advisory_xact_lock_shared(3)",
                         "pg_try_advisory_xact_lock_shared(3)"}) {
        INFO(f);
        exec(db, "BEGIN");
        if (std::string_view(f).starts_with("pg_try")) CHECK(one(db, std::string("SELECT ") + f) == "t");
        else exec(db, std::string("SELECT ") + f);
        CHECK(one(db, "SELECT count(*) FROM pg_locks WHERE locktype = 'advisory'") == "0");
        CHECK(one(other, "SELECT pg_try_advisory_lock(3), pg_advisory_unlock(3)") == "t|t");
        // A session of this thread: 40P01 at once (it would wait forever).
        CHECK(state_of(other, "INSERT INTO w VALUES (1)") == "40P01");
        exec(db, "COMMIT");
        CHECK(other.exec("INSERT INTO w VALUES (1)"));
    }
    // A READ ONLY transaction's takes nothing (no SQL locks in a transaction).
    exec(db, "BEGIN READ ONLY");
    CHECK(one(db, "SELECT pg_try_advisory_xact_lock(4)") == "t");
    exec(db, "SELECT pg_advisory_xact_lock(4)");
    CHECK(one(other, "SELECT pg_try_advisory_lock(4), pg_advisory_unlock(4)") == "t|t");
    CHECK(state_of(other, "INSERT INTO w VALUES (2)") == "none");
    exec(db, "COMMIT");
    // Outside a transaction block: the statement's writer, nothing held after.
    CHECK(one(db, "SELECT pg_try_advisory_xact_lock(5)") == "t");
    CHECK(one(db, "SELECT count(*) FROM pg_locks WHERE locktype = 'advisory'") == "0");
    // A session's holds: until it ends.
    {
        auto third = db.session();
        CHECK(one(third, "SELECT pg_try_advisory_lock(6)") == "t");
        CHECK(one(db, "SELECT pg_try_advisory_lock(6)") == "f");
    }
    CHECK(one(db, "SELECT pg_try_advisory_lock(6)") == "t");
    exec(db, "SELECT pg_advisory_unlock_all()");
    CHECK(one(db, "SELECT count(*) FROM pg_locks WHERE objid = 6") == "0");
}

TEST_CASE("G13: a wait ends when the hold goes; lock_timeout; a deadlock", "[sql][advisory]")
{
    auto db = open_db();
    auto other = db.session();
    exec(db, "SELECT pg_advisory_lock(20)");
    std::string got;
    fibers::fiber waiter([&] { got = one(other, "SELECT pg_advisory_lock(20) IS NOT NULL, pg_advisory_unlock(20)"); });
    // The waiter shows in pg_locks and pg_stat_activity before it gets the lock.
    for (int i = 0; i < 100 && one(db, "SELECT count(*) FROM pg_locks WHERE NOT granted") == "0"; i++) {
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(one(db, "SELECT count(*) FROM pg_locks WHERE NOT granted AND objid = 20 AND waitstart IS NOT NULL") == "1");
    CHECK(one(db, "SELECT count(*) FROM pg_stat_activity WHERE wait_event = 'advisory'") == "1");
    exec(db, "SELECT pg_advisory_unlock(20)");
    waiter.join();
    CHECK(got == "t|t");

    exec(db, "SELECT pg_advisory_lock(21)");
    exec(other, "SET lock_timeout = '30ms'");
    CHECK(state_of(other, "SELECT pg_advisory_lock(21)") == "55P03");
    CHECK(one(db, "SELECT count(*) FROM pg_locks WHERE NOT granted") == "0");

    // A cycle: the one that looks after deadlock_timeout fails, the other gets the key.
    exec(other, "SET lock_timeout = 0");
    exec(other, "SET deadlock_timeout = '20ms'");
    exec(db, "SET deadlock_timeout = '10s'");
    exec(other, "SELECT pg_advisory_lock(22)");
    std::string first;
    fibers::fiber a([&] { first = state_of(db, "SELECT pg_advisory_lock(22)"); });
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(20));
    CHECK(state_of(other, "SELECT pg_advisory_lock(21)") == "40P01");
    exec(other, "SELECT pg_advisory_unlock(22)");
    a.join();
    CHECK(first == "none");
}

TEST_CASE("G13: EXPLAIN EXECUTE, CREATE TABLE AS EXECUTE", "[sql][advisory]")
{
    auto db = open_db();
    exec(db, "PREPARE q(int) AS SELECT $1 + 1 AS x, 'a'::text AS y");
    CHECK(one(db, "EXPLAIN EXECUTE q(1)").starts_with("Project"));
    CHECK(state_of(db, "EXPLAIN EXECUTE q(1, 2)") == "42601");
    exec(db, "CREATE TABLE t AS EXECUTE q(41)");
    CHECK(one(db, "SELECT x, y FROM t") == "42|a");
    exec(db, "CREATE TABLE u (a) AS EXECUTE q(1) WITH NO DATA");
    CHECK(one(db, "SELECT count(*) FROM u") == "0");
    CHECK(one(db, "SELECT string_agg(attname, ',' ORDER BY attnum) FROM pg_attribute WHERE attrelid = 'u'::regclass AND attnum > 0") == "a,y");
    exec(db, "PREPARE w AS INSERT INTO t VALUES (1, 'b')");
    CHECK(state_of(db, "CREATE TABLE v AS EXECUTE w") == "42809");
    CHECK(state_of(db, "CREATE TABLE v AS EXECUTE nope") == "26000");
}
