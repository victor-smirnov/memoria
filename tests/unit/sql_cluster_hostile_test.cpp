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

// Series 13 H-R12 (docs/pg-gaps-cluster-review.md): CL2, CL3 as an attacker.
// The law under attack is L2 (docs/msqld-cluster-design.md): a transaction
// that writes roles and rows has both or neither. The attacks:
// - savepoints released, nested and rolled back to around role statements;
// - role statements that fail halfway;
// - PL/pgSQL EXCEPTION blocks;
// - procedures' COMMIT / ROLLBACK, with crash images at both phases;
// - waits across the cluster's and the databases' writers;
// - references made while their role is dropped, and DROP ROLE from another
//   database of the same process's cluster.
// H-R15: CL8's migration as an attacker ([hr15]): files whose own roles'
// memberships make a cycle together, a file's role of the cluster's name with
// other attributes (SUPERUSER), a crash at each phase of a migration, many
// files of overlapping roles.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>
#include <memoria/core/tools/uuid.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <format>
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

std::string count(Database& db, std::string_view table)
{
    return column(db, std::format("SELECT count(*) FROM {}", table)).at(0);
}

struct TempDir {
    fs::path path;
    explicit TempDir(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = fs::path(dir && *dir ? dir : "/tmp") / std::format("sql-cluster-hr12-{}-{}", tag, ::getpid());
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

TEST_CASE("H-R12: savepoints around role statements: released, nested, failed", "[sql][cluster][hr12]")
{
    TempDir dir("sp");
    auto cluster = open_cluster(dir / "catalog.mdb");
    auto a = open_joined(dir / "a.mdb", cluster);
    exec(a, "CREATE TABLE t (x int)");
    exec(a, "CREATE ROLE old1");
    exec(a, "CREATE ROLE old2");

    SECTION("a released savepoint's role writes belong to the one around it")
    {
        exec(a, "BEGIN");
        exec(a, "SAVEPOINT outer_sp");
        exec(a, "SAVEPOINT inner_sp");
        exec(a, "CREATE ROLE rel1");
        exec(a, "RELEASE inner_sp");
        CHECK(state_of(a, "ROLLBACK TO outer_sp") == "0A000");
        exec(a, "ROLLBACK");
        CHECK_FALSE(has_role(a, "rel1"));
    }
    SECTION("a role statement that failed wrote nothing: ROLLBACK TO it and commit")
    {
        exec(a, "BEGIN");
        exec(a, "INSERT INTO t VALUES (1)");
        exec(a, "SAVEPOINT s");
        CHECK(state_of(a, "CREATE ROLE old1") == "42710");
        exec(a, "ROLLBACK TO s");
        exec(a, "INSERT INTO t VALUES (2)");
        exec(a, "COMMIT");
        CHECK(count(a, "t") == "2");
    }
    SECTION("a role statement that failed halfway leaves nothing of it")
    {
        // DROP ROLE old1, nosuch: old1 dropped, then 42704.
        exec(a, "BEGIN");
        exec(a, "INSERT INTO t VALUES (1)");
        exec(a, "SAVEPOINT s");
        CHECK(state_of(a, "DROP ROLE old1, nosuch") == "42704");
        const auto st = state_of(a, "ROLLBACK TO s");
        if (st == "none") {
            exec(a, "INSERT INTO t VALUES (2)");
            exec(a, "COMMIT");
            CHECK(count(a, "t") == "2");
        }
        else {
            CHECK(st == "0A000");
            exec(a, "ROLLBACK");
            CHECK(count(a, "t") == "0");
        }
        CHECK(has_role(a, "old1"));
    }
    SECTION("an autocommitted role statement that failed halfway leaves nothing")
    {
        CHECK(state_of(a, "DROP ROLE old1, nosuch") == "42704");
        CHECK(has_role(a, "old1"));
        CHECK(state_of(a, "GRANT old1 TO old2, nosuch") == "42704");
        CHECK(column(a, "SELECT count(*) FROM pg_auth_members m JOIN pg_roles r ON r.oid = m.roleid WHERE r.rolname = 'old1'")
              == std::vector<std::string>{"0"});
    }
}

TEST_CASE("H-R12: a PL/pgSQL EXCEPTION block undoes its role statements", "[sql][cluster][hr12]")
{
    TempDir dir("exc");
    auto cluster = open_cluster(dir / "catalog.mdb");
    auto a = open_joined(dir / "a.mdb", cluster);
    exec(a, "CREATE TABLE t (x int)");
    exec(a, "CREATE ROLE base");
    exec(a, R"(CREATE FUNCTION f() RETURNS text LANGUAGE plpgsql AS $$
BEGIN
    INSERT INTO t VALUES (1);
    BEGIN
        CREATE ROLE ex_inner;
        GRANT base TO ex_inner;
        INSERT INTO t VALUES (2);
        RAISE EXCEPTION 'undo';
    EXCEPTION WHEN raise_exception THEN
        RETURN 'caught';
    END;
END $$)");
    const auto st = state_of(a, "SELECT f()");
    if (st == "none") {
        // Caught: the block's writes undone, the function's before it kept.
        CHECK_FALSE(has_role(a, "ex_inner"));
        CHECK(column(a, "SELECT x FROM t") == std::vector<std::string>{"1"});
    }
    else {
        // Refused as a whole: nothing of it.
        CHECK(st == "0A000");
        CHECK_FALSE(has_role(a, "ex_inner"));
        CHECK(count(a, "t") == "0");
    }
    // A block that ends well keeps its role statements.
    exec(a, R"(CREATE FUNCTION g() RETURNS void LANGUAGE plpgsql AS $$
BEGIN
    BEGIN
        CREATE ROLE ex_kept;
    EXCEPTION WHEN others THEN NULL;
    END;
END $$)");
    exec(a, "SELECT g()");
    CHECK(has_role(a, "ex_kept"));
}

TEST_CASE("H-R12: a procedure's COMMIT and ROLLBACK with role statements", "[sql][cluster][hr12]")
{
    TempDir dir("proc");
    HookReset reset;
    const std::string cl = dir / "catalog.mdb", db = dir / "a.mdb";
    {
        auto cluster = open_cluster(cl);
        auto a = open_joined(db, cluster);
        exec(a, "CREATE TABLE t (x int)");
        exec(a, R"(CREATE PROCEDURE p() LANGUAGE plpgsql AS $$
BEGIN
    CREATE ROLE pr1;
    INSERT INTO t VALUES (1);
    COMMIT;
    CREATE ROLE pr2;
    INSERT INTO t VALUES (2);
    ROLLBACK;
    CREATE ROLE pr3;
    INSERT INTO t VALUES (3);
END $$)");
        int steps = 0;
        auto copy_at = [&](int step) {
            steps++;
            if (steps > 2) return;   // the first COMMIT's images
            const std::string sfx = std::format(".crash{}", step);
            fs::copy_file(cl, cl + sfx, fs::copy_options::overwrite_existing);
            fs::copy_file(db, db + sfx, fs::copy_options::overwrite_existing);
        };
        Database::set_two_phase_hook(copy_at);
        exec(a, "CALL p()");
        Database::set_two_phase_hook({});
        CHECK(steps == 4);   // two commits of both: the procedure's and the CALL's
        CHECK(has_role(a, "pr1"));
        CHECK_FALSE(has_role(a, "pr2"));
        CHECK(has_role(a, "pr3"));
        CHECK(column(a, "SELECT x FROM t ORDER BY x") == std::vector<std::string>{"1", "3"});
    }
    // A crash inside the procedure's COMMIT: both or neither.
    {
        auto a = open_alone(db + ".crash1");
        auto cluster = open_cluster(cl + ".crash1", [&](const UUID& m) { return a.decided(m); });
        REQUIRE(a.set_cluster(cluster));
        CHECK_FALSE(has_role(a, "pr1"));
        CHECK(count(a, "t") == "0");
    }
    {
        auto a = open_alone(db + ".crash2");
        auto cluster = open_cluster(cl + ".crash2", [&](const UUID& m) { return a.decided(m); });
        REQUIRE(a.set_cluster(cluster));
        CHECK(has_role(a, "pr1"));
        CHECK(count(a, "t") == "1");
    }
}

TEST_CASE("H-R12: waits across the cluster's and the databases' writers end", "[sql][cluster][hr12]")
{
    TempDir dir("wait");
    auto cluster = open_cluster(dir / "catalog.mdb");
    auto a = open_joined(dir / "a.mdb", cluster);
    auto b = open_joined(dir / "b.mdb", cluster);
    exec(a, "CREATE TABLE ta (x int)");
    exec(b, "CREATE TABLE tb (x int)");
    auto a2 = a.session();
    auto b2 = b.session();

    // a holds the cluster's writer (and its database's); b holds its database's
    // and asks for the cluster's: refused (same thread), not a hang.
    exec(a, "BEGIN");
    exec(a, "CREATE ROLE w_a");
    exec(b, "BEGIN");
    exec(b, "INSERT INTO tb VALUES (1)");
    const auto st = state_of(b, "CREATE ROLE w_b");
    CHECK((st == "40P01" || st == "55P03"));
    exec(b, "ROLLBACK");
    // a's own database's other session: its writer is a's.
    const auto st2 = state_of(a2, "INSERT INTO ta VALUES (1)");
    CHECK((st2 == "40P01" || st2 == "55P03"));
    exec(a, "INSERT INTO ta VALUES (2)");
    exec(a, "COMMIT");
    CHECK(has_role(b2, "w_a"));
    CHECK(column(a2, "SELECT x FROM ta") == std::vector<std::string>{"2"});
    // All free again.
    exec(b, "BEGIN");
    exec(b, "CREATE ROLE w_b");
    exec(b, "INSERT INTO tb VALUES (3)");
    exec(b, "COMMIT");
    CHECK(has_role(a, "w_b"));
    CHECK(count(b2, "tb") == "1");
}

TEST_CASE("H-R12: new references to a role dropped meanwhile, of every kind", "[sql][cluster][hr12]")
{
    TempDir dir("refs");
    auto cluster = open_cluster(dir / "catalog.mdb");
    auto a = open_joined(dir / "a.mdb", cluster);
    auto b = open_joined(dir / "b.mdb", cluster);
    exec(a, "CREATE TABLE t (x int)");
    const std::vector<std::string> refs = {
        "ALTER TABLE t OWNER TO victim",
        "GRANT SELECT ON t TO victim",
        "GRANT SELECT (x) ON t TO victim",
        "ALTER DEFAULT PRIVILEGES GRANT SELECT ON TABLES TO victim",
        "CREATE POLICY pv ON t TO victim USING (true)",
        "CREATE SCHEMA sv AUTHORIZATION victim",
        "CREATE FUNCTION fv() RETURNS int LANGUAGE sql AS 'SELECT 1'; ALTER FUNCTION fv() OWNER TO victim",
        "CREATE SEQUENCE qv; GRANT USAGE ON SEQUENCE qv TO victim",
    };
    for (const auto& r: refs) {
        INFO(r);
        exec(a, "CREATE ROLE victim");
        exec(a, "BEGIN");
        exec(a, r);
        exec(b, "DROP ROLE victim");
        CHECK(state_of(a, "COMMIT") == "40001");
        CHECK_FALSE(has_role(a, "victim"));
        // No reference survived: the role made again has none.
        exec(a, "CREATE ROLE victim");
        CHECK(column(a, "SELECT count(*) FROM pg_class c WHERE c.relowner = (SELECT oid FROM pg_roles WHERE rolname = 'victim') OR c.relacl::text LIKE '%victim%'")
              == std::vector<std::string>{"0"});
        exec(a, "DROP ROLE victim");
    }
    // A reference made in another database's committed object keeps DROP ROLE out.
    exec(a, "CREATE ROLE kept");
    exec(a, "GRANT SELECT ON t TO kept");
    auto r = b.exec("DROP ROLE kept");
    REQUIRE_FALSE(r);
    CHECK(sqlstate(r.error()) == "2BP01");
    CHECK(to_string(r.error()).find("1 object in database a") != std::string::npos);
    exec(a, "REVOKE SELECT ON t FROM kept");
    exec(b, "DROP ROLE kept");
}

TEST_CASE("H-R15: files whose memberships make a cycle together", "[sql][cluster][hr15]")
{
    TempDir dir("cycle");
    using V = std::vector<std::string>;
    {
        auto a = open_alone(dir / "a.mdb");
        exec(a, "CREATE ROLE x");
        exec(a, "CREATE ROLE y");
        exec(a, "GRANT x TO y");   // y a member of x
    }
    {
        auto b = open_alone(dir / "b.mdb");
        exec(b, "CREATE ROLE x");
        exec(b, "CREATE ROLE y");
        exec(b, "CREATE ROLE z");
        exec(b, "GRANT y TO x");   // x a member of y: with a's, a cycle
        exec(b, "GRANT z TO y");   // y a member of z: kept
    }
    auto cluster = open_cluster(dir / "catalog.mdb");
    auto a = open_joined(dir / "a.mdb", cluster);
    auto b = open_joined(dir / "b.mdb", cluster);
    // No role is a member of itself through others (PostgreSQL's
    // check_circularity): a's membership kept, b's that would close a cycle not.
    const auto loops = column(b, R"(WITH RECURSIVE m(member, role) AS (
            SELECT member, roleid FROM pg_auth_members
            UNION SELECT a.member, m.role FROM pg_auth_members a JOIN m ON a.roleid = m.member)
        SELECT count(*) FROM m WHERE member = role)");
    CHECK(loops == V{"0"});
    CHECK(column(b, "SELECT pg_has_role('y', 'x', 'MEMBER')::text") == V{"true"});
    CHECK(column(b, "SELECT pg_has_role('x', 'y', 'MEMBER')::text") == V{"false"});
    CHECK(column(b, "SELECT pg_has_role('y', 'z', 'MEMBER')::text") == V{"true"});
    CHECK(state_of(b, "GRANT y TO x") == "0LP01");
    (void)a;
}

TEST_CASE("H-R15: a file's role of a cluster role's name keeps the cluster's attributes", "[sql][cluster][hr15]")
{
    TempDir dir("attrs");
    using V = std::vector<std::string>;
    {
        auto a = open_alone(dir / "a.mdb");
        exec(a, "CREATE ROLE eve SUPERUSER CREATEROLE BYPASSRLS LOGIN PASSWORD 'pw'");
        exec(a, "CREATE ROLE mallory");
        exec(a, "GRANT pg_write_all_data TO mallory");
        exec(a, "CREATE TABLE t (x int)");
        exec(a, "ALTER TABLE t OWNER TO eve");
    }
    auto cluster = open_cluster(dir / "catalog.mdb");
    {
        auto o = open_joined(dir / "o.mdb", cluster);
        exec(o, "CREATE ROLE eve NOLOGIN");
    }
    auto a = open_joined(dir / "a.mdb", cluster);
    CHECK(column(a, "SELECT (rolsuper OR rolcreaterole OR rolbypassrls OR rolcanlogin)::text FROM pg_roles WHERE rolname = 'eve'") == V{"false"});
    CHECK(column(a, "SELECT (rolpassword IS NULL)::text FROM pg_authid WHERE rolname = 'eve'") == V{"true"});
    CHECK(column(a, "SELECT pg_get_userbyid(relowner) FROM pg_class WHERE relname = 't'") == V{"eve"});
    // A role new to the cluster comes with its file's memberships.
    CHECK(column(a, "SELECT pg_has_role('mallory', 'pg_write_all_data', 'MEMBER')::text") == V{"true"});
}

TEST_CASE("H-R15: a crash at each phase of a migration", "[sql][cluster][hr15]")
{
    TempDir dir("crash");
    HookReset reset;
    using V = std::vector<std::string>;
    const std::string cl = dir / "catalog.mdb", db = dir / "a.mdb";
    {
        auto a = open_alone(db);
        exec(a, "CREATE ROLE ann");
        exec(a, "CREATE ROLE staff");
        exec(a, "GRANT staff TO ann");
        exec(a, "CREATE TABLE t (x int)");
        exec(a, "ALTER TABLE t OWNER TO ann");
        exec(a, "GRANT SELECT ON t TO staff");
    }
    { auto cluster = open_cluster(cl); }
    fs::copy_file(cl, cl + ".before");
    fs::copy_file(db, db + ".before");
    int steps = 0;
    {
        auto cluster = open_cluster(cl);
        auto a = open_alone(db);
        Database::set_two_phase_hook([&](int step) {
            steps++;
            const std::string sfx = std::format(".crash{}", step);
            fs::copy_file(cl, cl + sfx, fs::copy_options::overwrite_existing);
            fs::copy_file(db, db + sfx, fs::copy_options::overwrite_existing);
        });
        REQUIRE(a.set_cluster(cluster));
        Database::set_two_phase_hook({});
    }
    REQUIRE(steps >= 2);
    // Each image: the migration all there or not at all; joined again, the
    // same roles, owners and grants, the roles once.
    for (int step = 1; step <= 2; step++) {
        const std::string sfx = std::format(".crash{}", step);
        auto a = open_alone(db + sfx);
        auto cluster = open_cluster(cl + sfx, [&](const UUID& m) { return a.decided(m); });
        REQUIRE(a.set_cluster(cluster));
        CHECK(column(a, "SELECT count(*) FROM pg_roles WHERE rolname IN ('ann', 'staff')") == V{"2"});
        CHECK(column(a, "SELECT pg_get_userbyid(relowner) FROM pg_class WHERE relname = 't'") == V{"ann"});
        CHECK(column(a, "SELECT relacl::text FROM pg_class WHERE relname = 't'") == V{"{ann=arwdDxtm/ann,staff=r/ann}"});
        CHECK(column(a, "SELECT pg_has_role('ann', 'staff', 'MEMBER')::text") == V{"true"});
    }
}

TEST_CASE("H-R15: many files of overlapping roles joined in turn", "[sql][cluster][hr15]")
{
    TempDir dir("many");
    using V = std::vector<std::string>;
    constexpr int Files = 6;
    for (int f = 0; f < Files; f++) {
        auto a = open_alone(dir / std::format("d{}.mdb", f));
        for (int r = 0; r < 4; r++) {
            const int k = (f + r) % 5;   // roles k0..k4, each file four of them
            exec(a, std::format("CREATE ROLE k{} {}", k, f % 2 ? "CREATEDB" : "NOCREATEDB"));
        }
        exec(a, "CREATE TABLE t (x int)");
        exec(a, std::format("ALTER TABLE t OWNER TO k{}", f % 5));
        exec(a, std::format("GRANT SELECT ON t TO k{}", (f + 1) % 5));
        exec(a, std::format("GRANT k{} TO k{}", (f + 2) % 5, (f + 3) % 5));
        exec(a, std::format("ALTER DATABASE d{} OWNER TO k{}", f, (f + 1) % 5));
    }
    auto cluster = open_cluster(dir / "catalog.mdb");
    std::vector<Database> dbs;
    for (int f = 0; f < Files; f++) dbs.push_back(open_joined(dir / std::format("d{}.mdb", f), cluster));
    auto& last = dbs.back();
    CHECK(column(last, "SELECT count(*) FROM pg_roles WHERE rolname LIKE 'k_'") == V{"5"});
    // The first file a role was in decides its attributes: k0..k3 file 0's
    // (NOCREATEDB), k4 file 1's (CREATEDB).
    CHECK(column(last, "SELECT string_agg(rolname || '=' || rolcreatedb::text, ',' ORDER BY rolname) FROM pg_roles WHERE rolname LIKE 'k_'")
          == V{"k0=false,k1=false,k2=false,k3=false,k4=true"});
    for (int f = 0; f < Files; f++) {
        auto& d = dbs[size_t(f)];
        CHECK(column(d, "SELECT pg_get_userbyid(relowner) FROM pg_class WHERE relname = 't'") == V{std::format("k{}", f % 5)});
        CHECK(column(d, std::format("SELECT pg_get_userbyid(datdba) FROM pg_database WHERE datname = 'd{}'", f))
              == V{std::format("k{}", (f + 1) % 5)});
        CHECK(column(d, std::format("SELECT has_table_privilege('k{}', 't', 'SELECT')::text", (f + 1) % 5)) == V{"true"});
    }
    const auto loops = column(last, R"(WITH RECURSIVE m(member, role) AS (
            SELECT member, roleid FROM pg_auth_members
            UNION SELECT a.member, m.role FROM pg_auth_members a JOIN m ON a.roleid = m.member)
        SELECT count(*) FROM m WHERE member = role)");
    CHECK(loops == V{"0"});
    // Any of them dropped: refused while a file refers to it.
    CHECK(state_of(last, "DROP ROLE k0") == "2BP01");
}
