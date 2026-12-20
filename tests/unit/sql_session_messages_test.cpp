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

// What a session hears besides rows (docs/sql-session-messages-design.md): an
// error's position (S1), notices (S2), SQL cursors (S3). The expected texts and
// positions are PostgreSQL 18's.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <format>
#include <string>
#include <thread>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

Database open_db()
{
    auto db = Database::open();
    REQUIRE(db);
    return std::move(*db);
}

// A statement's error: its SQLSTATE, message and position.
struct Failure {
    std::string state, message;
    int position{};
};

Failure failure(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (st) {
        auto r = st->step();
        if (r) return Failure{"none", "", 0};
        return Failure{sqlstate(r.error()), sql_message(r.error()), sql_position(r.error())};
    }
    return Failure{sqlstate(st.error()), sql_message(st.error()), sql_position(st.error())};
}

}

TEST_CASE("sql session: an error's position", "[sql][session]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE pt(id int, s text); CREATE VIEW pv AS SELECT id FROM pt"));
    struct Case {
        const char* sql;
        const char* state;
        int position;   // PostgreSQL's P for this text
    };
    for (const auto& c: {Case{"SELECT nope FROM pt", "42703", 8}, Case{"SELECT id, s, pt.zz FROM pt", "42703", 15},
                         Case{"SELECT * FROM nothere", "42P01", 15}, Case{"SELECT foo(1) FROM pt", "42883", 8},
                         Case{"SELECT 1 + 'a'::text", "42883", 10}, Case{"SELEC 1", "42601", 1},
                         Case{"SELECT id FROM pt WHERE s = 1", "42883", 27}, Case{"SELECT (SELECT x FROM pt)", "42703", 16},
                         Case{"SELECT id FROM pt p JOIN nothere2 q ON true", "42P01", 26},
                         Case{"SELECT count(*) FROM pt GROUP BY bad", "42703", 34}, Case{"SELECT 1 FROM pt ORDER BY nope2", "42703", 27},
                         Case{"SELECT (1", "42601", 10}, Case{"SELECT id FROM pv WHERE id = 'x'", "22P02", 30}}) {
        INFO(c.sql);
        const auto f = failure(db, c.sql);
        CHECK(f.state == c.state);
        CHECK(f.position == c.position);
        // The position is not in the message, the SQLSTATE is read as before.
        CHECK(f.message.find("SQLSTATE") == std::string::npos);
    }
    // PostgreSQL's message of a syntax error: the token, no line and column.
    CHECK(failure(db, "SELEC 1").message == "syntax error at or near \"SELEC\"");
    CHECK(failure(db, "SELECT (1").message == "syntax error at end of input");
    // Execution's errors have none, as PostgreSQL's.
    CHECK(failure(db, "SELECT 1 / 0").position == 0);
    CHECK(failure(db, "SELECT 1 / 0").state == "22012");
}

TEST_CASE("sql session: a position in characters of a script", "[sql][session]")
{
    auto db = open_db();
    // Database::exec runs a script's statements as parsed: positions in the script.
    const std::string script = "SELECT 'ééé'; SELECT missing";
    auto r = db.exec(script);
    REQUIRE(!r);
    CHECK(sql_position(r.error()) == 25);                 // bytes: 'ééé' is 6 of them
    CHECK(pg_error_position(r.error(), script) == 22);   // characters: 3
    // A statement prepared from its own text (msqld's simple Query): its offset in the script.
    auto st = db.prepare("SELECT missing");
    REQUIRE(!st);
    CHECK(sql_position(st.error()) == 8);
    CHECK(pg_error_position(st.error(), script, 14) == 19);
    auto none = db.exec("SELECT 1 / 0");
    REQUIRE(!none);
    CHECK(pg_error_position(none.error(), "SELECT 1 / 0") == 0);
}

namespace {

// A statement's notices, one line each: "SEVERITY STATE: message[ | detail]".
std::string notices_of(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(std::string(text) + ": " + to_string(st.error()));
    while (true) {
        auto r = st->step();
        if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
        if (!*r) break;
    }
    std::string out;
    for (const auto& n: st->notices()) {
        out += (out.empty() ? "" : "\n") + n.severity + " " + n.sqlstate + ": " + n.message;
        if (!n.detail.empty()) out += " | " + n.detail;
    }
    return out;
}

}

TEST_CASE("sql session: notices", "[sql][session]")
{
    auto db = open_db();
    // PostgreSQL 18's, statement by statement.
    CHECK(notices_of(db, "DROP TABLE IF EXISTS nx1, nx2")
          == "NOTICE 00000: table \"nx1\" does not exist, skipping\nNOTICE 00000: table \"nx2\" does not exist, skipping");
    CHECK(notices_of(db, "DROP VIEW IF EXISTS nv") == "NOTICE 00000: view \"nv\" does not exist, skipping");
    CHECK(notices_of(db, "DROP INDEX IF EXISTS ni") == "NOTICE 00000: index \"ni\" does not exist, skipping");
    CHECK(notices_of(db, "DROP SCHEMA IF EXISTS ns") == "NOTICE 00000: schema \"ns\" does not exist, skipping");
    CHECK(notices_of(db, "CREATE TABLE nt(a int)").empty());
    CHECK(notices_of(db, "CREATE TABLE IF NOT EXISTS nt(a int)") == "NOTICE 42P07: relation \"nt\" already exists, skipping");
    CHECK(notices_of(db, "CREATE INDEX nti ON nt(a)").empty());
    CHECK(notices_of(db, "CREATE INDEX IF NOT EXISTS nti ON nt(a)") == "NOTICE 42P07: relation \"nti\" already exists, skipping");
    CHECK(notices_of(db, "CREATE SCHEMA IF NOT EXISTS public") == "NOTICE 42P06: schema \"public\" already exists, skipping");
    CHECK(notices_of(db, "ALTER TABLE IF EXISTS nx RENAME TO ny") == "NOTICE 00000: relation \"nx\" does not exist, skipping");
    CHECK(notices_of(db, "ALTER TABLE IF EXISTS nx ADD COLUMN b int") == "NOTICE 00000: relation \"nx\" does not exist, skipping");
    CHECK(notices_of(db, "ALTER TABLE nt ADD COLUMN IF NOT EXISTS a int")
          == "NOTICE 42701: column \"a\" of relation \"nt\" already exists, skipping");
    CHECK(notices_of(db, "ALTER TABLE nt DROP COLUMN IF EXISTS zz")
          == "NOTICE 00000: column \"zz\" of relation \"nt\" does not exist, skipping");
    {
        auto st = db.prepare("CREATE TABLE IF NOT EXISTS nt AS SELECT 1");
        REQUIRE(st);
        REQUIRE(st->step());
        CHECK(st->tag() == "CREATE TABLE AS");
        CHECK(st->notices().size() == 1);
    }
    // CASCADE: one dropped named, more counted with each in the DETAIL.
    REQUIRE(db.exec("CREATE VIEW nvv AS SELECT * FROM nt"));
    CHECK(notices_of(db, "DROP TABLE nt CASCADE") == "NOTICE 00000: drop cascades to view nvv");
    REQUIRE(db.exec("CREATE TABLE ca(x int); CREATE VIEW cv1 AS SELECT * FROM ca; CREATE VIEW cv2 AS SELECT * FROM cv1"));
    CHECK(notices_of(db, "DROP TABLE ca CASCADE")
          == "NOTICE 00000: drop cascades to 2 other objects | drop cascades to view cv1\ndrop cascades to view cv2");
    REQUIRE(db.exec("CREATE SCHEMA cs; CREATE TABLE cs.t(x int); CREATE VIEW cs.v AS SELECT * FROM cs.t"));
    CHECK(notices_of(db, "DROP SCHEMA cs CASCADE")
          == "NOTICE 00000: drop cascades to 2 other objects | drop cascades to table cs.t\ndrop cascades to view cs.v");
    REQUIRE(db.exec("CREATE TABLE cb(x int, y int); CREATE VIEW cbv AS SELECT y FROM cb"));
    CHECK(notices_of(db, "ALTER TABLE cb DROP COLUMN y CASCADE") == "NOTICE 00000: drop cascades to view cbv");
    // Transactions' warnings; the statement goes on.
    CHECK(notices_of(db, "COMMIT") == "WARNING 25P01: there is no transaction in progress");
    CHECK(notices_of(db, "ROLLBACK") == "WARNING 25P01: there is no transaction in progress");
    REQUIRE(db.exec("BEGIN"));
    CHECK(notices_of(db, "BEGIN") == "WARNING 25001: there is already a transaction in progress");
    CHECK(db.in_transaction());
    CHECK(notices_of(db, "ROLLBACK").empty());
    // A run's notices are its own: the next run starts with none.
    auto st = db.prepare("DROP TABLE IF EXISTS gone");
    REQUIRE(st);
    REQUIRE(st->step());
    CHECK(st->notices().size() == 1);
    st->reset();
    REQUIRE(st->step());
    CHECK(st->notices().size() == 1);
}

namespace {

// A statement's rows, one line each, "a|b" (NULL for none), and its tag.
std::string rows_of(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) return "error " + sqlstate(st.error());
    std::string out;
    while (true) {
        auto r = st->step();
        if (!r) return "error " + sqlstate(r.error());
        if (!*r) break;
        std::string line;
        for (size_t c = 0; c < st->column_count(); c++) line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        out += (out.empty() ? "" : ";") + line;
    }
    return out + " (" + st->tag() + ")";
}

}

TEST_CASE("sql session: cursors' directions", "[sql][session][cursor]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE ct(id int, s text); INSERT INTO ct SELECT i, 'r' || i FROM generate_series(1, 5) i; BEGIN"));
    CHECK(rows_of(db, "DECLARE c SCROLL CURSOR FOR SELECT id, s FROM ct ORDER BY id") == " (DECLARE CURSOR)");
    // PostgreSQL 18's rows and tags, in this order.
    struct Case {
        const char* sql;
        const char* rows;
    };
    for (const auto& c: {Case{"FETCH c", "1|r1 (FETCH 1)"}, Case{"FETCH 2 FROM c", "2|r2;3|r3 (FETCH 2)"},
                         Case{"FETCH NEXT IN c", "4|r4 (FETCH 1)"}, Case{"FETCH PRIOR FROM c", "3|r3 (FETCH 1)"},
                         Case{"FETCH FIRST c", "1|r1 (FETCH 1)"}, Case{"FETCH LAST c", "5|r5 (FETCH 1)"},
                         Case{"FETCH ABSOLUTE 2 c", "2|r2 (FETCH 1)"}, Case{"FETCH ABSOLUTE -2 c", "4|r4 (FETCH 1)"},
                         Case{"FETCH RELATIVE 1 c", "5|r5 (FETCH 1)"}, Case{"FETCH RELATIVE -3 c", "2|r2 (FETCH 1)"},
                         Case{"FETCH RELATIVE 0 c", "2|r2 (FETCH 1)"}, Case{"FETCH FORWARD 10 c", "3|r3;4|r4;5|r5 (FETCH 3)"},
                         Case{"FETCH c", " (FETCH 0)"}, Case{"FETCH BACKWARD 2 c", "5|r5;4|r4 (FETCH 2)"},
                         Case{"FETCH BACKWARD ALL c", "3|r3;2|r2;1|r1 (FETCH 3)"},
                         Case{"FETCH FORWARD ALL c", "1|r1;2|r2;3|r3;4|r4;5|r5 (FETCH 5)"}, Case{"MOVE ABSOLUTE 3 c", " (MOVE 1)"},
                         Case{"MOVE FORWARD 10 c", " (MOVE 2)"}, Case{"MOVE BACKWARD 2 c", " (MOVE 2)"},
                         Case{"FETCH ALL c", "5|r5 (FETCH 1)"}, Case{"FETCH -1 c", "5|r5 (FETCH 1)"},
                         Case{"FETCH FORWARD -2 c", "4|r4;3|r3 (FETCH 2)"}, Case{"FETCH ABSOLUTE 0 c", " (FETCH 0)"},
                         Case{"FETCH ABSOLUTE 100 c", " (FETCH 0)"}, Case{"FETCH ABSOLUTE -100 c", " (FETCH 0)"}}) {
        INFO(c.sql);
        CHECK(rows_of(db, c.sql) == c.rows);
    }
    // NO SCROLL: forward only (55000).
    REQUIRE(db.exec("DECLARE n NO SCROLL CURSOR FOR SELECT id FROM ct ORDER BY id"));
    CHECK(rows_of(db, "FETCH 2 n") == "1;2 (FETCH 2)");
    CHECK(rows_of(db, "FETCH ABSOLUTE 4 n") == "4 (FETCH 1)");
    CHECK(rows_of(db, "FETCH PRIOR n") == "error 55000");
    REQUIRE(db.exec("ROLLBACK; BEGIN; DECLARE n NO SCROLL CURSOR FOR SELECT id FROM ct ORDER BY id"));
    CHECK(rows_of(db, "FETCH RELATIVE 0 n") == " (FETCH 0)");
    CHECK(rows_of(db, "FETCH n") == "1 (FETCH 1)");
    CHECK(rows_of(db, "FETCH RELATIVE 0 n") == "error 55000");
    REQUIRE(db.exec("ROLLBACK"));
}

TEST_CASE("sql session: cursors' lives", "[sql][session][cursor]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE ct(id int); INSERT INTO ct SELECT i FROM generate_series(1, 5) i"));
    CHECK(rows_of(db, "DECLARE c0 CURSOR FOR SELECT * FROM ct") == "error 25P01");
    CHECK(rows_of(db, "FETCH c0") == "error 34000");
    REQUIRE(db.exec("BEGIN; DECLARE c CURSOR FOR SELECT 1"));
    CHECK(rows_of(db, "DECLARE c CURSOR FOR SELECT 2") == "error 42P03");
    REQUIRE(db.exec("ROLLBACK"));
    CHECK(rows_of(db, "FETCH c") == "error 34000");
    // A cursor's rows are DECLARE's: later writes are not seen.
    REQUIRE(db.exec("BEGIN; DECLARE h CURSOR WITH HOLD FOR SELECT id FROM ct WHERE id > 3 ORDER BY id; "
                    "DECLARE w CURSOR WITHOUT HOLD FOR SELECT 1 AS one; INSERT INTO ct VALUES (9)"));
    CHECK(rows_of(db, "SELECT name, statement, is_holdable, is_binary, is_scrollable FROM pg_cursors ORDER BY name")
          == "h|DECLARE h CURSOR WITH HOLD FOR SELECT id FROM ct WHERE id > 3 ORDER BY id|t|f|t;"
             "w|DECLARE w CURSOR WITHOUT HOLD FOR SELECT 1 AS one|f|f|t (SELECT 2)");
    // now() is the transaction's (Q-R35): not after the cursor's creation.
    CHECK(rows_of(db, "SELECT creation_time >= now(), creation_time < now() + interval '1 minute' FROM pg_cursors LIMIT 1") == "t|t (SELECT 1)");
    REQUIRE(db.exec("COMMIT"));
    // At the commit: WITHOUT HOLD closed, WITH HOLD kept.
    CHECK(rows_of(db, "SELECT name FROM pg_cursors") == "h (SELECT 1)");
    CHECK(rows_of(db, "FETCH ALL h") == "4;5 (FETCH 2)");
    CHECK(rows_of(db, "FETCH w") == "error 34000");
    // A WITH HOLD one declared in a transaction rolled back goes with it.
    REQUIRE(db.exec("BEGIN; DECLARE h2 CURSOR WITH HOLD FOR SELECT 1; ROLLBACK"));
    CHECK(rows_of(db, "FETCH h2") == "error 34000");
    CHECK(rows_of(db, "FETCH h") == " (FETCH 0)");
    // ... and one of a failed transaction too; an earlier one stays.
    REQUIRE(db.exec("BEGIN; DECLARE h3 CURSOR WITH HOLD FOR SELECT 1"));
    REQUIRE(!db.exec("SELECT 1 / 0"));
    REQUIRE(db.exec("COMMIT"));
    CHECK(rows_of(db, "SELECT name FROM pg_cursors") == "h (SELECT 1)");
    CHECK(rows_of(db, "DECLARE x CURSOR WITH HOLD FOR SELECT 'x' AS x") == " (DECLARE CURSOR)");
    CHECK(rows_of(db, "CLOSE x") == " (CLOSE CURSOR)");
    CHECK(rows_of(db, "CLOSE x") == "error 34000");
    CHECK(rows_of(db, "CLOSE ALL") == " (CLOSE CURSOR ALL)");
    CHECK(rows_of(db, "SELECT count(*) FROM pg_cursors") == "0 (SELECT 1)");
    CHECK(rows_of(db, "BEGIN; DECLARE b BINARY CURSOR FOR SELECT 1").starts_with("error"));
    REQUIRE(db.exec("ROLLBACK"));
    // Parameters, as a protocol's DECLARE binds them.
    REQUIRE(db.exec("BEGIN"));
    auto st = db.prepare("DECLARE p CURSOR FOR SELECT id FROM ct WHERE id > $1 ORDER BY id");
    REQUIRE(st);
    REQUIRE(st->bind(1, Value::of_int(TypeId::int4, 4)));
    REQUIRE(st->step());
    CHECK(rows_of(db, "FETCH ALL p") == "5;9 (FETCH 2)");
    // FETCH's columns are its cursor's, known when it is prepared.
    auto f = db.prepare("FETCH 0 FROM p");
    REQUIRE(f);
    REQUIRE(f->column_count() == 1);
    CHECK(f->column_name(0) == "id");
    REQUIRE(db.exec("ROLLBACK"));
}

TEST_CASE("sql session: each session's cursors", "[sql][session][cursor]")
{
    auto db = open_db();
    // A server's sessions swap their settings in and out: each has its own cursors.
    const auto a = db.settings();
    REQUIRE(db.exec("DECLARE h CURSOR WITH HOLD FOR SELECT 1 AS one"));
    const auto with_h = db.settings();
    REQUIRE(with_h.cursors);
    db.set_settings(Database::Settings{});
    CHECK(rows_of(db, "FETCH h") == "error 34000");
    CHECK(rows_of(db, "SELECT count(*) FROM pg_cursors") == "0 (SELECT 1)");
    REQUIRE(db.exec("DECLARE h CURSOR WITH HOLD FOR SELECT 2 AS two"));
    CHECK(rows_of(db, "FETCH h") == "2 (FETCH 1)");
    db.set_settings(with_h);
    CHECK(rows_of(db, "FETCH h") == "1 (FETCH 1)");
    (void)a;
}

TEST_CASE("sql session: the cursor statements' words are names too", "[sql][session][cursor]")
{
    auto db = open_db();
    // Keywords now, names and bare labels as before (PostgreSQL's unreserved ones).
    REQUIRE(db.exec("CREATE TABLE move(close int, prior int, no int, forward int, \"cursor\" int, hold int, scroll int)"));
    REQUIRE(db.exec("INSERT INTO move VALUES (1, 2, 3, 4, 5, 6, 7)"));
    CHECK(rows_of(db, "SELECT close, prior, no, forward, cursor, hold, scroll FROM move") == "1|2|3|4|5|6|7 (SELECT 1)");
    CHECK(rows_of(db, "SELECT 1 prior, 2 forward, 3 no, m.close FROM move m") == "1|2|3|1 (SELECT 1)");
    CHECK(rows_of(db, "SELECT x.no FROM move AS x") == "3 (SELECT 1)");
    CHECK(rows_of(db, "SELECT count(*) FROM pg_get_keywords() WHERE word IN ('declare', 'cursor', 'fetch', 'move', 'close') AND catcode = 'U'")
          == "4 (SELECT 1)");
}

// docs/sql-testing-plan.md, V0: SQL's prepared statements, one namespace with
// a server's named ones (Database::add_prepared). PostgreSQL 19's texts
// (tests/pgdiff/inputs/prepare_execute.sql compares them).
TEST_CASE("sql session: PREPARE, EXECUTE, DEALLOCATE", "[sql][session]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE pe(id int PRIMARY KEY, v text, d date)"));
    REQUIRE(db.exec("PREPARE ins(int, text) AS INSERT INTO pe VALUES ($1, $2, '2026-01-01')"));
    auto run = [&](std::string_view text) {
        auto st = db.prepare(text);
        REQUIRE(st);
        std::string rows;
        while (true) {
            auto more = st->step();
            REQUIRE(more);
            if (!*more) break;
            for (size_t c = 0; c < st->column_count(); c++) rows += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
            rows += ";";
        }
        return st->tag() + " " + rows;
    };
    CHECK(run("EXECUTE ins(1, 'a')") == "INSERT 0 1 ");
    CHECK(run("EXECUTE ins('2', 'b')") == "INSERT 0 1 ");
    REQUIRE(db.exec("PREPARE q AS SELECT id, v FROM pe WHERE id >= $1 ORDER BY id"));
    CHECK(run("EXECUTE q(1)") == "SELECT 2 1|a;2|b;");
    {
        auto st = db.prepare("EXECUTE q(2)");
        REQUIRE(st);
        REQUIRE(st->column_count() == 2);
        CHECK(st->column_name(1) == "v");
    }
    // A DML statement's parameters typed by the statement (a date from a string).
    REQUIRE(db.exec("PREPARE dd AS INSERT INTO pe VALUES ($1, 'x', $2)"));
    CHECK(run("EXECUTE dd(9, '2026-02-02')") == "INSERT 0 1 ");

    CHECK(failure(db, "PREPARE q AS SELECT 1").state == "42P05");
    CHECK(failure(db, "EXECUTE nosuch").state == "26000");
    CHECK(failure(db, "EXECUTE q('x')").message == "invalid input syntax for type integer: \"x\"");
    {
        auto r = db.exec("EXECUTE q(1, 2)");
        REQUIRE(!r);
        CHECK(sqlstate(r.error()) == "42601");
        CHECK(sql_message(r.error()) == "wrong number of parameters for prepared statement \"q\"");
        CHECK(sql_detail(r.error()) == "Expected 1 parameters but got 2.");
    }
    // Not undone by a rollback.
    REQUIRE(db.exec("BEGIN; PREPARE inside AS SELECT 42; ROLLBACK"));
    CHECK(run("EXECUTE inside") == "SELECT 1 42;");
    CHECK(run("SELECT name, from_sql FROM pg_prepared_statements ORDER BY name") ==
          "SELECT 4 dd|t;ins|t;inside|t;q|t;");

    CHECK(run("DEALLOCATE q") == "DEALLOCATE ");
    CHECK(failure(db, "EXECUTE q(1)").state == "26000");
    CHECK(failure(db, "DEALLOCATE q").state == "26000");
    CHECK(run("DEALLOCATE ALL") == "DEALLOCATE ALL ");
    CHECK(failure(db, "EXECUTE ins(5, 'e')").state == "26000");

    // A server's named statement: EXECUTE's too, its name taken once.
    auto st = db.prepare("SELECT $1::int + 1");
    REQUIRE(st);
    REQUIRE(db.add_prepared("proto", *st));
    CHECK(!db.add_prepared("proto", *st));
    CHECK(failure(db, "PREPARE proto AS SELECT 1").state == "42P05");
    CHECK(run("EXECUTE proto(41)") == "SELECT 1 42;");
    CHECK(run("SELECT from_sql FROM pg_prepared_statements") == "SELECT 1 f;");
    CHECK(db.find_prepared("proto").has_value());
    CHECK(db.drop_prepared("proto"));
    CHECK(!db.drop_prepared("proto"));
}

TEST_CASE("sql session: a constraint's error has PostgreSQL's DETAIL", "[sql][session]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE cd(id int PRIMARY KEY, v text NOT NULL, n int CHECK (n > 0)); INSERT INTO cd VALUES (1, 'a', 1)"));
    auto detail = [&](std::string_view text) {
        auto r = db.exec(text);
        REQUIRE(!r);
        return sqlstate(r.error()) + " " + sql_message(r.error()) + " / " + sql_detail(r.error());
    };
    CHECK(detail("INSERT INTO cd VALUES (1, 'b', 2)") ==
          "23505 duplicate key value violates unique constraint \"cd_pkey\" / Key (id)=(1) already exists.");
    CHECK(detail("INSERT INTO cd VALUES (2, NULL, 2)") ==
          "23502 null value in column \"v\" of relation \"cd\" violates not-null constraint / Failing row contains (2, null, 2).");
    CHECK(detail("UPDATE cd SET n = 0") ==
          "23514 new row for relation \"cd\" violates check constraint \"cd_n_check\" / Failing row contains (1, a, 0).");
    // An error without one.
    auto r = db.exec("SELECT nosuch");
    REQUIRE(!r);
    CHECK(sql_detail(r.error()).empty());
}

// docs/sql-notify-design.md: an embedded session's LISTEN / NOTIFY, and two
// sessions of one database (a server's, through Settings).
TEST_CASE("sql session: LISTEN and NOTIFY", "[sql][session][notify]")
{
    auto db = open_db();
    auto texts = [](const std::vector<Notification>& ns) {
        std::string r;
        for (const auto& n: ns) r += n.channel + ":" + n.payload + ";";
        return r;
    };
    REQUIRE(db.exec("LISTEN ch"));
    REQUIRE(db.exec("NOTIFY ch, 'one'; NOTIFY other, 'unheard'"));
    CHECK(texts(db.take_notifications()) == "ch:one;");
    CHECK(db.take_notifications().empty());
    REQUIRE(db.exec("BEGIN; NOTIFY ch, 'x'; NOTIFY ch, 'x'; SELECT pg_notify('ch', 'y')"));
    CHECK(db.take_notifications().empty());
    REQUIRE(db.exec("COMMIT"));
    CHECK(texts(db.take_notifications()) == "ch:x;ch:y;");
    REQUIRE(db.exec("BEGIN; NOTIFY ch, 'gone'; ROLLBACK"));
    CHECK(db.take_notifications().empty());

    // Two sessions: the registry delivers to the other's inbox and wakes it.
    db.set_session(101);
    auto first = db.settings();
    db.set_settings(Database::Settings{});
    int woken = 0;
    db.set_session(202, [&] { woken++; });
    REQUIRE(db.exec("LISTEN ch"));
    auto second = db.settings();
    db.set_settings(first);
    REQUIRE(db.exec("NOTIFY ch, 'both'"));
    CHECK(woken == 1);
    const auto got = second.take_notifications();
    REQUIRE(got.size() == 1);
    CHECK(got[0].pid == 101);
    CHECK(got[0].payload == "both");
    CHECK(texts(db.take_notifications()) == "ch:both;");
    // An ended session receives nothing, its wake not called.
    second.end_session();
    REQUIRE(db.exec("NOTIFY ch, 'after'"));
    CHECK(woken == 1);
    CHECK(second.take_notifications().empty());
}

// P-R10 (docs/parallelism-review.md): pg_sleep waits, a cancel and
// statement_timeout end it; pg_cancel_backend, pg_terminate_backend of the
// session itself fail its statement as PostgreSQL's (57014, 57P01); of no
// session: false and a WARNING. An embedded database's sessions all have the
// process's pid (pg_backend_pid): one of them is the session itself.
TEST_CASE("sql session: pg_sleep and signals to sessions", "[sql][session][interrupt]")
{
    using namespace std::chrono_literals;
    auto db = open_db();
    auto t0 = std::chrono::steady_clock::now();
    CHECK(failure(db, "SELECT pg_sleep(0.2), pg_sleep(NULL), pg_sleep(-1), pg_sleep('NaN')").state == "none");
    CHECK(std::chrono::steady_clock::now() - t0 >= 200ms);

    auto intr = db.interrupt();
    t0 = std::chrono::steady_clock::now();
    std::thread canceller([intr] {
        std::this_thread::sleep_for(100ms);
        intr->request();
    });
    const auto cancelled = failure(db, "SELECT pg_sleep(30)");
    canceller.join();
    CHECK(cancelled.state == "57014");
    CHECK(cancelled.message == "canceling statement due to user request");
    REQUIRE(db.exec("SET statement_timeout = 50"));
    const auto timed_out = failure(db, "SELECT pg_sleep(30)");
    REQUIRE(db.exec("SET statement_timeout = 0"));
    CHECK(timed_out.state == "57014");
    CHECK(timed_out.message == "canceling statement due to statement timeout");
    CHECK(std::chrono::steady_clock::now() - t0 < 5s);

    const auto self_cancel = failure(db, "SELECT pg_cancel_backend(pg_backend_pid())");
    CHECK(self_cancel.state == "57014");
    const auto self_terminate = failure(db, "SELECT pg_terminate_backend(pg_backend_pid())");
    CHECK(self_terminate.state == "57P01");
    CHECK(self_terminate.message == "terminating connection due to administrator command");

    CHECK(notices_of(db, "SELECT pg_cancel_backend(999999), pg_terminate_backend(999999, 10)")
          == "WARNING 01000: PID 999999 is not a PostgreSQL backend process\n"
             "WARNING 01000: PID 999999 is not a PostgreSQL backend process");
    auto other = db.session();
    auto pid = other.prepare("SELECT pg_backend_pid()");
    REQUIRE(pid);
    REQUIRE(pid->step());
    const auto other_pid = pid->column(0).i;
    CHECK(other_pid == ::getpid());
    CHECK(failure(db, std::format("SELECT pg_cancel_backend({})", other_pid)).state == "57014");
    CHECK(failure(db, std::format("SELECT pg_terminate_backend({}, -1)", other_pid)).state == "22023");
    CHECK(failure(db, "SELECT pg_sleep('x')").state == "22P02");
}

// docs/msqld-databases-design.md, D3, D5: CREATE, DROP, ALTER DATABASE are a
// server's: without one 0A000; their options checked by the engine; with a
// server's hooks they reach it (DROP's IF EXISTS a notice when it had none),
// and pg_database, pg_stat_activity list its databases.
TEST_CASE("sql session: a server's databases", "[sql][session][databases]")
{
    auto db = open_db();
    const auto none = failure(db, "CREATE DATABASE x");
    CHECK(none.state == "0A000");
    CHECK(none.message == "CREATE DATABASE needs a server of many databases");
    CHECK(failure(db, "DROP DATABASE x").state == "0A000");
    CHECK(failure(db, "ALTER DATABASE x RENAME TO y").state == "0A000");
    CHECK(failure(db, "CREATE DATABASE x bogus 1").message == "option \"bogus\" not recognized");
    CHECK(failure(db, "CREATE DATABASE x bogus 1").position == 19);
    CHECK(failure(db, "CREATE DATABASE x TEMPLATE a TEMPLATE b").message == "conflicting or redundant options");
    CHECK(failure(db, "CREATE DATABASE x ENCODING 'LATIN1'").state == "0A000");
    CHECK(failure(db, "CREATE DATABASE x LOCALE 'en_US.UTF-8'").state == "0A000");
    CHECK(failure(db, "CREATE DATABASE x IS_TEMPLATE true").state == "0A000");
    CHECK(failure(db, "CREATE DATABASE x CONNECTION LIMIT 5").state == "0A000");
    CHECK(failure(db, "CREATE DATABASE x TABLESPACE nope").state == "42704");
    CHECK(failure(db, "DROP DATABASE x WITH (nope)").message == "unrecognized DROP DATABASE option \"nope\"");
    REQUIRE(db.exec("BEGIN"));
    CHECK(failure(db, "DROP DATABASE x").message == "DROP DATABASE cannot run inside a transaction block");
    REQUIRE(db.exec("ROLLBACK"));
    // "database" is still a name.
    REQUIRE(db.exec("CREATE TABLE database(database int)"));
    CHECK(failure(db, "SELECT database FROM database").state == "none");

    // A server: its hooks called, its databases listed.
    std::vector<std::string> calls;
    auto other = std::make_shared<Database>(db.session());
    Database::ServerHooks hooks;
    hooks.databases = [&] {
        return std::vector<Database::DatabaseRow>{{"postgres", 5, nullptr}, {"two", 16384, other}};
    };
    hooks.create_database = [&](int32_t, const std::string& name, const std::string& templ, const std::string&) -> Expected<void> {
        calls.push_back("create " + name + " " + templ);
        return {};
    };
    hooks.drop_database = [&](int32_t, const std::string& name, bool force) -> Expected<bool> {
        calls.push_back("drop " + name + (force ? " force" : ""));
        return name == "two";
    };
    hooks.rename_database = [&](int32_t, const std::string& name, const std::string& target) -> Expected<void> {
        calls.push_back("rename " + name + " " + target);
        return {};
    };
    db.set_server_hooks(std::move(hooks));
    db.set_name("postgres");
    // CL5: OWNER a role (an unknown one refused).
    CHECK(failure(db, "CREATE DATABASE n3 OWNER me").state == "42704");
    REQUIRE(db.exec("CREATE ROLE me"));
    REQUIRE(db.exec("CREATE DATABASE \"New\" WITH TEMPLATE = two OWNER me; CREATE DATABASE n2 TEMPLATE template0"));
    REQUIRE(db.exec("DROP DATABASE two (FORCE); ALTER DATABASE a RENAME TO b"));
    CHECK(notices_of(db, "DROP DATABASE IF EXISTS gone") == "NOTICE 00000: database \"gone\" does not exist, skipping");
    CHECK(failure(db, "DROP DATABASE gone").state == "3D000");
    CHECK(calls == std::vector<std::string>{"create New two", "create n2 template0", "drop two force", "rename a b", "drop gone", "drop gone"});
    auto st = db.prepare("SELECT string_agg(oid || ':' || datname, ',' ORDER BY oid), current_database() FROM pg_database");
    REQUIRE(st);
    REQUIRE(st->step());
    CHECK(std::string(st->column(0).s) == "5:postgres,16384:two");
    CHECK(std::string(st->column(1).s) == "postgres");
}
