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

// The laws of sequences (docs/sql-sequences-design.md, section 1): S1-S5, T1,
// W, D2, over a memory store and an OLTP store. The state is the snapshot's
// (S2: a rollback gives values back, unlike PostgreSQL). PostgreSQL's texts
// are tests/pgdiff/inputs/sequences.sql's.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>
#include <memoria/fibers/fiber.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <set>
#include <string>
#include <atomic>
#include <mutex>
#include <thread>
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

int64_t one(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(std::string(text) + ": " + to_string(st.error()));
    auto r = st->step();
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
    REQUIRE(*r);
    return st->column(0).i;
}

std::string state_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    return r ? "none" : sqlstate(r.error());
}

// A database file of the test's own under TMPDIR, removed at the end.
struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-seq-{}-{}.db", tag, ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    ~TempFile()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

Database open_kind(const TempFile& f, StoreKind kind)
{
    auto db = Database::open(f.path.string(), kind);
    REQUIRE(db);
    return std::move(*db);
}

void laws(Database& db)
{
    // Savepoints: both stores have them (an OLTP store's since F4); the
    // probe stays for a store without.
    exec(db, "BEGIN");
    const bool savepoints = bool(db.exec("SAVEPOINT probe"));
    exec(db, "ROLLBACK");
    // S1: distinct, increasing in call order, one session's after another's.
    exec(db, "CREATE SEQUENCE s");
    auto other = db.session();
    int64_t prev = 0;
    for (int i = 0; i < 100; i++) {
        const int64_t v = one(i % 2 ? db : other, "SELECT nextval('s')");
        CHECK(v > prev);
        prev = v;
    }
    // S2: the state is the snapshot's: a rollback (of a transaction, to a
    // savepoint, a failed statement) gives the values back.
    exec(db, "BEGIN");
    const int64_t in_txn = one(db, "SELECT nextval('s')");
    CHECK(in_txn == prev + 1);
    CHECK(one(db, "SELECT nextval('s')") == in_txn + 1);
    exec(db, "ROLLBACK");
    CHECK(one(db, "SELECT last_value FROM s") == prev);
    CHECK(one(db, "SELECT nextval('s')") == in_txn);
    CHECK(state_of(db, "SELECT nextval('s'), 1 / 0") == "22012");
    CHECK(one(db, "SELECT nextval('s')") == in_txn + 1);
    exec(db, "BEGIN");
    CHECK(one(db, "SELECT nextval('s')") == in_txn + 2);
    if (savepoints) {
        exec(db, "SAVEPOINT p");
        CHECK(one(db, "SELECT nextval('s')") == in_txn + 3);
        CHECK(one(db, "SELECT nextval('s')") == in_txn + 4);
        exec(db, "ROLLBACK TO SAVEPOINT p");
        CHECK(one(db, "SELECT last_value FROM s") == in_txn + 2);
    }
    CHECK(one(db, "SELECT nextval('s')") == in_txn + 3);
    exec(db, "COMMIT");
    // S3: the session's memory.
    CHECK(one(db, "SELECT currval('s')") == in_txn + 3);
    CHECK(one(other, "SELECT currval('s')") == prev - 1);   // i = 98 was its last
    CHECK(one(db, "SELECT lastval()") == in_txn + 3);
    exec(db, "DISCARD SEQUENCES");
    CHECK(state_of(db, "SELECT currval('s')") == "55000");
    CHECK(state_of(db, "SELECT lastval()") == "55000");
    // S4: assign.
    CHECK(one(db, "SELECT setval('s', 50)") == 50);
    CHECK(one(other, "SELECT nextval('s')") == 51);
    exec(db, "SELECT setval('s', 70, false)");
    CHECK(one(other, "SELECT nextval('s')") == 70);
    CHECK(state_of(db, "SELECT setval('s', 0)") == "22003");
    // S5: bounds, cycle.
    exec(db, "CREATE SEQUENCE b MAXVALUE 2");
    CHECK(one(db, "SELECT nextval('b')") == 1);
    CHECK(one(db, "SELECT nextval('b')") == 2);
    CHECK(state_of(db, "SELECT nextval('b')") == "2200H");
    CHECK(state_of(db, "SELECT nextval('b')") == "2200H");
    exec(db, "ALTER SEQUENCE b CYCLE");
    CHECK(one(db, "SELECT nextval('b')") == 1);
    exec(db, "CREATE SEQUENCE down INCREMENT -5 MINVALUE -12 MAXVALUE 0 CYCLE");
    CHECK(one(db, "SELECT nextval('down')") == 0);
    CHECK(one(db, "SELECT nextval('down')") == -5);
    CHECK(one(db, "SELECT nextval('down')") == -10);
    CHECK(one(db, "SELECT nextval('down')") == 0);
    // T1: definitions are the transaction's.
    exec(db, "BEGIN");
    exec(db, "ALTER SEQUENCE s INCREMENT 100");
    exec(db, "CREATE SEQUENCE t1");
    CHECK(state_of(other, "SELECT nextval('t1')") == "42P01");
    exec(db, "ROLLBACK");
    CHECK(state_of(db, "SELECT nextval('t1')") == "42P01");
    const int64_t before = one(db, "SELECT nextval('s')");
    CHECK(one(db, "SELECT nextval('s')") == before + 1);
    exec(db, "BEGIN");
    exec(db, "DROP SEQUENCE s");
    exec(db, "ROLLBACK");
    CHECK(one(db, "SELECT nextval('s')") == before + 2);
    // T1 with S2: an ALTER's transaction's later uses roll back with it.
    // W: nextval and setval take the writer; another session of this thread
    // would wait for it forever (40P01); its reads do not wait.
    exec(db, "CREATE SEQUENCE h");
    CHECK(one(db, "SELECT nextval('h')") == 1);
    exec(db, "BEGIN");
    exec(db, "ALTER SEQUENCE h INCREMENT 10");
    CHECK(one(db, "SELECT nextval('h')") == 11);
    CHECK(state_of(other, "SELECT nextval('h')") == "40P01");
    CHECK(state_of(other, "SELECT setval('h', 5)") == "40P01");
    CHECK(one(other, "SELECT last_value FROM h") == 1);
    exec(db, "ROLLBACK");
    CHECK(one(other, "SELECT nextval('h')") == 2);
    exec(db, "BEGIN");
    CHECK(one(db, "SELECT nextval('h')") == 3);
    CHECK(state_of(other, "SELECT nextval('h')") == "40P01");
    exec(db, "COMMIT");
    CHECK(one(other, "SELECT nextval('h')") == 4);
    exec(db, "BEGIN");
    exec(db, "ALTER SEQUENCE h RESTART WITH 100");
    exec(db, "COMMIT");
    CHECK(one(other, "SELECT nextval('h')") == 100);
    // A sequence made again under a RID a rolled-back one had starts anew.
    exec(db, "BEGIN");
    exec(db, "CREATE SEQUENCE again START 10");
    CHECK(one(db, "SELECT nextval('again')") == 10);
    exec(db, "ROLLBACK");
    exec(db, "CREATE SEQUENCE again START 20");
    CHECK(one(db, "SELECT nextval('again')") == 20);
}

}

TEST_CASE("sql sequences: laws S1-S5, T1, W (memory store)", "[sql][sequences]")
{
    auto db = Database::open();
    REQUIRE(db);
    laws(*db);
}

TEST_CASE("sql sequences: laws S1-S5, T1, W (OLTP store)", "[sql][sequences][oltp]")
{
    TempFile f("oltp-laws");
    auto db = open_kind(f, StoreKind::oltp);
    laws(db);
}

// Across threads: an OLTP store's sessions of other threads read the state
// a commit left (P3.2); their nextval is a write, refused there (0A000: a
// server runs it on the database's thread). Then S1 and W over fibers of its
// thread: writers one at a time, every value once, no gaps.
TEST_CASE("sql sequences: S1 across threads and fibers", "[sql][sequences][oltp]")
{
    constexpr int N = 8, K = 500;
    {
        TempFile f("oltp-threads");
        auto db = open_kind(f, StoreKind::oltp);
        exec(db, "CREATE SEQUENCE s");
        exec(db, "CREATE TABLE k(id bigint PRIMARY KEY)");
        std::mutex fm;
        std::string failure;
        std::atomic<int> running{N};
        std::vector<std::thread> ts;
        for (int i = 0; i < N; i++) {
            ts.emplace_back([&] {
                {
                    auto s = db.session();
                    auto fail = [&](std::string e) {
                        std::lock_guard lk(fm);
                        if (failure.empty()) failure = std::move(e);
                    };
                    if (auto r = s.exec("SELECT nextval('s')"); r || sqlstate(r.error()) != "0A000") fail("nextval on another thread");
                    int64_t seen = 0;
                    for (int k = 0; k < K; k++) {
                        auto st = s.prepare("SELECT CASE WHEN is_called THEN last_value ELSE 0 END, (SELECT count(*) FROM k) FROM s");
                        if (!st) { fail(to_string(st.error())); break; }
                        auto more = st->step();
                        if (!more || !*more) { fail(more ? "no row" : to_string(more.error())); break; }
                        // The snapshot's: the state and the rows committed with it.
                        const int64_t v = st->column(0).i, rows = st->column(1).i;
                        if (v < seen || v != rows) { fail(std::format("state {} after {}, rows {}", v, seen, rows)); break; }
                        seen = v;
                    }
                }
                Database::close_thread_reads();
                running--;
            });
        }
        int64_t inserted = 0;
        exec(db, "INSERT INTO k VALUES (nextval('s'))");
        inserted++;
        while (running.load()) {
            exec(db, "INSERT INTO k VALUES (nextval('s'))");
            inserted++;
        }
        for (auto& t: ts) t.join();
        INFO(failure);
        REQUIRE(failure.empty());
        CHECK(one(db, "SELECT count(*) FROM k") == inserted);
        CHECK(one(db, "SELECT max(id) FROM k") == inserted);
    }
    {
        TempFile f("oltp-fibers");
        auto db = open_kind(f, StoreKind::oltp);
        exec(db, "CREATE SEQUENCE s");
        exec(db, "CREATE TABLE k(id bigint PRIMARY KEY)");
        std::set<int64_t> all;
        std::vector<fibers::fiber> fs;
        for (int i = 0; i < N; i++) {
            fs.emplace_back([&, i] {
                auto s = db.session();
                for (int k = 0; k < K / 10; k++) {
                    // Reads and writes taking values, interleaved by the writer's waits.
                    if (i % 2) {
                        auto r = s.exec("INSERT INTO k VALUES (nextval('s'))");
                        if (!r) FAIL(to_string(r.error()));
                    }
                    else {
                        auto st = s.prepare("SELECT nextval('s')");
                        if (st && st->step()) all.insert(st->column(0).i);
                    }
                }
            });
        }
        for (auto& x: fs) x.join();
        CHECK(one(db, "SELECT count(*) FROM k") == N / 2 * (K / 10));
        CHECK(all.size() == size_t(N / 2 * (K / 10)));
        CHECK(one(db, "SELECT count(*) FROM k WHERE id IN (SELECT id FROM k)") == N / 2 * (K / 10));
        CHECK(one(db, "SELECT nextval('s')") == N * (K / 10) + 1);
        // No gaps: every value given went to a committed statement.
        std::set<int64_t> ids(all);
        auto st = db.prepare("SELECT id FROM k");
        REQUIRE(st);
        while (*st->step()) ids.insert(st->column(0).i);
        CHECK(ids.size() == size_t(N * (K / 10)));
        CHECK(*ids.rbegin() == N * (K / 10));
    }
}

// W: a session of another fiber waits for the transaction that took a value
// (it holds the writer), then takes the value its commit left; after its
// rollback, the value it had taken (S2).
TEST_CASE("sql sequences: a sequence's writer waited for (OLTP, fibers)", "[sql][sequences][oltp]")
{
    TempFile f("hold");
    auto db = open_kind(f, StoreKind::oltp);
    exec(db, "CREATE SEQUENCE h");
    CHECK(one(db, "SELECT nextval('h')") == 1);
    for (bool commit: {true, false}) {
        INFO((commit ? "commit" : "rollback"));
        std::vector<std::string> order;
        int64_t took = 0, got = 0;
        fibers::fiber holder([&] {
            auto s = db.session();
            exec(s, "BEGIN");
            took = one(s, "SELECT nextval('h')");
            order.push_back("took");
            for (int i = 0; i < 20; i++) fibers::this_fiber::sleep_for(std::chrono::milliseconds(1));
            order.push_back("end");
            exec(s, commit ? "COMMIT" : "ROLLBACK");
        });
        fibers::fiber waiter([&] {
            auto s = db.session();
            while (order.empty()) fibers::this_fiber::yield();
            got = one(s, "SELECT nextval('h')");
            order.push_back("got");
        });
        holder.join();
        waiter.join();
        CHECK(order == std::vector<std::string>{"took", "end", "got"});
        CHECK(got == (commit ? took + 1 : took));
    }
    // lock_timeout bounds the wait.
    std::vector<std::string> order{""};
    fibers::fiber again([&] {
        auto s = db.session();
        exec(s, "BEGIN");
        one(s, "SELECT nextval('h')");
        order.push_back("held");
        for (int i = 0; i < 100 && order.back() != "timed out"; i++) fibers::this_fiber::sleep_for(std::chrono::milliseconds(1));
        exec(s, "ROLLBACK");
    });
    fibers::fiber timed([&] {
        auto s = db.session();
        while (order.back() != "held") fibers::this_fiber::yield();
        exec(s, "SET lock_timeout = 20");
        CHECK(state_of(s, "SELECT nextval('h')") == "55P03");
        order.push_back("timed out");
    });
    again.join();
    timed.join();
    CHECK(one(db, "SELECT nextval('h')") == 5);   // 2, 3 committed; 4 given again, then 5 rolled back
}

// D2: a database reopened after a clean close goes on where its commits
// left it (a rolled-back value is given again).
TEST_CASE("sql sequences: D2, the state on reopen", "[sql][sequences]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        INFO((kind == StoreKind::oltp ? "oltp" : "memory"));
        TempFile f(kind == StoreKind::oltp ? "d2-oltp" : "d2-memory");
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE SEQUENCE s START 10 INCREMENT 5");
            exec(db, "CREATE TABLE k(id bigint)");
            exec(db, "INSERT INTO k VALUES (nextval('s'))");
            CHECK(one(db, "SELECT nextval('s')") == 15);
            exec(db, "BEGIN");
            CHECK(one(db, "SELECT nextval('s')") == 20);
            exec(db, "ROLLBACK");
            REQUIRE(db.close());
        }
        {
            auto db = open_kind(f, kind);
            CHECK(one(db, "SELECT nextval('s')") == 20);
            CHECK(one(db, "SELECT nextval('s')") == 25);
            exec(db, "SELECT setval('s', 100)");
            REQUIRE(db.close());
        }
        {
            auto db = open_kind(f, kind);
            CHECK(one(db, "SELECT nextval('s')") == 105);
            CHECK(one(db, "SELECT last_value FROM s") == 105);
        }
    }
}

// SQ2: serial over a reopen. The table's SQL says serial; its default is
// made again from the sequence's link, with the sequence's name now; a
// default dropped with its sequence (CASCADE) stays dropped; OWNED BY holds.
TEST_CASE("sql sequences: serial defaults over a reopen", "[sql][sequences]")
{
    auto text = [](Database& db, std::string_view q) {
        auto st = db.prepare(q);
        if (!st) FAIL(to_string(st.error()));
        auto r = st->step();
        if (!r || !*r) FAIL("no row");
        return format(st->column(0)).value_or("NULL");
    };
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        INFO((kind == StoreKind::oltp ? "oltp" : "memory"));
        TempFile f(kind == StoreKind::oltp ? "serial-oltp" : "serial-memory");
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE TABLE t(id serial PRIMARY KEY, v int)");
            exec(db, "CREATE TABLE u(id bigserial, k int DEFAULT nextval('t_id_seq'))");
            exec(db, "INSERT INTO t(v) VALUES (1), (2)");
            exec(db, "ALTER SEQUENCE t_id_seq RENAME TO t_ids");
            exec(db, "ALTER TABLE t RENAME COLUMN id TO ident");
            exec(db, "DROP SEQUENCE u_id_seq CASCADE");
            REQUIRE(db.close());
        }
        {
            auto db = open_kind(f, kind);
            CHECK(one(db, "INSERT INTO t(v) VALUES (3) RETURNING ident") == 3);
            CHECK(text(db, "SELECT column_default FROM information_schema.columns WHERE table_name = 't' AND column_name = 'ident'")
                  == "nextval('t_ids'::regclass)");
            CHECK(text(db, "SELECT pg_get_serial_sequence('t', 'ident')") == "public.t_ids");
            CHECK(text(db, "SELECT column_default FROM information_schema.columns WHERE table_name = 'u' AND column_name = 'id'") == "NULL");
            CHECK(one(db, "INSERT INTO u(id) VALUES (7) RETURNING k") == 4);
            CHECK(state_of(db, "DROP SEQUENCE t_ids") == "2BP01");
            // Its table's drop drops it: u's default depends on it.
            CHECK(state_of(db, "DROP TABLE t") == "2BP01");
            exec(db, "DROP TABLE t CASCADE");
            CHECK(one(db, "SELECT count(*) FROM pg_sequences") == 0);
            CHECK(text(db, "SELECT column_default FROM information_schema.columns WHERE table_name = 'u' AND column_name = 'k'") == "NULL");
        }
    }
}

// SQ3: identity over a reopen. The column's kind is the table's SQL (its
// CREATE, the ALTER COLUMN forms appended); its sequence an owned object
// marked identity; its default made again from the link, never shown. The
// options changed through ALTER COLUMN are the sequence's; a rolled-back
// DROP IDENTITY leaves both.
TEST_CASE("sql sequences: identity over a reopen", "[sql][sequences]")
{
    auto text = [](Database& db, std::string_view q) {
        auto st = db.prepare(q);
        if (!st) FAIL(to_string(st.error()));
        auto r = st->step();
        if (!r || !*r) FAIL("no row");
        return format(st->column(0)).value_or("NULL");
    };
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        INFO((kind == StoreKind::oltp ? "oltp" : "memory"));
        TempFile f(kind == StoreKind::oltp ? "identity-oltp" : "identity-memory");
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE TABLE t(id int GENERATED ALWAYS AS IDENTITY (START 10), v int)");
            exec(db, "CREATE TABLE u(id bigint NOT NULL, v int)");
            exec(db, "ALTER TABLE u ALTER COLUMN id ADD GENERATED BY DEFAULT AS IDENTITY (SEQUENCE NAME u_ids)");
            exec(db, "ALTER TABLE u ALTER COLUMN id SET GENERATED ALWAYS SET INCREMENT BY 5");
            exec(db, "CREATE TABLE w(id int GENERATED BY DEFAULT AS IDENTITY, v int)");
            exec(db, "INSERT INTO t(v) VALUES (1)");
            exec(db, "INSERT INTO u(v) VALUES (1)");
            exec(db, "BEGIN");
            exec(db, "ALTER TABLE t ALTER COLUMN id DROP IDENTITY");
            exec(db, "ROLLBACK");
            exec(db, "ALTER TABLE w ALTER COLUMN id DROP IDENTITY");
            exec(db, "ALTER TABLE t RENAME COLUMN id TO ident");
            REQUIRE(db.close());
        }
        {
            auto db = open_kind(f, kind);
            CHECK(one(db, "INSERT INTO t(v) VALUES (2) RETURNING ident") == 11);
            CHECK(state_of(db, "INSERT INTO t VALUES (1, 3)") == "428C9");
            CHECK(one(db, "INSERT INTO u(v) VALUES (2) RETURNING id") == 6);
            CHECK(state_of(db, "INSERT INTO u VALUES (1, 3)") == "428C9");
            CHECK(text(db, "SELECT string_agg(attname || ':' || attidentity || ':' || atthasdef, ',' ORDER BY attrelid::regclass::text) "
                           "FROM pg_attribute WHERE attrelid IN ('t'::regclass, 'u'::regclass, 'w'::regclass) AND attnum = 1")
                  == "ident:a:false,id:a:false,id::false");
            CHECK(one(db, "SELECT count(*) FROM pg_attrdef") == 0);
            CHECK(text(db, "SELECT pg_get_serial_sequence('u', 'id')") == "public.u_ids");
            CHECK(one(db, "SELECT count(*) FROM pg_sequences") == 2);
            CHECK(state_of(db, "DROP SEQUENCE u_ids") == "2BP01");
            CHECK(state_of(db, "ALTER SEQUENCE u_ids OWNED BY NONE") == "0A000");
            CHECK(text(db, "SELECT identity_increment FROM information_schema.columns WHERE table_name = 'u' AND column_name = 'id'") == "5");
            exec(db, "ALTER TABLE t ALTER COLUMN ident SET GENERATED BY DEFAULT RESTART WITH 100");
            REQUIRE(db.close());
        }
        {
            auto db = open_kind(f, kind);
            CHECK(one(db, "INSERT INTO t VALUES (1, 4) RETURNING ident") == 1);
            CHECK(one(db, "INSERT INTO t(v) VALUES (5) RETURNING ident") == 100);
            exec(db, "DROP TABLE t");
            exec(db, "ALTER TABLE u DROP COLUMN id");
            CHECK(one(db, "SELECT count(*) FROM pg_sequences") == 0);
        }
    }
}
