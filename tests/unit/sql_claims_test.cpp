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

// V8 (docs/sql-testing-plan.md): the claims of kb/embedded-sql.md that no other
// test shows, each by the API a program uses. The table of the claims and
// their tests is in docs/sql-testing-plan.md, "V8".

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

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
    if (!r) {
        FAIL(to_string(r.error()));
    }
}

// A statement's rows, each its values' texts joined by '|' (NULL for a null).
std::vector<std::string> rows(Statement& st)
{
    std::vector<std::string> r;
    while (true) {
        auto more = st.step();
        if (!more) FAIL(to_string(more.error()));
        if (!*more) break;
        std::string line;
        for (size_t c = 0; c < st.column_count(); c++) {
            line += (c ? "|" : "") + format(st.column(c)).value_or("NULL");
        }
        r.push_back(std::move(line));
    }
    st.reset();
    return r;
}

std::vector<std::string> rows(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(to_string(st.error()));
    return rows(*st);
}

std::string state_of(const Expected<bool>& r)
{
    return r ? std::string("none") : sqlstate(r.error());
}

using Lines = std::vector<std::string>;

}

TEST_CASE("claims: parameters, unbound and in a simple query", "[sql][claims]")
{
    auto db = open_db();
    // "A parameter left unbound reads NULL."
    auto st = db.prepare("SELECT $1::int IS NULL, $2::text");
    REQUIRE(st);
    CHECK(rows(*st) == Lines{"t|NULL"});
    REQUIRE(st->bind(2, Value::of_text(TypeId::text, "x")));
    CHECK(rows(*st) == Lines{"t|x"});

    // "exec refuses a statement reading $n with 42P02"; require_no_params() for
    // text a program did not write.
    auto r = db.exec("SELECT $1");
    REQUIRE(!r);
    CHECK(sqlstate(r.error()) == "42P02");
    auto q = db.prepare("SELECT $1");
    REQUIRE(q);
    auto check = q->require_no_params();
    REQUIRE(!check);
    CHECK(sqlstate(check.error()) == "42P02");
    auto none = db.prepare("SELECT 1");
    REQUIRE(none);
    CHECK(none->require_no_params());
}

TEST_CASE("claims: statements after DDL", "[sql][claims]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE t(a int, b int); INSERT INTO t VALUES (1, 2)");

    // "A Statement is re-planned after DDL to the table's new columns."
    auto plain = db.prepare("SELECT * FROM t");
    REQUIRE(plain);
    CHECK(rows(*plain) == Lines{"1|2"});
    // "... one after fix_result_shape() fails with 0A000 when its result's types change."
    auto fixed = db.prepare("SELECT * FROM t");
    REQUIRE(fixed);
    fixed->fix_result_shape();
    CHECK(rows(*fixed) == Lines{"1|2"});
    exec(db, "PREPARE named AS SELECT * FROM t");

    exec(db, "ALTER TABLE t ADD COLUMN c text DEFAULT 'z'");
    CHECK(rows(*plain) == Lines{"1|2|z"});
    CHECK(plain->column_count() == 3);
    CHECK(state_of(fixed->step()) == "0A000");
    // "a named PREPARE's" too.
    auto e = db.exec("EXECUTE named");
    REQUIRE(!e);
    CHECK(sqlstate(e.error()) == "0A000");

    // A change that keeps the result's types: the fixed statement runs.
    auto same = db.prepare("SELECT a FROM t");
    REQUIRE(same);
    same->fix_result_shape();
    exec(db, "ALTER TABLE t ADD COLUMN d int");
    CHECK(rows(*same) == Lines{"1"});
}

TEST_CASE("claims: errors from outside the engine, detached statements", "[sql][claims]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE t(a int)");

    // "a caller that parses statements itself reports its errors with fail_transaction()".
    db.fail_transaction();   // outside a transaction: nothing
    CHECK(db.transaction_status() == 'I');
    exec(db, "BEGIN; INSERT INTO t VALUES (1)");
    db.fail_transaction();
    CHECK(db.transaction_status() == 'E');
    auto r = db.exec("INSERT INTO t VALUES (2)");
    REQUIRE(!r);
    CHECK(sqlstate(r.error()) == "25P02");
    exec(db, "ROLLBACK");
    CHECK(rows(db, "SELECT count(*) FROM t") == Lines{"0"});

    // Another session's failed SET does not abort the open transaction
    // (it was set_detached's claim; a server's connections are sessions now).
    exec(db, "BEGIN; INSERT INTO t VALUES (1)");
    auto other = db.session();
    auto bad = other.set("no_such_parameter", "1");
    REQUIRE(!bad);
    auto shown = other.show("work_mem");
    REQUIRE(shown);
    CHECK(db.transaction_status() == 'T');
    exec(db, "COMMIT");
    CHECK(rows(db, "SELECT count(*) FROM t") == Lines{"1"});
}

// V8, found by the audit of docs/sql-tables-design.md T-c3: "$user" in the
// search path is the schema of the session's user, for names and for
// creation alike (it was the user's for current_schema only).
TEST_CASE("claims: \"$user\" in the search path", "[sql][claims]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE before_schema(a int)");
    CHECK(rows(db, "SELECT relnamespace::regnamespace FROM pg_class WHERE relname = 'before_schema'") == Lines{"public"});
    exec(db, "CREATE SCHEMA memoria");   // the default user's name
    exec(db, "CREATE TABLE x(a int); CREATE TABLE public.y(b int)");
    CHECK(rows(db, "SELECT current_schema, relnamespace::regnamespace FROM pg_class WHERE relname = 'x'")
          == Lines{"memoria|memoria"});
    CHECK(rows(db, "SELECT count(*) FROM y") == Lines{"0"});   // public after it
    exec(db, "CREATE TABLE memoria.y(c int)");
    CHECK(rows(db, "SELECT * FROM y") == Lines{});
    CHECK(db.prepare("SELECT c FROM y"));   // memoria.y, first
    exec(db, "CREATE ROLE bob");   // G7: a role to be
    exec(db, "SET session_authorization = 'bob'");
    CHECK(rows(db, "SELECT current_schema") == Lines{"public"});
    CHECK(db.prepare("SELECT b FROM y"));   // public.y now
}

// V8, P-b's claim made true: set_config(name, value, true) is the
// transaction's, as SET LOCAL.
TEST_CASE("claims: set_config with is_local", "[sql][claims]")
{
    auto db = open_db();
    exec(db, "BEGIN");
    CHECK(rows(db, "SELECT set_config('work_mem', '8MB', true)") == Lines{"8MB"});
    CHECK(rows(db, "SHOW work_mem") == Lines{"8MB"});
    exec(db, "COMMIT");
    CHECK(rows(db, "SHOW work_mem") == Lines{"4MB"});
    // Outside a transaction block: the statement's.
    CHECK(rows(db, "SELECT set_config('work_mem', '9MB', true)") == Lines{"9MB"});
    CHECK(rows(db, "SHOW work_mem") == Lines{"4MB"});
    // A plain one after a local one: the session's.
    exec(db, "BEGIN");
    rows(db, "SELECT set_config('work_mem', '8MB', true)");
    rows(db, "SELECT set_config('work_mem', '5MB', false)");
    exec(db, "COMMIT");
    CHECK(rows(db, "SHOW work_mem") == Lines{"5MB"});
}

// V8, docs/sql-tables-design.md T-f: a table whose primary key is one integer
// column keeps its rows by the key, with no index of its own.
TEST_CASE("claims: an integer primary key has no index", "[sql][claims]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE i(id int PRIMARY KEY, v text); CREATE TABLE s(id text PRIMARY KEY, v text)");
    exec(db, "INSERT INTO i VALUES (1, 'a'), (2, 'b'); INSERT INTO s VALUES ('1', 'a')");
    CHECK(rows(db, "SELECT pg_indexes_size('i')") == Lines{"0"});
    CHECK(rows(db, "SELECT pg_indexes_size('s') > 0") == Lines{"t"});
    // A shift of the keys that collides on the way: accepted (PostgreSQL checks
    // a unique key per row and refuses it; the clustered table checks at the end).
    exec(db, "UPDATE i SET id = id + 1");
    CHECK(rows(db, "SELECT id, v FROM i ORDER BY id") == (Lines{"2|a", "3|b"}));
}

namespace {

template <typename R>
std::string state(const R& r)
{
    return r ? std::string("none") : sqlstate(r.error());
}

}

// V8, docs/sql-tables-design.md T-c2: ALTER VIEW renames only a view; a rename
// rewrites the views reading the relation, leaving their CTEs' names and their
// own aliases.
TEST_CASE("claims: renames, ALTER VIEW and the views' texts", "[sql][claims]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE t(a int); INSERT INTO t VALUES (1)");
    CHECK(state(db.exec("ALTER VIEW t RENAME TO u")) == "42809");
    exec(db, "CREATE VIEW by_alias AS SELECT x.a FROM t x");
    exec(db, "CREATE VIEW by_name AS SELECT t.a FROM t");
    // `t` inside the view is its CTE, not the table.
    exec(db, "CREATE VIEW by_cte AS WITH t AS (SELECT 10 AS a) SELECT a FROM t");
    exec(db, "CREATE VIEW both_ AS WITH c AS (SELECT a FROM t) SELECT c.a FROM c");
    exec(db, "ALTER TABLE t RENAME TO t2");
    CHECK(rows(db, "SELECT * FROM by_alias") == Lines{"1"});
    CHECK(rows(db, "SELECT * FROM by_name") == Lines{"1"});
    CHECK(rows(db, "SELECT * FROM by_cte") == Lines{"10"});
    CHECK(rows(db, "SELECT * FROM both_") == Lines{"1"});
    exec(db, "ALTER VIEW by_cte RENAME TO by_cte2");
    CHECK(rows(db, "SELECT * FROM by_cte2") == Lines{"10"});
}

// V8, docs/sql-tables-design.md T-c3: 3F000 with no schema to create in, 2BP01
// for a schema with relations, the search path restored by ROLLBACK TO.
TEST_CASE("claims: schemas' errors and the search path's rollback", "[sql][claims][savepoints]")
{
    auto db = open_db();
    exec(db, "SET search_path TO nosuch");
    CHECK(state(db.exec("CREATE TABLE t(a int)")) == "3F000");
    exec(db, "RESET search_path");
    exec(db, "CREATE SCHEMA s; CREATE TABLE s.t(a int)");
    CHECK(state(db.exec("DROP SCHEMA s")) == "2BP01");
    CHECK(state(db.exec("DROP SCHEMA pg_catalog")) != "none");
    exec(db, "BEGIN");
    exec(db, "SET search_path TO s, public");
    exec(db, "SAVEPOINT a");
    exec(db, "SET search_path TO public");
    CHECK(db.show("search_path") == "public");
    exec(db, "ROLLBACK TO a");
    CHECK(db.show("search_path") == "s, public");
    exec(db, "ROLLBACK");
    CHECK(db.show("search_path") == "\"$user\", public");
    exec(db, "DROP SCHEMA s CASCADE");
}

// V8, docs/sql-session-messages-design.md S-c: ROLLBACK TO SAVEPOINT closes the
// cursors declared after the savepoint and keeps the earlier ones (PostgreSQL's).
TEST_CASE("claims: cursors and ROLLBACK TO", "[sql][claims][savepoints]")
{
    auto db = open_db();
    exec(db, "BEGIN");
    exec(db, "DECLARE before CURSOR FOR SELECT g FROM generate_series(1, 3) g");
    exec(db, "SAVEPOINT a");
    exec(db, "DECLARE after_ CURSOR WITH HOLD FOR SELECT 1");
    CHECK(rows(db, "FETCH 1 FROM before") == Lines{"1"});
    exec(db, "ROLLBACK TO a");
    CHECK(rows(db, "SELECT name FROM pg_cursors ORDER BY name") == Lines{"before"});
    exec(db, "SAVEPOINT probe");
    CHECK(state(db.exec("FETCH 1 FROM after_")) == "34000");
    exec(db, "ROLLBACK TO probe");
    // The fetch inside the rolled-back part is not undone (PostgreSQL's).
    CHECK(rows(db, "FETCH 1 FROM before") == Lines{"2"});
    exec(db, "SAVEPOINT b");
    exec(db, "DECLARE kept CURSOR FOR SELECT 1");
    exec(db, "RELEASE b");
    exec(db, "ROLLBACK TO a");
    CHECK(rows(db, "SELECT name FROM pg_cursors ORDER BY name") == Lines{"before"});
    exec(db, "COMMIT");
}
