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

// CL3 (docs/msqld-cluster-design.md): databases joined to a cluster's system
// database. The laws: a role made in one database's session is every joined
// database's (L1); a transaction that writes roles and rows has both or
// neither, a crash between its phases included (L2); a commit that newly
// refers to a role another session dropped fails (L3); a savepoint before a
// role statement can not be rolled back to.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>
#include <memoria/core/tools/uuid.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_get_random_seed.hpp>

#include <cstdlib>
#include <filesystem>
#include <map>
#include <format>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

namespace fs = std::filesystem;

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
}

std::vector<std::string> column(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(std::string(text) + ": " + to_string(st.error()));
    std::vector<std::string> r;
    while (true) {
        auto more = st->step();
        if (!more) FAIL(std::string(text) + ": " + to_string(more.error()));
        if (!*more) break;
        r.push_back(format(st->column(0)).value_or("NULL"));
    }
    return r;
}

std::string state_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    return r ? std::string("none") : sqlstate(r.error());
}

bool has_role(Database& db, std::string_view name)
{
    return !column(db, std::format("SELECT rolname FROM pg_roles WHERE rolname = '{}'", name)).empty();
}

bool has_table(Database& db, std::string_view name)
{
    return !column(db, std::format("SELECT relname FROM pg_class WHERE relname = '{}'", name)).empty();
}

struct TempDir {
    fs::path path;
    explicit TempDir(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = fs::path(dir && *dir ? dir : "/tmp") / std::format("sql-cluster-{}-{}", tag, ::getpid());
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    std::string operator/(std::string_view name) const { return (path / name).string(); }
};

Database open_cluster(const std::string& path, std::function<bool (const UUID&)> decided = {})
{
    auto c = Database::open_cluster(path, std::move(decided));
    if (!c) FAIL(path + ": " + to_string(c.error()));
    return std::move(*c);
}

Database open_joined(const std::string& path, const Database& cluster)
{
    auto db = Database::open(path, StoreKind::oltp);
    if (!db) FAIL(path + ": " + to_string(db.error()));
    auto j = db->set_cluster(cluster);
    if (!j) FAIL(path + ": " + to_string(j.error()));
    return std::move(*db);
}

Database open_alone(const std::string& path)
{
    auto db = Database::open(path, StoreKind::oltp);
    if (!db) FAIL(path + ": " + to_string(db.error()));
    return std::move(*db);
}

struct HookReset {
    ~HookReset() { Database::set_two_phase_hook({}); }
};

} // namespace

TEST_CASE("CL3: a role made in one database is every joined database's", "[sql][cluster][cl3]")
{
    TempDir dir("l1");
    {
        auto cluster = open_cluster(dir / "catalog.mdb");
        auto a = open_joined(dir / "a.mdb", cluster);
        auto b = open_joined(dir / "b.mdb", cluster);
        auto b2 = b.session();

        exec(a, "CREATE ROLE r1 LOGIN");
        CHECK(has_role(b, "r1"));
        CHECK(has_role(b2, "r1"));

        exec(b, "CREATE TABLE t (x int)");
        exec(b, "INSERT INTO t VALUES (1)");
        exec(b, "GRANT SELECT ON t TO r1");
        exec(b, "SET ROLE r1");
        CHECK(column(b, "SELECT x FROM t") == std::vector<std::string>{"1"});
        CHECK(state_of(b, "INSERT INTO t VALUES (2)") == "42501");
        exec(b, "RESET ROLE");

        // Renamed in another database: the grant follows the role.
        exec(a, "ALTER ROLE r1 RENAME TO r1x");
        CHECK(column(b, "SELECT relacl::text FROM pg_class WHERE relname = 't'").at(0).find("r1x=r/") != std::string::npos);
        CHECK_FALSE(has_role(b2, "r1"));

        // A membership: the cluster's alone.
        exec(b, "CREATE ROLE r2");
        exec(a, "GRANT r2 TO r1x");
        CHECK(column(b, "SELECT pg_has_role('r1x', 'r2', 'MEMBER')") == std::vector<std::string>{"t"});
    }
    // The roles are the cluster's, not the databases'.
    {
        auto alone = open_alone(dir / "b.mdb");
        CHECK_FALSE(has_role(alone, "r1x"));
        CHECK(has_table(alone, "t"));
    }
    {
        auto cluster = open_cluster(dir / "catalog.mdb");
        auto b = open_joined(dir / "b.mdb", cluster);
        CHECK(has_role(b, "r1x"));
        CHECK(has_role(b, "r2"));
        CHECK(column(b, "SELECT pg_has_role('r1x', 'r2', 'MEMBER')") == std::vector<std::string>{"t"});
    }
}

TEST_CASE("CL3: a transaction that writes roles and rows has both or neither", "[sql][cluster][cl3]")
{
    TempDir dir("l2");
    {
        auto cluster = open_cluster(dir / "catalog.mdb");
        auto a = open_joined(dir / "a.mdb", cluster);
        exec(a, "CREATE TABLE t (x int)");

        exec(a, "BEGIN");
        exec(a, "CREATE ROLE both1");
        exec(a, "CREATE TABLE both_t (x int)");
        exec(a, "INSERT INTO t VALUES (1)");
        exec(a, "COMMIT");

        exec(a, "BEGIN");
        exec(a, "CREATE ROLE gone1");
        exec(a, "INSERT INTO t VALUES (2)");
        exec(a, "ROLLBACK");
        CHECK_FALSE(has_role(a, "gone1"));

        // A failed statement: the transaction's COMMIT is a rollback.
        exec(a, "BEGIN");
        exec(a, "CREATE ROLE gone2");
        exec(a, "INSERT INTO t VALUES (3)");
        CHECK(state_of(a, "SELECT 1 / 0") == "22012");
        (void)a.exec("COMMIT");
        CHECK_FALSE(has_role(a, "gone2"));

        // A statement outside a block: both, at its end.
        exec(a, "CREATE ROLE alone1");
        CHECK(state_of(a, "CREATE ROLE alone1") == "42710");

        // The rows' transactions without roles go on as before.
        exec(a, "INSERT INTO t VALUES (4)");
        CHECK(column(a, "SELECT x FROM t ORDER BY x") == std::vector<std::string>{"1", "4"});
    }
    {
        auto cluster = open_cluster(dir / "catalog.mdb");
        auto a = open_joined(dir / "a.mdb", cluster);
        CHECK(has_role(a, "both1"));
        CHECK(has_table(a, "both_t"));
        CHECK(has_role(a, "alone1"));
        CHECK_FALSE(has_role(a, "gone1"));
        CHECK_FALSE(has_role(a, "gone2"));
        CHECK(column(a, "SELECT x FROM t ORDER BY x") == std::vector<std::string>{"1", "4"});
    }
}

TEST_CASE("CL3: a crash between the two phases: the database's decision rules", "[sql][cluster][cl3]")
{
    TempDir dir("crash");
    HookReset reset;
    const std::string cl = dir / "catalog.mdb", db = dir / "a.mdb";
    auto copy_at = [&](int step) {
        const std::string sfx = std::format(".crash{}", step);
        fs::copy_file(cl, cl + sfx, fs::copy_options::overwrite_existing);
        fs::copy_file(db, db + sfx, fs::copy_options::overwrite_existing);
    };
    {
        auto cluster = open_cluster(cl);
        auto a = open_joined(db, cluster);
        exec(a, "CREATE TABLE t (x int)");
        exec(a, "INSERT INTO t VALUES (1)");
        Database::set_two_phase_hook(copy_at);
        exec(a, "BEGIN");
        exec(a, "CREATE ROLE rc");
        exec(a, "INSERT INTO t VALUES (2)");
        exec(a, "COMMIT");
        Database::set_two_phase_hook({});
        CHECK(has_role(a, "rc"));
    }
    // After the prepare, before the decision: the cluster's head in doubt,
    // not recorded: dropped.
    {
        auto a = open_alone(db + ".crash1");
        CHECK(column(a, "SELECT x FROM t ORDER BY x") == std::vector<std::string>{"1"});
        auto refused = Database::open_cluster(cl + ".crash1", {});
        REQUIRE_FALSE(refused);
        CHECK(to_string(refused.error()).find("in doubt") != std::string::npos);
        auto cluster = open_cluster(cl + ".crash1", [&](const UUID& m) { return a.decided(m); });
        REQUIRE(a.set_cluster(cluster));
        CHECK_FALSE(has_role(a, "rc"));
        // The cluster goes on.
        exec(a, "CREATE ROLE after1");
        CHECK(has_role(a, "after1"));
    }
    // After the decision: kept, at every reopen before the cluster's next commit.
    for (int round = 0; round < 2; round++) {
        auto a = open_alone(db + ".crash2");
        CHECK(column(a, "SELECT x FROM t ORDER BY x") == std::vector<std::string>{"1", "2"});
        auto cluster = open_cluster(cl + ".crash2", [&](const UUID& m) { return a.decided(m); });
        REQUIRE(a.set_cluster(cluster));
        CHECK(has_role(a, "rc"));
    }
    {
        auto a = open_alone(db + ".crash2");
        auto cluster = open_cluster(cl + ".crash2", [&](const UUID& m) { return a.decided(m); });
        REQUIRE(a.set_cluster(cluster));
        exec(a, "CREATE ROLE after2");
    }
    {
        // The cluster's commit since: no head in doubt, no decision asked.
        auto cluster = open_cluster(cl + ".crash2");
        auto a = open_joined(db + ".crash2", cluster);
        CHECK(has_role(a, "rc"));
        CHECK(has_role(a, "after2"));
    }
}

TEST_CASE("CL3: a role statement alone commits the cluster only", "[sql][cluster][cl3]")
{
    TempDir dir("one");
    HookReset reset;
    int steps = 0;
    auto cluster = open_cluster(dir / "catalog.mdb");
    auto a = open_joined(dir / "a.mdb", cluster);
    exec(a, "CREATE TABLE t (x int)");
    Database::set_two_phase_hook([&](int) { steps++; });
    exec(a, "CREATE ROLE o1");
    exec(a, "ALTER ROLE o1 CREATEDB");
    exec(a, "BEGIN");
    exec(a, "CREATE ROLE o2");
    exec(a, "GRANT o1 TO o2");
    exec(a, "SELECT x FROM t");
    exec(a, "COMMIT");
    exec(a, "INSERT INTO t VALUES (1)");
    CHECK(steps == 0);
    exec(a, "BEGIN");
    exec(a, "DROP ROLE o2");
    exec(a, "INSERT INTO t VALUES (2)");
    exec(a, "COMMIT");
    CHECK(steps == 2);
    CHECK_FALSE(has_role(a, "o2"));
    CHECK(column(a, "SELECT count(*) FROM t") == std::vector<std::string>{"2"});
}

TEST_CASE("CL3: the cluster has one writer", "[sql][cluster][cl3]")
{
    TempDir dir("writer");
    auto cluster = open_cluster(dir / "catalog.mdb");
    auto a = open_joined(dir / "a.mdb", cluster);
    auto b = open_joined(dir / "b.mdb", cluster);
    exec(a, "BEGIN");
    exec(a, "CREATE ROLE w1");
    exec(b, "SET lock_timeout = '50ms'");
    const std::string st = state_of(b, "CREATE ROLE w2");
    CHECK((st == "55P03" || st == "40P01"));
    // Rows of another database: not the cluster's writer's.
    exec(b, "CREATE TABLE t (x int)");
    exec(b, "INSERT INTO t VALUES (1)");
    exec(a, "COMMIT");
    exec(b, "CREATE ROLE w2");
    CHECK(has_role(b, "w1"));
    CHECK(has_role(a, "w2"));
}

TEST_CASE("CL3: a savepoint before a role statement can not be rolled back to", "[sql][cluster][cl3]")
{
    TempDir dir("sp");
    auto cluster = open_cluster(dir / "catalog.mdb");
    auto a = open_joined(dir / "a.mdb", cluster);
    exec(a, "CREATE TABLE t (x int)");

    exec(a, "BEGIN");
    exec(a, "SAVEPOINT s1");
    exec(a, "CREATE ROLE sp1");
    CHECK(state_of(a, "ROLLBACK TO s1") == "0A000");
    exec(a, "ROLLBACK");
    CHECK_FALSE(has_role(a, "sp1"));

    exec(a, "BEGIN");
    exec(a, "CREATE ROLE sp2");
    exec(a, "SAVEPOINT s2");
    exec(a, "INSERT INTO t VALUES (1)");
    exec(a, "ROLLBACK TO s2");
    exec(a, "INSERT INTO t VALUES (2)");
    exec(a, "RELEASE s2");
    exec(a, "COMMIT");
    CHECK(has_role(a, "sp2"));
    CHECK(column(a, "SELECT x FROM t") == std::vector<std::string>{"2"});
}

TEST_CASE("CL3: a commit that newly refers to a role dropped meanwhile fails", "[sql][cluster][cl3]")
{
    TempDir dir("refs");
    auto cluster = open_cluster(dir / "catalog.mdb");
    auto a = open_joined(dir / "a.mdb", cluster);
    auto b = open_joined(dir / "b.mdb", cluster);
    exec(a, "CREATE ROLE rr");
    exec(a, "CREATE TABLE t (x int)");

    exec(a, "BEGIN");
    exec(a, "GRANT SELECT ON t TO rr");
    exec(b, "DROP ROLE rr");
    CHECK(state_of(a, "COMMIT") == "40001");
    CHECK(column(a, "SELECT coalesce(relacl::text, 'none') FROM pg_class WHERE relname = 't'") == std::vector<std::string>{"none"});

    // A reference already there is not checked again (no cluster's writer).
    exec(a, "CREATE ROLE rr2");
    exec(a, "GRANT SELECT ON t TO rr2");
    exec(a, "GRANT INSERT ON t TO rr2");
}

TEST_CASE("CL3: a database joins a cluster outside a transaction; a memory store's too", "[sql][cluster][cl3]")
{
    TempDir dir("kinds");
    auto cluster = open_cluster(dir / "catalog.mdb");
    auto a = open_joined(dir / "a.mdb", cluster);
    exec(a, "CREATE ROLE k1");
    exec(a, "BEGIN");
    CHECK_FALSE(a.set_cluster(cluster));
    exec(a, "ROLLBACK");
    // A memory store (CL4): its commit after the cluster's (no durable
    // decision to record, no two phases).
    auto mem = Database::open();
    REQUIRE(mem);
    REQUIRE(mem->set_cluster(cluster));
    CHECK(has_role(*mem, "k1"));
    exec(*mem, "BEGIN");
    exec(*mem, "CREATE ROLE k2");
    exec(*mem, "CREATE TABLE t (x int)");
    exec(*mem, "COMMIT");
    CHECK(has_role(a, "k2"));
    CHECK(has_table(*mem, "t"));
}

// CL5: a database's attributes (owner, ACL, limits, settings). Without a
// cluster they are the database's own catalog's; joined, the cluster's.
TEST_CASE("CL5: a database's attributes without a cluster are its own", "[sql][cluster][cl5]")
{
    TempDir dir("attrs");
    {
        auto db = open_alone(dir / "d.mdb");
        exec(db, "CREATE ROLE r LOGIN CREATEDB");
        exec(db, "ALTER DATABASE d SET work_mem = '8MB'");
        exec(db, "ALTER ROLE r IN DATABASE d SET search_path = s1");
        exec(db, "ALTER ROLE r SET statement_timeout = '1min'");
        exec(db, "ALTER ROLE ALL SET lock_timeout = '2s'");
        exec(db, "ALTER DATABASE d WITH CONNECTION LIMIT 3 IS_TEMPLATE true");
        exec(db, "REVOKE CONNECT ON DATABASE d FROM PUBLIC");
        exec(db, "GRANT CONNECT ON DATABASE d TO r");
        // In a transaction, rolled back: none of it.
        exec(db, "BEGIN");
        exec(db, "ALTER DATABASE d SET work_mem = '1MB'");
        exec(db, "ALTER DATABASE d OWNER TO r");
        exec(db, "ROLLBACK");
        CHECK(state_of(db, "ALTER DATABASE d ALLOW_CONNECTIONS false") == "55006");
        CHECK(state_of(db, "ALTER DATABASE d CONNECTION LIMIT -2") == "22023");
        CHECK(state_of(db, "ALTER DATABASE d SET no_such_parameter = 1") == "42704");
        CHECK(state_of(db, "ALTER DATABASE nope SET work_mem = '1MB'") == "3D000");
        CHECK(state_of(db, "ALTER DATABASE d SET TABLESPACE nope") == "42704");
    }
    {
        auto db = open_alone(dir / "d.mdb");
        CHECK(column(db, "SELECT datconnlimit::text || ' ' || datistemplate::text || ' ' || datacl::text FROM pg_database")
              == std::vector<std::string>{"3 true {=T/memoria,memoria=CTc/memoria,r=c/memoria}"});
        CHECK(column(db, "SELECT setdatabase::text || ' ' || (setrole <> 0)::text || ' ' || setconfig::text FROM pg_db_role_setting ORDER BY 1")
              == std::vector<std::string>{"0 false {lock_timeout=2s}", "0 true {statement_timeout=1min}", "5 false {work_mem=8MB}",
                                          "5 true {search_path=s1}"});
        const auto l = db.login_database();
        CHECK(l.connlimit == 3);
        CHECK(l.allow);
        using KV = std::vector<std::pair<std::string, std::string>>;
        CHECK(db.login_settings("r") == KV{{"lock_timeout", "2s"}, {"work_mem", "8MB"}, {"statement_timeout", "1min"}, {"search_path", "s1"}});
        CHECK(db.login_settings("other") == KV{{"lock_timeout", "2s"}, {"work_mem", "8MB"}});
        // Its owner and privileges keep the role (pg_shdepend's).
        exec(db, "ALTER DATABASE d OWNER TO r");
        CHECK(state_of(db, "DROP ROLE r") == "2BP01");
        exec(db, "ALTER DATABASE d OWNER TO CURRENT_USER");
        exec(db, "REVOKE ALL ON DATABASE d FROM r");
        exec(db, "DROP ROLE r");
        // Its settings went with it.
        CHECK(column(db, "SELECT count(*) FROM pg_db_role_setting WHERE setrole <> 0") == std::vector<std::string>{"0"});
    }
}

TEST_CASE("CL5: a joined database's attributes are the cluster's; roles' OIDs too", "[sql][cluster][cl5]")
{
    TempDir dir("cattrs");
    {
        auto cluster = open_cluster(dir / "catalog.mdb");
        auto a = open_joined(dir / "a.mdb", cluster);
        exec(a, "CREATE TABLE pad1 (x int)");   // the database's own OIDs past the cluster's
        exec(a, "CREATE TABLE pad2 (x int)");
        exec(a, "CREATE ROLE r");
        exec(a, "CREATE TABLE t (x int)");
        exec(a, "ALTER TABLE t OWNER TO r");
        // A role's OID is the cluster's (were: this database's object's of the same RID).
        CHECK(column(a, "SELECT (relowner = (SELECT oid FROM pg_roles WHERE rolname = 'r'))::text FROM pg_class WHERE relname = 't'")
              == std::vector<std::string>{"true"});
        CHECK(column(a, "SELECT pg_get_userbyid(relowner) FROM pg_class WHERE relname = 't'") == std::vector<std::string>{"r"});
        exec(a, "ALTER DATABASE a SET work_mem = '6MB'");
        exec(a, "GRANT CREATE ON DATABASE a TO r");
        auto a2 = a.session();
        CHECK(column(a2, "SELECT setconfig::text FROM pg_db_role_setting") == std::vector<std::string>{"{work_mem=6MB}"});
        CHECK(column(a2, "SELECT has_database_privilege('r', 'a', 'CREATE')::text") == std::vector<std::string>{"true"});
    }
    {
        auto alone = open_alone(dir / "a.mdb");
        CHECK(column(alone, "SELECT count(*) FROM pg_db_role_setting") == std::vector<std::string>{"0"});
    }
    {
        auto cluster = open_cluster(dir / "catalog.mdb");
        auto a = open_joined(dir / "a.mdb", cluster);
        CHECK(column(a, "SELECT setconfig::text FROM pg_db_role_setting") == std::vector<std::string>{"{work_mem=6MB}"});
        CHECK(column(a, "SELECT has_database_privilege('r', 'a', 'CREATE')::text") == std::vector<std::string>{"true"});
    }
}

TEST_CASE("CL7: the predefined roles, their members kept, their privileges", "[sql][cluster][cl7]")
{
    TempDir dir("predef");
    using V = std::vector<std::string>;
    {
        auto db = open_alone(dir / "d.mdb");
        // Every catalog has them, at PostgreSQL's OIDs, NOLOGIN; with no role
        // made, the bootstrap superuser is still alone (no checks).
        CHECK(column(db, "SELECT count(*) FROM pg_roles WHERE rolname LIKE 'pg\\_%' AND NOT rolcanlogin") == V{"16"});
        CHECK(column(db, "SELECT oid::text || ' ' || rolname FROM pg_roles WHERE rolname IN ('pg_monitor', 'pg_read_all_data', 'pg_database_owner') "
                         "ORDER BY oid") == V{"3373 pg_monitor", "6171 pg_database_owner", "6181 pg_read_all_data"});
        CHECK(column(db, "SELECT r.rolname FROM pg_auth_members a JOIN pg_roles r ON r.oid = a.roleid "
                         "WHERE a.member = 3373 ORDER BY 1")
              == V{"pg_read_all_settings", "pg_read_all_stats", "pg_stat_scan_tables"});
        exec(db, "CREATE TABLE t (a int)");
        exec(db, "CREATE SEQUENCE s");
        exec(db, "CREATE SCHEMA hidden");
        exec(db, "CREATE TABLE hidden.h (a int)");
        exec(db, "CREATE ROLE reader LOGIN");
        exec(db, "CREATE ROLE writer LOGIN");
        exec(db, "CREATE ROLE keeper LOGIN");
        exec(db, "CREATE ROLE nobody LOGIN");
        exec(db, "GRANT pg_read_all_data TO reader");
        exec(db, "GRANT pg_write_all_data TO writer");
        exec(db, "GRANT pg_maintain, pg_checkpoint TO keeper");
        // The reserved names and the pinned roles.
        CHECK(state_of(db, "CREATE ROLE pg_mine") == "42939");
        CHECK(state_of(db, "DROP ROLE pg_monitor") == "2BP01");
        CHECK(state_of(db, "ALTER ROLE pg_monitor LOGIN") == "42939");
        CHECK(state_of(db, "ALTER ROLE pg_monitor SET work_mem = '1MB'") == "42939");
        CHECK(state_of(db, "ALTER ROLE pg_monitor RENAME TO mon") == "42939");
        CHECK(state_of(db, "GRANT pg_database_owner TO reader") == "0LP01");
        CHECK(state_of(db, "GRANT reader TO pg_database_owner") == "0LP01");
        CHECK(state_of(db, "CREATE ROLE x IN ROLE pg_database_owner") == "0LP01");
    }
    {
        auto db = open_alone(dir / "d.mdb");   // the members kept across a reopen
        CHECK(column(db, "SELECT pg_has_role('reader', 'pg_read_all_data', 'USAGE')::text") == V{"true"});
        CHECK(column(db, "SELECT pg_has_role('nobody', 'pg_read_all_data', 'USAGE')::text") == V{"false"});
        CHECK(column(db, "SELECT has_table_privilege('reader', 't', 'SELECT')::text || has_table_privilege('reader', 't', 'INSERT')::text")
              == V{"truefalse"});
        CHECK(column(db, "SELECT has_table_privilege('writer', 't', 'SELECT')::text || has_table_privilege('writer', 't', 'INSERT,UPDATE,DELETE')::text"
                         " || has_table_privilege('writer', 't', 'TRUNCATE')::text")
              == V{"falsetruefalse"});
        CHECK(column(db, "SELECT has_schema_privilege('reader', 'hidden', 'USAGE')::text || has_schema_privilege('reader', 'hidden', 'CREATE')::text")
              == V{"truefalse"});
        CHECK(column(db, "SELECT has_sequence_privilege('writer', 's', 'UPDATE')::text") == V{"true"});
        exec(db, "SET ROLE reader");
        CHECK(column(db, "SELECT count(*) FROM hidden.h") == V{"0"});
        CHECK(column(db, "SELECT last_value::text FROM s") == V{"1"});
        CHECK(state_of(db, "INSERT INTO t VALUES (1)") == "42501");
        CHECK(state_of(db, "CHECKPOINT") == "42501");
        exec(db, "RESET ROLE");
        exec(db, "SET ROLE writer");
        exec(db, "INSERT INTO hidden.h VALUES (1)");
        CHECK(state_of(db, "SELECT * FROM t") == "42501");
        CHECK(column(db, "SELECT nextval('s')::text") == V{"1"});
        exec(db, "RESET ROLE");
        exec(db, "CREATE MATERIALIZED VIEW mv AS SELECT 1 AS x");
        exec(db, "SET ROLE keeper");
        exec(db, "REFRESH MATERIALIZED VIEW mv");
        exec(db, "CHECKPOINT");
        exec(db, "RESET ROLE");
        exec(db, "SET ROLE nobody");
        CHECK(state_of(db, "REFRESH MATERIALIZED VIEW mv") == "42501");
        exec(db, "RESET ROLE");
        // pg_database_owner: the database's owner is its member, implicitly.
        exec(db, "GRANT SELECT ON t TO pg_database_owner");
        CHECK(column(db, "SELECT has_table_privilege('nobody', 't', 'SELECT')::text") == V{"false"});
        exec(db, "ALTER DATABASE d OWNER TO nobody");
        CHECK(column(db, "SELECT has_table_privilege('nobody', 't', 'SELECT')::text || pg_has_role('nobody', 'pg_database_owner', 'MEMBER')::text")
              == V{"truetrue"});
        exec(db, "ALTER DATABASE d OWNER TO CURRENT_USER");
        // REVOKE: the member gone, after a reopen too.
        exec(db, "REVOKE pg_read_all_data FROM reader");
        CHECK(column(db, "SELECT pg_has_role('reader', 'pg_read_all_data', 'USAGE')::text") == V{"false"});
    }
    {
        auto db = open_alone(dir / "d.mdb");
        CHECK(column(db, "SELECT pg_has_role('reader', 'pg_read_all_data', 'USAGE')::text || pg_has_role('writer', 'pg_write_all_data', 'USAGE')::text")
              == V{"falsetrue"});
        // aclexplode: a privilege a row, the bits' order, PUBLIC 0.
        exec(db, "CREATE TABLE g (a int)");
        exec(db, "GRANT SELECT, UPDATE ON g TO reader WITH GRANT OPTION");
        exec(db, "GRANT INSERT ON g TO PUBLIC");
        CHECK(column(db, "SELECT pg_get_userbyid(a.grantee) || ' ' || a.privilege_type || ' ' || a.is_grantable::text "
                         "FROM pg_class c, aclexplode(c.relacl) a WHERE c.relname = 'g' AND a.grantee <> c.relowner")
              == V{"reader SELECT true", "reader UPDATE true", "unknown (OID=0) INSERT false"});
        CHECK(column(db, "SELECT count(*) FROM (SELECT (aclexplode(relacl)).* FROM pg_class WHERE relname = 'g') x") == V{"11"});
        CHECK(column(db, "SELECT count(*) FROM aclexplode('{}'::aclitem[])") == V{"0"});
        CHECK(column(db, "SELECT grantee::text FROM aclexplode('{=r/memoria}'::aclitem[])") == V{"0"});
        CHECK(state_of(db, "SELECT * FROM aclexplode('{ghost=r/memoria}'::aclitem[])") == "42704");
    }
}

TEST_CASE("CL7: a cluster's predefined roles' members are the cluster's", "[sql][cluster][cl7]")
{
    TempDir dir("cpredef");
    using V = std::vector<std::string>;
    {
        auto cluster = open_cluster(dir / "catalog.mdb");
        auto a = open_joined(dir / "a.mdb", cluster);
        auto b = open_joined(dir / "b.mdb", cluster);
        exec(a, "CREATE ROLE r LOGIN");
        exec(a, "GRANT pg_monitor TO r");
        CHECK(column(b, "SELECT pg_has_role('r', 'pg_read_all_stats', 'USAGE')::text") == V{"true"});
    }
    {
        auto alone = open_alone(dir / "a.mdb");   // not the database's own
        CHECK(column(alone, "SELECT count(*) FROM pg_auth_members a JOIN pg_roles r ON r.oid = a.member WHERE r.rolname = 'r'") == V{"0"});
    }
    {
        auto cluster = open_cluster(dir / "catalog.mdb");
        auto b = open_joined(dir / "b.mdb", cluster);
        CHECK(column(b, "SELECT pg_has_role('r', 'pg_monitor', 'MEMBER')::text") == V{"true"});
    }
}

TEST_CASE("CL8: a database with roles of its own joined: its roles taken into the cluster", "[sql][cluster][cl8]")
{
    TempDir dir("migrate");
    using V = std::vector<std::string>;
    {
        // A file made alone (the embedded engine's; a --data directory's from before CL4).
        auto db = open_alone(dir / "old.mdb");
        exec(db, "CREATE ROLE ann LOGIN PASSWORD 'pw'");
        exec(db, "CREATE ROLE bob LOGIN CREATEDB");
        exec(db, "CREATE ROLE staff");
        exec(db, "GRANT staff TO ann");
        exec(db, "GRANT pg_read_all_data TO bob");
        exec(db, "CREATE TABLE t (a int, b int)");
        exec(db, "ALTER TABLE t OWNER TO ann");
        exec(db, "GRANT SELECT ON t TO staff");
        exec(db, "GRANT UPDATE (b) ON t TO bob");
        exec(db, "GRANT SELECT ON t TO bob WITH GRANT OPTION");
        exec(db, "ALTER DEFAULT PRIVILEGES FOR ROLE ann GRANT INSERT ON TABLES TO bob");
        exec(db, "ALTER TABLE t ENABLE ROW LEVEL SECURITY");
        exec(db, "CREATE POLICY p ON t TO staff USING (a > 0)");
        exec(db, "ALTER DATABASE old OWNER TO bob");
        exec(db, "ALTER ROLE ann IN DATABASE old SET work_mem = '7MB'");
    }
    {
        auto cluster = open_cluster(dir / "catalog.mdb");
        {
            auto other = open_joined(dir / "other.mdb", cluster);
            exec(other, "CREATE ROLE bob LOGIN");   // the cluster's bob: its attributes kept
            exec(other, "CREATE ROLE pad1");
            exec(other, "CREATE ROLE pad2");       // the cluster's RIDs apart from the file's
        }
        auto db = open_joined(dir / "old.mdb", cluster);
        CHECK(column(db, "SELECT rolname FROM pg_roles WHERE rolname IN ('ann', 'bob', 'staff', 'pad1') ORDER BY 1")
              == V{"ann", "bob", "pad1", "staff"});
        CHECK(column(db, "SELECT pg_get_userbyid(relowner) FROM pg_class WHERE relname = 't'") == V{"ann"});
        CHECK(column(db, "SELECT relacl::text FROM pg_class WHERE relname = 't'") == V{"{ann=arwdDxtm/ann,staff=r/ann,bob=r*/ann}"});
        CHECK(column(db, "SELECT attacl::text FROM pg_attribute WHERE attrelid = 't'::regclass AND attname = 'b'") == V{"{bob=w/ann}"});
        CHECK(column(db, "SELECT pg_get_userbyid(defaclrole) || ' ' || defaclacl::text FROM pg_default_acl") == V{"ann {ann=arwdDxtm/ann,bob=a/ann}"});
        CHECK(column(db, "SELECT roles::text FROM pg_policies WHERE policyname = 'p'") == V{"{staff}"});
        CHECK(column(db, "SELECT pg_get_userbyid(datdba) FROM pg_database WHERE datname = 'old'") == V{"bob"});
        CHECK(column(db, "SELECT pg_get_userbyid(setrole) || ' ' || setconfig::text FROM pg_db_role_setting WHERE setrole <> 0") == V{"ann {work_mem=7MB}"});
        CHECK(column(db, "SELECT pg_has_role('ann', 'staff', 'MEMBER')::text || pg_has_role('bob', 'pg_read_all_data', 'MEMBER')::text") == V{"truetrue"});
        CHECK(column(db, "SELECT rolcreatedb::text FROM pg_roles WHERE rolname = 'bob'") == V{"false"});   // the cluster's
        CHECK(column(db, "SELECT (rolpassword IS NOT NULL)::text FROM pg_authid WHERE rolname = 'ann'") == V{"true"});
        exec(db, "SET ROLE staff");
        CHECK(column(db, "SELECT count(*) FROM t") == V{"0"});
        exec(db, "RESET ROLE");
        CHECK(state_of(db, "DROP ROLE ann") == "2BP01");   // the file's table refers to it
        // Another database of the cluster sees them (a server counts its references, CL4).
        auto other = open_joined(dir / "other.mdb", cluster);
        CHECK(column(other, "SELECT pg_has_role('ann', 'staff', 'MEMBER')::text") == V{"true"});
    }
    {
        // The file's own roles are gone; joined again: nothing to take.
        {
            auto alone = open_alone(dir / "old.mdb");
            CHECK(column(alone, "SELECT count(*) FROM pg_roles WHERE rolname NOT LIKE 'pg\\_%'") == V{"1"});   // the bootstrap superuser's row
        }
        auto cluster = open_cluster(dir / "catalog.mdb");
        auto db = open_joined(dir / "old.mdb", cluster);
        CHECK(column(db, "SELECT pg_get_userbyid(relowner) FROM pg_class WHERE relname = 't'") == V{"ann"});
    }
}

TEST_CASE("CL8: MAINTAIN of VACUUM, ANALYZE, REINDEX; pg_has_role WITH ADMIN OPTION", "[sql][cluster][cl8]")
{
    TempDir dir("maintain");
    using V = std::vector<std::string>;
    auto db = open_alone(dir / "m.mdb");
    exec(db, "CREATE ROLE nobody");
    exec(db, "CREATE ROLE keeper");
    exec(db, "CREATE ROLE all_keeper IN ROLE pg_maintain");
    exec(db, "CREATE TABLE m (a int)");
    exec(db, "CREATE INDEX m_a ON m (a)");
    exec(db, "GRANT MAINTAIN ON m TO keeper");
    exec(db, "CREATE SCHEMA rs");
    auto warnings = [&](std::string_view sql) {
        auto st = db.prepare(sql);
        if (!st) FAIL(std::string(sql) + ": " + to_string(st.error()));
        auto r = st->step();
        if (!r) FAIL(std::string(sql) + ": " + to_string(r.error()));
        std::string w;
        for (const auto& n: st->notices()) w += n.severity + ": " + n.message + "\n";
        return w;
    };
    exec(db, "SET ROLE nobody");
    CHECK(warnings("VACUUM m") == "WARNING: permission denied to vacuum \"m\", skipping it\n");
    CHECK(warnings("ANALYZE m") == "WARNING: permission denied to analyze \"m\", skipping it\n");
    CHECK(state_of(db, "REINDEX TABLE m") == "42501");
    CHECK(state_of(db, "REINDEX INDEX m_a") == "42501");
    CHECK(state_of(db, "REINDEX SCHEMA rs") == "42501");
    for (const char* r: {"keeper", "all_keeper"}) {
        exec(db, std::string("SET ROLE ") + r);
        CHECK(warnings("VACUUM m").empty());
        CHECK(state_of(db, "REINDEX INDEX m_a") == "none");
        CHECK(state_of(db, "REINDEX SCHEMA rs") == (std::string_view(r) == "keeper" ? "42501" : "none"));
    }
    exec(db, "RESET ROLE");
    // A relation named through a schema: the schema's USAGE first
    // (PostgreSQL's lookup), pg_read_all_data's includes it.
    exec(db, "CREATE TABLE rs.x (a int)");
    exec(db, "GRANT SELECT ON rs.x TO nobody");
    exec(db, "SET ROLE nobody");
    {
        auto r = db.exec("SELECT * FROM rs.x");
        REQUIRE(!r);
        CHECK(sqlstate(r.error()) == "42501");
        CHECK(to_string(r.error()).find("permission denied for schema rs") != std::string::npos);
    }
    exec(db, "RESET ROLE");
    exec(db, "GRANT pg_read_all_data TO nobody");
    exec(db, "SET ROLE nobody");
    CHECK(column(db, "SELECT count(*) FROM rs.x") == V{"0"});
    exec(db, "RESET ROLE");
    // ADMIN OPTION: an explicit grant's; the database owner is
    // pg_database_owner's member without it; a role is not its own admin.
    exec(db, "CREATE ROLE boss");
    exec(db, "CREATE ROLE grp");
    exec(db, "GRANT grp TO boss WITH ADMIN OPTION");
    exec(db, "ALTER DATABASE m OWNER TO boss");
    CHECK(column(db, "SELECT pg_has_role('boss', 'grp', 'MEMBER WITH ADMIN OPTION')::text") == V{"true"});
    CHECK(column(db, "SELECT pg_has_role('boss', 'pg_database_owner', 'MEMBER')::text") == V{"true"});
    CHECK(column(db, "SELECT pg_has_role('boss', 'pg_database_owner', 'MEMBER WITH ADMIN OPTION')::text") == V{"false"});
    CHECK(column(db, "SELECT pg_has_role('boss', 'boss', 'USAGE WITH ADMIN OPTION')::text") == V{"false"});
    CHECK(column(db, "SELECT pg_has_role('boss', 'pg_database_owner', 'USAGE WITH ADMIN OPTION, MEMBER')::text") == V{"true"});
}

// L3 (docs/msqld-cluster-design.md): no reference to a role outlives it.
// Random role statements over two databases of a cluster; after each, every
// owner, ACL item, default privilege and policy role of both names a role.
TEST_CASE("CL8: law L3, no reference outlives its role", "[sql][cluster][cl8][law]")
{
    TempDir dir("l3");
    auto cluster = open_cluster(dir / "catalog.mdb");
    std::vector<Database> dbs;
    dbs.push_back(open_joined(dir / "a.mdb", cluster));
    dbs.push_back(open_joined(dir / "b.mdb", cluster));
    // A server's count of the other databases' references (msqld's
    // Server::role_references): DROP ROLE's check across databases.
    for (size_t i = 0; i < dbs.size(); i++) {
        Database::ServerHooks hooks;
        hooks.role_references = [&dbs, i](uint64_t rid) {
            std::vector<std::pair<std::string, size_t>> r;
            for (size_t j = 0; j < dbs.size(); j++) {
                if (j == i) continue;
                if (const size_t n = dbs[j].role_references(rid)) r.emplace_back(j ? "b" : "a", n);
            }
            return r;
        };
        dbs[i].set_server_hooks(std::move(hooks));
    }
    const char* dangling = R"(
        WITH r AS (SELECT oid FROM pg_roles UNION ALL SELECT 0),
        refs(what, rid) AS (
            SELECT 'relowner ' || relname, relowner FROM pg_class
            UNION ALL SELECT 'relacl ' || c.relname, a.grantee FROM pg_class c, aclexplode(c.relacl) a
            UNION ALL SELECT 'relacl grantor ' || c.relname, a.grantor FROM pg_class c, aclexplode(c.relacl) a
            UNION ALL SELECT 'nspowner ' || nspname, nspowner FROM pg_namespace
            UNION ALL SELECT 'nspacl ' || n.nspname, a.grantee FROM pg_namespace n, aclexplode(n.nspacl) a
            UNION ALL SELECT 'proowner ' || proname, proowner FROM pg_proc
            UNION ALL SELECT 'defaclrole', defaclrole FROM pg_default_acl
            UNION ALL SELECT 'defaclacl', a.grantee FROM pg_default_acl d, aclexplode(d.defaclacl) a
            UNION ALL SELECT 'polroles ' || polname, unnest(polroles) FROM pg_policy
            UNION ALL SELECT 'datdba ' || datname, datdba FROM pg_database)
        SELECT what || ' ' || rid FROM refs WHERE rid NOT IN (SELECT oid FROM r) ORDER BY 1)";
    std::mt19937 rng(Catch::getSeed());
    auto pick = [&](size_t n) { return size_t(std::uniform_int_distribution<size_t>(0, n - 1)(rng)); };
    std::vector<std::string> roles;
    int made = 0, tables = 0, dropped = 0, refused = 0;
    std::string log;   // the statements so far, a failure's context
    for (int step = 0; step < 300; step++) {
        Database& db = dbs[pick(2)];
        const std::string dbname = &db == &dbs[0] ? "a" : "b";
        const auto op = roles.size() < 2 ? 0 : pick(9);
        auto role = [&] { return roles[pick(roles.size())]; };
        std::string sql;
        switch (op) {
        case 0: roles.push_back("r" + std::to_string(made++)); sql = "CREATE ROLE " + roles.back(); break;
        case 1: {
            const auto t = "t" + std::to_string(tables++);
            sql = "CREATE TABLE " + t + " (x int); ALTER TABLE " + t + " OWNER TO " + role()
                + "; ALTER TABLE " + t + " ENABLE ROW LEVEL SECURITY";
            break;
        }
        case 2: sql = std::format("GRANT SELECT ON ALL TABLES IN SCHEMA public TO {}", role()); break;
        case 3: sql = std::format("ALTER DEFAULT PRIVILEGES FOR ROLE {} GRANT INSERT ON TABLES TO {}", role(), role()); break;
        case 4:
            if (!tables) continue;
            sql = std::format("CREATE POLICY p{} ON t{} TO {} USING (true)", step, pick(tables), role());
            break;
        case 5: sql = std::format("CREATE SCHEMA s{} AUTHORIZATION {}", step, role()); break;
        case 6: sql = std::format("REASSIGN OWNED BY {} TO {}", role(), role()); break;
        case 7: sql = std::format("DROP OWNED BY {}", role()); break;
        case 8: {
            const auto i = pick(roles.size());
            sql = "DROP ROLE " + roles[i];
            log += dbname + ": " + sql + " (" + state_of(db, sql) + ")\n";
            if (!has_role(db, roles[i])) {
                roles.erase(roles.begin() + long(i));
                dropped++;
            }
            else {
                refused++;
            }
            sql.clear();
            break;
        }
        }
        if (!sql.empty()) {
            const auto s = state_of(db, sql);
            // A table named by a policy may be gone (DROP OWNED); the rest succeed.
            if (s != "none" && s != "42P01") FAIL(dbname + ": " + sql + ": " + s);
        }
        if (!sql.empty()) log += dbname + ": " + sql + "\n";
        for (auto& d: dbs) {
            auto st = d.prepare(dangling);
            if (!st) FAIL(log + to_string(st.error()));
            std::vector<std::string> bad;
            while (true) {
                auto more = st->step();
                if (!more) FAIL(log + to_string(more.error()));
                if (!*more) break;
                bad.push_back(format(st->column(0)).value_or("NULL"));
            }
            if (!bad.empty()) FAIL(std::format("{}{} dangling, first: {}", log, bad.size(), bad[0]));
        }
    }
    INFO(std::format("{} roles made, {} dropped, {} drops refused", made, dropped, refused));
    CHECK(dropped > 0);
    CHECK(refused > 0);
}

// L5: a predefined role grants what PostgreSQL's does and nothing more: each
// role against each operation (a model of PostgreSQL 17's checks).
TEST_CASE("CL8: law L5, the predefined roles' privileges", "[sql][cluster][cl8][law]")
{
    TempDir dir("l5");
    auto db = open_alone(dir / "l5.mdb");
    exec(db, "CREATE TABLE t (x int)");
    exec(db, "CREATE SCHEMA s");
    exec(db, "CREATE TABLE s.u (x int)");
    exec(db, "CREATE MATERIALIZED VIEW mv AS SELECT 1");
    struct Op { const char* name; const char* sql; };
    const Op ops[] = {
        {"select", "SELECT * FROM t"},
        {"select_s", "SELECT * FROM s.u"},
        {"insert", "INSERT INTO t VALUES (1)"},
        {"update", "UPDATE t SET x = 2"},
        {"delete", "DELETE FROM t"},
        {"truncate", "TRUNCATE t"},
        {"refresh", "REFRESH MATERIALIZED VIEW mv"},
        {"reindex", "REINDEX TABLE t"},
        {"checkpoint", "CHECKPOINT"},
        {"create_s", "CREATE TABLE s.v (x int)"},
    };
    // PostgreSQL 17: the operations each grants (all else 42501).
    const std::map<std::string, std::set<std::string>> grants = {
        {"", {}},
        {"pg_read_all_data", {"select", "select_s"}},
        {"pg_write_all_data", {"insert", "delete", "update"}},   // UPDATE t SET x = 2: no SELECT needed
        {"pg_maintain", {"refresh", "reindex"}},
        {"pg_checkpoint", {"checkpoint"}},
        {"pg_monitor", {}},
        {"pg_signal_backend", {}},
        {"pg_read_server_files", {}},
        {"pg_database_owner", {}},   // its member is the database's owner; not this role
        {"pg_read_all_stats", {}},
    };
    int n = 0;
    for (const auto& [pre, allowed]: grants) {
        const auto r = std::format("l5_{}", n++);
        exec(db, "CREATE ROLE " + r);
        if (!pre.empty() && pre != "pg_database_owner") exec(db, std::format("GRANT {} TO {}", pre, r));
        for (const auto& op: ops) {
            exec(db, "BEGIN");
            exec(db, "SET LOCAL ROLE " + r);
            const auto s = state_of(db, op.sql);
            exec(db, "ROLLBACK");
            INFO(std::format("{} {}: {}", pre.empty() ? "(none)" : pre, op.name, s));
            CHECK((s == "none") == allowed.contains(op.name));
            if (s != "none") CHECK(s == "42501");
        }
    }
}
