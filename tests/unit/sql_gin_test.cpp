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

// GIN indexes (docs/sql-gin-design.md, G4): the rows a query reads by a GIN
// index are the rows it reads without one, after inserts, updates, deletes and
// a rollback; the statements' messages are PostgreSQL's.

#include <memoria/sql/database.hpp>
#include <memoria/sql/json.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <random>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

// The rows' ids of a query, in order, joined by ','.
std::string ids(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) {
        FAIL(text + ": " + to_string(st.error()));
    }
    std::string r;
    while (true) {
        auto more = st->step();
        if (!more) {
            FAIL(text + ": " + to_string(more.error()));
        }
        if (!*more) break;
        r += (r.empty() ? "" : ",") + format(st->column(0)).value_or("NULL");
    }
    return r;
}

std::string plan_of(Database& db, const std::string& text)
{
    auto st = db.prepare("EXPLAIN " + text);
    REQUIRE(st);
    std::string r;
    while (true) {
        auto more = st->step();
        REQUIRE(more);
        if (!*more) break;
        r += format(st->column(0)).value_or("") + "\n";
    }
    return r;
}

std::string error_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    return r ? std::string("none") : sqlstate(r.error()) + "|" + sql_message(r.error());
}

struct Gen {
    std::mt19937_64 rng;

    std::string scalar()
    {
        const char* s[] = {"null", "true", "false", "1", "1.0", "2", "-3.50", "\"a\"", "\"b\"", "\"ab\"", "\"\""};
        return s[rng() % std::size(s)];
    }

    std::string key() { return std::string(1, char('a' + rng() % 4)); }

    std::string json(int depth)
    {
        const int k = int(rng() % (depth > 1 ? 4 : 8));
        if (k < 3) return scalar();
        if (k < 6) {
            std::string s = "{";
            const size_t n = rng() % 4;
            for (size_t i = 0; i < n; i++) s += (i ? ", \"" : "\"") + key() + "\": " + json(depth + 1);
            return s + "}";
        }
        std::string s = "[";
        const size_t n = rng() % 4;
        for (size_t i = 0; i < n; i++) s += (i ? ", " : "") + json(depth + 1);
        return s + "]";
    }

    std::string array()
    {
        std::string s = "{";
        const size_t n = rng() % 5;
        for (size_t i = 0; i < n; i++) s += (i ? "," : "") + (rng() % 6 == 0 ? std::string("NULL") : std::to_string(rng() % 6));
        return s + "}";
    }

    static std::string quoted(const std::string& s)
    {
        std::string r = "'";
        for (char c: s) {
            r += c;
            if (c == '\'') r += '\'';
        }
        return r + "'";
    }

    // A jsonpath of a path, a filter and an equality (J5.3).
    std::string path_part(const char* root = "$")
    {
        std::string p = root;
        const size_t n = 1 + rng() % 3;
        for (size_t i = 0; i < n; i++) {
            switch (rng() % 7) {
                case 0: p += "[*]"; break;
                case 1: p += ".*"; break;
                case 2: p += ".**"; break;
                case 3: p += "[0]"; break;
                default: p += "." + key();
            }
        }
        return p;
    }

    std::string jsonpath_bool(int depth, const char* root = "$")
    {
        switch (rng() % (depth > 1 ? 3 : 7)) {
            case 0: case 1: return path_part(root) + " == " + scalar();
            case 2: return "exists(" + path_part(root) + " ? (@." + key() + " == " + scalar() + "))";
            case 3: return "(" + jsonpath_bool(depth + 1, root) + " && " + jsonpath_bool(depth + 1, root) + ")";
            case 4: return "(" + jsonpath_bool(depth + 1, root) + " || " + jsonpath_bool(depth + 1, root) + ")";
            case 5: return "!(" + jsonpath_bool(depth + 1, root) + ")";
            default: return path_part(root) + " != " + scalar();
        }
    }

    std::string jsonpath_pred()
    {
        const std::string mode = rng() % 3 ? "" : "strict ";
        switch (rng() % 4) {
            case 0: return "j @? " + quoted(mode + path_part());
            case 1: return "j @? " + quoted(mode + path_part() + " ? (@ == " + scalar() + ")");
            case 2: return "j @? " + quoted(mode + path_part() + " ? (" + jsonpath_bool(1, "@") + ")");
            default: return "j @@ " + quoted(mode + jsonpath_bool(0));
        }
    }

    // A query's predicate over j and a.
    std::string pred()
    {
        if (rng() % 3 == 0) return jsonpath_pred();
        switch (rng() % 9) {
            case 0: case 1: return "j @> " + quoted(json(1));
            case 2: return "j ? " + quoted(key());
            case 3: return "j ?| ARRAY[" + quoted(key()) + ", " + quoted(key()) + "]";
            case 4: return rng() % 3 ? "j ?& ARRAY[" + quoted(key()) + ", " + quoted(key()) + "]" : std::string("j ?& '{}'::text[]");
            case 5: return "a @> " + quoted(array());
            case 6: return "a && " + quoted(array());
            case 7: return "a = " + quoted(array());
            default: return "j @> " + quoted(scalar());
        }
    }
};

}

TEST_CASE("sql gin: rows by the index are the rows without it", "[sql][gin]")
{
    if (!jsonb_supported()) SKIP("jsonb needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    Gen g{std::mt19937_64(3)};
    REQUIRE(db->exec("CREATE TABLE t (id int PRIMARY KEY, j jsonb, a int[])"));
    REQUIRE(db->exec("CREATE TABLE u (id int PRIMARY KEY, j jsonb, a int[])"));   // no index
    auto insert = [&](int id) {
        const std::string j = g.rng() % 10 ? Gen::quoted(g.json(0)) : std::string("NULL");
        const std::string a = g.rng() % 10 ? Gen::quoted(g.array()) : std::string("NULL");
        for (const char* t: {"t", "u"}) {
            REQUIRE(db->exec(std::format("INSERT INTO {} VALUES ({}, {}, {})", t, id, j, a)));
        }
    };
    for (int i = 1; i <= 300; i++) insert(i);
    REQUIRE(db->exec("CREATE INDEX t_j ON t USING gin (j)"));
    REQUIRE(db->exec("CREATE INDEX t_jp ON t USING gin (j jsonb_path_ops)"));
    REQUIRE(db->exec("CREATE INDEX t_a ON t USING gin (a)"));
    // jsonb_path_ops for @> when jsonb_ops is gone.
    REQUIRE(db->exec("CREATE TABLE p (id int PRIMARY KEY, j jsonb, a int[])"));
    REQUIRE(db->exec("INSERT INTO p SELECT * FROM u"));
    REQUIRE(db->exec("CREATE INDEX p_jp ON p USING gin (j jsonb_path_ops)"));
    CHECK(plan_of(*db, "SELECT id FROM t WHERE j @> '{\"a\": 1}'").find("Bitmap Heap Scan t (gin") != std::string::npos);
    CHECK(plan_of(*db, "SELECT id FROM p WHERE j @> '{\"a\": 1}'").find("Bitmap Heap Scan p (gin p_jp: j @>)") != std::string::npos);
    CHECK(plan_of(*db, "SELECT id FROM t WHERE a && '{1}'").find("Bitmap Heap Scan t (gin t_a: a &&)") != std::string::npos);
    CHECK(plan_of(*db, "SELECT id FROM p WHERE j @@ '$.a == 1'").find("Bitmap Heap Scan p (gin p_jp: j @@)") != std::string::npos);
    CHECK(plan_of(*db, "SELECT id FROM t WHERE j @? '$.a ? (@ == 1)'").find("gin t_j") != std::string::npos);
    auto check_all = [&](int n) {
        for (int i = 0; i < n; i++) {
            const std::string p = g.pred();
            INFO(p);
            const auto want = ids(*db, "SELECT id FROM u WHERE " + p + " ORDER BY id");
            CHECK(ids(*db, "SELECT id FROM t WHERE " + p) == want);
            if (p.starts_with("j @")) CHECK(ids(*db, "SELECT id FROM p WHERE " + p) == want);
        }
    };
    check_all(600);
    // Updates, deletes, inserts; a rollback's undone.
    for (const char* t: {"t", "u", "p"}) {
        REQUIRE(db->exec(std::format("UPDATE {} SET j = j || '{{\"c\": [1, \"x\"]}}' WHERE id % 7 = 0 AND jsonb_typeof(j) = 'object'", t)));
        REQUIRE(db->exec(std::format("UPDATE {} SET a = a || 5 WHERE id % 5 = 0", t)));
        REQUIRE(db->exec(std::format("DELETE FROM {} WHERE id % 11 = 0", t)));
    }
    for (int i = 301; i <= 340; i++) {
        insert(i);
        REQUIRE(db->exec(std::format("INSERT INTO p SELECT * FROM u WHERE id = {}", i)));
    }
    REQUIRE(db->exec("BEGIN"));
    REQUIRE(db->exec("DELETE FROM t WHERE id < 100"));
    REQUIRE(db->exec("UPDATE t SET j = '{\"a\": 1}', a = '{1}'"));
    REQUIRE(db->exec("ROLLBACK"));
    check_all(600);
}

TEST_CASE("sql gin: CREATE INDEX USING gin as PostgreSQL's", "[sql][gin]")
{
    if (!jsonb_supported()) SKIP("jsonb needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE t (id int, j jsonb, a text[], n int)"));
    CHECK(error_of(*db, "CREATE INDEX ON t USING gin (n)") == "42704|data type integer has no default operator class for access method \"gin\"");
    CHECK(error_of(*db, "CREATE INDEX ON t USING gin (j foo_ops)") == "42704|operator class \"foo_ops\" does not exist for access method \"gin\"");
    CHECK(error_of(*db, "CREATE INDEX ON t USING gin (a jsonb_path_ops)") == "42804|operator class \"jsonb_path_ops\" does not accept data type text[]");
    CHECK(error_of(*db, "CREATE UNIQUE INDEX ON t USING gin (j)") == "0A000|access method \"gin\" does not support unique indexes");
    REQUIRE(db->exec("CREATE INDEX ON t USING gin (j jsonb_path_ops)"));
    REQUIRE(db->exec("INSERT INTO t VALUES (1, '{\"x\": {\"y\": [1, 2]}}', '{p,q}', 1)"));
    CHECK(ids(*db, "SELECT id FROM t WHERE j @> '{\"x\": {\"y\": [2]}}'") == "1");
    CHECK(ids(*db, "SELECT indexdef FROM pg_indexes WHERE tablename = 't'") == "CREATE INDEX t_j_idx ON public.t USING gin (j jsonb_path_ops)");
    // A table rewritten keeps its GIN index.
    REQUIRE(db->exec("ALTER TABLE t ADD COLUMN m int DEFAULT 3"));
    CHECK(ids(*db, "SELECT id FROM t WHERE j @> '{\"x\": {\"y\": [1]}}'") == "1");
    CHECK(plan_of(*db, "SELECT id FROM t WHERE j @> '{\"x\": {\"y\": [1]}}'").find("gin t_j_idx") != std::string::npos);
}
