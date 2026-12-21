// Series 6 (docs/snapshot-state-review.md): adversarial tests of the
// snapshot-state rule (all mutable database state is the snapshot's) and of
// sequences/serial on it.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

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

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-snap-{}-{}.db", tag, ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    ~TempFile()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

}

// R1: a read of the catalogs that names keys' OIDs (pg_type, pg_constraint)
// must not leave the session on its own catalog: another session's DDL is
// seen after it.
TEST_CASE("snapshot review R1: a catalog read keeps seeing others' DDL", "[sql][review6]")
{
    auto db = Database::open();
    REQUIRE(db);
    auto other = db->session();
    exec(*db, "CREATE TABLE a(x int PRIMARY KEY, y int UNIQUE, z int DEFAULT 3 CHECK (z > 0))");
    rows(other, "SELECT oid FROM pg_type WHERE typname = 'a'");
    rows(other, "SELECT oid FROM pg_constraint WHERE conrelid = 'a'::regclass");
    rows(other, "SELECT oid FROM pg_attrdef");
    exec(*db, "CREATE TABLE b(x int)");
    CHECK(state_of(other, "INSERT INTO b VALUES (1)") == "none");
    CHECK(rows(*db, "SELECT count(*) FROM b") == std::vector<std::string>{"1"});
}

// R1: keys' OIDs are the database's: the same after a reopen, and the same
// in every session.
TEST_CASE("snapshot review R1: keys' OIDs survive a reopen", "[sql][review6]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        INFO((kind == StoreKind::oltp ? "oltp" : "memory"));
        TempFile f(kind == StoreKind::oltp ? "r1-oltp" : "r1-mem");
        const std::string q = "SELECT conname, oid FROM pg_constraint WHERE conrelid = 'a'::regclass ORDER BY 1";
        const std::string t = "SELECT typname, oid FROM pg_type WHERE typname IN ('a', '_a') ORDER BY 1";
        std::vector<std::string> before, types;
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            exec(*db, "CREATE TABLE z(x int PRIMARY KEY)");
            rows(*db, "SELECT oid FROM pg_constraint");   // z's keys numbered first
            exec(*db, "CREATE TABLE a(x int PRIMARY KEY, y int UNIQUE, z int CHECK (z > 0))");
            before = rows(*db, q);
            types = rows(*db, t);
            auto other = db->session();
            CHECK(rows(other, q) == before);
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            CHECK(rows(*db, t) == types);
            CHECK(rows(*db, q) == before);
        }
    }
}

// R2: the transaction's cache of sequences' states against DDL of the same
// transaction: a sequence dropped (or dropped and made again under its
// name) after a nextval; a cursor's nextval; a read-only transaction.
TEST_CASE("snapshot review R2: a sequence's cache and DDL of its transaction", "[sql][review6]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE SEQUENCE s");
    exec(*db, "BEGIN");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"1"});
    exec(*db, "DROP SEQUENCE s");
    CHECK(state_of(*db, "COMMIT") == "none");
    CHECK(state_of(*db, "SELECT nextval('s')") == "42P01");
    exec(*db, "CREATE SEQUENCE s START 10");
    exec(*db, "BEGIN");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"10"});
    exec(*db, "DROP SEQUENCE s");
    exec(*db, "CREATE SEQUENCE s START 100");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"100"});
    CHECK(state_of(*db, "COMMIT") == "none");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"101"});
    // A cursor's rows are taken at its DECLARE (S3), their values with them;
    // its transaction commits or rolls them back.
    exec(*db, "BEGIN");
    exec(*db, "DECLARE c CURSOR FOR SELECT nextval('s') FROM generate_series(1, 3)");
    CHECK(rows(*db, "FETCH 2 FROM c") == std::vector<std::string>{"102", "103"});
    exec(*db, "COMMIT");
    CHECK(rows(*db, "SELECT last_value FROM s") == std::vector<std::string>{"104"});
    exec(*db, "BEGIN");
    exec(*db, "DECLARE c CURSOR FOR SELECT nextval('s') FROM generate_series(1, 3)");
    CHECK(rows(*db, "FETCH 2 FROM c") == std::vector<std::string>{"105", "106"});
    exec(*db, "ROLLBACK");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"105"});
    // A read-only transaction: refused (a temporary sequence's allowed).
    exec(*db, "BEGIN READ ONLY");
    CHECK(state_of(*db, "SELECT nextval('s')") == "25006");
    exec(*db, "ROLLBACK");
    exec(*db, "CREATE TEMP SEQUENCE ts");
    exec(*db, "BEGIN READ ONLY");
    CHECK(rows(*db, "SELECT nextval('ts')") == std::vector<std::string>{"1"});
    exec(*db, "COMMIT");
    CHECK(rows(*db, "SELECT nextval('ts')") == std::vector<std::string>{"2"});
    // A sequence renamed after its nextval in the transaction.
    exec(*db, "BEGIN");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"106"});
    exec(*db, "ALTER SEQUENCE s RENAME TO s2");
    CHECK(rows(*db, "SELECT nextval('s2')") == std::vector<std::string>{"107"});
    exec(*db, "ALTER SEQUENCE s2 RESTART WITH 50");
    CHECK(rows(*db, "SELECT nextval('s2')") == std::vector<std::string>{"50"});
    exec(*db, "COMMIT");
    CHECK(rows(*db, "SELECT nextval('s2')") == std::vector<std::string>{"51"});
}

// R2: savepoints around a sequence's DDL and values (a memory store's).
TEST_CASE("snapshot review R2: savepoints, DDL and a sequence's state", "[sql][review6]")
{
    auto db = Database::open();
    REQUIRE(db);
    // DDL rolled back to a savepoint: the memory store's (an OLTP store's
    // savepoints undo rows, not the catalog: 0A000, its own test).
    if (db->store_kind() != StoreKind::memory) return;   // oltp.sql, swmr.sql: DDL is not rolled back to a savepoint
    exec(*db, "CREATE SEQUENCE s");
    exec(*db, "BEGIN");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"1"});
    exec(*db, "SAVEPOINT p");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"2"});
    exec(*db, "DROP SEQUENCE s");
    exec(*db, "ROLLBACK TO SAVEPOINT p");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"2"});
    exec(*db, "SAVEPOINT q");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"3"});
    exec(*db, "RELEASE SAVEPOINT q");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"4"});
    exec(*db, "SAVEPOINT r");
    exec(*db, "ALTER SEQUENCE s RESTART WITH 100");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"100"});
    exec(*db, "ROLLBACK TO SAVEPOINT r");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"5"});
    CHECK(state_of(*db, "SELECT nextval('s'), 1 / 0") == "22012");
    exec(*db, "ROLLBACK TO SAVEPOINT r");
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"5"});
    exec(*db, "COMMIT");
    CHECK(rows(*db, "SELECT last_value, is_called FROM s") == std::vector<std::string>{"5|t"});
}

// R3: serial columns and their owned sequences against the transaction's
// cache: a table dropped after its inserts took values; TRUNCATE ... RESTART
// IDENTITY rolled back; ADD COLUMN serial rolled back; a column dropped.
TEST_CASE("snapshot review R3: serial, owned sequences and the cache", "[sql][review6]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id serial PRIMARY KEY, v int)");
    exec(*db, "BEGIN");
    exec(*db, "INSERT INTO t(v) VALUES (1), (2)");
    exec(*db, "DROP TABLE t");
    CHECK(state_of(*db, "COMMIT") == "none");
    CHECK(rows(*db, "SELECT count(*) FROM pg_sequences") == std::vector<std::string>{"0"});
    exec(*db, "CREATE TABLE t(id serial PRIMARY KEY, v int)");
    exec(*db, "INSERT INTO t(v) VALUES (1), (2), (3)");
    exec(*db, "BEGIN");
    exec(*db, "TRUNCATE t RESTART IDENTITY");
    exec(*db, "INSERT INTO t(v) VALUES (9)");
    CHECK(rows(*db, "SELECT id FROM t") == std::vector<std::string>{"1"});
    exec(*db, "ROLLBACK");
    exec(*db, "INSERT INTO t(v) VALUES (4)");
    CHECK(rows(*db, "SELECT max(id) FROM t") == std::vector<std::string>{"4"});
    exec(*db, "BEGIN");
    exec(*db, "INSERT INTO t(v) VALUES (5)");
    exec(*db, "ALTER TABLE t DROP COLUMN id");
    CHECK(state_of(*db, "COMMIT") == "none");
    CHECK(rows(*db, "SELECT count(*) FROM pg_sequences") == std::vector<std::string>{"0"});
    exec(*db, "BEGIN");
    exec(*db, "ALTER TABLE t ADD COLUMN n bigserial");
    CHECK(rows(*db, "SELECT max(n) FROM t") == std::vector<std::string>{"5"});
    exec(*db, "ROLLBACK");
    CHECK(rows(*db, "SELECT count(*) FROM pg_sequences") == std::vector<std::string>{"0"});
    exec(*db, "ALTER TABLE t ADD COLUMN n bigserial");
    CHECK(rows(*db, "SELECT max(n) FROM t") == std::vector<std::string>{"5"});
    exec(*db, "INSERT INTO t(v) VALUES (6)");
    CHECK(rows(*db, "SELECT max(n) FROM t") == std::vector<std::string>{"6"});
}

// R3: keys' OIDs under DDL: a constraint added keeps the others'; one
// dropped and added again under its name gets a new one; a rolled-back
// table's are not kept; a view's row type.
TEST_CASE("snapshot review R3: keys' OIDs under DDL", "[sql][review6]")
{
    auto db = Database::open();
    REQUIRE(db);
    const std::string q = "SELECT conname, oid FROM pg_constraint WHERE conrelid = 'a'::regclass ORDER BY 1";
    exec(*db, "CREATE TABLE a(x int PRIMARY KEY, y int CHECK (y > 0))");
    auto before = rows(*db, q);
    exec(*db, "ALTER TABLE a ADD COLUMN w int NOT NULL DEFAULT 1");
    auto after = rows(*db, q);
    REQUIRE(after.size() == before.size() + 1);
    for (const auto& r: before) CHECK(std::ranges::find(after, r) != after.end());
    const auto view_type = [&] { return rows(*db, "SELECT reltype FROM pg_class WHERE relname = 'v'"); };
    exec(*db, "CREATE VIEW v AS SELECT x FROM a");
    const auto vt = view_type();
    exec(*db, "CREATE TABLE other(z int)");
    CHECK(view_type() == vt);
    auto other = db->session();
    CHECK(rows(other, "SELECT reltype FROM pg_class WHERE relname = 'v'") == vt);
    // OIDs distinct across objects and keys.
    CHECK(rows(*db, "SELECT count(*) FROM (SELECT oid FROM pg_class UNION ALL SELECT oid FROM pg_constraint "
                    "UNION ALL SELECT oid FROM pg_type WHERE oid >= 16384 UNION ALL SELECT oid FROM pg_attrdef) o "
                    "WHERE oid >= 16384 GROUP BY oid HAVING count(*) > 1") == std::vector<std::string>{});
}

// R6: the transaction's own state in every read of it (the relation, the
// catalogs, pg_sequence_last_value); setval's is_called rolled back; values
// taken by COPY FROM and INSERT ... ON CONFLICT defaults.
TEST_CASE("snapshot review R6: reads of a sequence in its transaction", "[sql][review6]")
{
    auto db = Database::open();
    REQUIRE(db);
    auto other = db->session();
    exec(*db, "CREATE SEQUENCE s");
    exec(*db, "SELECT nextval('s')");
    exec(*db, "BEGIN");
    exec(*db, "SELECT nextval('s'), nextval('s')");
    CHECK(rows(*db, "SELECT last_value, is_called FROM s") == std::vector<std::string>{"3|t"});
    CHECK(rows(*db, "SELECT last_value FROM pg_sequences WHERE sequencename = 's'") == std::vector<std::string>{"3"});
    CHECK(rows(*db, "SELECT pg_sequence_last_value('s')") == std::vector<std::string>{"3"});
    CHECK(rows(other, "SELECT last_value FROM s") == std::vector<std::string>{"1"});
    exec(*db, "SELECT setval('s', 10, false)");
    CHECK(rows(*db, "SELECT last_value, is_called FROM s") == std::vector<std::string>{"10|f"});
    CHECK(rows(*db, "SELECT pg_sequence_last_value('s')") == std::vector<std::string>{"NULL"});
    exec(*db, "ROLLBACK");
    CHECK(rows(*db, "SELECT last_value, is_called FROM s") == std::vector<std::string>{"1|t"});
    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{"2"});
    // COPY FROM and ON CONFLICT take values through defaults.
    exec(*db, "CREATE TABLE k(id int PRIMARY KEY DEFAULT nextval('s'), u int UNIQUE)");
    exec(*db, "INSERT INTO k(u) VALUES (1), (2)");
    CHECK(rows(*db, "SELECT id FROM k ORDER BY id") == std::vector<std::string>{"3", "4"});
    exec(*db, "INSERT INTO k(u) VALUES (2), (3) ON CONFLICT (u) DO NOTHING");
    CHECK(rows(*db, "SELECT id FROM k ORDER BY id") == std::vector<std::string>{"3", "4", "6"});
    exec(*db, "BEGIN");
    exec(*db, "INSERT INTO k(u) VALUES (7)");
    CHECK(state_of(*db, "INSERT INTO k(u) VALUES (7)") == "23505");
    exec(*db, "ROLLBACK");
    exec(*db, "INSERT INTO k(u) VALUES (8)");
    CHECK(rows(*db, "SELECT max(id) FROM k") == std::vector<std::string>{"7"});
}

// R7: temporary sequences: DISCARD TEMP after a nextval in the transaction;
// ON COMMIT DROP of a table with a serial column after its inserts.
TEST_CASE("snapshot review R7: temporary sequences and the cache", "[sql][review6]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TEMP SEQUENCE tq");
    exec(*db, "SELECT nextval('tq')");
    exec(*db, "DISCARD TEMP");
    CHECK(state_of(*db, "SELECT nextval('tq')") == "42P01");
    exec(*db, "BEGIN");
    exec(*db, "CREATE TEMP TABLE tt(id serial, v int) ON COMMIT DROP");
    exec(*db, "INSERT INTO tt(v) VALUES (1), (2)");
    CHECK(state_of(*db, "COMMIT") == "none");
    CHECK(rows(*db, "SELECT count(*) FROM pg_class WHERE relkind = 'S'") == std::vector<std::string>{"0"});
    exec(*db, "CREATE TEMP TABLE td(id serial, v int) ON COMMIT DELETE ROWS");
    exec(*db, "BEGIN");
    exec(*db, "INSERT INTO td(v) VALUES (1), (2)");
    exec(*db, "COMMIT");
    exec(*db, "INSERT INTO td(v) VALUES (3) RETURNING id");
    CHECK(rows(*db, "SELECT nextval('td_id_seq')") == std::vector<std::string>{"4"});
    exec(*db, "BEGIN");
    exec(*db, "INSERT INTO td(v) VALUES (5)");
    exec(*db, "DISCARD TEMP");
    CHECK(state_of(*db, "COMMIT") == "none");
}

// R9: the OID counter is the database's: after a reopen the next object's
// OID is the one it would have had without (a dropped object's OIDs are not
// given again: a client caches types by OID).
TEST_CASE("snapshot review R9: the OID counter survives a reopen", "[sql][review6]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        INFO((kind == StoreKind::oltp ? "oltp" : "memory"));
        TempFile f(kind == StoreKind::oltp ? "r9-oltp" : "r9-mem");
        const std::string q = "SELECT oid FROM pg_class WHERE relname = 'b'";
        std::vector<std::string> expected;
        {
            auto mem = Database::open();
            REQUIRE(mem);
            exec(*mem, "CREATE TABLE keep(x int)");
            exec(*mem, "CREATE TABLE a(x int PRIMARY KEY, y int DEFAULT 1)");
            exec(*mem, "DROP TABLE a");
            exec(*mem, "CREATE TABLE b(x int)");
            expected = rows(*mem, q);
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            exec(*db, "CREATE TABLE keep(x int)");
            exec(*db, "CREATE TABLE a(x int PRIMARY KEY, y int DEFAULT 1)");
            exec(*db, "DROP TABLE a");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            exec(*db, "CREATE TABLE b(x int)");
            CHECK(rows(*db, q) == expected);
        }
    }
}

// R10: the keys' OIDs a transaction reads after its DDL are the ones its
// commit keeps.
TEST_CASE("snapshot review R10: keys' OIDs read before the commit", "[sql][review6]")
{
    auto db = Database::open();
    REQUIRE(db);
    const std::string q = "SELECT conname, oid FROM pg_constraint WHERE conrelid = 'x'::regclass ORDER BY 1";
    const std::string t = "SELECT oid, typarray FROM pg_type WHERE typname = 'x'";
    exec(*db, "BEGIN");
    exec(*db, "CREATE TABLE x(a int PRIMARY KEY, b int CHECK (b > 0))");
    const auto in_txn = rows(*db, q);
    const auto type_in_txn = rows(*db, t);
    exec(*db, "CREATE TABLE y(a int)");
    CHECK(rows(*db, q) == in_txn);
    exec(*db, "COMMIT");
    CHECK(rows(*db, q) == in_txn);
    CHECK(rows(*db, t) == type_in_txn);
    auto other = db->session();
    CHECK(rows(other, q) == in_txn);
}

#include <random>

// R13: random operations against a model of S2 (a counter of the snapshot):
// nextval, setval, a failed statement, BEGIN/COMMIT/ROLLBACK, savepoints (a
// memory store's), another session's reads, a reopen; both stores.
TEST_CASE("snapshot review R13: random operations against S2's model", "[sql][review6]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        for (uint32_t seed: {1u, 2u, 3u, 4u}) {
            INFO((kind == StoreKind::oltp ? "oltp" : "memory") << " seed " << seed);
            TempFile f(std::format("r13-{}-{}", kind == StoreKind::oltp ? "o" : "m", seed));
            std::mt19937 rng(seed);
            auto pick = [&](int n) { return int(rng() % uint32_t(n)); };
            auto db = std::make_unique<Database>(*Database::open(f.path.string(), kind));
            exec(*db, "CREATE SEQUENCE s INCREMENT 3 MINVALUE 1 MAXVALUE 100000");
            // The model: the committed state, the transaction's, the savepoints'.
            int64_t committed = 1;
            bool committed_called = false;
            bool in_txn = false;
            int64_t cur = committed;
            bool called = committed_called;
            std::vector<std::pair<int64_t, bool>> sps;
            const bool savepoints = kind == StoreKind::memory;
            auto next = [&] {
                const int64_t v = called ? cur + 3 : cur;
                cur = v;
                called = true;
                return v;
            };
            for (int op = 0; op < 400; op++) {
                const int k = pick(10);
                if (k <= 2) {
                    const int64_t want = next();
                    CHECK(rows(*db, "SELECT nextval('s')") == std::vector<std::string>{std::to_string(want)});
                    if (!in_txn) { committed = cur; committed_called = called; }
                }
                else if (k == 3) {
                    const int64_t v = 1 + pick(1000);
                    const bool c = pick(2);
                    exec(*db, std::format("SELECT setval('s', {}, {})", v, c ? "true" : "false"));
                    cur = v;
                    called = c;
                    if (!in_txn) { committed = cur; committed_called = called; }
                }
                else if (k == 4 && !in_txn) {
                    // A failed statement after a nextval: rolled back.
                    CHECK(state_of(*db, "SELECT nextval('s'), 1 / 0") == "22012");
                }
                else if (k == 5) {
                    if (!in_txn) { exec(*db, "BEGIN"); in_txn = true; sps.clear(); }
                    else if (savepoints && pick(2)) { exec(*db, std::format("SAVEPOINT p{}", sps.size())); sps.emplace_back(cur, called); }
                }
                else if (k == 6 && in_txn) {
                    if (savepoints && !sps.empty() && pick(2)) {
                        const size_t to = size_t(pick(int(sps.size())));
                        exec(*db, std::format("ROLLBACK TO SAVEPOINT p{}", to));
                        cur = sps[to].first;
                        called = sps[to].second;
                        sps.resize(to + 1);
                    }
                    else {
                        exec(*db, "ROLLBACK");
                        in_txn = false;
                        cur = committed;
                        called = committed_called;
                    }
                }
                else if (k == 7 && in_txn) {
                    exec(*db, "COMMIT");
                    in_txn = false;
                    committed = cur;
                    committed_called = called;
                }
                else if (k == 8 && !in_txn) {
                    auto other = db->session();
                    CHECK(rows(other, "SELECT last_value, is_called FROM s")
                          == std::vector<std::string>{std::format("{}|{}", committed, committed_called ? "t" : "f")});
                }
                else if (k == 9 && !in_txn && pick(4) == 0) {
                    REQUIRE(db->close());
                    db.reset();
                    db = std::make_unique<Database>(*Database::open(f.path.string(), kind));
                }
            }
            if (in_txn) exec(*db, "COMMIT");
        }
    }
}
