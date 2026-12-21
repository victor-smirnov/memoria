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

// The SQL engine's API (docs/sql-engine-design.md, 6.1): prepare, bind, step;
// the parser's statements; numeric and the values' texts; the errors' messages
// and SQLSTATEs. The SQL semantics are tested by tests/sql (sqllogictest's
// records with PostgreSQL's outcomes).

#include <sys/wait.h>
#include <memoria/sql/database.hpp>
#include <memoria/sql/inspect.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/sql/numeric.hpp>
#include <memoria/sql/parser.hpp>
#include <memoria/sql/value.hpp>

#include <memoria/introspect/synthetic.hpp>
#include <memoria/tables/introspect_relation.hpp>
#include <memoria/tables/row.hpp>
#include <memoria/tables/row_table.hpp>
#include <memoria/core/datatypes/catalog.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <thread>
#include <fstream>
#include <random>
#include <memoria/fibers/fiber.hpp>
#include <set>
#include <string>
#include <vector>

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

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) {
        FAIL(to_string(r.error()));
    }
}

// The rows of a query, each a line of its values' texts ("NULL" for a null).
std::vector<std::string> rows(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) {
        FAIL(to_string(st.error()));
    }
    std::vector<std::string> r;
    while (true) {
        auto more = st->step();
        if (!more) {
            FAIL(to_string(more.error()));
        }
        if (!*more) break;
        std::string line;
        for (size_t c = 0; c < st->column_count(); c++) {
            line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        }
        r.push_back(line);
    }
    return r;
}

// The error of a script: its SQLSTATE and message.
std::pair<std::string, std::string> error_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (r) {
        return {"none", ""};
    }
    return {sqlstate(r.error()), to_string(r.error())};
}

bool has(const std::string& text, std::string_view part)
{
    return text.find(part) != std::string::npos;
}

}

TEST_CASE("sql: numeric's arithmetic and text are PostgreSQL's", "[sql]")
{
    TextPool pool;
    auto n = [&](std::string_view s) { return *Numeric::parse(s, pool); };
    CHECK(n("1.50").text() == "1.50");
    CHECK(add(n("1.5"), n("2.25"), pool)->text() == "3.75");
    CHECK(mul(n("1.5"), n("-2.25"), pool)->text() == "-3.375");
    // select_div_scale: at least 16 digits after the point, more for small quotients.
    CHECK(div(n("3"), n("2"), pool)->text() == "1.5000000000000000");
    CHECK(div(n("1"), n("3.0"), pool)->text() == "0.33333333333333333333");
    CHECK(mod(n("-7"), n("3"), pool)->text() == "-1");
    CHECK(compare(n("1.0"), n("1.00")) == 0);
    CHECK(hash(n("1.0")) == hash(n("1.00")));
    CHECK_FALSE(div(n("1"), n("0"), pool));
    CHECK(has(to_string(div(n("1"), n("0"), pool).error()), "SQLSTATE 22012"));
}

TEST_CASE("sql: values' texts and casts", "[sql]")
{
    TextPool pool;
    CHECK(format(Value::of_float(TypeId::float8, 1e15)) == "1e+15");
    CHECK(format(Value::of_float(TypeId::float8, 0.1 + 0.2)) == "0.30000000000000004");
    CHECK(format(Value::of_float(TypeId::float4, double(123456.789f))) == "123456.79");
    CHECK(format(Value::of_bool(true)) == "t");
    CHECK_FALSE(format(Value::null_of(TypeId::int4)));
    // Floats to integers round half to even, numerics half away from zero.
    CHECK(cast(Value::of_float(TypeId::float8, 2.5), SqlType{TypeId::int4}, pool)->i == 2);
    CHECK(cast(Value::of_numeric(*Numeric::parse("2.5", pool)), SqlType{TypeId::int4}, pool)->i == 3);
    auto over = cast(Value::of_int(TypeId::int4, 40000), SqlType{TypeId::int2}, pool);
    REQUIRE_FALSE(over);
    CHECK(has(to_string(over.error()), "smallint out of range"));
    auto bad = parse_value("abc", SqlType{TypeId::int4}, pool);
    REQUIRE_FALSE(bad);
    CHECK(has(to_string(bad.error()), "invalid input syntax for type integer: \"abc\""));
}

TEST_CASE("sql: the parser takes scripts and names the place of an error", "[sql]")
{
    auto s = parse_sql("CREATE TABLE t(a int); SELECT a FROM t WHERE a > 1;; INSERT INTO t VALUES (1)");
    REQUIRE(s);
    REQUIRE(s->size() == 3);
    CHECK((*s)[1]->text == "SELECT a FROM t WHERE a > 1");
    CHECK((*s)[2]->kind == ast::SK::insert);

    auto e = parse_sql("SELECT a FROM WHERE");
    REQUIRE_FALSE(e);
    CHECK(sqlstate(e.error()) == "42601");
    CHECK(has(to_string(e.error()), "syntax error at or near \"WHERE\""));

    // Keywords without case; quoted names keep theirs.
    auto q = parse_sql("select \"Mixed\" From T");
    REQUIRE(q);
    CHECK((*q)[0]->query->items[0].expr->text == "Mixed");
    CHECK((*q)[0]->query->from[0]->name == "t");
}

TEST_CASE("sql: prepare, bind and step", "[sql]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE t(a integer PRIMARY KEY, b text, c numeric(6,2))");
    {
        auto ins = db.prepare("INSERT INTO t VALUES ($1, $2, $3)");
        REQUIRE(ins);
        for (int i = 1; i <= 3; i++) {
            ins->reset();
            REQUIRE(ins->bind(1, Value::of_int(TypeId::int8, i)));
            REQUIRE(ins->bind(2, Value::of_text(TypeId::text, std::string(size_t(i), 'x'))));
            // An untyped text is the parameter's type's input.
            REQUIRE(ins->bind(3, Value::of_text(TypeId::unknown, "1.005")));
            auto r = ins->step();
            REQUIRE(r);
            CHECK_FALSE(*r);
            CHECK(ins->changes() == 1);
        }
    }

    auto st = db.prepare("SELECT a, b, c FROM t WHERE a >= $1 ORDER BY a");
    REQUIRE(st);
    REQUIRE(st->column_count() == 3);
    CHECK(st->column_name(1) == "b");
    CHECK(st->column_type(2).id == TypeId::numeric);
    REQUIRE(st->bind(1, Value::of_int(TypeId::int4, 2)));
    std::vector<std::string> got;
    while (*st->step()) {
        got.push_back(std::to_string(st->column(0).i) + std::string(st->column(1).s) + *format(st->column(2)));
    }
    CHECK(got == std::vector<std::string>{"2xx1.01", "3xxx1.01"});

    // A reset runs it again; a new binding changes the rows.
    st->reset();
    REQUIRE(st->bind(1, Value::of_int(TypeId::int4, 3)));
    REQUIRE(*st->step());
    CHECK(st->column(0).i == 3);
    CHECK_FALSE(*st->step());

    // A statement prepared before a change of the catalog binds again.
    auto all = db.prepare("SELECT * FROM t");
    REQUIRE(all);
    CHECK(all->column_count() == 3);
    exec(db, "DROP TABLE t; CREATE TABLE t(z text); INSERT INTO t VALUES ('q')");
    REQUIRE(*all->step());
    CHECK(all->column_count() == 1);
    CHECK(all->column(0).s == "q");
}

TEST_CASE("sql: transactions are branches; a failed statement changes nothing", "[sql]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE t(a int UNIQUE)");
    exec(db, "INSERT INTO t VALUES (1), (2)");

    // A statement is atomic: the second row's duplicate undoes the first.
    auto [state, msg] = error_of(db, "INSERT INTO t VALUES (3), (1)");
    CHECK(state == "23505");
    CHECK(has(msg, "duplicate key value violates unique constraint \"t_a_key\""));
    CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"2"});

    exec(db, "BEGIN");
    CHECK(db.in_transaction());
    exec(db, "INSERT INTO t VALUES (3)");
    exec(db, "CREATE TABLE u(x int)");
    CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"3"});
    exec(db, "ROLLBACK");
    CHECK_FALSE(db.in_transaction());
    CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"2"});
    // The catalog rolled back too: u is gone.
    CHECK(error_of(db, "SELECT * FROM u").first == "42P01");

    exec(db, "BEGIN; INSERT INTO t VALUES (5); COMMIT");
    CHECK(rows(db, "SELECT max(a) FROM t") == std::vector<std::string>{"5"});
    // The index follows the rows: a removed key may come back.
    exec(db, "DELETE FROM t WHERE a = 5; INSERT INTO t VALUES (5)");
    exec(db, "UPDATE t SET a = a + 10");
    CHECK(rows(db, "SELECT a FROM t ORDER BY a") == std::vector<std::string>{"11", "12", "15"});
    CHECK(error_of(db, "INSERT INTO t VALUES (12)").first == "23505");
}

TEST_CASE("sql: errors are PostgreSQL's messages and SQLSTATEs", "[sql]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE t(a int NOT NULL, b text); CREATE TABLE u(a int)");
    exec(db, "CREATE VIEW v AS SELECT a FROM t");

    struct Case {
        const char* sql;
        const char* state;
        const char* message;
    };
    const Case cases[] = {
        {"SELECT x FROM t", "42703", "column \"x\" does not exist"},
        {"SELECT t.x FROM t", "42703", "column t.x does not exist"},
        {"SELECT w.a FROM t", "42P01", "missing FROM-clause entry for table \"w\""},
        {"SELECT * FROM nosuch", "42P01", "relation \"nosuch\" does not exist"},
        {"SELECT a FROM t, u", "42702", "column reference \"a\" is ambiguous"},
        {"SELECT b, count(*) FROM t", "42803",
         "column \"t.b\" must appear in the GROUP BY clause or be used in an aggregate function"},
        {"SELECT a FROM t WHERE sum(a) > 1", "42803", "aggregate functions are not allowed in WHERE"},
        {"SELECT max(min(a)) FROM t", "42803", "aggregate function calls cannot be nested"},
        {"SELECT 1 + 'x'::text", "42883", "operator does not exist: integer + text"},
        {"SELECT foo(1)", "42883", "function foo(integer) does not exist"},
        {"SELECT 2147483647 + 1", "22003", "integer out of range"},
        {"SELECT 1 / 0", "22012", "division by zero"},
        {"SELECT 'x'::int", "22P02", "invalid input syntax for type integer: \"x\""},
        {"SELECT 1::nosuchtype", "42704", "type \"nosuchtype\" does not exist"},
        {"SELECT (SELECT a FROM (VALUES (1), (2)) s(a))", "21000",
         "more than one row returned by a subquery used as an expression"},
        {"SELECT 1 UNION SELECT 1, 2", "42601", "each UNION query must have the same number of columns"},
        {"SELECT a FROM t ORDER BY 2", "42P10", "ORDER BY position 2 is not in select list"},
        {"INSERT INTO t VALUES (NULL, 'x')", "23502",
         "null value in column \"a\" of relation \"t\" violates not-null constraint"},
        {"INSERT INTO t VALUES (1, 'x', 3)", "42601", "INSERT has more expressions than target columns"},
        {"CREATE TABLE t(z int)", "42P07", "relation \"t\" already exists"},
        {"DROP TABLE t", "2BP01", "cannot drop table t because other objects depend on it"},
        {"DROP INDEX nosuch", "42704", "index \"nosuch\" does not exist"},
        {"SELECT a FROM t LIMIT -1", "2201W", "LIMIT must not be negative"},
        {"SELEC 1", "42601", "syntax error at or near \"SELEC\""},
    };
    for (const auto& c: cases) {
        INFO(c.sql);
        auto [state, msg] = error_of(db, c.sql);
        CHECK(state == c.state);
        CHECK(has(msg, c.message));
    }
    // IF EXISTS and IF NOT EXISTS are quiet.
    exec(db, "DROP TABLE IF EXISTS nosuch; CREATE TABLE IF NOT EXISTS u(q int)");
}

TEST_CASE("sql: intermediates across many batches (6.3)", "[sql]")
{
    // Batches of about 64 KB of words: 20,000 rows of two columns cross
    // several; a recursive CTE's log drops the batches it has read.
    auto db = open_db();
    exec(db, "CREATE TABLE t(id int PRIMARY KEY, s text)");
    exec(db, "INSERT INTO t WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 20000) "
             "SELECT n, 'v' || (n % 1000) FROM r");
    CHECK(rows(db, "SELECT count(*), count(DISTINCT s), min(s), max(s) FROM t") ==
          std::vector<std::string>{"20000|1000|v0|v999"});
    // A join whose build side and a sort whose input span batches; strings
    // decoded from them after the batches were sealed.
    CHECK(rows(db, "SELECT a.s, b.id FROM t a JOIN t b ON a.id = b.id + 1 ORDER BY a.s DESC, b.id DESC LIMIT 2") ==
          std::vector<std::string>{"v999|19998", "v999|18998"});
    CHECK(rows(db, "SELECT s FROM t GROUP BY s HAVING count(*) = 20 ORDER BY s LIMIT 3") ==
          std::vector<std::string>{"v0", "v1", "v10"});
    CHECK(rows(db, "SELECT count(*) FROM (SELECT s FROM t UNION SELECT 'w' || id FROM t) u") ==
          std::vector<std::string>{"21000"});
    CHECK(rows(db, "WITH RECURSIVE r(n, s) AS (SELECT 1, 'a' UNION SELECT n + 1, s || '' FROM r WHERE n < 30000) "
                   "SELECT count(*), max(n), min(s) FROM r") == std::vector<std::string>{"30000|30000|a"});
    // DML reads the table into batches first.
    exec(db, "UPDATE t SET s = s || '!' WHERE id % 2 = 0");
    CHECK(rows(db, "SELECT count(*) FROM t WHERE s LIKE '%!'") == std::vector<std::string>{"10000"});
    exec(db, "DELETE FROM t WHERE id > 100");
    CHECK(rows(db, "SELECT count(*), max(id) FROM t") == std::vector<std::string>{"100|100"});
}

TEST_CASE("sql: external relations by their access patterns (6.5, R3)", "[sql]")
{
    namespace syn = introspect::synthetic;
    syn::Params params;
    params.nodes = 200;
    params.roots = 2;
    auto set = syn::make_synthetic(params);
    auto db = open_db();
    for (const auto& r: set.catalog.relations()) {
        REQUIRE(db.attach(r->name(), tables::introspect_relation(r)));
    }
    CHECK_FALSE(db.attach("tnodes", tables::introspect_relation(set.catalog.relations()[0])));
    // They are pg_catalog's (T-c3): a table of the name is another schema's,
    // and the name alone is pg_catalog's, searched first (PostgreSQL's).
    exec(db, "CREATE TABLE tnodes(a integer)");
    CHECK(rows(db, "SELECT count(*) FROM public.tnodes") == std::vector<std::string>{"0"});
    CHECK(rows(db, "SELECT count(*) FROM tnodes") == rows(db, "SELECT count(*) FROM pg_catalog.tnodes"));
    CHECK(rows(db, "SELECT count(*) FROM tnodes") != std::vector<std::string>{"0"});
    CHECK(error_of(db, "DROP TABLE tnodes").first == "42809");
    exec(db, "DROP TABLE public.tnodes");

    // A constant binds {id}: one open, one row.
    set.stats->reset();
    const auto* n37 = set.forest->node(37);
    REQUIRE(n37);
    CHECK(rows(db, "SELECT id, parent_id, depth FROM tnodes WHERE id = 37") ==
          std::vector<std::string>{std::format("37|{}|{}", *n37->parent_id, n37->depth)});
    CHECK(set.stats->tnodes.opens == 1);
    CHECK(set.stats->tnodes_by_pattern[0] == 1);
    CHECK(set.stats->tnodes.rows == 1);

    // A recursive walk to the root: a bind join per step by {id}.
    set.stats->reset();
    auto path = rows(db, "WITH RECURSIVE p(id) AS (SELECT 37 UNION ALL SELECT t.parent_id FROM tnodes t JOIN p ON t.id = p.id "
                         "WHERE t.parent_id IS NOT NULL) SELECT id FROM p");
    std::vector<std::string> want;
    for (auto id: set.forest->path_to_root(37)) want.push_back(std::to_string(id));
    CHECK(path == want);
    CHECK(set.stats->tnodes_by_pattern[2] == 0);   // no scan
    const auto plan = rows(db, "EXPLAIN WITH RECURSIVE p(id) AS (SELECT 37 UNION ALL SELECT t.parent_id FROM tnodes t JOIN p "
                               "ON t.id = p.id) SELECT id FROM p");
    std::string text;
    for (const auto& l: plan) text += l + "\n";
    INFO(text);
    CHECK(has(text, "Recursive Union All"));
    CHECK(has(text, "Bind Join (per row)"));
    CHECK(has(text, "External tnodes by (id)"));
    CHECK(has(rows(db, "EXPLAIN SELECT * FROM tnodes").back(), "External Scan tnodes"));

    // Children by {parent_id}, joined to a table of ours.
    exec(db, "CREATE TABLE pick(id bigint)");
    exec(db, "INSERT INTO pick VALUES (0), (1)");
    set.stats->reset();
    const auto kids = rows(db, "SELECT count(*) FROM pick JOIN tnodes t ON t.parent_id = pick.id");
    CHECK(kids == std::vector<std::string>{std::to_string(set.forest->children(0).size() + set.forest->children(1).size())});
    CHECK(set.stats->tnodes_by_pattern[1] == 2);
    CHECK(set.stats->tnodes_by_pattern[2] == 0);

    // A scan, when nothing binds; aggregates and windows over it.
    CHECK(rows(db, "SELECT count(*), max(depth) >= 1 FROM tnodes") == std::vector<std::string>{"200|t"});

    // trange needs both columns: refused without, read with.
    auto [state, msg] = error_of(db, "SELECT * FROM trange");
    CHECK(state == "0A000");
    CHECK(has(msg, "start, count"));
    CHECK(rows(db, "SELECT sum(value) FROM trange WHERE start = 10 AND count = 3") == std::vector<std::string>{"33"});
    CHECK(rows(db, "SELECT r.value FROM pick p JOIN trange r ON r.start = p.id + 5 AND r.count = 2 ORDER BY 1") ==
          std::vector<std::string>{"5", "6", "6", "7"});
    // Writes are refused.
    CHECK(error_of(db, "INSERT INTO tnodes VALUES (1)").first != "none");
}

// C5 (docs/sql-engine-design.md, 12.1): equalities on an index's leading columns
// read the table by the index; a join to few rows reads it per row.
TEST_CASE("sql: tables are read by their indexes", "[sql]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE a(id integer PRIMARY KEY, x integer, s text)");
    exec(db, "CREATE INDEX a_xs ON a(x, s)");
    exec(db, "INSERT INTO a WITH RECURSIVE r(g) AS (SELECT 1 UNION ALL SELECT g + 1 FROM r WHERE g < 500) "
             "SELECT g, g % 10, 's' || (g % 3) FROM r");
    exec(db, "CREATE TABLE b(k integer)");
    exec(db, "INSERT INTO b VALUES (5), (7)");

    auto plan = [&](std::string_view q) {
        std::string text;
        for (const auto& l: rows(db, std::string("EXPLAIN ") + std::string(q))) text += l + "\n";
        return text;
    };
    CHECK(has(plan("SELECT * FROM a WHERE id = 42"), "Index Scan a (id)"));
    CHECK(has(plan("SELECT * FROM a WHERE x = 3"), "Index Scan a (x)"));
    CHECK(has(plan("SELECT * FROM a WHERE s = 's1' AND x = 3"), "Index Scan a (x, s)"));
    // The unique key bound whole before a longer non-unique prefix.
    CHECK(has(plan("SELECT * FROM a WHERE x = 3 AND s = 's1' AND id = 13"), "Index Scan a (id)"));
    // Not the index's leading column: a scan.
    CHECK(has(plan("SELECT * FROM a WHERE s = 's1'"), "Scan a\n"));
    // A cast column is not the column.
    CHECK(has(plan("SELECT * FROM a WHERE x = 3.0"), "Scan a\n"));
    const auto join = plan("SELECT * FROM b JOIN a ON a.id = b.k");
    CHECK(has(join, "Bind Join (per row)"));
    CHECK(has(join, "Index Scan a (id)"));
    CHECK(rows(db, "SELECT a.s FROM b JOIN a ON a.id = b.k ORDER BY a.id") == std::vector<std::string>{"s2", "s1"});
    // As many rows as the table: a hash join.
    CHECK(has(plan("SELECT * FROM a a1 JOIN a a2 ON a2.id = a1.x"), "Hash Inner Join"));
    // Ranges: of the leading column, or of the column after the equalities.
    CHECK(has(plan("SELECT * FROM a WHERE id BETWEEN 10 AND 20"), "Index Scan a (range of id)"));
    CHECK(has(plan("SELECT * FROM a WHERE 10 < id"), "Index Scan a (range of id)"));
    CHECK(has(plan("SELECT * FROM a WHERE x = 3 AND s > 's0'"), "Index Scan a (x; range of s)"));
    CHECK(rows(db, "SELECT count(*) FROM a WHERE id > 10 AND id <= 20") == std::vector<std::string>{"10"});
    // IN of values: a lookup each.
    CHECK(has(plan("SELECT * FROM a WHERE id IN (1, 2, 3)"), "Index Scan a (id of 3 values)"));
    CHECK(has(plan("SELECT * FROM a WHERE x = 3 AND s IN ('s0', 's1')"), "Index Scan a (x; s of 2 values)"));
    CHECK(has(plan("SELECT * FROM a WHERE id NOT IN (1, 2)"), "Scan a\n"));
    CHECK(rows(db, "SELECT count(*) FROM a WHERE id IN (1, 2, 2, 600, NULL)") == std::vector<std::string>{"2"});
    CHECK(rows(db, "SELECT count(*) FROM a WHERE x = 3 AND s > 's0'") == std::vector<std::string>{"33"});
    CHECK(rows(db, "SELECT count(*) FROM a WHERE x + 0 = 3 AND s || '' > 's0'") == std::vector<std::string>{"33"});
    // Ranges and IN lists of the rows joined before: an index nested loop.
    const auto ranged = plan("SELECT * FROM b JOIN a ON a.id BETWEEN b.k AND b.k + 2");
    CHECK(has(ranged, "Bind Join (per row)"));
    CHECK(has(ranged, "Index Scan a (range of id)"));
    CHECK(has(plan("SELECT * FROM b JOIN a ON a.x = b.k AND a.s >= 's' || b.k"), "Index Scan a (x; range of s)"));
    CHECK(has(plan("SELECT * FROM b JOIN a ON a.id IN (b.k, b.k * 10)"), "Index Scan a (id of 2 values)"));
    CHECK(rows(db, "SELECT b.k, a.id FROM b JOIN a ON a.id BETWEEN b.k AND b.k + 1 ORDER BY 1, 2") ==
          std::vector<std::string>{"5|5", "5|6", "7|7", "7|8"});
    CHECK(rows(db, "SELECT b.k, a.id FROM b JOIN a ON a.id IN (b.k, b.k * 100) ORDER BY 1, 2") ==
          std::vector<std::string>{"5|5", "5|500", "7|7"});
    // LEFT joins too: a row without a match padded with NULLs.
    const auto left = plan("SELECT * FROM b LEFT JOIN a ON a.id = b.k * 100");
    CHECK(has(left, "Bind Left Join (per row)"));
    CHECK(has(left, "Index Scan a (id)"));
    CHECK(rows(db, "SELECT b.k, a.id FROM b LEFT JOIN a ON a.id = b.k * 100 ORDER BY 1") ==
          std::vector<std::string>{"5|500", "7|NULL"});
}

// C12 (docs/sql-engine-design.md, 12.1): savepoints, and a transaction an
// error aborts, with PostgreSQL's SQLSTATEs.
TEST_CASE("sql: savepoints and aborted transactions", "[sql][savepoints]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE t(a int PRIMARY KEY)");
    CHECK(error_of(db, "SAVEPOINT s").first == "25P01");
    CHECK(error_of(db, "ROLLBACK TO s").first == "25P01");
    CHECK(error_of(db, "RELEASE s").first == "25P01");

    exec(db, "BEGIN; INSERT INTO t VALUES (1); SAVEPOINT s; INSERT INTO t VALUES (2)");
    auto [state, msg] = error_of(db, "ROLLBACK TO nope");
    CHECK(state == "3B001");
    CHECK(has(msg, "savepoint \"nope\" does not exist"));
    // Aborted: everything but ROLLBACK (TO) fails.
    CHECK(error_of(db, "SELECT 1").first == "25P02");
    CHECK(has(error_of(db, "INSERT INTO t VALUES (3)").second, "current transaction is aborted"));
    exec(db, "ROLLBACK TO s");
    CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"1"});
    exec(db, "COMMIT");
    CHECK_FALSE(db.in_transaction());
    CHECK(rows(db, "SELECT a FROM t") == std::vector<std::string>{"1"});

    // A failed statement outside a transaction aborts nothing.
    CHECK(error_of(db, "INSERT INTO t VALUES (1)").first == "23505");
    CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"1"});

    // Many savepoints in one transaction: their snapshots are dropped at its end.
    exec(db, "BEGIN");
    for (int i = 10; i < 60; i++) {
        exec(db, std::format("SAVEPOINT p{0}; INSERT INTO t VALUES ({0})", i));
        if (i % 2) exec(db, std::format("ROLLBACK TO p{}", i));
    }
    exec(db, "COMMIT");
    CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"26"});
}

// C18 (docs/sql-engine-design.md, 12.1): the catalog's temporal datatypes are
// SQL's dates and timestamps, from 1970-01-01 (catalog.hpp), in relations of
// the table model as in the engine's tables.
TEST_CASE("sql: dates and timestamps of the catalog's datatypes", "[sql]")
{
    namespace tb = memoria::tables;
    namespace lw = logos::writ;
    auto h = std::make_shared<tb::TableHeader>("ev");
    REQUIRE(h->row().add_column("id", tb::ColType::of<BigInt>(), false));
    REQUIRE(h->row().add_column("day", tb::ColType::of<Date>()));
    REQUIRE(h->row().add_column("at", tb::ColType::of<Timestamp>()));
    REQUIRE(h->row().add_column("tod", tb::ColType::of<Time>()));

    // 1970-01-02, 1999-12-31 and 2024-02-29: days from 1970-01-01.
    const int64_t days[] = {1, 10956, 19782};
    std::vector<lw::WritCtr> docs;
    for (int64_t i = 0; i < 3; i++) {
        auto doc = *lw::WritCtr::make(1024);
        auto& arena = doc.arena();
        tb::RowBuilder b(h->row());
        REQUIRE(b.set("id", *detail::dt_make_int(arena, i)));
        REQUIRE(b.set("day", *to_writ<Date>(arena, days[i])));
        REQUIRE(b.set("at", *to_writ<Timestamp>(arena, days[i] * 86400000000ll + 3600000000ll)));
        REQUIRE(b.set("tod", *to_writ<Time>(arena, 3661000001ll)));
        docs.push_back(*b.build_doc());
    }
    auto db = open_db();
    REQUIRE(db.attach("ev", tb::row_table(h, std::move(docs))));
    CHECK(rows(db, "SELECT id, day, at, tod FROM ev ORDER BY id") ==
          std::vector<std::string>{"0|1970-01-02|1970-01-02 01:00:00|01:01:01.000001",
                                   "1|1999-12-31|1999-12-31 01:00:00|01:01:01.000001",
                                   "2|2024-02-29|2024-02-29 01:00:00|01:01:01.000001"});
    CHECK(rows(db, "SELECT id FROM ev WHERE day >= DATE '2000-01-01'") == std::vector<std::string>{"2"});
    CHECK(rows(db, "SELECT max(at) - min(at), max(day) - min(day) FROM ev") ==
          std::vector<std::string>{"19781 days|19781"});

    // The engine's tables: the columns are of those datatypes, written and
    // read back across the epochs.
    exec(db, "CREATE TABLE t(d date, ts timestamptz)");
    exec(db, "INSERT INTO t SELECT day, at FROM ev");
    exec(db, "INSERT INTO t VALUES ('1900-03-01', '1901-01-01 00:00:01+00')");
    CHECK(rows(db, "SELECT d, ts FROM t ORDER BY d") ==
          std::vector<std::string>{"1900-03-01|1901-01-01 00:00:01+00", "1970-01-02|1970-01-02 01:00:00+00",
                                   "1999-12-31|1999-12-31 01:00:00+00", "2024-02-29|2024-02-29 01:00:00+00"});
}

TEST_CASE("sql: the files of saves a crash cut short are removed at the open (review Q-R39)", "[sql]")
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("memoria-sql-q39-" + std::to_string(::getpid()));
    fs::create_directories(dir);
    const std::string path = (dir / "db.mdb").string();
    // A process that ran and is gone: its number free.
    const pid_t child = ::fork();
    if (child == 0) ::_exit(0);
    REQUIRE(child > 0);
    ::waitpid(child, nullptr, 0);
    auto touch = [](const fs::path& f) { std::ofstream(f) << "x"; };
    const fs::path dead = dir / std::format("db.mdb.tmp.{}.3", child);
    const fs::path live = dir / std::format("db.mdb.tmp.{}.0", ::getppid());
    const fs::path other = dir / "db.mdb.tmp.x.0";
    const fs::path another = dir / std::format("other.mdb.tmp.{}.0", child);
    for (const auto& f: {dead, live, other, another}) touch(f);
    {
        auto db = Database::open(path);
        REQUIRE(db);
        exec(*db, "CREATE TABLE t(a int)");
        REQUIRE(db->close());
    }
    CHECK(!fs::exists(dead));
    CHECK(fs::exists(live));
    CHECK(fs::exists(other));
    CHECK(fs::exists(another));
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_CASE("sql: a damaged database file is refused, not parsed (review Q-R15)", "[sql]")
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("memoria-sql-q15-" + std::to_string(::getpid()));
    fs::create_directories(dir);
    const std::string path = (dir / "db.mdb").string();
    {
        auto db = Database::open(path);
        REQUIRE(db);
        exec(*db, "CREATE TABLE t(id integer PRIMARY KEY, s text)");
        exec(*db, "INSERT INTO t SELECT i, repeat('v', 50) || i FROM generate_series(1, 2000) i");
        REQUIRE(db->close());
    }
    std::string image;
    {
        std::ifstream in(path, std::ios::binary);
        image.assign(std::istreambuf_iterator<char>(in), {});
    }
    REQUIRE(image.size() > 1000);
    CHECK(image[7] == 4);   // sealed (docs/memory-store-image.md)
    auto write = [&](const std::string& bytes) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), std::streamsize(bytes.size()));
    };
    // One bit anywhere, a cut, a byte more: refused.
    for (size_t at: {size_t(20), image.size() / 3, image.size() / 2, image.size() - 30, image.size() - 1}) {
        std::string b = image;
        b[at] = char(b[at] ^ 0x10);
        write(b);
        INFO("bit at " << at << " of " << image.size());
        CHECK_FALSE(Database::open(path));
    }
    for (size_t n: {size_t(17), size_t(100), image.size() / 2, image.size() - 1}) {
        write(image.substr(0, n));
        INFO("cut at " << n);
        CHECK_FALSE(Database::open(path));
    }
    write(image + "x");
    CHECK_FALSE(Database::open(path));
    write(image);
    {
        auto db = Database::open(path);
        REQUIRE(db);
        CHECK(rows(*db, "SELECT count(*) FROM t") == std::vector<std::string>{"2000"});
    }

    // A symbolic link: the file it points to is written, the link kept.
    const std::string link = (dir / "link.mdb").string();
    fs::create_symlink(path, link);
    {
        auto db = Database::open(link);
        REQUIRE(db);
        exec(*db, "INSERT INTO t VALUES (5000, 'via link')");
        REQUIRE(db->close());
    }
    CHECK(fs::is_symlink(link));
    {
        auto db = Database::open(path);
        REQUIRE(db);
        CHECK(rows(*db, "SELECT s FROM t WHERE id = 5000") == std::vector<std::string>{"via link"});
    }

    // Its mode kept; a file we may not write is not replaced; no file left
    // beside it.
    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
    {
        auto db = Database::open(path);
        REQUIRE(db);
        exec(*db, "INSERT INTO t VALUES (5001, 'x')");
        REQUIRE(db->close());
    }
    CHECK(fs::status(path).permissions() == (fs::perms::owner_read | fs::perms::owner_write));
    if (::geteuid() != 0) {
        fs::permissions(path, fs::perms::owner_read);
        auto db = Database::open(path);
        REQUIRE(db);
        exec(*db, "INSERT INTO t VALUES (5002, 'x')");
        CHECK_FALSE(db->close());
        fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
    }
    size_t files = 0;
    for (const auto& e: fs::directory_iterator(dir)) {
        (void)e;
        files++;
    }
    CHECK(files == 2);   // the database and the link

    // A relative path is the open's working directory's.
    const fs::path cwd = fs::current_path();
    fs::current_path(dir);
    {
        auto db = Database::open("rel.mdb");
        REQUIRE(db);
        exec(*db, "CREATE TABLE r(a int)");
        fs::current_path(cwd);
        REQUIRE(db->close());
    }
    CHECK(fs::exists(dir / "rel.mdb"));
    fs::remove_all(dir);
}

TEST_CASE("sql: a database in a file, written at close and at a checkpoint", "[sql]")
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("memoria-sql-file-" + std::to_string(::getpid()));
    fs::create_directories(dir);
    const std::string path = (dir / "db.mdb").string();
    {
        auto db = Database::open(path);
        REQUIRE(db);
        exec(*db, "CREATE TABLE t(id integer PRIMARY KEY, s text); CREATE INDEX t_s ON t(s)");
        exec(*db, "INSERT INTO t SELECT i, 'v' || i FROM generate_series(1, 100) i");
        exec(*db, "ALTER TABLE t ADD COLUMN z integer DEFAULT 7");
        CHECK(!fs::exists(path));   // not written at each commit
    }
    REQUIRE(fs::exists(path));
    {
        auto db = Database::open(path);
        REQUIRE(db);
        CHECK(rows(*db, "SELECT count(*), sum(z) FROM t") == std::vector<std::string>{"100|700"});
        CHECK(rows(*db, "SELECT id FROM t WHERE s = 'v42'") == std::vector<std::string>{"42"});
        exec(*db, "INSERT INTO t VALUES (101, 'x', 1)");
        exec(*db, "CHECKPOINT");
        exec(*db, "BEGIN");
        exec(*db, "DELETE FROM t");
        auto in_txn = db->checkpoint();
        REQUIRE(!in_txn);
        CHECK(sqlstate(in_txn.error()) == "25001");
        // Closed with the transaction open: it is rolled back, the rest written.
    }
    {
        auto db = Database::open(path);
        REQUIRE(db);
        CHECK(rows(*db, "SELECT count(*) FROM t") == std::vector<std::string>{"101"});
    }
    // Not a database.
    const std::string bad = (dir / "bad.mdb").string();
    {
        std::ofstream(bad) << "not a store";
    }
    CHECK(!Database::open(bad));
    fs::remove_all(dir);
}

TEST_CASE("sql: a session's settings, kept by a server per connection", "[sql]")
{
    auto db = open_db();
    CHECK(db.show("DateStyle") == "ISO, MDY");
    CHECK(db.show("datestyle") == "ISO, MDY");
    REQUIRE(db.set("extra_float_digits", "3"));
    CHECK(db.show("extra_float_digits") == "3");
    exec(db, "SET application_name = 'one'; SET search_path TO app, public");
    CHECK(db.show("application_name") == "one");
    CHECK(db.show("search_path") == "app, public");

    // Values the engine does not follow, read-only and unknown parameters.
    auto bad = db.set("DateStyle", "German");
    REQUIRE(!bad);
    CHECK(sqlstate(bad.error()) == "22023");
    bad = db.set("server_version", "1");
    REQUIRE(!bad);
    CHECK(sqlstate(bad.error()) == "55P02");
    auto unknown = db.show("no_such");
    REQUIRE(!unknown);
    CHECK(sqlstate(unknown.error()) == "42704");
    REQUIRE(db.set("DateStyle", "iso"));
    CHECK(db.show("DateStyle") == "ISO, MDY");

    // A session's settings out, another's in, the first back.
    auto first = db.settings();
    db.set_settings(Database::Settings{});
    CHECK(db.show("application_name") == "");
    CHECK(db.show("search_path") == "\"$user\", public");
    db.set_settings(first);
    CHECK(db.show("application_name") == "one");

    bool reports_tz = false;
    for (const auto& [k, v]: db.reported()) reports_tz |= k == "TimeZone" && v == "UTC";
    CHECK(reports_tz);
    exec(db, "RESET application_name");
    CHECK(db.show("application_name") == "");
}

TEST_CASE("sql: the transaction's status and a DML statement described before it runs", "[sql]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE t(id int PRIMARY KEY, s text)");
    CHECK(db.transaction_status() == 'I');
    exec(db, "BEGIN");
    CHECK(db.transaction_status() == 'T');
    CHECK(!db.exec("SELECT nope FROM t"));
    CHECK(db.transaction_status() == 'E');
    exec(db, "ROLLBACK");
    CHECK(db.transaction_status() == 'I');

    auto st = db.prepare("INSERT INTO t VALUES ($1, $2) RETURNING s, id");
    REQUIRE(st);
    REQUIRE(st->param_count() == 2);
    CHECK(st->param_type(0).id == TypeId::int4);
    CHECK(st->param_type(1).id == TypeId::text);
    REQUIRE(st->column_count() == 2);
    CHECK(st->column_name(0) == "s");
    CHECK(st->column_type(1).id == TypeId::int4);
    // Described, nothing written; text parameters cast to the inferred types.
    CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"0"});
    REQUIRE(st->bind(1, Value::of_text(TypeId::unknown, "7")));
    REQUIRE(st->bind(2, Value::of_text(TypeId::unknown, "seven")));
    auto r = st->step();
    REQUIRE(r);
    CHECK(*r);
    CHECK(st->column(1).i == 7);
}

TEST_CASE("sql: an ON CONFLICT DO UPDATE's parameters described before it runs", "[sql]")
{
    // Prisma's upsert: parameters in DO UPDATE's SET and WHERE, after the
    // VALUES' (PostgreSQL's ParameterDescription has all of them).
    auto db = open_db();
    exec(db, "CREATE TABLE u(k text PRIMARY KEY, v int, w int)");
    auto st = db.prepare("INSERT INTO u VALUES ($1, $2, $3) ON CONFLICT (k) DO UPDATE SET v = $4, w = $5 "
                         "WHERE u.k = $6 RETURNING v, w");
    REQUIRE(st);
    REQUIRE(st->param_count() == 6);
    CHECK(st->param_type(3).id == TypeId::int4);
    CHECK(st->param_type(4).id == TypeId::int4);
    CHECK(st->param_type(5).id == TypeId::text);
    CHECK(rows(db, "SELECT count(*) FROM u") == std::vector<std::string>{"0"});
    for (int round = 0; round < 2; round++) {
        REQUIRE(st->bind(1, Value::of_text(TypeId::unknown, "x")));
        REQUIRE(st->bind(2, Value::of_int(TypeId::int4, 1)));
        REQUIRE(st->bind(3, Value::of_int(TypeId::int4, 2)));
        REQUIRE(st->bind(4, Value::of_int(TypeId::int4, 10)));
        REQUIRE(st->bind(5, Value::of_int(TypeId::int4, 20)));
        REQUIRE(st->bind(6, Value::of_text(TypeId::unknown, "x")));
        auto r = st->step();
        REQUIRE(r);
        CHECK(*r);
        CHECK(st->column(0).i == (round == 0 ? 1 : 10));
        st->reset();
    }
    CHECK(rows(db, "SELECT k, v, w FROM u") == std::vector<std::string>{"x|10|20"});
    // DO NOTHING and a parameter only in the WHERE.
    auto nothing = db.prepare("INSERT INTO u VALUES ($1, 0, 0) ON CONFLICT DO NOTHING");
    REQUIRE(nothing);
    CHECK(nothing->param_count() == 1);
    auto only_where = db.prepare("INSERT INTO u VALUES ('x', 0, 0) ON CONFLICT (k) DO UPDATE SET v = 0 WHERE u.w > $1");
    REQUIRE(only_where);
    REQUIRE(only_where->param_count() == 1);
    CHECK(only_where->param_type(0).id == TypeId::int4);
}

TEST_CASE("sql: a parameter's bytes are copied when it is bound", "[sql]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE b(k int, v bytea, t text)");
    auto st = db.prepare("INSERT INTO b VALUES ($1, $2, $3)");
    REQUIRE(st);
    std::string buf = "\x01\x02";
    std::string tbuf = "hello";
    REQUIRE(st->bind(1, Value::of_int(TypeId::int4, 1)));
    REQUIRE(st->bind(2, Value::of_text(TypeId::bytea, buf)));
    REQUIRE(st->bind(3, Value::of_text(TypeId::unknown, tbuf)));
    buf.assign("\0\0", 2);   // the caller's buffer changes before the statement runs
    tbuf = "XXXXX";
    REQUIRE(st->step());
    CHECK(rows(db, "SELECT v, t FROM b") == std::vector<std::string>{"\\x0102|hello"});
}

TEST_CASE("sql: untyped parameters bound before a DML statement first runs", "[sql]")
{
    // A DML statement binds when it runs: the values bound before (its
    // parameters' types not known yet) take the types it infers then, as
    // PostgreSQL's unknown-typed parameters do.
    auto db = open_db();
    exec(db, "CREATE TABLE o(id int, placed date, at timestamp, ok boolean)");
    auto ins = db.prepare("INSERT INTO o VALUES ($1, $2, $3, $4)");
    REQUIRE(ins);
    REQUIRE(ins->bind(1, Value::of_text(TypeId::unknown, "1")));
    REQUIRE(ins->bind(2, Value::of_text(TypeId::unknown, "2026-12-01")));
    REQUIRE(ins->bind(3, Value::of_text(TypeId::unknown, "2026-12-01 10:00:00")));
    REQUIRE(ins->bind(4, Value::of_text(TypeId::unknown, "yes")));
    auto r = ins->step();
    INFO((r ? std::string() : to_string(r.error())));
    REQUIRE(r);
    // Run again: the types are known at bind now.
    ins->reset();
    REQUIRE(ins->bind(1, Value::of_text(TypeId::unknown, "2")));
    REQUIRE(ins->bind(2, Value::of_text(TypeId::unknown, "2026-12-02")));
    REQUIRE(ins->step());

    auto upd = db.prepare("UPDATE o SET ok = $1 WHERE placed = $2");
    REQUIRE(upd);
    REQUIRE(upd->bind(1, Value::of_text(TypeId::unknown, "false")));
    REQUIRE(upd->bind(2, Value::of_text(TypeId::unknown, "2026-12-01")));
    REQUIRE(upd->step());
    CHECK(upd->changes() == 1);
    CHECK(rows(db, "SELECT id, placed, at, ok FROM o ORDER BY id") ==
          std::vector<std::string>{"1|2026-12-01|2026-12-01 10:00:00|f", "2|2026-12-02|2026-12-01 10:00:00|t"});

    // A value its type's input refuses: the error of its run.
    auto bad = db.prepare("DELETE FROM o WHERE placed = $1");
    REQUIRE(bad);
    REQUIRE(bad->bind(1, Value::of_text(TypeId::unknown, "not a date")));
    auto e = bad->step();
    REQUIRE_FALSE(e);
    CHECK(sqlstate(e.error()) == "22007");
}

TEST_CASE("sql: client_encoding's names as PostgreSQL cleans them", "[sql]")
{
    auto db = open_db();
    for (const char* v: {"UTF8", "utf-8", "'utf-8'", "Unicode", "UTF_8"}) {
        INFO(v);
        auto r = db.set("client_encoding", v);
        REQUIRE(r);
        CHECK(*db.show("client_encoding") == "UTF8");
    }
    CHECK_FALSE(db.set("client_encoding", "LATIN1"));
}

TEST_CASE("sql: DEALLOCATE without a server's session", "[sql]")
{
    // The engine alone has no SQL-level prepared statements: ALL drops none,
    // a name is not there (msqld's sessions take DEALLOCATE themselves).
    auto db = open_db();
    auto all = db.prepare("DEALLOCATE ALL");
    REQUIRE(all);
    REQUIRE(all->step());
    CHECK(all->tag() == "DEALLOCATE ALL");
    for (const char* text: {"DEALLOCATE s1", "deallocate prepare s1"}) {
        auto st = db.prepare(text);
        REQUIRE(st);
        auto r = st->step();
        REQUIRE_FALSE(r);
        CHECK(sqlstate(r.error()) == "26000");
        CHECK(to_string(r.error()).find("prepared statement \"s1\" does not exist") != std::string::npos);
    }
    // The words stay names.
    exec(db, "CREATE TABLE prepare(deallocate int)");
    CHECK(rows(db, "SELECT deallocate FROM prepare") == std::vector<std::string>{});
}

// Q-R3 (docs/sql-ctr-review.md): a table rewritten by ALTER TABLE keeps its
// rows' RIDs, and its next RID (T2: stable, never given twice).
TEST_CASE("sql: ALTER TABLE keeps the rows' RIDs", "[sql]")
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("memoria-sql-rids-" + std::to_string(::getpid()));
    fs::create_directories(dir);
    const std::string path = (dir / "db.mdb").string();
    auto rids_of = [&](std::string_view table) {
        std::vector<int64_t> out;
        auto store = load_memory_store(U8String(path));
        auto in = sql::Inspection::open(store->master());
        REQUIRE(in);
        REQUIRE(*in);
        for (const auto& r: (*in)->relations()) {
            if (r.name == table && r.kind == "table") {
                REQUIRE((*in)->rows(r.oid, [&](int64_t rid, std::string_view) {
                    out.push_back(rid);
                    return true;
                }));
            }
        }
        return out;
    };
    {
        auto db = Database::open(path);
        REQUIRE(db);
        exec(*db, "CREATE TABLE t(a integer, s text)");
        exec(*db, "INSERT INTO t SELECT i, repeat('x', i % 7) FROM generate_series(1, 100) i");
        exec(*db, "DELETE FROM t WHERE a % 10 <> 0 OR a = 100");
        exec(*db, "CREATE TABLE e(a integer)");
        exec(*db, "INSERT INTO e SELECT i FROM generate_series(1, 50) i");
        exec(*db, "DELETE FROM e");
        exec(*db, "CHECKPOINT");
    }
    const auto before = rids_of("t");
    CHECK(before == std::vector<int64_t>{10, 20, 30, 40, 50, 60, 70, 80, 90});
    {
        auto db = Database::open(path);
        REQUIRE(db);
        exec(*db, "ALTER TABLE t ADD COLUMN b integer DEFAULT 0");
        exec(*db, "ALTER TABLE t DROP COLUMN s");
        exec(*db, "INSERT INTO t VALUES (1000, 1)");
        exec(*db, "ALTER TABLE e ADD COLUMN b integer DEFAULT 0");
        exec(*db, "INSERT INTO e VALUES (1, 1)");
        exec(*db, "CHECKPOINT");
    }
    const auto e = rids_of("e");
    REQUIRE(e.size() == 1);
    CHECK(e[0] > 50);
    auto after = rids_of("t");
    REQUIRE(after.size() == before.size() + 1);
    CHECK(std::vector<int64_t>(after.begin(), after.end() - 1) == before);
    CHECK(after.back() > 100);
    fs::remove_all(dir);
}

// Q-R4: an index key longer than the index takes is PostgreSQL's 54000.
TEST_CASE("sql: an index key too long is 54000", "[sql]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE h(b text); CREATE INDEX hb ON h(b)");
    const auto [state, message] = error_of(db, "INSERT INTO h VALUES (repeat('q', 4000))");
    INFO(message);
    CHECK(state == "54000");
    CHECK(rows(db, "SELECT count(*) FROM h") == std::vector<std::string>{"0"});
}

// Q-R5: transactions. A statement not parsed aborts one; its modes fixed
// after a query and in a savepoint; SET undone by ROLLBACK and ROLLBACK TO;
// CHECKPOINT in a block.
TEST_CASE("sql: transactions' errors, modes and settings", "[sql][savepoints]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE t(a int)");

    exec(db, "BEGIN; INSERT INTO t VALUES (1)");
    CHECK(error_of(db, "selec 1").first == "42601");
    CHECK(db.transaction_status() == 'E');
    CHECK(error_of(db, "INSERT INTO t VALUES (2)").first == "25P02");
    exec(db, "COMMIT");
    CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"0"});

    exec(db, "BEGIN READ ONLY; SELECT 1");
    CHECK(error_of(db, "SET TRANSACTION READ WRITE").first == "25001");
    exec(db, "ROLLBACK");
    exec(db, "BEGIN READ ONLY; SELECT 1");
    CHECK(error_of(db, "SET transaction_read_only = off").first == "25001");
    exec(db, "ROLLBACK");
    exec(db, "BEGIN READ ONLY; SELECT 1");
    CHECK(error_of(db, "SELECT set_config('transaction_read_only', 'off', false)").first == "25001");
    exec(db, "ROLLBACK");
    exec(db, "BEGIN READ ONLY; SAVEPOINT a");
    CHECK(error_of(db, "SET TRANSACTION READ WRITE").first == "25001");
    exec(db, "ROLLBACK");
    exec(db, "BEGIN; SELECT 1");
    CHECK(error_of(db, "SET TRANSACTION ISOLATION LEVEL READ COMMITTED").first == "25001");
    exec(db, "ROLLBACK");
    // Before a query: allowed.
    exec(db, "BEGIN READ ONLY; SET TRANSACTION READ WRITE; INSERT INTO t VALUES (3); COMMIT");
    CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"1"});

    exec(db, "BEGIN; SET work_mem = '1MB'; ROLLBACK");
    CHECK(rows(db, "SHOW work_mem") == std::vector<std::string>{"4MB"});
    exec(db, "BEGIN; SET work_mem = '1MB'; SAVEPOINT a; SET work_mem = '2MB'; ROLLBACK TO a");
    CHECK(rows(db, "SHOW work_mem") == std::vector<std::string>{"1MB"});
    exec(db, "COMMIT");
    CHECK(rows(db, "SHOW work_mem") == std::vector<std::string>{"1MB"});
    exec(db, "BEGIN; SAVEPOINT a; SET TRANSACTION READ ONLY; ROLLBACK TO a; INSERT INTO t VALUES (4); COMMIT");
    CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"2"});

    exec(db, "BEGIN; CHECKPOINT; INSERT INTO t VALUES (5); COMMIT");
    CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"3"});
}

TEST_CASE("sql: CHECKPOINT in a transaction block writes at its end", "[sql]")
{
    const std::string path = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") +
                             std::format("/sql_test_ckpt_{}.mdb", ::getpid());
    std::filesystem::remove(path);
    {
        auto o = Database::open(path);
        REQUIRE(o);
        auto db = std::move(*o);
        exec(db, "CREATE TABLE t(a int); CHECKPOINT");
        exec(db, "BEGIN; INSERT INTO t VALUES (1); CHECKPOINT; INSERT INTO t VALUES (2); COMMIT");
        // Not written at close: the CHECKPOINT's file is read back.
        exec(db, "INSERT INTO t VALUES (3)");
        auto copy = path + ".copy";
        std::filesystem::copy_file(path, copy, std::filesystem::copy_options::overwrite_existing);
        auto c = Database::open(copy);
        REQUIRE(c);
        CHECK(rows(*c, "SELECT count(*) FROM t") == std::vector<std::string>{"2"});
    }
    std::filesystem::remove(path);
    std::filesystem::remove(path + ".copy");
}

// Q-R7: a CHECK naming its table, after the table's rename, and keys' names,
// in a database read back from its file.
TEST_CASE("sql: a CHECK after a rename and keys' names, reopened", "[sql]")
{
    const std::string path = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") +
                             std::format("/sql_test_q7_{}.mdb", ::getpid());
    std::filesystem::remove(path);
    {
        auto o = Database::open(path);
        REQUIRE(o);
        auto db = std::move(*o);
        exec(db, "CREATE TABLE ck(a int, c int CHECK (ck.c > 0), UNIQUE(a), UNIQUE(a)); ALTER TABLE ck RENAME TO ck2; CHECKPOINT");
    }
    {
        auto o = Database::open(path);
        REQUIRE(o);
        auto db = std::move(*o);
        exec(db, "INSERT INTO ck2 VALUES (1, 3)");
        CHECK(error_of(db, "INSERT INTO ck2 VALUES (2, -3)").first == "23514");
        CHECK(rows(db, "SELECT conname FROM pg_constraint WHERE conrelid = 'ck2'::regclass AND contype = 'u' ORDER BY 1") ==
              std::vector<std::string>{"ck_a_key"});   // one key of the same columns (Q-R37)
    }
    std::filesystem::remove(path);
}

// G11 (docs/sql-pg-gaps-design.md): a materialized view's query, its
// populated flag and its readers' links are the catalog's: kept across a
// reopen; a rename of a relation it reads rewrites its query; a rolled back
// REFRESH ... WITH NO DATA leaves it populated.
TEST_CASE("sql: materialized views, reopened", "[sql]")
{
    const std::string path = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") +
                             std::format("/sql_test_g11_{}.mdb", ::getpid());
    std::filesystem::remove(path);
    {
        auto o = Database::open(path);
        REQUIRE(o);
        auto db = std::move(*o);
        exec(db, "CREATE TABLE mb(a int); INSERT INTO mb VALUES (1), (2)");
        exec(db, "CREATE MATERIALIZED VIEW mm AS SELECT sum(a) AS s FROM mb");
        exec(db, "CREATE MATERIALIZED VIEW mn AS SELECT a FROM mb WITH NO DATA");
        exec(db, "ALTER TABLE mb RENAME TO mb2; INSERT INTO mb2 VALUES (3)");
        exec(db, "BEGIN; REFRESH MATERIALIZED VIEW mm WITH NO DATA; ROLLBACK");
        CHECK(rows(db, "SELECT s FROM mm") == std::vector<std::string>{"3"});
        exec(db, "CHECKPOINT");
    }
    {
        auto o = Database::open(path);
        REQUIRE(o);
        auto db = std::move(*o);
        CHECK(rows(db, "SELECT s FROM mm") == std::vector<std::string>{"3"});
        CHECK(error_of(db, "SELECT * FROM mn").first == "55000");
        exec(db, "REFRESH MATERIALIZED VIEW mm; REFRESH MATERIALIZED VIEW mn");
        CHECK(rows(db, "SELECT s FROM mm") == std::vector<std::string>{"6"});
        CHECK(rows(db, "SELECT count(*) FROM mn") == std::vector<std::string>{"3"});
        CHECK(rows(db, "SELECT relname, relkind, relispopulated FROM pg_class WHERE relname IN ('mm', 'mn') ORDER BY 1") ==
              std::vector<std::string>{"mm|m|t", "mn|m|t"});
        CHECK(error_of(db, "DROP TABLE mb2").first == "2BP01");
        CHECK(error_of(db, "INSERT INTO mm VALUES (1)").first == "42809");
        exec(db, "DROP TABLE mb2 CASCADE");
        CHECK(rows(db, "SELECT count(*) FROM pg_class WHERE relkind = 'm'") == std::vector<std::string>{"0"});
    }
    std::filesystem::remove(path);
}

// P1 step 2b (docs/msqld-parallelism-design.md): a rollback goes back to the
// committed catalog, not to the store's objects read again. A table's
// large-value table, made in a transaction rolled back, is forgotten with it
// (it changes the catalog without a new version); a rollback of DDL brings the
// relations back as they were; a data-only rollback keeps the catalog.
TEST_CASE("sql: a rollback restores the committed catalog (P1 step 2b)", "[sql]")
{
    auto o = Database::open();
    REQUIRE(o);
    auto db = std::move(*o);
    exec(db, "CREATE TABLE lg(id int, s text)");
    exec(db, "BEGIN; INSERT INTO lg VALUES (1, repeat('x', 100000)); ROLLBACK");
    exec(db, "INSERT INTO lg VALUES (2, repeat('y', 100000))");
    CHECK(rows(db, "SELECT id, length(s) FROM lg") == std::vector<std::string>{"2|100000"});

    // A failed autocommit statement that made the large-value table.
    exec(db, "CREATE TABLE lg2(id int, s text)");
    CHECK(error_of(db, "INSERT INTO lg2 VALUES (1, repeat('z', 100000)), (2, (1/0)::text)").first == "22012");
    exec(db, "INSERT INTO lg2 VALUES (3, repeat('w', 100000))");
    CHECK(rows(db, "SELECT id, length(s) FROM lg2") == std::vector<std::string>{"3|100000"});

    exec(db, "BEGIN; CREATE TABLE gone(a int); ALTER TABLE lg ADD COLUMN c int; DROP TABLE lg2; ROLLBACK");
    CHECK(error_of(db, "SELECT * FROM gone").first == "42P01");
    CHECK(rows(db, "SELECT count(*) FROM information_schema.columns WHERE table_name = 'lg'") == std::vector<std::string>{"2"});
    CHECK(rows(db, "SELECT count(*) FROM lg2") == std::vector<std::string>{"1"});

    exec(db, "BEGIN; INSERT INTO lg VALUES (5, 'a'); DELETE FROM lg2; ROLLBACK");
    CHECK(rows(db, "SELECT count(*) FROM lg") == std::vector<std::string>{"1"});
    CHECK(rows(db, "SELECT count(*) FROM lg2") == std::vector<std::string>{"1"});
    exec(db, "INSERT INTO lg VALUES (6, 'b')");
    CHECK(rows(db, "SELECT id FROM lg ORDER BY id") == std::vector<std::string>{"2", "6"});
}

// P1 step 2c (docs/msqld-parallelism-design.md): sessions of one database,
// each its own transactions, settings, temporary schema and prepared
// statements, over one store and one committed catalog.
TEST_CASE("sql: sessions of one database (P1 step 2c)", "[sql]")
{
    auto o = Database::open();
    REQUIRE(o);
    auto a = std::move(*o);
    auto b = a.session();

    // Committed DDL and rows are the others' at their next statement.
    exec(a, "CREATE TABLE t(x int)");
    exec(b, "INSERT INTO t VALUES (1)");
    CHECK(rows(a, "SELECT count(*) FROM t") == std::vector<std::string>{"1"});

    // Settings, temporary relations and prepared statements are the session's.
    exec(b, "SET application_name = 'bee'; CREATE TEMP TABLE tt(y int); PREPARE p AS SELECT 1");
    CHECK(rows(a, "SHOW application_name") == std::vector<std::string>{""});
    CHECK(rows(b, "SHOW application_name") == std::vector<std::string>{"bee"});
    CHECK(error_of(a, "SELECT * FROM tt").first == "42P01");
    CHECK(error_of(a, "EXECUTE p").first == "26000");

    // A transaction block reads its snapshot; one that only read commits
    // without putting back the master it began with.
    exec(b, "BEGIN");
    CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"1"});
    exec(a, "INSERT INTO t VALUES (2); CREATE TABLE u(z int)");
    CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"1"});
    CHECK(error_of(b, "SELECT * FROM u").first == "42P01");
    exec(b, "COMMIT");
    CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"2"});
    CHECK(rows(b, "SELECT count(*) FROM u") == std::vector<std::string>{"0"});

    // One writer per branch (P0): a block that writes holds it to its end; a
    // session of the same thread that would write fails at once (it would
    // wait forever), one that reads does not wait.
    exec(b, "BEGIN; INSERT INTO t VALUES (3)");
    CHECK(error_of(a, "INSERT INTO t VALUES (4)").first == "40P01");
    CHECK(rows(a, "SELECT count(*) FROM t") == std::vector<std::string>{"2"});
    exec(b, "COMMIT");
    exec(a, "INSERT INTO t VALUES (4)");
    CHECK(rows(b, "SELECT x FROM t ORDER BY x") == std::vector<std::string>{"1", "2", "3", "4"});

    // A block that read, then writes after another's commit: it writes on the
    // head, the other's rows kept; after another's DDL: the head's catalog
    // taken, the statement bound again (CC7, docs/msqld-concurrency-design.md).
    exec(b, "BEGIN");
    CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"4"});
    exec(a, "INSERT INTO t VALUES (5)");
    exec(b, "INSERT INTO t VALUES (6); COMMIT");
    CHECK(rows(a, "SELECT count(*) FROM t") == std::vector<std::string>{"6"});
    exec(b, "BEGIN");
    CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"6"});
    exec(a, "CREATE TABLE w(q int)");
    exec(b, "INSERT INTO t VALUES (7)");
    CHECK(rows(b, "SELECT count(*) FROM w") == std::vector<std::string>{"0"});
    exec(b, "ROLLBACK");
    // A transaction that changed its own catalog (a temporary table) can
    // not take another's: 40001.
    exec(b, "BEGIN; CREATE TEMP TABLE tt_cc7(z int)");
    CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"6"});
    exec(a, "ALTER TABLE w ADD COLUMN r int");
    CHECK(error_of(b, "INSERT INTO t VALUES (7)").first == "40001");
    exec(b, "ROLLBACK");
    // READ WRITE: the writer from the BEGIN; the other's write waits for it
    // (one thread here: the wait is a deadlock, as above).
    exec(b, "BEGIN READ WRITE");
    CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"6"});
    CHECK(error_of(a, "INSERT INTO t VALUES (8)").first == "40P01");
    exec(b, "ROLLBACK");
    // A locking SELECT is the block's first write (CC4): the writer taken,
    // the head read (another's commit since the snapshot seen); no row locked.
    for (const char* lock: {"FOR UPDATE", "FOR NO KEY UPDATE", "FOR SHARE", "FOR KEY SHARE"}) {
        CAPTURE(lock);
        exec(b, "BEGIN");
        CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"6"});
        exec(a, "INSERT INTO t VALUES (8)");
        CHECK(rows(b, std::format("SELECT x FROM t WHERE x > 5 ORDER BY x {}", lock)) == std::vector<std::string>{"6", "8"});
        CHECK(error_of(a, "INSERT INTO t VALUES (9)").first == "40P01");
        exec(b, "COMMIT");
        exec(a, "DELETE FROM t WHERE x = 8");
    }
    // Not a write: outside a block, in a READ ONLY one, of a temporary table.
    exec(b, "SELECT x FROM t FOR UPDATE");
    exec(b, "BEGIN READ ONLY; SELECT x FROM t FOR UPDATE");
    exec(a, "INSERT INTO t VALUES (8)");
    exec(b, "COMMIT");
    exec(b, "BEGIN; CREATE TEMP TABLE tt_cc4(z int); SELECT z FROM tt_cc4 FOR UPDATE");
    exec(a, "DELETE FROM t WHERE x = 8");
    exec(b, "ROLLBACK");
    // A function's locking SELECT takes it too.
    exec(a, "CREATE FUNCTION f_cc4() RETURNS int LANGUAGE plpgsql AS $$ DECLARE v int; BEGIN SELECT x INTO v FROM t WHERE x = 6 FOR UPDATE; RETURN v; END $$");
    exec(b, "BEGIN");
    CHECK(rows(b, "SELECT f_cc4()") == std::vector<std::string>{"6"});
    CHECK(error_of(a, "INSERT INTO t VALUES (9)").first == "40P01");
    exec(b, "COMMIT; DROP FUNCTION f_cc4()");
    // A transaction's advisory lock, a try form too, takes the writer and
    // nothing else (no SQL locks in a transaction): what another committed
    // before it is seen, the other's write waits, pg_locks holds no advisory
    // lock. A session's lock stays an advisory lock and leaves the block a
    // reader.
    for (const char* lock: {"pg_advisory_xact_lock(7)", "pg_advisory_xact_lock_shared(7)", "pg_try_advisory_xact_lock(7)",
                            "pg_try_advisory_xact_lock_shared(7)"}) {
        CAPTURE(lock);
        exec(b, "BEGIN");
        CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"6"});
        exec(a, "INSERT INTO t VALUES (8)");
        exec(b, std::format("SELECT {}", lock));
        CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"7"});
        CHECK(rows(b, "SELECT count(*) FROM pg_locks WHERE locktype = 'advisory'") == std::vector<std::string>{"0"});
        CHECK(error_of(a, "INSERT INTO t VALUES (9)").first == "40P01");
        exec(b, "COMMIT");
        exec(a, "DELETE FROM t WHERE x = 8");
    }
    for (const char* lock: {"pg_advisory_lock(7)", "pg_try_advisory_lock(7)"}) {
        CAPTURE(lock);
        exec(b, "BEGIN");
        CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"6"});
        exec(b, std::format("SELECT {}", lock));
        CHECK(rows(b, "SELECT count(*) FROM pg_locks WHERE locktype = 'advisory'") == std::vector<std::string>{"1"});
        exec(a, "INSERT INTO t VALUES (8)");
        CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"6"});
        exec(b, "COMMIT; SELECT pg_advisory_unlock_all()");
        exec(a, "DELETE FROM t WHERE x = 8");
    }
    exec(a, "DROP TABLE w; DELETE FROM t WHERE x > 4");
    CHECK(rows(b, "SELECT x FROM t ORDER BY x") == std::vector<std::string>{"1", "2", "3", "4"});

    // A session's rolled back DDL is not the other's.
    exec(b, "BEGIN; DROP TABLE u; CREATE TABLE v(w int); ROLLBACK");
    CHECK(rows(a, "SELECT count(*) FROM u") == std::vector<std::string>{"0"});
    CHECK(error_of(a, "SELECT * FROM v").first == "42P01");
    CHECK(rows(b, "SELECT count(*) FROM u") == std::vector<std::string>{"0"});
}

// P1 step 3: a transaction block that only read, with savepoints, commits
// nothing and drops its savepoints' snapshots (they were left in the store's
// history and written to its file, which then crashed the next process at
// its close).
TEST_CASE("sql: a read-only block's savepoints leave nothing in the file (P1 step 3)", "[sql]")
{
    const std::string path = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") +
                             std::format("/sql_test_ro_sp_{}.mdb", ::getpid());
    std::filesystem::remove(path);
    {
        auto o = Database::open(path);
        REQUIRE(o);
        auto db = std::move(*o);
        auto other = db.session();
        exec(db, "CREATE TABLE t(x int); INSERT INTO t VALUES (1)");
        exec(other, "BEGIN; SAVEPOINT s; SELECT 1; ROLLBACK TO s; SAVEPOINT u; COMMIT");
        exec(db, "BEGIN; SELECT 1");
        exec(other, "SELECT 1");
        exec(db, "COMMIT; CREATE TABLE u(y int); BEGIN; INSERT INTO u VALUES (1); ROLLBACK; DROP TABLE u");
        exec(db, "CHECKPOINT");
        REQUIRE(db.close());
    }
    for (int i = 0; i < 2; i++) {
        auto o = Database::open(path);
        REQUIRE(o);
        auto db = std::move(*o);
        CHECK(rows(db, "SELECT x FROM t") == std::vector<std::string>{"1"});
        REQUIRE(db.close());
    }
    std::filesystem::remove(path);
}

// P1 step 4's law (docs/msqld-parallelism-design.md): sessions of one
// database never see each other's settings, search paths, temporary
// relations, prepared statements, cursors or channels. Three sessions run a
// random interleaving of operations on that state; each one's observations
// are those of a model of it alone.
TEST_CASE("sql: a database in an OLTP store (P0)", "[sql][oltp]")
{
    namespace fs = std::filesystem;
    const char* dir = std::getenv("TMPDIR");
    const fs::path path = fs::path(dir && *dir ? dir : "/tmp") / std::format("sql-oltp-{}.db", ::getpid());
    std::error_code ec;
    fs::remove(path, ec);
    struct Remove {
        fs::path p;
        ~Remove() { std::error_code e; fs::remove(p, e); }
    } remove{path};
    {
        auto o = Database::open(path.string(), StoreKind::oltp);
        REQUIRE(o);
        auto db = std::move(*o);
        exec(db, "CREATE TABLE t(x int PRIMARY KEY, s text); INSERT INTO t VALUES (1, 'a'), (2, 'b')");
        // A rolled back block leaves nothing; a committed one is the file's.
        exec(db, "BEGIN; INSERT INTO t VALUES (3, 'c'); DELETE FROM t WHERE x = 1; ROLLBACK");
        exec(db, "BEGIN; UPDATE t SET s = 'bb' WHERE x = 2; INSERT INTO t VALUES (4, 'd'); COMMIT");
        // Savepoints by the undo log (F4): the rows after one undone; DDL
        // after one makes its ROLLBACK TO 0A000, the block aborted.
        exec(db, "BEGIN; INSERT INTO t VALUES (5, 'e'); SAVEPOINT s; INSERT INTO t VALUES (50, 'x'); DELETE FROM t WHERE x = 2");
        exec(db, "ROLLBACK TO s");
        CHECK(rows(db, "SELECT count(*), sum(x) FROM t") == std::vector<std::string>{"4|12"});
        exec(db, "SAVEPOINT u; CREATE TABLE z(a int)");
        CHECK(error_of(db, "ROLLBACK TO u").first == "0A000");
        CHECK(error_of(db, "SELECT 1").first == "25P02");
        exec(db, "ROLLBACK");
        // A block that read first writes on the head.
        exec(db, "BEGIN");
        CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"3"});
        exec(db, "INSERT INTO t VALUES (6, 'f'); COMMIT");
        exec(db, "CHECKPOINT");
        CHECK(rows(db, "SELECT current_database()") == std::vector<std::string>{path.stem().string()});
        // A failed statement outside a block writes nothing.
        CHECK(error_of(db, "INSERT INTO t VALUES (7, 'g'), (1, 'dup')").first == "23505");
    }
    // Opened again as the kind it is.
    auto o = Database::open(path.string());
    REQUIRE(o);
    auto db = std::move(*o);
    CHECK(rows(db, "SELECT x, s FROM t ORDER BY x") == std::vector<std::string>{"1|a", "2|bb", "4|d", "6|f"});
    CHECK(error_of(db, "SAVEPOINT x").first == "25P01");   // outside a block: as PostgreSQL
}

TEST_CASE("sql: a session's user or search path changed is no change of the catalog", "[sql]")
{
    // A commit after SET search_path or SET SESSION AUTHORIZATION published a
    // catalog version: another session's transaction then failed its write
    // with 40001 (found by P3.2's load: every msqld session sets its user).
    for (const char* set: {"SET search_path = public", "SET session_authorization = 'bob'"}) {
        auto o = Database::open();
        REQUIRE(o);
        auto a = std::move(*o);
        exec(a, "CREATE TABLE t(k int); CREATE ROLE bob; GRANT SELECT, INSERT ON t TO bob");   // G7: bob a role with rights
        auto b = a.session();
        exec(b, "BEGIN");
        CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"0"});
        exec(a, set);
        exec(a, "INSERT INTO t VALUES (1)");
        INFO(set);
        CHECK(error_of(b, "INSERT INTO t VALUES (2)").first == "none");
        exec(b, "COMMIT");
        CHECK(rows(a, "SELECT count(*) FROM t") == std::vector<std::string>{"2"});
    }
}

TEST_CASE("sql: reads on other threads, an OLTP store (P3.2)", "[sql][oltp][threads]")
{
    namespace fs = std::filesystem;
    const char* dir = std::getenv("TMPDIR");
    const fs::path path = fs::path(dir && *dir ? dir : "/tmp") / std::format("sql-readers-{}.db", ::getpid());
    std::error_code ec;
    fs::remove(path, ec);
    struct Remove {
        fs::path p;
        ~Remove() { std::error_code e; fs::remove(p, e); }
    } remove{path};
    auto o = Database::open(path.string(), StoreKind::oltp);
    REQUIRE(o);
    auto db = std::move(*o);
    exec(db, "CREATE TABLE t(k int PRIMARY KEY, v int)");
    exec(db, "INSERT INTO t SELECT g, 0 FROM generate_series(1, 500) g");

    // The readers' checks: thrown, not Catch2's (not for other threads).
    std::mutex fm;
    std::string failure;
    auto fail = [&](std::string m) {
        std::lock_guard lk(fm);
        if (failure.empty()) failure = std::move(m);
    };
    auto query = [](Database& s, std::string_view q) -> Expected<std::vector<std::string>> {
        LOGOS_TRY(auto st, s.prepare(q));
        std::vector<std::string> r;
        while (true) {
            LOGOS_TRY(bool more, st.step());
            if (!more) break;
            std::string line;
            for (size_t c = 0; c < st.column_count(); c++) line += (c ? "|" : "") + format(st.column(c)).value_or("NULL");
            r.push_back(line);
        }
        return r;
    };

    std::atomic<bool> done{false};
    std::atomic<int64_t> reads{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 3; i++) {
        readers.emplace_back([&] {
            {
                // A session made on this thread reads through its read context.
                auto s = db.session();
                int64_t last = -1;
                while (!done.load()) {
                    // Each commit set every row's v: a head is one commit's.
                    auto r = query(s, "SELECT count(*), min(v), max(v) FROM t");
                    if (!r) { fail(to_string(r.error())); break; }
                    int64_t n = 0, lo = 0, hi = 0;
                    if (std::sscanf((*r)[0].c_str(), "%ld|%ld|%ld", &n, &lo, &hi) != 3 || n != 500 || lo != hi) {
                        fail("not one commit's rows: " + (*r)[0]);
                        break;
                    }
                    if (lo < last) { fail("a head went back"); break; }
                    last = lo;
                    // The catalog goes with the head: the columns ALTER added
                    // are there with their defaults, or not yet.
                    auto w = query(s, "SELECT * FROM t WHERE k = 1");
                    if (!w || w->size() != 1) { fail(w ? "no row 1" : to_string(w.error())); break; }
                    auto side = query(s, "SELECT count(*) FROM side");
                    if (!side && sqlstate(side.error()) != "42P01") { fail(to_string(side.error())); break; }
                    reads++;
                }
                // A write here is the database's thread's.
                auto w = s.exec("INSERT INTO t VALUES (100000, 0)");
                if (w || sqlstate(w.error()) != "0A000") fail("a write on a reader thread");
                if (!s.portable()) fail("a reader's session not portable");
            }
            Database::close_thread_reads();
        });
    }
    for (int v = 1; v <= 40; v++) {
        exec(db, std::format("UPDATE t SET v = {}", v));
        if (v % 10 == 0) exec(db, std::format("ALTER TABLE t ADD COLUMN c{} int DEFAULT {}", v, v));
        if (v % 7 == 0) exec(db, "CREATE TABLE side(x int); INSERT INTO side VALUES (1)");
        if (v % 7 == 3) exec(db, "DROP TABLE IF EXISTS side");
        // The readers along.
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        const int64_t r0 = reads.load();
        while (reads.load() < r0 + 2 && failure.empty() && std::chrono::steady_clock::now() < until) std::this_thread::yield();
    }
    done = true;
    for (auto& t: readers) t.join();
    INFO(failure);
    CHECK(failure.empty());
    CHECK(reads.load() >= 80);
    CHECK(rows(db, "SELECT min(v), max(v), count(*) FROM t") == std::vector<std::string>{"40|40|500"});
}

TEST_CASE("sql: sessions in fibers, group commit on an OLTP store (P4)", "[sql][oltp]")
{
    namespace fs = std::filesystem;
    const char* dir = std::getenv("TMPDIR");
    const fs::path path = fs::path(dir && *dir ? dir : "/tmp") / std::format("sql-group-{}.db", ::getpid());
    std::error_code ec;
    fs::remove(path, ec);
    struct Remove {
        fs::path p;
        ~Remove() { std::error_code e; fs::remove(p, e); }
    } remove{path};
    {
        auto o = Database::open(path.string(), StoreKind::oltp);
        REQUIRE(o);
        auto db = std::move(*o);
        exec(db, "CREATE TABLE g(c int, i int, PRIMARY KEY (c, i))");
        // Writers in fibers: each commit waits for the group's consistency
        // point; the writer of one block makes the others wait, none lost.
        constexpr int F = 6, N = 25;
        std::vector<fibers::fiber> fs;
        std::vector<std::string> errors;
        for (int f = 0; f < F; f++) {
            fs.emplace_back([&, f] {
                auto s = db.session();
                for (int i = 0; i < N; i++) {
                    const bool block = i % 5 == 0;
                    auto r = s.exec(block ? std::format("BEGIN; INSERT INTO g VALUES ({}, {}); COMMIT", f, i)
                                          : std::format("INSERT INTO g VALUES ({}, {})", f, i));
                    if (!r) errors.push_back(to_string(r.error()));
                    fibers::this_fiber::yield();
                }
            });
        }
        // A reader beside them does not wait, and sees only commits.
        auto reader = db.session();
        int64_t last = 0;
        for (int k = 0; k < 20; k++) {
            auto n = std::stoll(rows(reader, "SELECT count(*) FROM g")[0]);
            CHECK(n >= last);
            last = n;
            fibers::this_fiber::yield();
        }
        for (auto& f: fs) f.join();
        CHECK(errors.empty());
        CHECK(rows(db, "SELECT count(*), count(DISTINCT c) FROM g") == std::vector<std::string>{std::format("{}|{}", F * N, F)});
    }
    // Every commit durable: read again from the file.
    auto o = Database::open(path.string());
    REQUIRE(o);
    auto db = std::move(*o);
    CHECK(rows(db, "SELECT count(*) FROM g") == std::vector<std::string>{"150"});
}

TEST_CASE("sql: a long statement lets its thread's other sessions run (P6)", "[sql][oltp]")
{
    namespace fs = std::filesystem;
    const char* dir = std::getenv("TMPDIR");
    const fs::path path = fs::path(dir && *dir ? dir : "/tmp") / std::format("sql-slice-{}.db", ::getpid());
    std::error_code ec;
    fs::remove(path, ec);
    struct Remove {
        fs::path p;
        ~Remove() { std::error_code e; fs::remove(p, e); sql::set_statement_slice(std::chrono::microseconds(0)); }
    } remove{path};
    auto o = Database::open(path.string(), StoreKind::oltp);
    REQUIRE(o);
    auto db = std::move(*o);
    exec(db, "CREATE TABLE p(k int PRIMARY KEY, v int)");
    exec(db, "INSERT INTO p SELECT g, g FROM generate_series(1, 1000) g");
    const auto long_one = "SELECT count(*) FROM generate_series(1, 20000000) a WHERE a % 7 = 3";
    // Short reads in a fiber while a long one runs in another: with a slice
    // they end before it (each between two of its slices); without one
    // they wait for it.
    auto run = [&](std::chrono::microseconds slice) {
        sql::set_statement_slice(slice);
        bool long_done = false;
        int short_before = 0;
        std::string error;
        fibers::fiber l([&] {
            auto s = db.session();
            auto r = s.exec(long_one);
            if (!r) error = to_string(r.error());
            long_done = true;
        });
        fibers::fiber q([&] {
            auto s = db.session();
            for (int i = 0; i < 5; i++) {
                auto r = s.exec(std::format("SELECT v FROM p WHERE k = {}", i + 1));
                if (!r) error = to_string(r.error());
                if (!long_done) short_before++;
                fibers::this_fiber::yield();
            }
        });
        l.join();
        q.join();
        INFO(error);
        CHECK(error.empty());
        return short_before;
    };
    CHECK(run(std::chrono::microseconds(500)) == 5);
    CHECK(run(std::chrono::microseconds(0)) <= 1);
    // The long statement's result is the same with yields.
    sql::set_statement_slice(std::chrono::microseconds(100));
    CHECK(rows(db, "SELECT count(*) FROM generate_series(1, 2000000) a WHERE a % 7 = 3") == std::vector<std::string>{"285714"});
}

// P-R4: a long write polls between its rows as a read does (it polled
// nowhere: statement_timeout and a cancel were ignored to its end, its
// thread's other sessions waited for it), often enough for the slice.
TEST_CASE("sql: a long write is interrupted and yields (P-R4)", "[sql][oltp]")
{
    namespace fs = std::filesystem;
    const char* dir = std::getenv("TMPDIR");
    const fs::path path = fs::path(dir && *dir ? dir : "/tmp") / std::format("sql-write-slice-{}.db", ::getpid());
    std::error_code ec;
    fs::remove(path, ec);
    struct Remove {
        fs::path p;
        ~Remove() { std::error_code e; fs::remove(p, e); sql::set_statement_slice(std::chrono::microseconds(0)); }
    } remove{path};
    auto o = Database::open(path.string(), StoreKind::oltp);
    REQUIRE(o);
    auto db = std::move(*o);
    exec(db, "CREATE TABLE p(k int PRIMARY KEY, v int)");
    exec(db, "INSERT INTO p SELECT g, g FROM generate_series(1, 1000) g");
    exec(db, "CREATE TABLE w(k int PRIMARY KEY, v int)");
    exec(db, "INSERT INTO w SELECT g, 0 FROM generate_series(1, 100000) g");

    // statement_timeout ends UPDATE, DELETE and INSERT ... SELECT; nothing of
    // them is left.
    for (const char* q: {"UPDATE w SET v = v + 1", "DELETE FROM w WHERE k > 0",
                         "INSERT INTO w SELECT g, 0 FROM generate_series(200001, 400000) g"}) {
        INFO(q);
        exec(db, "SET statement_timeout = 5");
        CHECK(error_of(db, q).first == "57014");
        exec(db, "SET statement_timeout = 0");
        CHECK(rows(db, "SELECT count(*), sum(v) FROM w") == std::vector<std::string>{"100000|0"});
    }

    // Short reads in a fiber while a long UPDATE runs in another end before it.
    sql::set_statement_slice(std::chrono::microseconds(200));
    bool long_done = false;
    int short_before = 0;
    std::string error;
    fibers::fiber l([&] {
        auto s = db.session();
        auto r = s.exec("UPDATE w SET v = v + 1");
        if (!r) error = to_string(r.error());
        long_done = true;
    });
    fibers::fiber q([&] {
        auto s = db.session();
        for (int i = 0; i < 5; i++) {
            auto r = s.exec(std::format("SELECT v FROM p WHERE k = {}", i + 1));
            if (!r) error = to_string(r.error());
            if (!long_done) short_before++;
            fibers::this_fiber::yield();
        }
    });
    l.join();
    q.join();
    INFO(error);
    CHECK(error.empty());
    CHECK(short_before == 5);
    CHECK(rows(db, "SELECT count(*), sum(v) FROM w") == std::vector<std::string>{"100000|100000"});
}

TEST_CASE("sql: the catalog as immutable versions (P2)", "[sql]")
{
    auto o = Database::open();
    REQUIRE(o);
    auto a = std::move(*o);
    exec(a, "CREATE TABLE t(x int)");
    exec(a, "INSERT INTO t VALUES (1)");
    auto b = a.session();
    auto c = a.session();

    // A transaction reads the version it took; another's DDL is published at
    // its commit and taken by the others at their next statement after.
    exec(b, "BEGIN");
    CHECK(rows(b, "SELECT * FROM t") == std::vector<std::string>{"1"});
    exec(a, "ALTER TABLE t ADD COLUMN y int DEFAULT 7");
    CHECK(rows(b, "SELECT count(*) FROM information_schema.columns WHERE table_name = 't'") == std::vector<std::string>{"1"});
    exec(b, "COMMIT");
    CHECK(rows(b, "SELECT * FROM t") == std::vector<std::string>{"1|7"});
    CHECK(rows(c, "SELECT * FROM t") == std::vector<std::string>{"1|7"});

    // DDL rolled back leaves the published version: no session sees it.
    exec(a, "BEGIN; CREATE TABLE gone(z int); CREATE INDEX t_x ON t(x); ALTER TABLE t RENAME TO t2; ROLLBACK");
    CHECK(error_of(c, "SELECT * FROM gone").first == "42P01");
    CHECK(rows(c, "SELECT * FROM t") == std::vector<std::string>{"1|7"});
    CHECK(rows(a, "SELECT count(*) FROM pg_indexes WHERE indexname = 't_x'") == std::vector<std::string>{"0"});

    // A table's first large value makes its large-value table: a catalog
    // change of the transaction's draft. Rolled back, the published table
    // has none, and the next first large value makes it again.
    exec(a, "CREATE TABLE lg(k int, v text)");
    exec(b, "BEGIN; INSERT INTO lg VALUES (1, repeat('x', 100000))");
    CHECK(rows(b, "SELECT k, length(v) FROM lg") == std::vector<std::string>{"1|100000"});
    exec(b, "ROLLBACK");
    exec(c, "INSERT INTO lg VALUES (2, repeat('y', 100000)), (3, repeat('z', 90000))");
    CHECK(rows(a, "SELECT k, length(v) FROM lg ORDER BY k") == std::vector<std::string>{"2|100000", "3|90000"});
    exec(b, "UPDATE lg SET v = repeat('w', 80000) WHERE k = 2");
    CHECK(rows(c, "SELECT k, length(v), left(v, 1) FROM lg ORDER BY k") == std::vector<std::string>{"2|80000|w", "3|90000|z"});
}

TEST_CASE("sql: one writer per branch, the others wait (P0)", "[sql][threads]")
{
    auto o = Database::open();
    REQUIRE(o);
    auto a = std::move(*o);
    exec(a, "CREATE TABLE t(x int)");

    // A writer of another thread waits for the block's end, then writes on
    // what it committed (no update lost); a reader does not wait.
    exec(a, "BEGIN; INSERT INTO t VALUES (1)");
    std::atomic<int> state{0};
    std::thread other([&] {
        auto b = a.session();
        CHECK(rows(b, "SELECT count(*) FROM t") == std::vector<std::string>{"0"});
        state = 1;
        exec(b, "INSERT INTO t SELECT count(*) + 10 FROM t");
        state = 2;
    });
    while (state.load() == 0) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(state.load() == 1);   // still waiting
    exec(a, "COMMIT");
    other.join();
    CHECK(rows(a, "SELECT x FROM t ORDER BY x") == std::vector<std::string>{"1", "11"});

    // lock_timeout bounds the wait: 55P03.
    exec(a, "BEGIN; INSERT INTO t VALUES (2)");
    std::thread timed([&] {
        auto b = a.session();
        exec(b, "SET lock_timeout = '30ms'");
        CHECK(error_of(b, "INSERT INTO t VALUES (3)").first == "55P03");
    });
    timed.join();
    exec(a, "ROLLBACK");
    CHECK(rows(a, "SELECT count(*) FROM t") == std::vector<std::string>{"2"});
}

TEST_CASE("sql: sessions keep their own state when interleaved (P1 step 4)", "[sql]")
{
    auto o = Database::open();
    REQUIRE(o);
    auto first = std::move(*o);
    exec(first, "CREATE SCHEMA s1; CREATE SCHEMA s2; CREATE TABLE s1.r(v int); CREATE TABLE s2.r(v int); "
                "INSERT INTO s1.r VALUES (1); INSERT INTO s2.r VALUES (2)");
    constexpr int N = 3;
    std::vector<Database> dbs;
    dbs.push_back(std::move(first));
    for (int i = 1; i < N; i++) dbs.push_back(dbs[0].session());

    struct Model {
        std::string app;
        int schema = 1;
        std::optional<int> prepared;
        int64_t temp_sum = 0;
        std::optional<int> cursor;   // a cursor declared in an open block: its value
        std::optional<std::string> channel;
    };
    std::vector<Model> m(N);
    for (int i = 0; i < N; i++) {
        exec(dbs[size_t(i)], std::format("SET application_name = 'a{}'; SET search_path = s1, public; CREATE TEMP TABLE tt(v int)", i));
        m[size_t(i)].app = std::format("a{}", i);
    }

    std::mt19937 rng(20261212);
    for (int step = 0; step < 600; step++) {
        const int i = int(rng() % N);
        auto& db = dbs[size_t(i)];
        auto& mi = m[size_t(i)];
        const int k = int(rng() % 1000);
        INFO("step " << step << ", session " << i << ", k " << k);
        switch (rng() % 10) {
            case 0:
                exec(db, std::format("SET application_name = 'a{}_{}'", i, k));
                mi.app = std::format("a{}_{}", i, k);
                break;
            case 1:
                CHECK(rows(db, "SHOW application_name") == std::vector<std::string>{mi.app});
                break;
            case 2:
                mi.schema = 1 + k % 2;
                exec(db, std::format("SET search_path = s{}, public", mi.schema));
                CHECK(rows(db, "SELECT v FROM r") == std::vector<std::string>{std::to_string(mi.schema)});
                break;
            case 3:
                if (mi.prepared) exec(db, "DEALLOCATE p");
                exec(db, std::format("PREPARE p AS SELECT {}", k));
                mi.prepared = k;
                break;
            case 4:
                if (mi.prepared) CHECK(rows(db, "EXECUTE p") == std::vector<std::string>{std::to_string(*mi.prepared)});
                else if (!mi.cursor) CHECK(error_of(db, "EXECUTE p").first == "26000");   // in a block: it would abort it
                break;
            case 5:
                if (mi.cursor) break;   // not in a block: its temporary table's write commits
                exec(db, std::format("INSERT INTO tt VALUES ({})", k));
                mi.temp_sum += k;
                break;
            case 6:
                CHECK(rows(db, "SELECT coalesce(sum(v), 0) FROM tt") == std::vector<std::string>{std::to_string(mi.temp_sum)});
                break;
            case 7:
                if (mi.cursor) {
                    CHECK(rows(db, "FETCH c") == std::vector<std::string>{std::to_string(*mi.cursor)});
                    exec(db, "COMMIT");
                    mi.cursor.reset();
                }
                else {
                    exec(db, std::format("BEGIN; DECLARE c CURSOR FOR SELECT {}", k));
                    mi.cursor = k;
                }
                break;
            case 8:
                if (mi.cursor) break;   // in a block: LISTEN takes effect at its commit
                if (mi.channel) exec(db, "UNLISTEN *");
                mi.channel = std::format("ch{}_{}", i, k % 5);
                exec(db, "LISTEN " + *mi.channel);
                break;
            case 9: {
                auto want = mi.channel ? std::vector<std::string>{*mi.channel} : std::vector<std::string>{};
                CHECK(rows(db, "SELECT * FROM pg_listening_channels()") == want);
                break;
            }
        }
    }
    for (int i = 0; i < N; i++) {
        auto& db = dbs[size_t(i)];
        if (m[size_t(i)].cursor) exec(db, "COMMIT");
        CHECK(rows(db, "SHOW application_name") == std::vector<std::string>{m[size_t(i)].app});
        CHECK(rows(db, "SELECT coalesce(sum(v), 0) FROM tt") == std::vector<std::string>{std::to_string(m[size_t(i)].temp_sum)});
        CHECK(rows(db, "SELECT v FROM r") == std::vector<std::string>{std::to_string(m[size_t(i)].schema)});
    }
    // Their temporary schemas are distinct.
    std::set<std::string> temps;
    for (auto& db: dbs) {
        auto r = rows(db, "SELECT nspname FROM pg_namespace WHERE oid = pg_my_temp_schema()");
        REQUIRE(r.size() == 1);
        temps.insert(r[0]);
    }
    CHECK(temps.size() == size_t(N));
}

// docs/sql-interrupt.md: a running statement stopped by its budget, by a
// request from another thread, by statement_timeout (laws I1-I4). M-R20
// (M-R10's open item: datascope's endless query blocked every session).
TEST_CASE("sql: a running statement is interrupted", "[sql][interrupt]")
{
    using namespace std::chrono_literals;
    auto db = open_db();
    auto intr = db.interrupt();
    const auto endless = "WITH RECURSIVE t(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM t) SELECT count(*) FROM t";

    SECTION("I1: a budget bounds an endless recursive query and a long series")
    {
        intr->set_budget(100ms);
        for (auto q: {endless, "SELECT count(*) FROM generate_series(1, 4000000000) AS g",
                      "SELECT count(*) FROM generate_series(1, 100000) a, generate_series(1, 100000) b"}) {
            INFO(q);
            const auto t0 = std::chrono::steady_clock::now();
            auto [state, text] = error_of(db, q);
            CHECK(state == "57014");
            CHECK(has(text, "statement timeout"));
            CHECK(std::chrono::steady_clock::now() - t0 < 5s);
        }
        intr->set_budget(0ms);
        CHECK(rows(db, "SELECT count(*) FROM generate_series(1, 10)") == std::vector<std::string>{"10"});
    }

    SECTION("I2: a request from another thread")
    {
        std::thread canceller([intr] {
            std::this_thread::sleep_for(100ms);
            intr->request();
        });
        auto [state, text] = error_of(db, endless);
        canceller.join();
        CHECK(state == "57014");
        CHECK(has(text, "user request"));
    }

    SECTION("I3: a request between statements fails the next one only; clear() drops it")
    {
        intr->request();
        CHECK(error_of(db, "SELECT 1").first == "57014");
        CHECK(rows(db, "SELECT 1") == std::vector<std::string>{"1"});
        intr->request();
        intr->clear();
        CHECK(rows(db, "SELECT 2") == std::vector<std::string>{"2"});
    }

    SECTION("statement_timeout")
    {
        exec(db, "SET statement_timeout = '100ms'");
        auto [state, text] = error_of(db, endless);
        CHECK(state == "57014");
        exec(db, "SET statement_timeout = 0");
        CHECK(rows(db, "SELECT 2") == std::vector<std::string>{"2"});
    }

    SECTION("I4: a cancelled write leaves the data as a failed statement")
    {
        exec(db, "CREATE TABLE t(v bigint)");
        exec(db, "INSERT INTO t VALUES (1)");
        intr->set_budget(100ms);
        auto [state, text] = error_of(db, "INSERT INTO t SELECT g FROM generate_series(1, 4000000000) AS g");
        intr->set_budget(0ms);
        CHECK(state == "57014");
        CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"1"});
        exec(db, "BEGIN");
        intr->set_budget(100ms);
        auto in_txn = error_of(db, endless);
        intr->set_budget(0ms);
        CHECK(in_txn.first == "57014");
        CHECK(error_of(db, "SELECT 1").first == "25P02");
        exec(db, "ROLLBACK");
        CHECK(rows(db, "SELECT count(*) FROM t") == std::vector<std::string>{"1"});
    }
}

// Database::exec binds against the catalog committed now, as prepare(): a
// session made before another's DDL found no table made since (42P01).
TEST_CASE("sql: exec sees another session's committed DDL", "[sql]")
{
    auto db = open_db();
    auto other = db.session();
    exec(db, "CREATE TABLE made_later(x int)");
    CHECK(error_of(other, "INSERT INTO made_later VALUES (1)").first == "none");
    exec(db, "ALTER TABLE made_later ADD COLUMN y int DEFAULT 7");
    CHECK(error_of(other, "INSERT INTO made_later(x) VALUES (2)").first == "none");
    CHECK(rows(db, "SELECT x, y FROM made_later ORDER BY x") == std::vector<std::string>{"1|7", "2|7"});
}
