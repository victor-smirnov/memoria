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

// X2 (docs/sql-fts-extensions-design.md 8): pg_export_snapshot() and SET
// TRANSACTION SNAPSHOT.

#include <memoria/sql/database.hpp>

#include "read_context_pin_law.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <optional>
#include <random>
#include <string>
#include <vector>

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

// What a transaction reads: t's rows and versions, its columns, the side tables.
const std::string State =
    "SELECT format('%s rows, v %s..%s; columns %s; %s side', (SELECT count(*) FROM t), (SELECT min(v) FROM t), (SELECT max(v) FROM t),"
    " (SELECT string_agg(attname, ',' ORDER BY attnum) FROM pg_attribute WHERE attrelid = 't'::regclass AND attnum > 0 AND NOT attisdropped),"
    " (SELECT count(*) FROM pg_class WHERE relname LIKE 'side%'))";

std::filesystem::path db_path(StoreKind kind, const char* what)
{
    const char* dir = std::getenv("TMPDIR");
    return std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-x2-{}-{}-{}.db", what, int(kind), ::getpid());
}

}

TEST_CASE("sql export snapshot X2-L1: an imported snapshot reads what its exporter read", "[sql][export-snapshot][x2]")
{
    // The law: the database's thread commits (rows, columns, tables) while
    // sessions on it and on two other threads export their transactions'
    // snapshots and import the live exports in transactions of their own
    // (another thread's, the same thread's): an importer reads the
    // exporter's state, whatever was committed since; an export ended
    // (COMMIT, ROLLBACK) is 22023.
    for (auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        CAPTURE(int(kind));
        const auto path = db_path(kind, "law");
        std::error_code ec;
        std::filesystem::remove(path, ec);
        auto opened = kind == StoreKind::memory ? Database::open() : Database::open(path.string(), kind);
        REQUIRE(opened);
        std::optional<Database> home(std::move(*opened));
        REQUIRE(home->exec("CREATE TABLE t(k int PRIMARY KEY, v int); INSERT INTO t SELECT g, 0 FROM generate_series(1, 200) g"));

        // Sessions: 0, 1 on the database's thread; 2, 3 on thread A; 4 on thread B.
        test::ContextThread ta, tb;
        std::vector<std::optional<Database>> sessions(5);
        auto thread_of = [&](int s) -> test::ContextThread* { return s < 2 ? nullptr : s < 4 ? &ta : &tb; };
        auto on = [&](int s, auto&& f) {
            if (auto* t = thread_of(s)) {
                std::string out;
                const auto failure = t->run([&] { out = f(*sessions[size_t(s)]); });
                REQUIRE(failure.empty());
                return out;
            }
            return std::string(f(*sessions[size_t(s)]));
        };
        sessions[0].emplace(home->session());
        sessions[1].emplace(home->session());
        REQUIRE(ta.run([&] { sessions[2].emplace(home->session()); sessions[3].emplace(home->session()); }).empty());
        REQUIRE(tb.run([&] { sessions[4].emplace(home->session()); }).empty());

        struct Export {
            int session{};
            std::string id, state;
        };
        std::vector<Export> exports;   // one a session at most
        std::vector<std::string> ended;
        std::vector<bool> busy(5);     // in an exporting transaction
        std::mt19937_64 g(2026 + unsigned(kind));
        auto rnd = [&](int n) { return int(std::uniform_int_distribution<int>(0, n - 1)(g)); };
        int version = 0, columns = 0, sides = 0, imports = 0, remote = 0, older = 0;

        for (int step = 0; step < 120; step++) {
            CAPTURE(step);
            switch (rnd(6)) {
                case 0: case 1: {   // a commit on the database's thread
                    version++;
                    std::string sql = std::format("UPDATE t SET v = {}", version);
                    if (rnd(5) == 0) sql += std::format("; INSERT INTO t VALUES ({}, {})", 1000 + version, version);
                    if (rnd(8) == 0) sql += std::format("; ALTER TABLE t ADD COLUMN c{} int DEFAULT {}", ++columns, version);
                    if (rnd(8) == 0) sql += std::format("; CREATE TABLE side{} (x int)", ++sides);
                    REQUIRE(home->exec(sql));
                    break;
                }
                case 2: {   // an export
                    const int s = rnd(5);
                    if (busy[size_t(s)]) break;
                    Export e;
                    e.session = s;
                    const bool rr = rnd(2);
                    e.state = on(s, [&](Database& d) {
                        if (run(d, rr ? "BEGIN ISOLATION LEVEL REPEATABLE READ" : "BEGIN") != "no rows") return std::string("BEGIN failed");
                        return run(d, State);
                    });
                    e.id = on(s, [&](Database& d) { return run(d, "SELECT pg_export_snapshot()"); });
                    REQUIRE(!e.id.starts_with("error"));
                    busy[size_t(s)] = true;
                    exports.push_back(e);
                    break;
                }
                case 3:   // an export ended
                    if (!exports.empty()) {
                        const size_t i = size_t(rnd(int(exports.size())));
                        const auto e = exports[i];
                        // The exporter's state as it was, to its end.
                        CHECK(on(e.session, [&](Database& d) { return run(d, State); }) == e.state);
                        REQUIRE(on(e.session, [&](Database& d) { return run(d, rnd(2) ? "COMMIT" : "ROLLBACK"); }) == "no rows");
                        busy[size_t(e.session)] = false;
                        ended.push_back(e.id);
                        exports.erase(exports.begin() + ptrdiff_t(i));
                    }
                    break;
                default: {   // an import into a session not in a transaction
                    std::vector<int> free;
                    for (int s = 0; s < 5; s++) if (!busy[size_t(s)]) free.push_back(s);
                    if (free.empty() || (exports.empty() && ended.empty())) break;
                    const int s = free[size_t(rnd(int(free.size())))];
                    const bool dead = !ended.empty() && (exports.empty() || rnd(4) == 0);
                    const std::string id = dead ? ended[size_t(rnd(int(ended.size())))] : exports[size_t(rnd(int(exports.size())))].id;
                    const auto got = on(s, [&](Database& d) {
                        if (run(d, rnd(2) ? "BEGIN ISOLATION LEVEL REPEATABLE READ" : "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY") != "no rows") return std::string("BEGIN failed");
                        const auto r = run(d, std::format("SET TRANSACTION SNAPSHOT '{}'", id));
                        std::string out = r == "no rows" ? run(d, State) : r;
                        if (run(d, "COMMIT") != "no rows") out += " (COMMIT failed)";
                        return out;
                    });
                    if (dead) {
                        CHECK(got == "error 22023");
                        break;
                    }
                    const auto& e = *std::find_if(exports.begin(), exports.end(), [&](const Export& x) { return x.id == id; });
                    CHECK(got == e.state);
                    imports++;
                    if (thread_of(s) != thread_of(e.session)) remote++;
                    if (e.state != run(*home, State)) older++;
                    break;
                }
            }
        }
        // The law met its cases: imports across threads, of states older than the head.
        CHECK(imports > 10);
        CHECK(remote > 3);
        CHECK(older > 3);
        for (const auto& e: exports) {
            REQUIRE(on(e.session, [&](Database& d) { return run(d, "ROLLBACK"); }) == "no rows");
        }
        REQUIRE(ta.run([&] { sessions[2].reset(); sessions[3].reset(); Database::close_thread_reads(); }).empty());
        REQUIRE(tb.run([&] { sessions[4].reset(); Database::close_thread_reads(); }).empty());
        sessions[0].reset();
        sessions[1].reset();
        REQUIRE(home->close());
        home.reset();
        std::filesystem::remove(path, ec);
    }
}

TEST_CASE("sql export snapshot X2: the exporter's transaction, the importer's checks", "[sql][export-snapshot][x2]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        CAPTURE(int(kind));
        const auto path = db_path(kind, "checks");
        std::error_code ec;
        std::filesystem::remove(path, ec);
        auto opened = kind == StoreKind::memory ? Database::open() : Database::open(path.string(), kind);
        REQUIRE(opened);
        std::optional<Database> db(std::move(*opened));
        REQUIRE(db->exec("CREATE TABLE t(k int PRIMARY KEY, v int); INSERT INTO t VALUES (1, 10), (2, 20)"));
        std::optional<Database> b(db->session());

        // An exporter that wrote exports what it read before its write.
        REQUIRE(run(*db, "BEGIN") == "no rows");
        REQUIRE(run(*db, "SELECT sum(v) FROM t") == "30");
        REQUIRE(run(*db, "UPDATE t SET v = v + 100") == "no rows");
        const auto id = run(*db, "SELECT pg_export_snapshot()");
        REQUIRE(!id.starts_with("error"));
        REQUIRE(run(*b, "BEGIN ISOLATION LEVEL REPEATABLE READ") == "no rows");
        CHECK(run(*b, std::format("SET TRANSACTION SNAPSHOT '{}'", id)) == "no rows");
        CHECK(run(*b, "SELECT sum(v) FROM t") == "30");
        // Its modes fixed, a second import too (PostgreSQL's first snapshot).
        CHECK(run(*b, "SET TRANSACTION ISOLATION LEVEL SERIALIZABLE") == "error 25001");
        REQUIRE(run(*b, "ROLLBACK") == "no rows");
        REQUIRE(run(*b, "BEGIN ISOLATION LEVEL REPEATABLE READ") == "no rows");
        REQUIRE(run(*b, std::format("SET TRANSACTION SNAPSHOT '{}'", id)) == "no rows");
        CHECK(run(*b, std::format("SET TRANSACTION SNAPSHOT '{}'", id)) == "error 25001");
        REQUIRE(run(*b, "ROLLBACK") == "no rows");
        REQUIRE(run(*db, "COMMIT") == "no rows");
        CHECK(run(*b, "SELECT sum(v) FROM t") == "230");
        // Outside a block (the WARNING; the engine's default isolation is
        // SERIALIZABLE): the export is gone.
        CHECK(run(*b, std::format("SET TRANSACTION SNAPSHOT '{}'", id)) == "error 22023");
        REQUIRE(run(*b, "BEGIN ISOLATION LEVEL REPEATABLE READ") == "no rows");
        CHECK(run(*b, std::format("SET TRANSACTION SNAPSHOT '{}'", id)) == "error 22023");
        REQUIRE(run(*b, "ROLLBACK") == "no rows");

        // An import, then a write of the importer: written on the head.
        REQUIRE(run(*db, "BEGIN ISOLATION LEVEL REPEATABLE READ") == "no rows");
        REQUIRE(run(*db, "SELECT count(*) FROM t") == "2");
        const auto id2 = run(*db, "SELECT pg_export_snapshot()");
        REQUIRE(run(*b, "INSERT INTO t VALUES (3, 30)") == "no rows");
        REQUIRE(run(*b, "BEGIN ISOLATION LEVEL REPEATABLE READ") == "no rows");
        REQUIRE(run(*b, std::format("SET TRANSACTION SNAPSHOT '{}'", id2)) == "no rows");
        CHECK(run(*b, "SELECT count(*) FROM t") == "2");
        CHECK(run(*b, "INSERT INTO t VALUES (4, 40)") == "no rows");
        REQUIRE(run(*b, "COMMIT") == "no rows");
        CHECK(run(*b, "SELECT count(*) FROM t") == "4");
        CHECK(run(*db, "SELECT count(*) FROM t") == "2");   // the exporter's view, still
        REQUIRE(run(*db, "COMMIT") == "no rows");

        // The checks, PostgreSQL's.
        REQUIRE(run(*db, "BEGIN ISOLATION LEVEL REPEATABLE READ") == "no rows");
        const auto rr = run(*db, "SELECT pg_export_snapshot()");
        REQUIRE(run(*db, "SAVEPOINT s") == "no rows");
        CHECK(run(*db, "SELECT pg_export_snapshot()") == "error 0A000");   // a subtransaction
        REQUIRE(run(*db, "ROLLBACK TO s") == "no rows");
        REQUIRE(run(*b, "BEGIN ISOLATION LEVEL READ COMMITTED") == "no rows");
        CHECK(run(*b, std::format("SET TRANSACTION SNAPSHOT '{}'", rr)) == "error 0A000");
        REQUIRE(run(*b, "ROLLBACK") == "no rows");
        REQUIRE(run(*b, "BEGIN ISOLATION LEVEL SERIALIZABLE") == "no rows");
        CHECK(run(*b, std::format("SET TRANSACTION SNAPSHOT '{}'", rr)) == "error 0A000");   // not a serializable one's
        REQUIRE(run(*b, "ROLLBACK") == "no rows");
        REQUIRE(run(*b, "BEGIN ISOLATION LEVEL REPEATABLE READ") == "no rows");
        CHECK(run(*b, "SELECT 1") == "1");
        CHECK(run(*b, std::format("SET TRANSACTION SNAPSHOT '{}'", rr)) == "error 25001");   // after a query
        REQUIRE(run(*b, "ROLLBACK") == "no rows");
        REQUIRE(run(*b, "BEGIN ISOLATION LEVEL REPEATABLE READ") == "no rows");
        CHECK(run(*b, "SET TRANSACTION SNAPSHOT 'nosuch'") == "error 22023");
        REQUIRE(run(*b, "ROLLBACK") == "no rows");
        REQUIRE(run(*db, "COMMIT") == "no rows");
        REQUIRE(run(*db, "BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY") == "no rows");
        const auto ro = run(*db, "SELECT pg_export_snapshot()");
        REQUIRE(run(*b, "BEGIN ISOLATION LEVEL SERIALIZABLE") == "no rows");
        CHECK(run(*b, std::format("SET TRANSACTION SNAPSHOT '{}'", ro)) == "error 0A000");   // read only into read-write
        REQUIRE(run(*b, "ROLLBACK") == "no rows");
        REQUIRE(run(*b, "BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY") == "no rows");
        CHECK(run(*b, std::format("SET TRANSACTION SNAPSHOT '{}'", ro)) == "no rows");
        REQUIRE(run(*b, "ROLLBACK") == "no rows");
        // Another database's.
        auto other = Database::open();
        REQUIRE(other);
        REQUIRE(run(*other, "BEGIN ISOLATION LEVEL REPEATABLE READ") == "no rows");
        CHECK(run(*other, std::format("SET TRANSACTION SNAPSHOT '{}'", ro)) == "error 0A000");
        REQUIRE(run(*other, "ROLLBACK") == "no rows");
        REQUIRE(run(*db, "COMMIT") == "no rows");
        // Outside a transaction block: the statement's.
        const auto once = run(*db, "SELECT pg_export_snapshot()");
        REQUIRE(run(*b, "BEGIN ISOLATION LEVEL REPEATABLE READ") == "no rows");
        CHECK(run(*b, std::format("SET TRANSACTION SNAPSHOT '{}'", once)) == "error 22023");
        REQUIRE(run(*b, "ROLLBACK") == "no rows");
        // In a function: after its caller's query.
        REQUIRE(db->exec("CREATE FUNCTION imp(id text) RETURNS void LANGUAGE plpgsql AS $$ BEGIN EXECUTE format('SET TRANSACTION SNAPSHOT %L', id); END $$"));
        REQUIRE(run(*b, "BEGIN ISOLATION LEVEL REPEATABLE READ") == "no rows");
        CHECK(run(*b, "SELECT imp('0000-0001-1')") == "error 25001");
        REQUIRE(run(*b, "ROLLBACK") == "no rows");
        b.reset();
        REQUIRE(db->close());
        db.reset();
        std::filesystem::remove(path, ec);
    }
}
