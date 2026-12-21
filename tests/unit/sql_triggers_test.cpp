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

// Triggers, F5 (docs/sql-functions-design.md 7): a reopen of a file store
// (memory and OLTP) keeps a table's and a view's triggers, their WHEN, their
// arguments, their state; a trigger's writes in an EXCEPTION block undone with
// it; the statement's error undoes a trigger's writes. PostgreSQL's behaviour
// of the rest: tests/pgdiff/inputs/triggers.sql, triggers_regress.sql.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <string>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
}

std::string rows(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) FAIL(std::string(sql) + ": " + to_string(st.error()));
    std::string out;
    while (true) {
        auto r = st->step();
        if (!r) FAIL(std::string(sql) + ": " + to_string(r.error()));
        if (!*r) break;
        std::string line;
        for (size_t i = 0; i < st->column_count(); i++) {
            auto t = format(st->column(i));
            line += (i ? "|" : "") + (t ? std::string(*t) : std::string("null"));
        }
        out += (out.empty() ? "" : "\n") + line;
    }
    return out;
}

// A statement's notices: "SEVERITY: message", a line each (its context after '@').
std::string notices(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) FAIL(std::string(sql) + ": " + to_string(st.error()));
    while (true) {
        auto r = st->step();
        if (!r) FAIL(std::string(sql) + ": " + to_string(r.error()));
        if (!*r) break;
    }
    std::string out;
    for (const auto& n: st->notices()) {
        out += (out.empty() ? "" : "\n") + n.severity + ": " + n.message;
        if (!n.detail.empty()) out += " [" + n.detail + "]";
        if (!n.hint.empty()) out += " {" + n.hint + "}";
    }
    return out;
}

std::string error_of(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    if (r) return "none";
    std::string s = sqlstate(r.error()) + ": " + sql_message(r.error());
    if (auto d = sql_detail(r.error()); !d.empty()) s += "\nDETAIL: " + d;
    if (auto h = sql_hint(r.error()); !h.empty()) s += "\nHINT: " + h;
    if (auto c = sql_context(r.error()); !c.empty()) s += "\nCONTEXT: " + c;
    return s;
}

int position_of(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    return r ? -1 : sql_position(r.error());
}

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-trig-{}-{}.db", tag, ::getpid());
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


namespace {

const char* const Setup[] = {
    "CREATE TABLE log (id serial, s text)",
    "CREATE TABLE t (a int PRIMARY KEY, b text)",
    R"(CREATE FUNCTION lg() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN
          INSERT INTO log(s) VALUES (tg_name || ':' || tg_op || ':' || coalesce(tg_argv[0], '-'));
          IF tg_level = 'STATEMENT' THEN RETURN NULL; END IF;
          IF tg_op = 'DELETE' THEN RETURN old; END IF;
          new.b := upper(new.b);
          RETURN new;
        END $$)",
    "CREATE TRIGGER b BEFORE INSERT OR UPDATE ON t FOR EACH ROW WHEN (new.a > 0) EXECUTE FUNCTION lg('w')",
    "CREATE TRIGGER s AFTER DELETE ON t FOR EACH STATEMENT EXECUTE FUNCTION lg()",
    "CREATE TRIGGER off AFTER INSERT ON t FOR EACH ROW EXECUTE FUNCTION lg('off')",
    "ALTER TABLE t DISABLE TRIGGER off",
    "CREATE VIEW v AS SELECT a, b FROM t",
    R"(CREATE FUNCTION vi() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN INSERT INTO t VALUES (new.a + 100, new.b); RETURN new; END $$)",
    "CREATE TRIGGER vi INSTEAD OF INSERT ON v FOR EACH ROW EXECUTE FUNCTION vi()",
};

}

TEST_CASE("triggers: a reopen of a file store", "[sql][fn][trigger]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        TempFile f(kind == StoreKind::oltp ? "oltp" : "mem");
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            for (const char* s: Setup) exec(*db, s);
            exec(*db, "INSERT INTO t VALUES (1, 'x'), (-1, 'y')");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            exec(*db, "INSERT INTO t VALUES (2, 'z')");
            exec(*db, "INSERT INTO v VALUES (3, 'q')");
            exec(*db, "DELETE FROM t WHERE a < 0");
            CHECK(rows(*db, "SELECT a, b FROM t ORDER BY a") == "1|X\n2|Z\n103|Q");
            CHECK(rows(*db, "SELECT s FROM log ORDER BY id") == "b:INSERT:w\nb:INSERT:w\nb:INSERT:w\ns:DELETE:-");
            CHECK(rows(*db, "SELECT tgname, tgenabled FROM pg_trigger ORDER BY tgname") == "b|O\noff|D\ns|O\nvi|O");
            CHECK(rows(*db, "SELECT pg_get_triggerdef(oid, true) FROM pg_trigger WHERE tgname = 'b'")
                  == "CREATE TRIGGER b BEFORE INSERT OR UPDATE ON t FOR EACH ROW WHEN (new.a > 0) EXECUTE FUNCTION lg('w')");
            // Renamed, dropped: so after another reopen.
            exec(*db, "ALTER TRIGGER s ON t RENAME TO s2");
            exec(*db, "DROP TRIGGER vi ON v");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            CHECK(rows(*db, "SELECT tgname FROM pg_trigger ORDER BY tgname") == "b\noff\ns2");
            // The INSTEAD OF trigger gone: v is automatically updatable (P1a),
            // its row the table's (vi's a + 100 no more), t's own trigger b fired.
            CHECK(error_of(*db, "INSERT INTO v VALUES (4, 'r')") == "none");
            CHECK(rows(*db, "SELECT a, b FROM t WHERE a IN (4, 104)") == "4|R");
            exec(*db, "DROP FUNCTION lg() CASCADE");
            CHECK(rows(*db, "SELECT count(*) FROM pg_trigger") == "0");
        }
    }
}

TEST_CASE("triggers: writes undone with their statement", "[sql][fn][trigger]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        TempFile f(kind == StoreKind::oltp ? "undo-oltp" : "undo-mem");
        auto dbx = Database::open(f.path.string(), kind);
        REQUIRE(dbx);
        auto& db = *dbx;
        for (const char* s: Setup) exec(db, s);
        exec(db, "INSERT INTO t VALUES (1, 'x')");
        // The statement fails after its triggers wrote: their rows go with it.
        CHECK(error_of(db, "INSERT INTO t VALUES (5, 'a'), (1, 'dup')").starts_with("23505:"));
        CHECK(rows(db, "SELECT count(*) FROM log") == "1");
        // In an EXCEPTION block: the block's statement and its triggers' writes undone.
        exec(db, R"(CREATE FUNCTION tryit() RETURNS text LANGUAGE plpgsql AS $$
            BEGIN
              BEGIN
                INSERT INTO t VALUES (7, 'g');
                RAISE EXCEPTION 'no';
              EXCEPTION WHEN raise_exception THEN
                RETURN (SELECT count(*) FROM log)::text || '/' || (SELECT count(*) FROM t)::text;
              END;
            END $$)");
        CHECK(rows(db, "SELECT tryit()") == "1/1");
        // BEGIN ... ROLLBACK: a trigger made in it is gone.
        exec(db, "BEGIN");
        exec(db, "CREATE TRIGGER tmp AFTER INSERT ON t FOR EACH ROW EXECUTE FUNCTION lg('tmp')");
        exec(db, "INSERT INTO t VALUES (8, 'h')");
        CHECK(rows(db, "SELECT count(*) FROM log") == "3");
        exec(db, "ROLLBACK");
        exec(db, "INSERT INTO t VALUES (9, 'i')");
        CHECK(rows(db, "SELECT s FROM log ORDER BY id") == "b:INSERT:w\nb:INSERT:w");
        CHECK(rows(db, "SELECT tgname FROM pg_trigger WHERE tgname = 'tmp'") == "");
    }
}

TEST_CASE("triggers: the errors' messages", "[sql][fn][trigger]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    for (const char* s: Setup) exec(db, s);
    CHECK(error_of(db, "SELECT lg()")
          == "0A000: trigger functions can only be called as triggers\nCONTEXT: compilation of PL/pgSQL function \"lg\" near line 1");
    CHECK(error_of(db, "CREATE FUNCTION x(int) RETURNS trigger LANGUAGE plpgsql AS 'begin return new; end'")
          == "42P13: trigger functions cannot have declared arguments\nHINT: The arguments of the trigger can be accessed through "
             "TG_NARGS and TG_ARGV instead.\nCONTEXT: compilation of PL/pgSQL function \"x\" near line 1");
    CHECK(error_of(db, "CREATE FUNCTION x() RETURNS trigger LANGUAGE sql AS 'select 1'") == "42P13: SQL functions cannot return type trigger");
    CHECK(error_of(db, "CREATE TRIGGER x BEFORE INSERT ON t FOR EACH ROW EXECUTE FUNCTION nosuch()")
          == "42883: function nosuch() does not exist");
    CHECK(error_of(db, "CREATE TRIGGER b BEFORE INSERT ON t FOR EACH ROW EXECUTE FUNCTION lg()")
          == "42710: trigger \"b\" for relation \"t\" already exists");
    CHECK(error_of(db, "CREATE TRIGGER x INSTEAD OF INSERT ON t FOR EACH ROW EXECUTE FUNCTION lg()")
          == "42809: \"t\" is a table\nDETAIL: Tables cannot have INSTEAD OF triggers.");
    CHECK(error_of(db, "CREATE TRIGGER x BEFORE INSERT ON v FOR EACH ROW EXECUTE FUNCTION lg()")
          == "42809: \"v\" is a view\nDETAIL: Views cannot have row-level BEFORE or AFTER triggers.");
    CHECK(error_of(db, "CREATE TRIGGER x BEFORE TRUNCATE ON t FOR EACH ROW EXECUTE FUNCTION lg()")
          == "0A000: TRUNCATE FOR EACH ROW triggers are not supported");
    CHECK(error_of(db, "CREATE TRIGGER x BEFORE UPDATE OF zz ON t FOR EACH ROW EXECUTE FUNCTION lg()")
          == "42703: column \"zz\" of relation \"t\" does not exist");
    CHECK(error_of(db, "CREATE TRIGGER x BEFORE INSERT OR INSERT ON t FOR EACH ROW EXECUTE FUNCTION lg()")
          == "42601: duplicate trigger events specified at or near \"INSERT\"");
    CHECK(position_of(db, "CREATE TRIGGER x BEFORE INSERT OR INSERT ON t FOR EACH ROW EXECUTE FUNCTION lg()") == 35);
    CHECK(error_of(db, "CREATE TRIGGER x BEFORE UPDATE OR UPDATE OF a ON t FOR EACH ROW EXECUTE FUNCTION lg()")
          == "42601: duplicate trigger events specified at or near \"ON\"");
    CHECK(error_of(db, "CREATE TRIGGER x AFTER INSERT ON t REFERENCING NEW TABLE AS n FOR EACH STATEMENT EXECUTE FUNCTION lg()")
          .starts_with("0A000: transition tables (REFERENCING) are not supported yet"));
    CHECK(error_of(db, "CREATE CONSTRAINT TRIGGER x AFTER INSERT ON t FOR EACH ROW EXECUTE FUNCTION lg()")
          .starts_with("0A000: constraint triggers are not supported yet"));
    CHECK(error_of(db, "DROP TRIGGER nosuch ON t") == "42704: trigger \"nosuch\" for table \"t\" does not exist");
    CHECK(error_of(db, "DROP FUNCTION lg()").starts_with("2BP01: cannot drop function lg() because other objects depend on it"));
    CHECK(error_of(db, "ALTER TABLE t DROP COLUMN a").starts_with("2BP01: cannot drop column a of table t because other objects depend on it"));
    // A trigger's function's errors.
    exec(db, "CREATE FUNCTION one() RETURNS trigger LANGUAGE plpgsql AS 'begin return 1; end'");
    exec(db, "CREATE TRIGGER one BEFORE INSERT ON log FOR EACH ROW EXECUTE FUNCTION one()");
    CHECK(error_of(db, "INSERT INTO log(s) VALUES ('a')")
          == "42804: cannot return non-composite value from function returning composite type\n"
             "CONTEXT: PL/pgSQL function one() line 1 at RETURN");
    exec(db, "DROP TRIGGER one ON log");
    exec(db, "CREATE FUNCTION none_() RETURNS trigger LANGUAGE plpgsql AS 'begin end'");
    exec(db, "CREATE TRIGGER n BEFORE INSERT ON log FOR EACH ROW EXECUTE FUNCTION none_()");
    CHECK(error_of(db, "INSERT INTO log(s) VALUES ('a')")
          == "2F005: control reached end of trigger procedure without RETURN\nCONTEXT: PL/pgSQL function none_()");
    exec(db, "DROP TRIGGER n ON log");
    // DDL on a table its own statement's triggers run on: 55006.
    exec(db, "CREATE FUNCTION ddl() RETURNS trigger LANGUAGE plpgsql AS 'begin create index on log (s); return new; end'");
    exec(db, "CREATE TRIGGER d BEFORE INSERT ON log FOR EACH ROW EXECUTE FUNCTION ddl()");
    CHECK(error_of(db, "INSERT INTO log(s) VALUES ('a')").starts_with(
        "55006: cannot CREATE INDEX \"log\" because it is being used by active queries in this session"));
    exec(db, "DROP TRIGGER d ON log");
    // A row a BEFORE trigger changed before the statement wrote it: 27000.
    exec(db, "CREATE TABLE sr (id int, n int)");
    exec(db, "INSERT INTO sr VALUES (1, 0)");
    exec(db, "CREATE FUNCTION bump() RETURNS trigger LANGUAGE plpgsql AS 'begin update sr set n = n + 1; return old; end'");
    exec(db, "CREATE TRIGGER bump BEFORE DELETE ON sr FOR EACH ROW EXECUTE FUNCTION bump()");
    CHECK(error_of(db, "DELETE FROM sr")
          == "27000: tuple to be deleted was already modified by an operation triggered by the current command\n"
             "HINT: Consider using an AFTER trigger instead of a BEFORE trigger to propagate changes to other rows.");
    CHECK(rows(db, "SELECT n FROM sr") == "0");
}
