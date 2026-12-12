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
TEST_CASE("sql: savepoints and aborted transactions", "[sql]")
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
TEST_CASE("sql: transactions' errors, modes and settings", "[sql]")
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
              std::vector<std::string>{"ck_a_key", "ck_a_key1"});
    }
    std::filesystem::remove(path);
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
