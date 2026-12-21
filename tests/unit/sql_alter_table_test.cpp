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

// G2 (docs/sql-pg-gaps-design.md): ALTER TABLE's actions survive a load. A
// table's definition is its SQL replayed (T-h): each test alters, reopens the
// database and finds the same table, over a memory store and an OLTP store.
// PostgreSQL's texts are tests/pgdiff/inputs/alter_table_g2.sql's.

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
    std::vector<std::string> r;
    while (true) {
        auto more = st->step();
        if (!more) FAIL(std::string(text) + ": " + to_string(more.error()));
        if (!*more) break;
        std::string line;
        for (size_t c = 0; c < st->column_count(); c++) {
            line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        }
        r.push_back(line);
    }
    return r;
}

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-alter-{}-{}.db", tag, ::getpid());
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

void each_kind(std::string_view tag, auto&& fn)
{
    for (StoreKind kind: {StoreKind::memory, StoreKind::oltp}) {
        TempFile f(std::format("{}-{}", tag, int(kind)));
        fn(f, kind);
    }
}

}

TEST_CASE("sql alter table: several actions and NOT NULL replayed at a load", "[sql][alter]")
{
    each_kind("g2a", [](const TempFile& f, StoreKind kind) {
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE TABLE t (a int, b text)");
            exec(db, "INSERT INTO t VALUES (1, 'x'), (2, 'y')");
            exec(db, "ALTER TABLE t ADD c int DEFAULT 5, ADD d text, ALTER a SET NOT NULL");
            // PostgreSQL's passes: DROP NOT NULL's before SET NOT NULL's (H-R2).
            exec(db, "ALTER TABLE t DROP d, ALTER c SET DEFAULT 6, ALTER b SET NOT NULL, ALTER b DROP NOT NULL");
            // An error in a later action undoes the earlier ones.
            CHECK(state_of(db, "ALTER TABLE t ADD e int, ALTER nosuch SET NOT NULL") == "42703");
            CHECK(state_of(db, "ALTER TABLE t ALTER a DROP NOT NULL, ADD a int") == "42701");
            exec(db, "CREATE TABLE z ()");
            exec(db, "INSERT INTO z DEFAULT VALUES");
            exec(db, "CREATE TABLE z2 (a int)");
            exec(db, "INSERT INTO z2 VALUES (1), (2)");
            exec(db, "ALTER TABLE z2 DROP a");
        }
        auto db = open_kind(f, kind);
        CHECK(rows(db, "SELECT * FROM t ORDER BY a") == std::vector<std::string>{"1|x|5", "2|y|5"});
        CHECK(state_of(db, "INSERT INTO t (a) VALUES (NULL)") == "23502");
        CHECK(state_of(db, "INSERT INTO t (a, b) VALUES (3, NULL)") == "23502");
        exec(db, "INSERT INTO t (a, b) VALUES (3, 'z')");
        CHECK(rows(db, "SELECT c FROM t WHERE a = 3") == std::vector<std::string>{"6"});
        CHECK(rows(db, "SELECT attname, attnotnull FROM pg_attribute WHERE attrelid = 't'::regclass AND attnum > 0 "
                       "AND NOT attisdropped ORDER BY attnum")
              == std::vector<std::string>{"a|t", "b|t", "c|f"});
        CHECK(rows(db, "SELECT count(*) FROM z") == std::vector<std::string>{"1"});
        CHECK(rows(db, "SELECT count(*) FROM z2") == std::vector<std::string>{"2"});
        exec(db, "INSERT INTO z2 DEFAULT VALUES");
        CHECK(rows(db, "SELECT count(*) FROM z2") == std::vector<std::string>{"3"});
    });
}

TEST_CASE("sql alter table: keys and checks added and dropped, replayed at a load", "[sql][alter]")
{
    each_kind("g2b", [](const TempFile& f, StoreKind kind) {
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE TABLE k (id int, v text, w int)");
            exec(db, "INSERT INTO k VALUES (5, 'e', 50), (1, 'a', 10), (3, 'c', 30)");
            exec(db, "CREATE INDEX k_w ON k (w)");
            exec(db, "ALTER TABLE k ADD UNIQUE (v)");
            exec(db, "ALTER TABLE k ADD PRIMARY KEY (id)");   // the table clustered by it
            exec(db, "ALTER TABLE k ADD CONSTRAINT wpos CHECK (w > 0)");
            exec(db, "ALTER TABLE k ADD CONSTRAINT wbig CHECK (w > 20) NOT VALID");
            exec(db, "ALTER TABLE k ADD CONSTRAINT wsmall CHECK (w < 100) NOT VALID");
            exec(db, "ALTER TABLE k VALIDATE CONSTRAINT wsmall");
            exec(db, "CREATE TABLE p (a int, b int, UNIQUE (a, b))");
            exec(db, "INSERT INTO p VALUES (1, 1), (1, 2)");
            exec(db, "ALTER TABLE p DROP CONSTRAINT p_a_b_key");
            exec(db, "INSERT INTO p VALUES (1, 1)");
            CHECK(state_of(db, "ALTER TABLE p ADD PRIMARY KEY (a)") == "23505");
        }
        auto db = open_kind(f, kind);
        CHECK(rows(db, "SELECT id, v FROM k ORDER BY id") == std::vector<std::string>{"1|a", "3|c", "5|e"});
        CHECK(rows(db, "SELECT v FROM k WHERE id = 3") == std::vector<std::string>{"c"});
        CHECK(rows(db, "SELECT id FROM k WHERE w = 50") == std::vector<std::string>{"5"});
        CHECK(state_of(db, "INSERT INTO k VALUES (3, 'x', 30)") == "23505");
        CHECK(state_of(db, "INSERT INTO k VALUES (4, 'a', 30)") == "23505");
        CHECK(state_of(db, "INSERT INTO k VALUES (NULL, 'n', 30)") == "23502");
        CHECK(state_of(db, "INSERT INTO k VALUES (4, 'd', -1)") == "23514");
        CHECK(state_of(db, "INSERT INTO k VALUES (4, 'd', 15)") == "23514");   // NOT VALID: new rows checked
        CHECK(state_of(db, "INSERT INTO k VALUES (4, 'd', 200)") == "23514");
        exec(db, "INSERT INTO k VALUES (4, 'd', 40)");
        CHECK(rows(db, "SELECT conname, contype, convalidated FROM pg_constraint WHERE conrelid = 'k'::regclass AND contype <> 'n' "
                       "ORDER BY conname")
              == std::vector<std::string>{"k_pkey|p|t", "k_v_key|u|t", "wbig|c|f", "wpos|c|t", "wsmall|c|t"});
        CHECK(state_of(db, "ALTER TABLE k VALIDATE CONSTRAINT wbig") == "23514");
        exec(db, "DELETE FROM k WHERE w <= 20");
        exec(db, "ALTER TABLE k VALIDATE CONSTRAINT wbig");
        exec(db, "ALTER TABLE k DROP CONSTRAINT k_v_key");
        exec(db, "INSERT INTO k VALUES (6, 'c', 60)");
        CHECK(rows(db, "SELECT count(*) FROM p") == std::vector<std::string>{"3"});
        CHECK(rows(db, "SELECT conname FROM pg_constraint WHERE conrelid = 'p'::regclass") == std::vector<std::string>{});
    });
}

TEST_CASE("sql alter table: a column's type changed, replayed at a load", "[sql][alter]")
{
    each_kind("g2c", [](const TempFile& f, StoreKind kind) {
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE TABLE t (id int PRIMARY KEY, s text, n numeric(6,2) DEFAULT 2.5 CHECK (n < 1000))");
            exec(db, "CREATE INDEX t_s ON t (s)");
            exec(db, "INSERT INTO t VALUES (3, '30', 3.4), (1, '10', 1.6), (2, '20', 2.5)");
            exec(db, "ALTER TABLE t ALTER id TYPE bigint, ALTER s TYPE int USING s::int * 2, ALTER n TYPE int");
            CHECK(state_of(db, "ALTER TABLE t ALTER n TYPE int USING n * 1000") == "23514");
        }
        auto db = open_kind(f, kind);
        CHECK(rows(db, "SELECT id, s, n FROM t ORDER BY id") == std::vector<std::string>{"1|20|2", "2|40|3", "3|60|3"});
        CHECK(rows(db, "SELECT id FROM t WHERE s = 40") == std::vector<std::string>{"2"});
        CHECK(rows(db, "SELECT id FROM t WHERE id = 3") == std::vector<std::string>{"3"});
        CHECK(rows(db, "SELECT format_type(atttypid, atttypmod) FROM pg_attribute WHERE attrelid = 't'::regclass AND attnum > 0 "
                       "ORDER BY attnum")
              == std::vector<std::string>{"bigint", "integer", "integer"});
        exec(db, "INSERT INTO t (id, s) VALUES (4, 80)");
        CHECK(rows(db, "SELECT n FROM t WHERE id = 4") == std::vector<std::string>{"3"});
        CHECK(state_of(db, "INSERT INTO t VALUES (4, 1, 1)") == "23505");
        CHECK(state_of(db, "INSERT INTO t VALUES (5, 1, 1000)") == "23514");
    });
}

TEST_CASE("sql alter table: views' columns, renamed constraints and NOT NULL names survive a load", "[sql][alter]")
{
    // H-R2 (docs/pg-gaps-cluster-review.md): a view's '*' expanded when it is
    // made, its references to a renamed column renamed (the view's column
    // names kept); RENAME CONSTRAINT; a NOT NULL's name chosen when made.
    each_kind("hr2", [](const TempFile& f, StoreKind kind) {
        {
            auto db = open_kind(f, kind);
            exec(db, "CREATE TABLE t (a int NOT NULL, b text CHECK (b <> ''), c int UNIQUE)");
            exec(db, "INSERT INTO t VALUES (1, 'x', 10)");
            exec(db, "CREATE VIEW v AS SELECT * FROM t");
            exec(db, "CREATE VIEW w AS SELECT a, b AS bb FROM (SELECT a, b FROM t) s WHERE s.a > 0");
            exec(db, "ALTER TABLE t ADD d int DEFAULT 4");
            exec(db, "ALTER TABLE t RENAME a TO aa");
            exec(db, "ALTER TABLE t RENAME CONSTRAINT t_b_check TO b_given");
            exec(db, "ALTER TABLE t RENAME CONSTRAINT t_c_key TO c_unique");
            exec(db, "ALTER TABLE t RENAME TO t2");
            exec(db, "ALTER TABLE t2 ALTER c SET NOT NULL");
            CHECK(state_of(db, "ALTER TABLE t2 RENAME CONSTRAINT nope TO x") == "42704");
            CHECK(state_of(db, "ALTER TABLE t2 RENAME CONSTRAINT b_given TO c_unique") == "42710");
        }
        auto db = open_kind(f, kind);
        CHECK(rows(db, "SELECT * FROM v") == std::vector<std::string>{"1|x|10"});
        CHECK(rows(db, "SELECT * FROM w") == std::vector<std::string>{"1|x"});
        CHECK(rows(db, "SELECT column_name FROM information_schema.columns WHERE table_name = 'v' ORDER BY ordinal_position")
              == std::vector<std::string>{"a", "b", "c"});
        CHECK(rows(db, "SELECT conname, contype FROM pg_constraint WHERE conrelid = 't2'::regclass ORDER BY 1")
              == std::vector<std::string>{"b_given|c", "c_unique|u", "t2_c_not_null|n", "t_a_not_null|n"});
        CHECK(state_of(db, "INSERT INTO t2 VALUES (2, '', 20)") == "23514");
        CHECK(state_of(db, "INSERT INTO t2 VALUES (2, 'y', 10)") == "23505");
        exec(db, "INSERT INTO t2 VALUES (2, 'y', 20)");
        CHECK(rows(db, "SELECT count(*) FROM v") == std::vector<std::string>{"2"});
    });
}
