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

// Foreign keys, FK1 (docs/sql-foreign-keys-design.md): laws L1 (integrity),
// L3 (RESTRICT against NO ACTION), L5 (dependencies), the DDL's errors with
// PostgreSQL's texts and codes, the catalog's rows, a reopen.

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

int64_t one(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(std::string(text) + ": " + to_string(st.error()));
    auto r = st->step();
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
    REQUIRE(*r);
    return st->column(0).i;
}

std::string text(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) FAIL(std::string(sql) + ": " + to_string(st.error()));
    std::string out;
    while (true) {
        auto r = st->step();
        if (!r) FAIL(std::string(sql) + ": " + to_string(r.error()));
        if (!*r) break;
        out += (out.empty() ? "" : "\n") + std::string(st->column(0).s);
    }
    return out;
}

// The error of a statement: "SQLSTATE: message" and its detail and hint, each on a line when there.
std::string error_of(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    if (r) return "none";
    std::string s = sqlstate(r.error()) + ": " + sql_message(r.error());
    if (auto d = sql_detail(r.error()); !d.empty()) s += "\nDETAIL: " + d;
    if (auto h = sql_hint(r.error()); !h.empty()) s += "\nHINT: " + h;
    return s;
}

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-fk-{}-{}.db", tag, ::getpid());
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

TEST_CASE("sql foreign keys: L1, a child's key is a parent's", "[sql][fk]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE p (id int PRIMARY KEY, name text UNIQUE)");
    exec(db, "CREATE TABLE c (id int PRIMARY KEY, pid int REFERENCES p, pname text REFERENCES p(name))");
    exec(db, "INSERT INTO p VALUES (1, 'a'), (2, 'b')");
    exec(db, "INSERT INTO c VALUES (10, 1, 'a'), (11, NULL, NULL)");   // MATCH SIMPLE: a NULL is not checked
    CHECK(error_of(db, "INSERT INTO c VALUES (12, 3, NULL)") ==
          "23503: insert or update on table \"c\" violates foreign key constraint \"c_pid_fkey\"\n"
          "DETAIL: Key (pid)=(3) is not present in table \"p\".");
    CHECK(error_of(db, "UPDATE c SET pname = 'z' WHERE id = 10") ==
          "23503: insert or update on table \"c\" violates foreign key constraint \"c_pname_fkey\"\n"
          "DETAIL: Key (pname)=(z) is not present in table \"p\".");
    // The statement's error undid its rows.
    CHECK(one(db, "SELECT count(*) FROM c") == 2);
    // ON CONFLICT DO UPDATE's rows, and COPY's (insert_rows), are checked too.
    CHECK(error_of(db, "INSERT INTO c VALUES (10, 7, NULL) ON CONFLICT (id) DO UPDATE SET pid = excluded.pid") ==
          "23503: insert or update on table \"c\" violates foreign key constraint \"c_pid_fkey\"\n"
          "DETAIL: Key (pid)=(7) is not present in table \"p\".");
    // A row referencing one the statement writes (PostgreSQL's checks at the statement's end).
    exec(db, "CREATE TABLE tree (id int PRIMARY KEY, up int REFERENCES tree)");
    exec(db, "INSERT INTO tree VALUES (2, 1), (1, NULL), (3, 2)");
    CHECK(error_of(db, "INSERT INTO tree VALUES (4, 4), (5, 6)") ==
          "23503: insert or update on table \"tree\" violates foreign key constraint \"tree_up_fkey\"\n"
          "DETAIL: Key (up)=(6) is not present in table \"tree\".");
    // A parent row removed while referenced; one moved and back in one statement is not.
    CHECK(error_of(db, "DELETE FROM p WHERE id = 1") ==
          "23503: update or delete on table \"p\" violates foreign key constraint \"c_pid_fkey\" on table \"c\"\n"
          "DETAIL: Key (id)=(1) is still referenced from table \"c\".");
    exec(db, "DELETE FROM p WHERE id = 2");
    exec(db, "INSERT INTO p VALUES (2, 'b')");
    exec(db, "UPDATE p SET id = CASE id WHEN 1 THEN 2 ELSE 1 END");   // NO ACTION: the keys are there after
    CHECK(error_of(db, "DELETE FROM tree WHERE id = 2") ==
          "23503: update or delete on table \"tree\" violates foreign key constraint \"tree_up_fkey\" on table \"tree\"\n"
          "DETAIL: Key (id)=(2) is still referenced from table \"tree\".");
    exec(db, "DELETE FROM tree");   // all of them: none referenced after
    // Keys of several columns, any order, MATCH FULL; values of other types.
    exec(db, "CREATE TABLE m (a int, b int, PRIMARY KEY (a, b))");
    exec(db, "CREATE TABLE mc (x int, y int, FOREIGN KEY (y, x) REFERENCES m (b, a) MATCH FULL)");
    exec(db, "INSERT INTO m VALUES (1, 2)");
    exec(db, "INSERT INTO mc VALUES (1, 2), (NULL, NULL)");
    CHECK(error_of(db, "INSERT INTO mc VALUES (2, 1)") ==
          "23503: insert or update on table \"mc\" violates foreign key constraint \"mc_y_x_fkey\"\n"
          "DETAIL: Key (y, x)=(1, 2) is not present in table \"m\".");
    CHECK(error_of(db, "INSERT INTO mc VALUES (NULL, 2)") ==
          "23503: insert or update on table \"mc\" violates foreign key constraint \"mc_y_x_fkey\"\n"
          "DETAIL: MATCH FULL does not allow mixing of null and nonnull key values.");
    CHECK(error_of(db, "DELETE FROM m") ==
          "23503: update or delete on table \"m\" violates foreign key constraint \"mc_y_x_fkey\" on table \"mc\"\n"
          "DETAIL: Key (b, a)=(2, 1) is still referenced from table \"mc\".");   // the foreign key's order (ri_ReportViolation)
    // Types: the parent key's operator family, or an implicit cast of the
    // child's type to the parent's (PostgreSQL's ATAddForeignKeyConstraint).
    CHECK(error_of(db, "CREATE TABLE n (w numeric REFERENCES p)").starts_with("42804"));
    exec(db, "CREATE TABLE n (v bigint REFERENCES p)");
    exec(db, "INSERT INTO n VALUES (1)");
    CHECK(error_of(db, "INSERT INTO n VALUES (3000000000)").starts_with("23503"));
    exec(db, "CREATE TABLE nk (k numeric PRIMARY KEY)");
    exec(db, "CREATE TABLE nr (i int REFERENCES nk)");
    exec(db, "INSERT INTO nk VALUES (1.5), (2)");
    exec(db, "INSERT INTO nr VALUES (2)");
    CHECK(error_of(db, "INSERT INTO nr VALUES (1)").starts_with("23503"));
    CHECK(error_of(db, "DELETE FROM nk WHERE k = 2").starts_with("23503"));
    exec(db, "DELETE FROM nk WHERE k = 1.5");
}

TEST_CASE("sql foreign keys: L3, RESTRICT is checked at once", "[sql][fk]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE p (id int PRIMARY KEY)");
    exec(db, "CREATE TABLE na (id int REFERENCES p)");
    exec(db, "CREATE TABLE re (id int REFERENCES p ON UPDATE RESTRICT ON DELETE RESTRICT)");
    exec(db, "INSERT INTO p VALUES (1), (2)");
    exec(db, "INSERT INTO na VALUES (1), (2)");
    exec(db, "UPDATE p SET id = 3 - id");   // NO ACTION: 1 and 2 are there after
    exec(db, "INSERT INTO re VALUES (1)");
    CHECK(error_of(db, "UPDATE p SET id = 3 - id") ==
          "23503: update or delete on table \"p\" violates RESTRICT setting of foreign key constraint \"re_id_fkey\" on table \"re\"\n"
          "DETAIL: Key (id)=(1) is referenced from table \"re\".");
}

TEST_CASE("sql foreign keys: L5, dependencies", "[sql][fk]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE p (id int PRIMARY KEY, k int)");
    exec(db, "CREATE UNIQUE INDEX p_k ON p (k)");
    exec(db, "CREATE TABLE c (id int REFERENCES p, k int REFERENCES p (k))");
    CHECK(error_of(db, "DROP TABLE p") ==
          "2BP01: cannot drop table p because other objects depend on it\n"
          "DETAIL: constraint c_id_fkey on table c depends on table p\n"
          "constraint c_k_fkey on table c depends on table p\n"
          "HINT: Use DROP ... CASCADE to drop the dependent objects too.");
    CHECK(error_of(db, "DROP INDEX p_k") ==
          "2BP01: cannot drop index p_k because other objects depend on it\n"
          "DETAIL: constraint c_k_fkey on table c depends on index p_k\n"
          "HINT: Use DROP ... CASCADE to drop the dependent objects too.");
    CHECK(error_of(db, "ALTER TABLE p DROP COLUMN k") ==
          "2BP01: cannot drop column k of table p because other objects depend on it\n"
          "DETAIL: constraint c_k_fkey on table c depends on column k of table p\n"
          "HINT: Use DROP ... CASCADE to drop the dependent objects too.");
    CHECK(error_of(db, "TRUNCATE p") ==
          "0A000: cannot truncate a table referenced in a foreign key constraint\n"
          "DETAIL: Table \"c\" references \"p\".\n"
          "HINT: Truncate table \"c\" at the same time, or use TRUNCATE ... CASCADE.");
    exec(db, "INSERT INTO p VALUES (1, 1)");
    exec(db, "INSERT INTO c VALUES (1, 1)");
    exec(db, "TRUNCATE p, c");
    exec(db, "INSERT INTO p VALUES (1, 1)");
    exec(db, "INSERT INTO c VALUES (1, 1)");
    exec(db, "TRUNCATE p CASCADE");
    CHECK(one(db, "SELECT count(*) FROM c") == 0);
    // A child's column dropped drops its foreign key.
    exec(db, "ALTER TABLE c DROP COLUMN id");
    CHECK(text(db, "SELECT conname FROM pg_constraint WHERE contype = 'f'") == "c_k_fkey");
    exec(db, "DROP INDEX p_k CASCADE");
    CHECK(one(db, "SELECT count(*) FROM pg_constraint WHERE contype = 'f'") == 0);
    exec(db, "ALTER TABLE c ADD CONSTRAINT back FOREIGN KEY (k) REFERENCES p");
    exec(db, "DROP TABLE p CASCADE");
    CHECK(one(db, "SELECT count(*) FROM pg_constraint WHERE contype = 'f'") == 0);
    // Temporary and permanent tables do not reference each other (42P16).
    exec(db, "CREATE TABLE q (id int PRIMARY KEY)");
    CHECK(error_of(db, "CREATE TEMP TABLE tq (id int REFERENCES q)") ==
          "42P16: constraints on temporary tables may reference only temporary tables");
    exec(db, "CREATE TEMP TABLE tp (id int PRIMARY KEY)");
    CHECK(error_of(db, "CREATE TABLE pq (id int REFERENCES tp)") ==
          "42P16: constraints on permanent tables may reference only permanent tables");
    exec(db, "CREATE TEMP TABLE tc (id int REFERENCES tp)");
    exec(db, "DISCARD TEMP");
}

TEST_CASE("sql foreign keys: the DDL's errors", "[sql][fk]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE p (id int PRIMARY KEY, t text, u int)");
    exec(db, "CREATE TABLE np (id int)");
    exec(db, "CREATE VIEW v AS SELECT 1 AS id");
    CHECK(error_of(db, "CREATE TABLE c (id int REFERENCES nope)") == "42P01: relation \"nope\" does not exist");
    CHECK(error_of(db, "CREATE TABLE c (id int REFERENCES v)") == "42809: referenced relation \"v\" is not a table");
    CHECK(error_of(db, "CREATE TABLE c (id int REFERENCES np)") == "42704: there is no primary key for referenced table \"np\"");
    CHECK(error_of(db, "CREATE TABLE c (id int REFERENCES p (u))") ==
          "42830: there is no unique constraint matching given keys for referenced table \"p\"");
    CHECK(error_of(db, "CREATE TABLE c (id int REFERENCES p (nope))") ==
          "42703: column \"nope\" referenced in foreign key constraint does not exist");
    CHECK(error_of(db, "CREATE TABLE c (id int, FOREIGN KEY (nope) REFERENCES p)") ==
          "42703: column \"nope\" referenced in foreign key constraint does not exist");
    CHECK(error_of(db, "CREATE TABLE c (a int, b int, FOREIGN KEY (a, b) REFERENCES p)") ==
          "42830: number of referencing and referenced columns for foreign key disagree");
    CHECK(error_of(db, "CREATE TABLE c (t text REFERENCES p)") ==
          "42804: foreign key constraint \"c_t_fkey\" cannot be implemented\n"
          "DETAIL: Key columns \"t\" of the referencing table and \"id\" of the referenced table are of incompatible types: text and integer.");
    CHECK(error_of(db, "CREATE TABLE c (id int CONSTRAINT x REFERENCES p, CONSTRAINT x CHECK (id > 0))") ==
          "42710: constraint \"x\" for relation \"c\" already exists");
    CHECK(error_of(db, "CREATE TABLE c (id int REFERENCES p MATCH PARTIAL)") == "0A000: MATCH PARTIAL not yet implemented");
    CHECK(error_of(db, "CREATE TABLE c (id int REFERENCES p INITIALLY DEFERRED NOT DEFERRABLE)") ==
          "42601: constraint declared INITIALLY DEFERRED must be DEFERRABLE");
    CHECK(error_of(db, "CREATE TABLE c (id int REFERENCES p DEFERRABLE NOT DEFERRABLE)") ==
          "42601: multiple DEFERRABLE/NOT DEFERRABLE clauses not allowed");
    CHECK(error_of(db, "CREATE TABLE c (id int REFERENCES p INITIALLY DEFERRED INITIALLY IMMEDIATE)") ==
          "42601: multiple INITIALLY IMMEDIATE/DEFERRED clauses not allowed");
    CHECK(error_of(db, "CREATE TABLE c (id int REFERENCES p (id, id))") ==
          "42830: foreign key referenced-columns list must not contain duplicates");
    CHECK(error_of(db, "CREATE TABLE c (id int REFERENCES p ON UPDATE SET NULL (id))") ==
          "0A000: a column list with SET NULL is only supported for ON DELETE actions");
    CHECK(error_of(db, "CREATE TABLE c (id int, x int, FOREIGN KEY (id) REFERENCES p ON DELETE SET NULL (x))") ==
          "42P10: column \"x\" referenced in ON DELETE SET action must be part of foreign key");
    exec(db, "CREATE TABLE c (id int REFERENCES p DEFERRABLE)");
    CHECK(error_of(db, "ALTER TABLE c ADD UNIQUE (id) NOT VALID") == "0A000: UNIQUE constraints cannot be marked NOT VALID");
    CHECK(error_of(db, "ALTER TABLE c ADD PRIMARY KEY (id) NOT VALID") == "0A000: PRIMARY KEY constraints cannot be marked NOT VALID");
    CHECK(error_of(db, "ALTER TABLE c DROP CONSTRAINT nope") == "42704: constraint \"nope\" of relation \"c\" does not exist");
    CHECK(error_of(db, "ALTER TABLE c VALIDATE CONSTRAINT nope") == "42704: constraint \"nope\" of relation \"c\" does not exist");
    CHECK(error_of(db, "ALTER TABLE p DROP CONSTRAINT p_pkey") ==
          "2BP01: cannot drop constraint p_pkey on table p because other objects depend on it\n"
          "DETAIL: constraint c_id_fkey on table c depends on index p_pkey\n"
          "HINT: Use DROP ... CASCADE to drop the dependent objects too.");
}

TEST_CASE("sql foreign keys: ALTER TABLE ADD, NOT VALID, VALIDATE, DROP", "[sql][fk]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE p (id int PRIMARY KEY)");
    exec(db, "CREATE TABLE c (id int)");
    exec(db, "INSERT INTO p VALUES (1)");
    exec(db, "INSERT INTO c VALUES (1), (2)");
    CHECK(error_of(db, "ALTER TABLE c ADD CONSTRAINT c_fk FOREIGN KEY (id) REFERENCES p") ==
          "23503: insert or update on table \"c\" violates foreign key constraint \"c_fk\"\n"
          "DETAIL: Key (id)=(2) is not present in table \"p\".");
    exec(db, "ALTER TABLE c ADD CONSTRAINT c_fk FOREIGN KEY (id) REFERENCES p NOT VALID");
    CHECK(text(db, "SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE conname = 'c_fk'") ==
          "FOREIGN KEY (id) REFERENCES p(id) NOT VALID");
    CHECK(one(db, "SELECT count(*) FROM pg_constraint WHERE conname = 'c_fk' AND NOT convalidated") == 1);
    CHECK(error_of(db, "INSERT INTO c VALUES (3)").starts_with("23503"));   // new rows are checked
    CHECK(error_of(db, "ALTER TABLE c VALIDATE CONSTRAINT c_fk").starts_with("23503"));
    exec(db, "DELETE FROM c WHERE id = 2");
    exec(db, "ALTER TABLE c VALIDATE CONSTRAINT c_fk");
    CHECK(one(db, "SELECT count(*) FROM pg_constraint WHERE conname = 'c_fk' AND convalidated") == 1);
    exec(db, "ALTER TABLE c DROP CONSTRAINT c_fk");
    exec(db, "ALTER TABLE c DROP CONSTRAINT IF EXISTS c_fk");
    exec(db, "INSERT INTO c VALUES (3)");
    // ADD COLUMN ... REFERENCES: the rows' new column checked.
    exec(db, "ALTER TABLE c ADD COLUMN pid int REFERENCES p");
    CHECK(error_of(db, "ALTER TABLE c ADD COLUMN qid int DEFAULT 5 REFERENCES p").starts_with("23503"));
    exec(db, "ALTER TABLE c ADD COLUMN rid int DEFAULT 1 REFERENCES p");
    CHECK(text(db, "SELECT conname FROM pg_constraint WHERE contype = 'f' ORDER BY 1") == "c_pid_fkey\nc_rid_fkey");
}

TEST_CASE("sql foreign keys: the catalog's rows", "[sql][fk]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE m (a int, b int, PRIMARY KEY (a, b))");
    exec(db, "CREATE TABLE mc (x int, y int, CONSTRAINT f FOREIGN KEY (y, x) REFERENCES m (b, a) MATCH FULL ON DELETE RESTRICT DEFERRABLE)");
    CHECK(text(db, "SELECT concat_ws(' ', contype, confrelid::regclass, conkey::text, confkey::text, confupdtype, confdeltype, "
                   "confmatchtype, condeferrable, conindid::regclass) FROM pg_constraint WHERE conname = 'f'") ==
          "f m {2,1} {2,1} a r f t m_pkey");
    CHECK(text(db, "SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE conname = 'f'") ==
          "FOREIGN KEY (y, x) REFERENCES m(b, a) MATCH FULL ON DELETE RESTRICT DEFERRABLE");
    CHECK(text(db, "SELECT concat_ws(' ', unique_constraint_name, match_option, update_rule, delete_rule) "
                   "FROM information_schema.referential_constraints") == "m_pkey FULL NO ACTION RESTRICT");
    CHECK(text(db, "SELECT concat_ws(' ', column_name, ordinal_position, position_in_unique_constraint) "
                   "FROM information_schema.key_column_usage WHERE constraint_name = 'f' ORDER BY ordinal_position") ==
          "y 1 2\nx 2 1");
    CHECK(text(db, "SELECT concat_ws(' ', table_name, column_name) FROM information_schema.constraint_column_usage "
                   "WHERE constraint_name = 'f' ORDER BY column_name") == "m a\nm b");
    CHECK(text(db, "SELECT concat_ws(' ', constraint_type, is_deferrable) FROM information_schema.table_constraints "
                   "WHERE constraint_name = 'f'") == "FOREIGN KEY YES");
}

TEST_CASE("sql foreign keys: over renames and a reopen", "[sql][fk]")
{
    TempFile f("reopen");
    {
        auto db = Database::open(f.path.string());
        REQUIRE(db);
        exec(*db, "CREATE TABLE p (id int PRIMARY KEY, k text UNIQUE)");
        exec(*db, "CREATE TABLE c (a int, pid int REFERENCES p, pk text, CONSTRAINT ck FOREIGN KEY (pk) REFERENCES p (k))");
        exec(*db, "INSERT INTO p VALUES (1, 'x')");
        exec(*db, "INSERT INTO c VALUES (0, 1, 'x')");
        exec(*db, "ALTER TABLE p RENAME TO pp");
        exec(*db, "ALTER TABLE pp RENAME COLUMN id TO ident");
        exec(*db, "ALTER TABLE c RENAME COLUMN pid TO ppid");
        exec(*db, "ALTER TABLE c DROP COLUMN a");   // the columns after it move, their attnums do not
        REQUIRE(db->close());
    }
    {
        auto db = Database::open(f.path.string());
        REQUIRE(db);
        CHECK(text(*db, "SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE contype = 'f' ORDER BY conname") ==
              "FOREIGN KEY (ppid) REFERENCES pp(ident)\nFOREIGN KEY (pk) REFERENCES pp(k)");
        CHECK(error_of(*db, "INSERT INTO c VALUES (2, 'x')") ==
              "23503: insert or update on table \"c\" violates foreign key constraint \"c_pid_fkey\"\n"
              "DETAIL: Key (ppid)=(2) is not present in table \"pp\".");
        CHECK(error_of(*db, "DELETE FROM pp").starts_with("23503"));
        exec(*db, "INSERT INTO c VALUES (1, NULL)");
    }
}

TEST_CASE("sql foreign keys: L2, the actions", "[sql][fk]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE p (id int PRIMARY KEY)");
    exec(db, "CREATE TABLE c (id int PRIMARY KEY, pid int REFERENCES p ON DELETE CASCADE ON UPDATE CASCADE)");
    exec(db, "CREATE TABLE g (id int PRIMARY KEY, cid int REFERENCES c ON DELETE SET NULL ON UPDATE CASCADE)");
    exec(db, "CREATE TABLE h (id int, gid int DEFAULT 0 REFERENCES g ON DELETE SET DEFAULT)");
    exec(db, "INSERT INTO p VALUES (1), (2)");
    exec(db, "INSERT INTO c VALUES (10, 1), (11, 1), (12, 2)");
    exec(db, "INSERT INTO g VALUES (100, 10), (101, 11), (102, 12), (0, NULL)");
    exec(db, "INSERT INTO h VALUES (1, 100), (2, 101), (3, 0)");
    // ON UPDATE CASCADE: the children's keys follow, through two tables.
    exec(db, "UPDATE p SET id = 5 WHERE id = 1");
    CHECK(one(db, "SELECT count(*) FROM c WHERE pid = 5") == 2);
    exec(db, "UPDATE c SET id = id + 100");
    CHECK(one(db, "SELECT sum(cid) FROM g") == 110 + 111 + 112);
    // SET DEFAULT: the default must be a key (ri_setdefault's lookup).
    exec(db, "DELETE FROM g WHERE id = 101");
    CHECK(one(db, "SELECT gid FROM h WHERE id = 2") == 0);
    CHECK(error_of(db, "DELETE FROM g WHERE id = 0") ==
          "23503: update or delete on table \"g\" violates foreign key constraint \"h_gid_fkey\" on table \"h\"\n"
          "DETAIL: Key (id)=(0) is still referenced from table \"h\".");
    // ON DELETE CASCADE, then SET NULL a level down.
    exec(db, "DELETE FROM p");
    CHECK(one(db, "SELECT count(*) FROM c") == 0);
    CHECK(one(db, "SELECT count(*) FROM g WHERE cid IS NULL") == 3);
    // A deep self-reference: a worklist, not a recursion.
    exec(db, "CREATE TABLE t (id int PRIMARY KEY, up int REFERENCES t ON DELETE CASCADE)");
    exec(db, "INSERT INTO t SELECT g, CASE WHEN g = 1 THEN NULL ELSE g - 1 END FROM generate_series(1, 20000) g");
    exec(db, "DELETE FROM t WHERE id = 2");
    CHECK(one(db, "SELECT count(*) FROM t") == 1);
    // A child's constraints hold under an action, with PostgreSQL's CONTEXT.
    exec(db, "CREATE TABLE q (a int, b int, UNIQUE (a, b))");
    exec(db, "CREATE TABLE qd (x int, y int NOT NULL, FOREIGN KEY (x, y) REFERENCES q (a, b) ON DELETE SET NULL)");
    exec(db, "INSERT INTO q VALUES (1, 2)");
    exec(db, "INSERT INTO qd VALUES (1, 2)");
    auto r = db.exec("DELETE FROM q");
    REQUIRE(!r);
    CHECK(sqlstate(r.error()) == "23502");
    CHECK(sql_context(r.error()) ==
          "SQL statement \"UPDATE ONLY \"public\".\"qd\" SET \"x\" = NULL, \"y\" = NULL WHERE $1 OPERATOR(pg_catalog.=) \"x\" AND $2 OPERATOR(pg_catalog.=) \"y\"\"");
    // RESTRICT's own words.
    exec(db, "CREATE TABLE r (id int PRIMARY KEY)");
    exec(db, "CREATE TABLE rr (id int REFERENCES r ON DELETE RESTRICT)");
    exec(db, "INSERT INTO r VALUES (1)");
    exec(db, "INSERT INTO rr VALUES (1)");
    CHECK(error_of(db, "DELETE FROM r") ==
          "23503: update or delete on table \"r\" violates RESTRICT setting of foreign key constraint \"rr_id_fkey\" on table \"rr\"\n"
          "DETAIL: Key (id)=(1) is referenced from table \"rr\".");
    // A cycle of cascades ends: each row removed once.
    exec(db, "CREATE TABLE ca (id int PRIMARY KEY, b int)");
    exec(db, "CREATE TABLE cb (id int PRIMARY KEY, a int REFERENCES ca ON DELETE CASCADE)");
    exec(db, "ALTER TABLE ca ADD FOREIGN KEY (b) REFERENCES cb ON DELETE CASCADE");
    exec(db, "INSERT INTO ca VALUES (1, NULL)");
    exec(db, "INSERT INTO cb VALUES (1, 1)");
    exec(db, "UPDATE ca SET b = 1");
    exec(db, "DELETE FROM ca");
    CHECK(one(db, "SELECT count(*) FROM cb") == 0);
}

TEST_CASE("sql foreign keys: FK3, deferred checks", "[sql][fk]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE p (id int PRIMARY KEY)");
    exec(db, "CREATE TABLE c (id int, pid int REFERENCES p DEFERRABLE INITIALLY DEFERRED)");
    exec(db, "CREATE TABLE i (id int, pid int CONSTRAINT i_fk REFERENCES p DEFERRABLE)");
    // L1 at COMMIT: a child before its parent passes; a parent never made fails the
    // COMMIT, which rolls the transaction back.
    exec(db, "BEGIN");
    exec(db, "INSERT INTO c VALUES (1, 1)");
    exec(db, "INSERT INTO p VALUES (1)");
    exec(db, "COMMIT");
    exec(db, "BEGIN");
    exec(db, "INSERT INTO c VALUES (2, 2)");
    CHECK(error_of(db, "COMMIT") ==
          "23503: insert or update on table \"c\" violates foreign key constraint \"c_pid_fkey\"\n"
          "DETAIL: Key (pid)=(2) is not present in table \"p\".");
    CHECK(one(db, "SELECT count(*) FROM c") == 1);
    // Outside a block a deferred key is the statement's.
    CHECK(error_of(db, "INSERT INTO c VALUES (3, 3)").starts_with("23503"));
    // A parent's key removed: only if still gone at COMMIT.
    exec(db, "BEGIN");
    exec(db, "DELETE FROM p WHERE id = 1");
    exec(db, "INSERT INTO p VALUES (1)");
    exec(db, "COMMIT");
    exec(db, "BEGIN");
    exec(db, "DELETE FROM p WHERE id = 1");
    CHECK(error_of(db, "COMMIT") ==
          "23503: update or delete on table \"p\" violates foreign key constraint \"c_pid_fkey\" on table \"c\"\n"
          "DETAIL: Key (id)=(1) is still referenced from table \"c\".");
    // SET CONSTRAINTS: deferred by name, IMMEDIATE checks what was kept.
    exec(db, "BEGIN");
    exec(db, "SET CONSTRAINTS i_fk DEFERRED");
    exec(db, "INSERT INTO i VALUES (1, 9)");
    CHECK(error_of(db, "SET CONSTRAINTS ALL IMMEDIATE") ==
          "23503: insert or update on table \"i\" violates foreign key constraint \"i_fk\"\n"
          "DETAIL: Key (pid)=(9) is not present in table \"p\".");
    exec(db, "ROLLBACK");
    exec(db, "BEGIN");
    CHECK(error_of(db, "SET CONSTRAINTS nope DEFERRED") == "42704: constraint \"nope\" does not exist");
    exec(db, "ROLLBACK");
    exec(db, "BEGIN");
    CHECK(error_of(db, "SET CONSTRAINTS p_pkey DEFERRED") == "55000: constraint \"p_pkey\" is not deferrable");
    exec(db, "ROLLBACK");
    // ALTER CONSTRAINT.
    exec(db, "ALTER TABLE i ALTER CONSTRAINT i_fk DEFERRABLE INITIALLY DEFERRED");
    CHECK(one(db, "SELECT count(*) FROM pg_constraint WHERE conname = 'i_fk' AND condeferred") == 1);
    CHECK(error_of(db, "ALTER TABLE i ALTER CONSTRAINT nope DEFERRABLE") == "42704: constraint \"nope\" of relation \"i\" does not exist");
    CHECK(error_of(db, "ALTER TABLE p ALTER CONSTRAINT p_pkey DEFERRABLE") ==
          "42809: constraint \"p_pkey\" of relation \"p\" is not a foreign key constraint");
    // A savepoint rolled back takes its kept checks (the memory store's savepoints).
    if (!db.exec("BEGIN; SAVEPOINT probe; ROLLBACK")) return;   // an OLTP store: none
    exec(db, "BEGIN");
    exec(db, "SAVEPOINT a");
    exec(db, "INSERT INTO c VALUES (6, 6)");
    exec(db, "ROLLBACK TO a");
    exec(db, "COMMIT");
}

TEST_CASE("sql foreign keys: FK4, NOT ENFORCED and the regress suite's rules", "[sql][fk]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE p (id int PRIMARY KEY)");
    // NOT ENFORCED: never checked, no actions, never valid; ENFORCED again checks the rows.
    exec(db, "CREATE TABLE c (id int CONSTRAINT c_fk REFERENCES p ON DELETE CASCADE NOT ENFORCED)");
    exec(db, "INSERT INTO c VALUES (1)");
    CHECK(text(db, "SELECT concat_ws(' ', conenforced, convalidated, pg_get_constraintdef(oid)) FROM pg_constraint WHERE conname = 'c_fk'") ==
          "f f FOREIGN KEY (id) REFERENCES p(id) ON DELETE CASCADE NOT ENFORCED");
    CHECK(error_of(db, "ALTER TABLE c VALIDATE CONSTRAINT c_fk") == "55000: cannot validate NOT ENFORCED constraint");
    CHECK(error_of(db, "ALTER TABLE c ALTER CONSTRAINT c_fk ENFORCED") ==
          "23503: insert or update on table \"c\" violates foreign key constraint \"c_fk\"\n"
          "DETAIL: Key (id)=(1) is not present in table \"p\".");
    exec(db, "INSERT INTO p VALUES (1)");
    // Only the attributes given change.
    exec(db, "ALTER TABLE c ALTER CONSTRAINT c_fk DEFERRABLE");
    exec(db, "ALTER TABLE c ALTER CONSTRAINT c_fk ENFORCED");
    CHECK(one(db, "SELECT count(*) FROM pg_constraint WHERE conname = 'c_fk' AND conenforced AND convalidated AND condeferrable") == 1);
    CHECK(error_of(db, "INSERT INTO c VALUES (2)").starts_with("23503"));
    CHECK(error_of(db, "ALTER TABLE c ALTER CONSTRAINT c_fk ENFORCED NOT ENFORCED").starts_with("42601: conflicting constraint properties"));
    CHECK(error_of(db, "CREATE TABLE d (id int REFERENCES p ENFORCED NOT ENFORCED)")
              .starts_with("42601: multiple ENFORCED/NOT ENFORCED clauses not allowed"));
    CHECK(error_of(db, "ALTER TABLE c ALTER CONSTRAINT c_fk NOT VALID").starts_with("0A000: constraints cannot be altered to be NOT VALID"));
    CHECK(error_of(db, "ALTER TABLE c ALTER CONSTRAINT c_fk NO INHERIT") ==
          "42809: constraint \"c_fk\" of relation \"c\" is not a not-null constraint");
    CHECK(error_of(db, "ALTER TABLE p ALTER CONSTRAINT p_pkey NOT ENFORCED") ==
          "42809: cannot alter enforceability of constraint \"p_pkey\" of relation \"p\"\n"
          "HINT: Only foreign key and check constraints can change enforceability.");
    CHECK(error_of(db, "CREATE TABLE d (id int, FOREIGN KEY (tableoid) REFERENCES p)") ==
          "0A000: system columns cannot be used in foreign keys");
    // A table a deferred check is kept on is not altered, truncated or dropped.
    exec(db, "CREATE TABLE e (id int REFERENCES p DEFERRABLE INITIALLY DEFERRED)");
    exec(db, "BEGIN");
    exec(db, "INSERT INTO e VALUES (5)");
    CHECK(error_of(db, "ALTER TABLE e ADD COLUMN x int") == "55006: cannot ALTER TABLE \"e\" because it has pending trigger events");
    exec(db, "ABORT");
    exec(db, "BEGIN");
    exec(db, "INSERT INTO e VALUES (5)");
    CHECK(error_of(db, "TRUNCATE e") == "55006: cannot TRUNCATE \"e\" because it has pending trigger events");
    exec(db, "ROLLBACK");
    exec(db, "BEGIN");
    exec(db, "INSERT INTO e VALUES (5)");
    CHECK(error_of(db, "DROP TABLE e") == "55006: cannot DROP TABLE \"e\" because it has pending trigger events");
    exec(db, "ROLLBACK");
    // A deferred check at COMMIT of a transaction made read-only after its writes.
    exec(db, "BEGIN");
    exec(db, "INSERT INTO e VALUES (1)");
    exec(db, "SET TRANSACTION READ ONLY");
    CHECK(error_of(db, "COMMIT") == "25006: cannot execute SELECT FOR KEY SHARE in a read-only transaction");
    CHECK(one(db, "SELECT count(*) FROM e") == 0);
    // Several cascades to one row: each finds it as the one before left it.
    exec(db, "CREATE TABLE u (id int PRIMARY KEY)");
    exec(db, "CREATE TABLE t (a int REFERENCES u ON UPDATE CASCADE, b int REFERENCES u ON UPDATE CASCADE)");
    exec(db, "INSERT INTO u VALUES (3)");
    exec(db, "INSERT INTO t VALUES (3, 3)");
    exec(db, "UPDATE u SET id = 4");
    CHECK(one(db, "SELECT a * 10 + b FROM t") == 44);
    // A key changed only in its image (-0 to 0) cascades (ri_KeysEqual's datum_image_eq).
    exec(db, "CREATE TABLE fp (a float8 PRIMARY KEY)");
    exec(db, "CREATE TABLE fc (x float8 REFERENCES fp ON UPDATE CASCADE)");
    exec(db, "INSERT INTO fp VALUES ('-0')");
    exec(db, "INSERT INTO fc VALUES ('-0')");
    exec(db, "UPDATE fp SET a = '0'");
    CHECK(text(db, "SELECT x::text FROM fc") == "0");
}
