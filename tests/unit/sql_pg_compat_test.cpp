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

// What PostgreSQL's drivers read (docs/sql-pg-compat-design.md, P4): operators
// spelled OPERATOR(pg_catalog.op), integers' bitwise operators, schema-qualified
// calls, the session's facts and settings, the reg types and the catalog's
// functions. The expected texts are PostgreSQL 19's.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>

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

std::string one(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) {
        FAIL(std::string(text) + ": " + to_string(st.error()));
    }
    auto more = st->step();
    if (!more) {
        FAIL(std::string(text) + ": " + to_string(more.error()));
    }
    REQUIRE(*more);
    std::string line;
    for (size_t c = 0; c < st->column_count(); c++) {
        line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
    }
    return line;
}

std::pair<std::string, std::string> error_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (r) return {"none", ""};
    return {sqlstate(r.error()), to_string(r.error())};
}

bool has(const std::string& text, std::string_view part)
{
    return text.find(part) != std::string::npos;
}

}

TEST_CASE("sql pg compat: integers' bitwise operators", "[sql][pgcompat]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT 5 & 3, 5 | 3, 5 # 3, ~5, 1 << 4, -16 >> 2") == "1|7|6|-6|16|-4");
    // C's shifts in the type's width, the count modulo it.
    CHECK(one(db, "SELECT 1::int2 << 15, 1 << 33, 1::int8 << 33, 7::int2 & 3::int8") == "-32768|2|8589934592|3");
    CHECK(one(db, "SELECT pg_typeof(1::int2 & 1::int2), pg_typeof(1::int2 << 1), pg_typeof(1 | 1::int8)") == "smallint|smallint|bigint");
    CHECK(error_of(db, "SELECT 1.5 & 1").first == "42883");
    CHECK(error_of(db, "SELECT ~'a'::text").first == "42883");
}

TEST_CASE("sql pg compat: OPERATOR(pg_catalog.op) and LIKE's operators", "[sql][pgcompat]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT 'abc' ~~ 'a%', 'abc' !~~ 'a%', 'ABC' ~~* 'a%', 'ABC' !~~* 'a%'") == "t|f|t|f");
    CHECK(one(db, "SELECT 1 OPERATOR(pg_catalog.=) 1, 'ab' OPERATOR(pg_catalog.||) 'c', 'abc' OPERATOR(pg_catalog.~~) 'a%'")
          == "t|abc|t");
    CHECK(one(db, "SELECT 'abc' OPERATOR(pg_catalog.~) 'b', 'abc' OPERATOR(pg_catalog.!~) 'b', 2 OPERATOR(=) 2") == "t|f|t");
    // Binding as "any other operator": tighter than comparison, looser than +.
    CHECK(one(db, "SELECT 2 OPERATOR(pg_catalog.*) 3 + 1, OPERATOR(pg_catalog.-) 5") == "8|-5");
    CHECK(one(db, "SELECT 1 OPERATOR(pg_catalog.=) 1 AND true") == "t");
    auto e = error_of(db, "SELECT 1 OPERATOR(public.=) 1");
    CHECK(e.first == "42883");
    CHECK(has(e.second, "operator does not exist: integer public.= integer"));
}

TEST_CASE("sql pg compat: schema-qualified calls", "[sql][pgcompat]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT pg_catalog.upper('x'), pg_catalog.replace('aba', 'a', 'c'), pg_catalog.format_type(23, NULL)") == "X|cbc|integer");
    auto e = error_of(db, "SELECT nope.upper('x')");
    CHECK(e.first == "3F000");
    CHECK(has(e.second, "schema \"nope\" does not exist"));
    CHECK(error_of(db, "SELECT public.upper('x')").first == "42883");
}

TEST_CASE("sql pg compat: the session's facts and settings", "[sql][pgcompat]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT current_user, session_user, user, current_catalog, current_database()") == "memoria|memoria|memoria|memory|memory");
    CHECK(one(db, "SELECT current_schema, current_schema(), current_schemas(false), current_schemas(true)")
          == "public|public|{public}|{pg_catalog,public}");
    REQUIRE(db.exec("CREATE SCHEMA s1; SET search_path = s1, nope, public"));
    CHECK(one(db, "SELECT current_schema, current_schemas(false), current_schemas(true)") == "s1|{s1,public}|{pg_catalog,s1,public}");
    CHECK(one(db, "SELECT pg_typeof(current_user), pg_typeof(current_schemas(true)), pg_typeof(version())") == "name|name[]|text");
    // A quoted name is a column's.
    CHECK(error_of(db, "SELECT \"current_user\"").first == "42703");

    CHECK(one(db, "SELECT current_setting('DateStyle'), current_setting('nope', true), current_setting('TimeZone', false)")
          == "ISO, MDY|NULL|UTC");
    CHECK(error_of(db, "SELECT current_setting('nope')").first == "42704");
    CHECK(one(db, "SELECT set_config('application_name', 'zz', false), current_setting('application_name')") == "zz|zz");
    CHECK(*db.show("application_name") == "zz");
    CHECK(error_of(db, "SELECT set_config('server_version', '1', false)").first == "55P02");
    CHECK(one(db, "SELECT version() LIKE 'PostgreSQL %'") == "t");
}

TEST_CASE("sql pg compat: reg types", "[sql][pgcompat]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE rt(id int PRIMARY KEY, v text); CREATE INDEX rt_v ON rt(v); CREATE SCHEMA s2; CREATE TABLE s2.other(x int)"));
    CHECK(one(db, "SELECT 'rt'::regclass, 's2.other'::regclass, 'public.rt'::regclass::text, 'rt_v'::regclass, 'rt_pkey'::regclass")
          == "rt|s2.other|rt|rt_v|rt_pkey");
    CHECK(one(db, "SELECT 'rt'::regclass = 'rt'::regclass::oid, 'rt'::regclass::oid::regclass, 'pg_class'::regclass::oid") == "t|rt|1259");
    CHECK(one(db, "SELECT relname FROM pg_class WHERE oid = 'rt'::regclass") == "rt");
    CHECK(one(db, "SELECT 'rt'::regclass = 'rt'") == "t");
    CHECK(one(db, "SELECT 99999999::regclass") == "99999999");
    CHECK(error_of(db, "SELECT 'nope'::regclass").first == "42P01");

    CHECK(one(db, "SELECT 'integer'::regtype, 'int4'::regtype::oid, 'character varying'::regtype, 'pg_catalog.int8'::regtype")
          == "integer|23|character varying|bigint");
    CHECK(one(db, "SELECT '_int4'::regtype, 'text[]'::regtype, 1007::regtype, 25::oid::regtype") == "integer[]|text[]|integer[]|text");
    CHECK(error_of(db, "SELECT 'nope'::regtype").first == "42704");

    CHECK(one(db, "SELECT 'pg_catalog.array_in'::regproc, 'int4in'::regproc::oid, 750::regproc") == "array_in|42|array_in");
    CHECK(error_of(db, "SELECT 'nope'::regproc").first == "42883");

    CHECK(one(db, "SELECT 'public'::regnamespace, 's2'::regnamespace::oid = (SELECT oid FROM pg_namespace WHERE nspname = 's2')") == "public|t");
    CHECK(error_of(db, "SELECT 'nope'::regnamespace").first == "3F000");
    CHECK(error_of(db, "CREATE TABLE bad(r regclass)").first == "0A000");
}

TEST_CASE("sql pg compat: the catalog's functions", "[sql][pgcompat]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE ft(id int PRIMARY KEY, v varchar(10)); CREATE INDEX ft_v ON ft(v)"));
    CHECK(one(db, "SELECT format_type(23, NULL), format_type(1043, 14), format_type(1043, -1), format_type(1700, 524294)")
          == "integer|character varying(10)|character varying|numeric(8,2)");
    CHECK(one(db, "SELECT format_type(1042, NULL), format_type(1042, -1), format_type(1042, 9), format_type(1007, NULL)")
          == "character|bpchar|character(5)|integer[]");
    CHECK(one(db, "SELECT format_type(999999, NULL), format_type(NULL, NULL)") == "???|NULL");
    CHECK(one(db, "SELECT pg_typeof(1), pg_typeof('a'::text), pg_typeof(ARRAY[1.5]), pg_typeof(now()), pg_typeof('x')")
          == "integer|text|numeric[]|timestamp with time zone|unknown");
    CHECK(one(db, "SELECT pg_get_indexdef('ft_v'::regclass), pg_get_indexdef('ft_v'::regclass, 1, false)")
          == "CREATE INDEX ft_v ON public.ft USING btree (v)|v");
    CHECK(one(db, "SELECT pg_get_indexdef('ft_pkey'::regclass), pg_get_indexdef(0)")
          == "CREATE UNIQUE INDEX ft_pkey ON public.ft USING btree (id)|NULL");
    CHECK(one(db, "SELECT pg_table_is_visible('ft'::regclass), pg_type_is_visible(23), pg_type_is_visible(999999)") == "t|t|NULL");
    CHECK(one(db, "SELECT obj_description('ft'::regclass, 'pg_class'), col_description('ft'::regclass, 1), has_table_privilege('ft', 'SELECT')")
          == "NULL|NULL|t");
    CHECK(one(db, "SELECT pg_get_expr('x + 1', 'ft'::regclass)") == "x + 1");
}

// P2, P3: records and set-returning functions in the select list.

namespace {

std::string all_rows(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) {
        FAIL(std::string(text) + ": " + to_string(st.error()));
    }
    std::string out;
    for (;;) {
        auto more = st->step();
        if (!more) {
            FAIL(std::string(text) + ": " + to_string(more.error()));
        }
        if (!*more) break;
        if (!out.empty()) out += ";";
        for (size_t c = 0; c < st->column_count(); c++) {
            out += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        }
    }
    return out;
}

}

TEST_CASE("sql pg compat: records", "[sql][pgcompat]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT ROW(1, 'a b'::text, NULL::int), (ROW(1, 'x'::text)).f2, (1, 2.5), pg_typeof(ROW(1))") == "(1,\"a b\",)|x|(1,2.5)|record");
    CHECK(one(db, "SELECT ((1, 'q'::text)).f1 + 1, (ROW(NULL::int, 2)).f1") == "2|NULL");
    CHECK(one(db, "SELECT ROW(1, 2) = ROW(1, 2), ROW(1, 2) < ROW(1, 3)") == "t|t");
    auto e = error_of(db, "SELECT (ROW(1, 2)).f3");
    CHECK(e.first == "42703");
    CHECK(has(e.second, "could not identify column \"f3\" in record data type"));
    e = error_of(db, "SELECT (1).x");
    CHECK(e.first == "42809");
    CHECK(has(e.second, "column notation .x applied to type integer, which is not a composite type"));
}

TEST_CASE("sql pg compat: set-returning functions in the select list", "[sql][pgcompat]")
{
    auto db = open_db();
    CHECK(all_rows(db, "SELECT generate_series(1, 3)") == "1;2;3");
    // Side by side, the shorter padded with NULL.
    CHECK(all_rows(db, "SELECT generate_series(1, 3) AS a, generate_series(1, 5, 2) b, 'k'") == "1|1|k;2|3|k;3|5|k");
    CHECK(all_rows(db, "SELECT unnest(ARRAY[1, 2]), generate_series(1, 4)") == "1|1;2|2;NULL|3;NULL|4");
    CHECK(all_rows(db, "SELECT generate_series(1.5, 3), generate_series(3, 1, -1)") == "1.5|3;2.5|2;NULL|1");
    // Every one empty: no row.
    CHECK(all_rows(db, "SELECT unnest(ARRAY[]::int[]), 1").empty());
    CHECK(all_rows(db, "SELECT generate_series(1, 0)").empty());

    CHECK(all_rows(db, "SELECT information_schema._pg_expandarray(ARRAY[10, 20, 30])") == "(10,1);(20,2);(30,3)");
    CHECK(all_rows(db, "SELECT (information_schema._pg_expandarray(ARRAY['a', 'b'])).n, (information_schema._pg_expandarray(ARRAY['a', 'b'])).x")
          == "1|a;2|b");

    REQUIRE(db.exec("CREATE VIEW pc AS SELECT * FROM (VALUES (1, NULL::int[]), (2, ARRAY[5, 6])) v(id, a)"));
    CHECK(all_rows(db, "SELECT id, unnest(a) FROM pc ORDER BY 2 DESC") == "2|6;2|5");
    CHECK(all_rows(db, "SELECT id, generate_series(1, id) g FROM pc ORDER BY id, g DESC LIMIT 2") == "1|1;2|2");
    // pgjdbc's getPrimaryKeys: the record through a subquery's column.
    CHECK(all_rows(db, "SELECT k.id, (k.e).x, (k.e).n FROM (SELECT id, information_schema._pg_expandarray(a) AS e FROM pc) k "
                       "WHERE (k.e).x > 5") == "2|6|2");
    // After grouping: the aggregates' values are its arguments.
    CHECK(all_rows(db, "SELECT count(*), generate_series(1, count(*)::int) FROM pc") == "2|1;2|2");
    CHECK(all_rows(db, "SELECT DISTINCT generate_series(1, 3) % 2 AS m ORDER BY m") == "0;1");
    CHECK(all_rows(db, "SELECT generate_series(1, 2) FROM pc GROUP BY id") == "1;2;1;2");

    // PostgreSQL's places they may not be in.

    {
        auto e = error_of(db, "SELECT sum(generate_series(1, 3))");
        CHECK(e.first == "42803");
        CHECK(has(e.second, "aggregate function calls cannot contain set-returning function calls"));
        e = error_of(db, "SELECT CASE WHEN true THEN generate_series(1, 2) END");
        CHECK(e.first == "0A000");
        CHECK(has(e.second, "set-returning functions are not allowed in CASE"));
        e = error_of(db, "SELECT * FROM pc WHERE id = generate_series(1, 2)");
        CHECK(e.first == "0A000");
        CHECK(has(e.second, "set-returning functions are not allowed in WHERE"));
        CHECK(error_of(db, "SELECT generate_series(1, generate_series(1, 2))").first == "0A000");
        CHECK(error_of(db, "SELECT unnest(1)").first == "42883");
    }
}

// P5: the catalog's relations as PostgreSQL's, its OIDs (P4).

TEST_CASE("sql pg compat: OIDs", "[sql][pgcompat]")
{
    auto db = open_db();
    CHECK(all_rows(db, "SELECT nspname, oid FROM pg_namespace WHERE nspname IN ('public', 'pg_catalog', 'information_schema') ORDER BY 1")
          == "information_schema|13354;pg_catalog|11;public|2200");
    REQUIRE(db.exec("CREATE TABLE o1(id int PRIMARY KEY); CREATE SCHEMA s3; CREATE TABLE s3.o2(x int)"));
    CHECK(one(db, "SELECT min(oid) >= 16384, count(*) FROM pg_class WHERE relname IN ('o1', 'o2', 'o1_pkey')") == "t|3");
    CHECK(one(db, "SELECT 's3'::regnamespace::oid >= 16384, 's3'::regnamespace, (SELECT relnamespace FROM pg_class WHERE relname = 'o2') = 's3'::regnamespace")
          == "t|s3|t");
    // A dropped object's OID is not given again while the counter has not wrapped.
    const auto before = one(db, "SELECT 'o1'::regclass::oid");
    REQUIRE(db.exec("DROP TABLE o1; CREATE TABLE o1(id int)"));
    CHECK(one(db, "SELECT 'o1'::regclass::oid") != before);
    CHECK(one(db, "SELECT 0::regtype, 0::regclass") == "-|-");
}

TEST_CASE("sql pg compat: OIDs stay over a database's reopening", "[sql][pgcompat]")
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("memoria-sql-oids-" + std::to_string(::getpid()));
    fs::create_directories(dir);
    const std::string path = (dir / "oids.mdb").string();
    std::string oids;
    {
        auto db = Database::open(path);
        REQUIRE(db);
        REQUIRE(db->exec("CREATE TABLE a(id int); CREATE TABLE b(id int); CREATE VIEW v AS SELECT * FROM a; DROP TABLE b"));
        oids = all_rows(*db, "SELECT relname, oid FROM pg_class WHERE relname IN ('a', 'v') ORDER BY 1");
        CHECK(one(*db, "SELECT current_database()") == "oids");
    }
    {
        auto db = Database::open(path);
        REQUIRE(db);
        CHECK(all_rows(*db, "SELECT relname, oid FROM pg_class WHERE relname IN ('a', 'v') ORDER BY 1") == oids);
        // The next object's OID after the ones made before.
        REQUIRE(db->exec("CREATE TABLE c(id int)"));
        CHECK(one(*db, "SELECT 'c'::regclass::oid > (SELECT max(oid) FROM pg_class WHERE relname IN ('a', 'v'))") == "t");
    }
    fs::remove_all(dir);
}

TEST_CASE("sql pg compat: the catalog's relations", "[sql][pgcompat]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE kt(id int PRIMARY KEY, code varchar(20) NOT NULL DEFAULT 'x', n numeric(10,2) CHECK (n > 0), u int, "
                    "UNIQUE (code, u)); CREATE INDEX kt_u ON kt(u)"));
    CHECK(all_rows(db, "SELECT typname, typlen, typelem::regtype, typcategory, typinput FROM pg_type WHERE oid IN (1007, 23, 1043) ORDER BY oid")
          == "int4|4|-|N|int4in;_int4|-1|integer|A|array_in;varchar|-1|-|S|varcharin");
    CHECK(all_rows(db, "SELECT attname, atttypid::regtype, atttypmod, attnotnull, atthasdef, attlen FROM pg_attribute "
                       "WHERE attrelid = 'kt'::regclass AND attnum > 0 ORDER BY attnum")
          == "id|integer|-1|t|f|4;code|character varying|24|t|t|-1;n|numeric|655366|f|f|-1;u|integer|-1|f|f|4");
    CHECK(one(db, "SELECT pg_get_expr(adbin, adrelid), adnum FROM pg_attrdef WHERE adrelid = 'kt'::regclass") == "'x'::character varying|2");
    CHECK(all_rows(db, "SELECT conname, contype, conkey, pg_get_constraintdef(oid) FROM pg_constraint WHERE conrelid = 'kt'::regclass ORDER BY conname")
          == "kt_code_not_null|n|{2}|NOT NULL code;kt_code_u_key|u|{2,4}|UNIQUE (code, u);kt_id_not_null|n|{1}|NOT NULL id;"
             "kt_n_check|c|{3}|CHECK ((n > 0));kt_pkey|p|{1}|PRIMARY KEY (id)");
    CHECK(all_rows(db, "SELECT c.relname, i.indisunique, i.indisprimary, i.indkey, i.indnatts FROM pg_index i "
                       "JOIN pg_class c ON c.oid = i.indexrelid WHERE i.indrelid = 'kt'::regclass ORDER BY 1")
          == "kt_code_u_key|t|f|2 4|2;kt_pkey|t|t|1|1;kt_u|f|f|4|1");
    // A key's constraint names its index.
    CHECK(one(db, "SELECT c.conindid = i.indexrelid FROM pg_constraint c JOIN pg_index i ON i.indrelid = c.conrelid AND i.indisprimary "
                  "WHERE c.contype = 'p'") == "t");
    CHECK(all_rows(db, "SELECT constraint_name, constraint_type FROM information_schema.table_constraints WHERE table_name = 'kt' ORDER BY 1")
          == "kt_code_not_null|CHECK;kt_code_u_key|UNIQUE;kt_id_not_null|CHECK;kt_n_check|CHECK;kt_pkey|PRIMARY KEY");
    CHECK(all_rows(db, "SELECT constraint_name, column_name, ordinal_position FROM information_schema.key_column_usage "
                       "WHERE table_name = 'kt' ORDER BY 1, 3")
          == "kt_code_u_key|code|1;kt_code_u_key|u|2;kt_pkey|id|1");
    // A table's row type.
    CHECK(one(db, "SELECT t.typtype, t.typname, t.typrelid = c.oid FROM pg_class c JOIN pg_type t ON t.oid = c.reltype WHERE c.relname = 'kt'")
          == "c|kt|t");
    CHECK(one(db, "SELECT setting FROM pg_settings WHERE name = 'max_index_keys'") == "32");
    REQUIRE(db.exec("SELECT set_config('application_name', 'probe', false)"));
    CHECK(one(db, "SELECT setting FROM pg_settings WHERE name = 'application_name'") == "probe");
    CHECK(one(db, "SELECT rolname = current_user, rolsuper FROM pg_roles") == "t|t");
    CHECK(one(db, "SELECT datname = current_database(), datallowconn FROM pg_database") == "t|t");
    CHECK(all_rows(db, "SELECT amname FROM pg_am ORDER BY oid") == "heap;btree;hash;gist;gin");   // gist: built as GIN (R2, FTS4)
    CHECK(one(db, "SELECT proname, prorettype::regtype, pg_get_function_result(oid) FROM pg_proc WHERE oid = 'int4in'::regproc")
          == "int4in|integer|integer");
    CHECK(one(db, "SELECT (SELECT relname FROM pg_class WHERE oid = 'kt'::regclass)") == "kt");
    // asyncpg's: an array type's element (its introspection's join).
    CHECK(one(db, "SELECT t.typname, e.typname, e.typdelim FROM pg_type t JOIN pg_type e ON t.typelem = e.oid WHERE t.oid = 1015")
          == "_varchar|varchar|,");
    CHECK(one(db, "SELECT count(*) FROM pg_range") == "6");   // G14: the built-in ranges
}

TEST_CASE("sql pg compat: CREATE OR REPLACE VIEW", "[sql][pgcompat]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE kt(id int, code text, n numeric); INSERT INTO kt VALUES (1, 'a', 2.5); CREATE VIEW kv AS SELECT id, code FROM kt"));
    const auto oid = one(db, "SELECT 'kv'::regclass::oid");
    REQUIRE(db.exec("CREATE OR REPLACE VIEW kv AS SELECT id, code, n FROM kt"));
    CHECK(one(db, "SELECT * FROM kv") == "1|a|2.5");
    CHECK(one(db, "SELECT 'kv'::regclass::oid") == oid);
    REQUIRE(db.exec("CREATE OR REPLACE VIEW kw AS SELECT 1 AS one"));
    CHECK(one(db, "SELECT * FROM kw") == "1");

    auto e = error_of(db, "CREATE OR REPLACE VIEW kv AS SELECT id AS x, code, n FROM kt");
    CHECK(e.first == "42P16");
    CHECK(has(e.second, "cannot change name of view column \"id\" to \"x\""));
    e = error_of(db, "CREATE OR REPLACE VIEW kv AS SELECT id FROM kt");
    CHECK(e.first == "42P16");
    CHECK(has(e.second, "cannot drop columns from view"));
    e = error_of(db, "CREATE OR REPLACE VIEW kv AS SELECT id::text AS id, code, n FROM kt");
    CHECK(e.first == "42P16");
    CHECK(has(e.second, "cannot change data type of view column \"id\" from integer to text"));
    e = error_of(db, "CREATE OR REPLACE VIEW kt AS SELECT 1");
    CHECK(e.first == "42809");
    CHECK(has(e.second, "\"kt\" is not a view"));
    CHECK(error_of(db, "CREATE VIEW kv AS SELECT 1").first == "42P07");
}

// FK1, FK2 (docs/sql-foreign-keys-design.md): the forms parse and are taken.
TEST_CASE("sql pg compat: foreign keys", "[sql][pgcompat]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE p(id int PRIMARY KEY)"));
    CHECK(db.exec("CREATE TABLE c0(id int, pid int REFERENCES p(id) ON DELETE CASCADE)"));
    CHECK(db.exec("CREATE TABLE c(id int, pid int, FOREIGN KEY (pid) REFERENCES p)"));
    CHECK(db.exec("ALTER TABLE p ADD COLUMN q int REFERENCES p(id)"));
    // A function named replace is not the keyword's.
    CHECK(one(db, "SELECT replace('aXb', 'X', '-')") == "a-b");
}

// P-e: what pgjdbc's DatabaseMetaData and ResultSetMetaData read.

TEST_CASE("sql pg compat: pg_get_keywords", "[sql][pgcompat]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT count(*) > 100, count(*) FILTER (WHERE catcode = 'U') > 50 FROM pg_get_keywords()") == "t|t");
    CHECK(one(db, "SELECT catcode, catdesc, barelabel FROM pg_catalog.pg_get_keywords() WHERE word = 'select'") == "R|reserved|f");
    // Each word's category is the parser's: an unreserved word is a name, a
    // reserved one is not; any word is a column's label after AS.
    auto st = db.prepare("SELECT word, catcode FROM pg_get_keywords() ORDER BY word");
    REQUIRE(st);
    std::vector<std::pair<std::string, std::string>> words;
    while (*st->step()) words.emplace_back(std::string(st->column(0).s), std::string(st->column(1).s));
    REQUIRE(!words.empty());
    for (const auto& [w, cat]: words) {
        INFO(w << " " << cat);
        const bool parsed = bool(db.exec("SELECT 1 FROM (SELECT 1) x(" + w + ")"));
        CHECK(parsed == (cat == "U"));
        CHECK(db.exec("SELECT 1 AS " + w));
    }
    // pgjdbc's getSQLKeywords.
    CHECK(one(db, "SELECT string_agg(word, ',') IS NOT NULL FROM pg_catalog.pg_get_keywords() WHERE word <> ALL ('{a,select}'::text[])") == "t");
    CHECK(one(db, "SELECT pg_is_other_temp_schema(2200), pg_my_temp_schema()") == "f|0");
}

TEST_CASE("sql pg compat: defaults as pg_get_expr gives them", "[sql][pgcompat]")
{
    auto db = open_db();
    // PostgreSQL 18's texts of each.
    REQUIRE(db.exec("CREATE TABLE dd(a int DEFAULT 7, b int DEFAULT -1, c bigint DEFAULT 7, d numeric DEFAULT 1.5, "
                    "h text DEFAULT 'x', i char(3) DEFAULT 'ab', j date DEFAULT '2020-01-01', k boolean DEFAULT true, "
                    "l timestamp DEFAULT now(), m int DEFAULT 1+2, r bigint DEFAULT 10000000000, u interval DEFAULT '1 day', "
                    "v numeric DEFAULT -2.5, w varchar(20) DEFAULT 'it''s')"));
    CHECK(all_rows(db, "SELECT pg_get_expr(adbin, adrelid) FROM pg_attrdef WHERE adrelid = 'dd'::regclass ORDER BY adnum")
          == "7;'-1'::integer;7;1.5;'x'::text;'ab'::bpchar;'2020-01-01'::date;true;now();(1 + 2);'10000000000'::bigint;"
             "'1 day'::interval;'-2.5'::numeric;'it''s'::character varying");
    CHECK(one(db, "SELECT column_default FROM information_schema.columns WHERE table_name = 'dd' AND column_name = 'w'")
          == "'it''s'::character varying");
}

TEST_CASE("sql pg compat: a result column's table and attribute", "[sql][pgcompat]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE ta(id int, s text); CREATE TABLE tb(k int, v text); CREATE VIEW vw AS SELECT s, id FROM ta"));
    const auto ta = uint32_t(std::stoul(one(db, "SELECT 'ta'::regclass::oid")));
    const auto tb = uint32_t(std::stoul(one(db, "SELECT 'tb'::regclass::oid")));
    const auto vw = uint32_t(std::stoul(one(db, "SELECT 'vw'::regclass::oid")));
    auto origins = [&](std::string_view q) {
        auto st = db.prepare(q);
        REQUIRE(st);
        std::string r;
        for (size_t i = 0; i < st->column_count(); i++) {
            const auto o = st->column_origin(i);
            const std::string t = o.table_oid == ta ? "ta" : o.table_oid == tb ? "tb" : o.table_oid == vw ? "vw" : std::to_string(o.table_oid);
            r += (i ? " " : "") + t + "." + std::to_string(o.column);
        }
        return r;
    };
    CHECK(origins("SELECT * FROM ta") == "ta.1 ta.2");
    CHECK(origins("SELECT s, id + 1, x.id FROM ta x") == "ta.2 0.0 ta.1");
    CHECK(origins("SELECT ta.s, tb.k FROM ta JOIN tb ON ta.id = tb.k ORDER BY 1 LIMIT 3") == "ta.2 tb.1");
    // Through a subquery and a CTE, as PostgreSQL's; a view's are its own.
    CHECK(origins("SELECT q.y FROM (SELECT s AS y FROM ta) q") == "ta.2");
    CHECK(origins("WITH c AS (SELECT v FROM tb) SELECT v FROM c") == "tb.2");
    CHECK(origins("SELECT id, s FROM vw") == "vw.2 vw.1");
    CHECK(origins("SELECT id FROM ta GROUP BY id") == "ta.1");
    CHECK(origins("SELECT count(*), max(s) FROM ta") == "0.0 0.0");
    CHECK(origins("SELECT id FROM ta UNION SELECT k FROM tb") == "0.0");
    CHECK(origins("SELECT (SELECT s FROM ta LIMIT 1)") == "0.0");
}

// docs/sql-testing-plan.md, V0: what the psql demo found missing. The expected
// texts are PostgreSQL 19's (tests/pgdiff/inputs/functions_v0.sql compares them).
TEST_CASE("sql pg compat: COLLATE", "[sql][pgcompat]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT 'b' COLLATE \"C\" < 'a', 'x' COLLATE pg_catalog.default, 'y' COLLATE \"POSIX\"") == "f|x|y");
    auto [s1, m1] = error_of(db, "SELECT 'x' COLLATE \"de_DE\"");
    CHECK(s1 == "42704");
    CHECK(has(m1, "collation \"de_DE\" for encoding \"UTF8\" does not exist"));
    auto [s2, m2] = error_of(db, "SELECT 1 COLLATE \"C\"");
    CHECK(s2 == "42804");
    CHECK(has(m2, "collations are not supported by type integer"));
}

TEST_CASE("sql pg compat: escape string constants", "[sql][pgcompat]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT E'a\\tb'") == "a\tb");
    CHECK(one(db, "SELECT E'it''s', E'it\\'s', E'\\\\', length(E'\\n'), E'\\q'") == "it's|it's|\\|1|q");
    CHECK(one(db, "SELECT E'\\x41\\101\\u00e9\\U0001F600'") == "AA\xC3\xA9\xF0\x9F\x98\x80");
    // A plain string keeps its backslashes (standard_conforming_strings).
    CHECK(one(db, "SELECT 'a\\tb', e'x\\ny' = 'x' || chr(10) || 'y'") == "a\\tb|t");
}

TEST_CASE("sql pg compat: generate_series of timestamps", "[sql][pgcompat]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT count(*), min(x), max(x) FROM generate_series('2026-01-01'::timestamp, '2026-01-02'::timestamp, "
                  "interval '6 hours') x") == "5|2026-01-01 00:00:00|2026-01-02 00:00:00");
    // A month added to the last value, not to the start (PostgreSQL's).
    CHECK(one(db, "SELECT count(*), max(x) FROM generate_series('2026-01-31'::timestamp, '2026-04-30'::timestamp, '1 month') x")
          == "4|2026-04-28 00:00:00");
    CHECK(one(db, "SELECT pg_typeof(generate_series('2026-01-01'::date, '2026-01-02'::date, '1 day'))") == "timestamp with time zone");
    CHECK(one(db, "SELECT count(*) FROM generate_series('2026-01-03'::timestamptz, '2026-01-01'::timestamptz, '-1 day')") == "3");
    auto [s, m] = error_of(db, "SELECT generate_series('2026-01-01'::timestamp, '2026-01-02'::timestamp, '0 days')");
    CHECK(s == "22023");
    CHECK(has(m, "step size cannot equal zero"));
}

TEST_CASE("sql pg compat: psql's catalog functions", "[sql][pgcompat]")
{
    auto db = open_db();
    CHECK(one(db, "SELECT pg_size_pretty(0::bigint), pg_size_pretty(10239::bigint), pg_size_pretty(10240::bigint), "
                  "pg_size_pretty(20971519::bigint), pg_size_pretty(-10240::bigint), pg_size_pretty(9223372036854775807)")
          == "0 bytes|10239 bytes|10 kB|20 MB|-10 kB|8192 PB");
    CHECK(one(db, "SELECT pg_get_userbyid(10) = current_user, pg_get_userbyid(6171), pg_get_userbyid(12345)")
          == "t|pg_database_owner|unknown (OID=12345)");
    CHECK(one(db, "SELECT pg_encoding_to_char(6), pg_encoding_to_char(0)") == "UTF8|SQL_ASCII");
    CHECK(one(db, "SELECT pg_function_is_visible(0) IS NULL, pg_operator_is_visible(0) IS NULL, pg_collation_is_visible(950)")
          == "t|t|t");
    REQUIRE(db.exec("CREATE TABLE tt(id int PRIMARY KEY, v text NOT NULL, n int CHECK (n > 0)); INSERT INTO tt VALUES (1, 'a', 1)"));
    CHECK(one(db, "SELECT tableoid::regclass, t.tableoid = 'tt'::regclass, id FROM tt t") == "tt|t|1");
    CHECK(one(db, "SELECT pg_table_is_visible('tt'::regclass), pg_relation_is_publishable('tt'::regclass)") == "t|t");
    // PostgreSQL 18's NOT NULL constraints, psql's \d+ lists them.
    CHECK(one(db, "SELECT string_agg(conname || ':' || contype, ',' ORDER BY conname) FROM pg_constraint "
                  "WHERE conrelid = 'tt'::regclass")
          == "tt_id_not_null:n,tt_n_check:c,tt_pkey:p,tt_v_not_null:n");
    CHECK(one(db, "SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE conname = 'tt_v_not_null'") == "NOT NULL v");
}

// docs/sql-testing-plan.md, V3: what PostgreSQL's regression tests found.

TEST_CASE("sql pg compat: V3 queries", "[sql][pgcompat]")
{
    auto db = open_db();
    // A recursive CTE whose recursive term does not read it is a plain UNION
    // (it looped before).
    CHECK(one(db, "WITH RECURSIVE x(id) AS (SELECT 1), y(id) AS (VALUES (1) UNION ALL SELECT id + 1 FROM x) "
                  "SELECT string_agg(id::text, ',' ORDER BY id) FROM y") == "1,2");
    // A recursive query that reads itself outside the form of a recursive UNION
    // is an error (it recursed in the binder before); the body's own WITH is
    // seen by both terms.
    CHECK(error_of(db, "WITH RECURSIVE x(n) AS (SELECT n FROM x) SELECT * FROM x").first == "42P19");
    CHECK(error_of(db, "WITH RECURSIVE x(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM x LIMIT 5) SELECT * FROM x").first == "0A000");
    CHECK(error_of(db, "WITH RECURSIVE x(n) AS ((SELECT n FROM x) UNION SELECT 0) SELECT * FROM x").first == "42P19");
    CHECK(one(db, "WITH RECURSIVE t(n) AS (WITH s AS (SELECT 3 AS m) SELECT 1 UNION ALL SELECT n + 1 FROM t, s WHERE n < m) "
                  "SELECT string_agg(n::text, ',') FROM t") == "1,2,3");
    // A recursive term reads the work table once, not in a subquery, an outer
    // join's nullable side or an aggregate (each looped before).
    CHECK(error_of(db, "WITH RECURSIVE x(n) AS (SELECT 1 UNION ALL SELECT count(*) FROM x) SELECT * FROM x").first == "42P19");
    CHECK(error_of(db, "WITH RECURSIVE x(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM x WHERE n IN (SELECT * FROM x)) "
                       "SELECT * FROM x").first == "42P19");
    CHECK(error_of(db, "WITH RECURSIVE x(n) AS (SELECT 1 UNION ALL SELECT x.n + 1 FROM (VALUES (1)) y(a) LEFT JOIN x ON x.n = y.a) "
                       "SELECT * FROM x").first == "42P19");
    CHECK(error_of(db, "WITH RECURSIVE x(n) AS (SELECT 1 UNION ALL SELECT a.n + 1 FROM x a, x b) SELECT * FROM x").first == "42P19");
    // A CTE's and a subquery's untyped columns are text.
    CHECK(one(db, "WITH q AS (SELECT 'foo' AS x) SELECT pg_typeof(x) FROM q") == "text");
    CHECK(one(db, "SELECT pg_typeof(x) FROM (SELECT 'foo' AS x) s") == "text");
    // t.* is t's columns, a USING column too.
    REQUIRE(db.exec("CREATE TABLE ta(k int, a text)"));
    REQUIRE(db.exec("CREATE TABLE tb(k int, b text)"));
    REQUIRE(db.exec("INSERT INTO ta VALUES (1, 'a'); INSERT INTO tb VALUES (1, 'b')"));
    CHECK(one(db, "SELECT tb.*, ta.* FROM ta JOIN tb USING (k)") == "1|b|1|a");
    // FOR UPDATE in a recursive query is refused (it looped: the clause was dropped).
    CHECK(error_of(db, "WITH RECURSIVE x(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM x FOR UPDATE) SELECT * FROM x").first == "0A000");
    // A CTE over an outer query's column read in a deeper subquery is refused
    // (it crashed: the correlation frame was the subquery's).
    CHECK(error_of(db, "SELECT (WITH c(v) AS (VALUES (k)) SELECT (SELECT v FROM c)) FROM ta").first == "0A000");
    CHECK(one(db, "SELECT string_agg((WITH c(v) AS (VALUES (k)) SELECT v FROM c)::text, ',') FROM ta") == "1");
    // A USING column of a right join is the right's, of a full join COALESCE of both.
    REQUIRE(db.exec("INSERT INTO ta VALUES (2, 'a2'); INSERT INTO tb VALUES (3, 'b3')"));
    CHECK(one(db, "SELECT string_agg(k || ':' || coalesce(ta.k::text, '-'), ',' ORDER BY k) FROM ta RIGHT JOIN tb USING (k)")
          == "1:1,3:-");
    CHECK(one(db, "SELECT string_agg(k::text, ',' ORDER BY k) FROM ta FULL JOIN tb USING (k)") == "1,2,3");
    CHECK(one(db, "SELECT string_agg(k::text, ',' ORDER BY k) FROM ta NATURAL FULL JOIN (SELECT k FROM tb) t") == "1,2,3");
    // Keywords are labels after AS; FOR UPDATE and [NOT] MATERIALIZED are taken.
    CHECK(one(db, "SELECT true AS true, 1 AS from, 2 AS select") == "t|1|2");
    CHECK(one(db, "SELECT k FROM ta FOR UPDATE") == "1");
    CHECK(one(db, "SELECT k FROM ta FOR NO KEY UPDATE OF ta SKIP LOCKED") == "1");
    CHECK(one(db, "WITH x AS MATERIALIZED (SELECT 1), y AS NOT MATERIALIZED (SELECT 2) SELECT * FROM x, y") == "1|2");
    // A cast's column is its operand's name, else its type's (FigureColname).
    auto st = db.prepare("SELECT 1::text, (1+2)::int8, '{1}'::int[], k::text, (CASE WHEN true THEN 1 END)::text FROM ta");
    REQUIRE(st);
    std::string names;
    for (size_t c = 0; c < st->column_count(); c++) names += (c ? "," : "") + std::string(st->column_name(c));
    CHECK(names == "text,int8,int4,k,text");
    CHECK(one(db, "SELECT (SELECT ARRAY[1,2,3])[1] AS v") == "1");
    // A set operation of arrays keeps their elements' type.
    CHECK(one(db, "SELECT string_agg(x::text, ' ' ORDER BY x) FROM (SELECT ARRAY[1,2] UNION SELECT '{3}') s(x)") == "{1,2} {3}");
    // EXPLAIN's options.
    CHECK(db.exec("EXPLAIN (COSTS OFF, VERBOSE) SELECT * FROM ta"));
    CHECK(db.exec("EXPLAIN ANALYZE SELECT 1"));
    CHECK(error_of(db, "EXPLAIN (FORMAT JSON) SELECT 1").first == "0A000");
}

TEST_CASE("sql pg compat: V3 DEFAULT", "[sql][pgcompat]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE t(a int DEFAULT 5, b text DEFAULT 'x', c int)"));
    CHECK(db.exec("INSERT INTO t VALUES (DEFAULT, DEFAULT, 1)"));
    CHECK(db.exec("INSERT INTO t DEFAULT VALUES"));
    CHECK(db.exec("INSERT INTO t(c, a) VALUES (2, DEFAULT)"));
    CHECK(db.exec("UPDATE t SET a = 7, c = DEFAULT WHERE c = 2"));
    CHECK(one(db, "SELECT string_agg(a || b || coalesce(c::text, '-'), ',' ORDER BY a, c) FROM t") == "5x1,5x-,7x-");
    CHECK(error_of(db, "SELECT DEFAULT").first == "42601");
}

TEST_CASE("sql pg compat: V3 transactions and maintenance", "[sql][pgcompat]")
{
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE t(a int)"));
    REQUIRE(db.exec("BEGIN ISOLATION LEVEL READ COMMITTED, READ ONLY"));
    CHECK(one(db, "SHOW transaction_isolation") == "read committed");
    CHECK(one(db, "SHOW transaction_read_only") == "on");
    CHECK(one(db, "SELECT count(*) FROM t") == "0");
    CHECK(error_of(db, "INSERT INTO t VALUES (1)").first == "25006");
    REQUIRE(db.exec("COMMIT"));   // of an aborted transaction: a rollback
    CHECK(one(db, "SHOW transaction_read_only") == "off");
    REQUIRE(db.exec("START TRANSACTION"));
    REQUIRE(db.exec("SET TRANSACTION READ ONLY"));
    CHECK(error_of(db, "CREATE TABLE u(a int)").first == "25006");
    REQUIRE(db.exec("ROLLBACK"));
    CHECK(db.exec("INSERT INTO t VALUES (1)"));
    // The planner's settings are kept and shown; booleans as PostgreSQL spells them.
    CHECK(db.exec("SET enable_seqscan TO off"));
    CHECK(one(db, "SHOW enable_seqscan") == "off");
    CHECK(db.exec("SET enable_seqscan = 'y'"));
    CHECK(one(db, "SHOW enable_seqscan") == "on");
    CHECK(error_of(db, "SET enable_seqscan = 'maybe'").first == "22023");
    CHECK(db.exec("SET work_mem = '64kB'"));
    // ANALYZE, VACUUM, REINDEX check the relations and do nothing else.
    CHECK(db.exec("ANALYZE"));
    CHECK(db.exec("ANALYZE t"));
    CHECK(db.exec("VACUUM (ANALYZE, VERBOSE) t"));
    CHECK(db.exec("REINDEX TABLE t"));
    CHECK(error_of(db, "VACUUM FULL nosuch").first == "42P01");
    CHECK(db.exec("CREATE INDEX ON t USING btree (a)"));
    // GIN over an integer: no operator class (docs/sql-gin-design.md, G2); GiST none at all.
    CHECK(error_of(db, "CREATE INDEX ON t USING gin (a)").first == "42704");
    CHECK(error_of(db, "CREATE INDEX ON t USING gist (a)").first == "0A000");
    CHECK(error_of(db, "CREATE INDEX ON t USING nosuch (a)").first == "42704");
}

TEST_CASE("sql pg compat: V4 values", "[sql][pgcompat]")
{
    // docs/sql-testing-plan.md, V4: the values matrix (tests/values) found these.
    auto db = open_db();
    REQUIRE(db.exec("CREATE TABLE b(x bytea); CREATE TABLE f(r real, d float8)"));
    // A bytea cast to bytea (an assignment's cast of ''::bytea): "cannot cast type bytea to bytea".
    CHECK(db.exec("INSERT INTO b VALUES (''::bytea), ('abc'::bytea)"));
    CHECK(one(db, "SELECT string_agg(x::text, ',') FROM b") == "\\x,\\x616263");
    // A numeric literal is a numeric however many its digits (docs/sql-numeric-design.md;
    // it was a float8 past 38 digits); to real as PostgreSQL's: rounded, then checked.
    CHECK(one(db, "SELECT 3.4028235e38::real") == "3.4028235e+38");
    CHECK(one(db, "SELECT 1.4e-45::real") == "1e-45");
    CHECK(one(db, "SELECT 5e-324::float8") == "5e-324");
    CHECK(one(db, "SELECT pg_typeof(1e100)") == "numeric");
    CHECK(one(db, "SELECT pg_typeof(1.5)") == "numeric");
    CHECK(error_of(db, "SELECT 3.5e38::float8::real").first == "22003");
    CHECK(error_of(db, "SELECT 1e-50::float8::real").first == "22003");
    CHECK(db.exec("INSERT INTO f VALUES (3.4028235e38, 1.7976931348623157e308)"));
    // A zone with seconds, and after the era (pgjdbc sends a BC date as "0001-12-31 BC -05").
    CHECK(one(db, "SELECT '0001-12-31 BC -05'::date") == "0001-12-31 BC");
    CHECK(one(db, "SELECT '0001-12-31 +00:00:00 BC'::date") == "0001-12-31 BC");
    CHECK(one(db, "SELECT '2000-01-01 10:00:00+01:30:15'::timestamptz") == "2000-01-01 08:29:45+00");
    // Infinite dates and timestamps (docs/sql-engine-design.md, 6.5).
    CHECK(one(db, "SELECT 'infinity'::date::text || ' ' || '-infinity'::timestamptz::text") == "infinity -infinity");
    CHECK(one(db, "SELECT 'infinity'::timestamp(2) > '294276-01-01'::timestamp") == "t");
    CHECK(one(db, "SELECT ('-infinity'::date + 1)::timestamp") == "-infinity");
    CHECK(error_of(db, "SELECT 'infinity'::date - '2000-01-01'::date").first == "22008");
}

TEST_CASE("sql pg compat: SET LOCAL, SET TIME ZONE, WITH ORDINALITY", "[sql][pgcompat]")
{
    auto db = open_db();
    // SET LOCAL: until the transaction's end, a COMMIT's too; outside one a warning, no effect.
    REQUIRE(db.exec("SET extra_float_digits = 1"));
    REQUIRE(db.exec("SET LOCAL extra_float_digits = 2"));
    CHECK(one(db, "SHOW extra_float_digits") == "1");
    REQUIRE(db.exec("BEGIN"));
    REQUIRE(db.exec("SET LOCAL extra_float_digits = 3"));
    REQUIRE(db.exec("SET LOCAL search_path = nope"));
    CHECK(one(db, "SHOW extra_float_digits") == "3");
    CHECK(one(db, "SHOW search_path") == "nope");
    REQUIRE(db.exec("COMMIT"));
    CHECK(one(db, "SHOW extra_float_digits") == "1");
    CHECK(one(db, "SHOW search_path") == "\"$user\", public");
    // A plain SET after SET LOCAL: the session's from then on.
    REQUIRE(db.exec("BEGIN"));
    REQUIRE(db.exec("SET LOCAL extra_float_digits = 2"));
    REQUIRE(db.exec("SET extra_float_digits = 3"));
    REQUIRE(db.exec("COMMIT"));
    CHECK(one(db, "SHOW extra_float_digits") == "3");
    // SET TIME ZONE: SET timezone; LOCAL and DEFAULT the default.
    REQUIRE(db.exec("SET TIME ZONE 'Europe/Moscow'"));
    CHECK(one(db, "SHOW timezone") == "Europe/Moscow");
    REQUIRE(db.exec("SET TIME ZONE LOCAL"));
    CHECK(one(db, "SHOW timezone") == "UTC");
    // `local` and `ordinality` are still names.
    CHECK(one(db, "SELECT local, ordinality FROM (SELECT 1 AS local, 2 AS ordinality) s") == "1|2");
    // WITH ORDINALITY: the rows numbered from 1 (bigint) in the function's order.
    CHECK(all_rows(db, "SELECT * FROM unnest(ARRAY['a', 'b', 'c']) WITH ORDINALITY") == "a|1;b|2;c|3");
    CHECK(all_rows(db, "SELECT n, x FROM generate_series(5, 6) WITH ORDINALITY AS g(x, n)") == "1|5;2|6");
    CHECK(one(db, "SELECT pg_typeof(ordinality) FROM unnest(ARRAY[1]) WITH ORDINALITY") == "bigint");
    CHECK(all_rows(db, "SELECT k, o FROM jsonb_each('{\"a\": 1, \"b\": 2}') WITH ORDINALITY AS e(k, v, o)") == "a|1;b|2");
}

TEST_CASE("sql pg compat: to_char, to_timestamp, to_date of a template (J3.3)", "[sql][pgcompat]")
{
    auto db = open_db();
    // to_char: PostgreSQL's template patterns, FM and TH, quoted text; an interval's.
    CHECK(one(db, "SELECT to_char(timestamp '2001-02-16 20:38:40.12', 'Day, DD Month YYYY HH12:MI:SS.MS AM')") ==
          "Friday   , 16 February  2001 08:38:40.120 PM");
    CHECK(one(db, "SELECT to_char(timestamp '2001-02-16 20:38:40', 'FMDay FMDDth \"of\" FMMonth, Q RM J')") ==
          "Friday 16th of February, 1 II   2451957");
    CHECK(one(db, "SELECT to_char(date '2020-01-05', 'IYYY-IW-ID DDDth'), to_char(interval '15h 2m 12s', 'HH24:MI:SS')") ==
          "2020-01-7 005th|15:02:12");
    CHECK(one(db, "SELECT to_char(timestamp '2001-02-16', ''), to_char(timestamp 'infinity', 'YYYY')") == "NULL|NULL");
    // timestamptz's in the session's zone.
    REQUIRE(db.exec("SET TIME ZONE 'America/New_York'"));
    CHECK(one(db, "SELECT to_char(timestamptz '2012-07-12 12:00:00+00', 'YYYY-MM-DD HH24:MI TZ OF tz')") ==
          "2012-07-12 08:00 EDT -04 edt");
    // to_timestamp: the text's zone, else the session's; to_date.
    CHECK(one(db, "SELECT to_timestamp('2012-07-12 12:00', 'YYYY-MM-DD HH24:MI') = timestamptz '2012-07-12 16:00:00+00'") == "t");
    CHECK(one(db, "SELECT to_timestamp('2012-07-12 12:00 +03', 'YYYY-MM-DD HH24:MI TZH') = timestamptz '2012-07-12 09:00:00+00'") == "t");
    REQUIRE(db.exec("RESET TIME ZONE"));
    CHECK(one(db, "SELECT to_timestamp('05 Dec 2000 10:30 PM', 'DD Mon YYYY HH:MI AM'), to_date('2000/JUN', 'YYYY/MON')") ==
          "2000-12-05 22:30:00+00|2000-06-01");
    CHECK(one(db, "SELECT to_date('2011 12  18', 'YYYY MM DD'), to_date('15 \"text between quote marks\" 98 54 45', "
                  "E'HH24 \"\\\\\"text between quote marks\\\\\"\" YY MI SS')") == "2011-12-18|1998-01-01");
    auto st = db.prepare("SELECT to_timestamp('2000 25', 'YYYY HH24')");
    REQUIRE(st);
    auto r = st->step();
    REQUIRE_FALSE(r);
    CHECK(sqlstate(r.error()) == "22008");
    auto st2 = db.prepare("SELECT to_timestamp('2000 13', 'YYYY HH12')");
    REQUIRE(st2);
    auto r2 = st2->step();
    REQUIRE_FALSE(r2);
    CHECK(sql_message(r2.error()) == "hour \"13\" is invalid for the 12-hour clock");
}

TEST_CASE("sql pg compat: CREATE SCHEMA's elements", "[sql][pgcompat][schema]")
{
    auto db = open_db();
    // P1c4: transformCreateSchemaStmtElements: each object in the new schema,
    // run by kind (a table's foreign keys last), the schema first in the path.
    REQUIRE(db.exec("CREATE SCHEMA se "
                    "CREATE VIEW v AS SELECT a FROM t "
                    "CREATE TABLE r (a int REFERENCES t) "
                    "CREATE TABLE t (a int PRIMARY KEY) "
                    "CREATE INDEX ON r (a) "
                    "CREATE SEQUENCE q"));
    CHECK(one(db, "SELECT count(*) FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace WHERE n.nspname = 'se'") == "6");
    CHECK(one(db, "SELECT conname, pg_get_constraintdef(oid) FROM pg_constraint WHERE conrelid = 'se.r'::regclass") ==
          "r_a_fkey|FOREIGN KEY (a) REFERENCES se.t(a)");
    CHECK(one(db, "SHOW search_path") == "\"$user\", public");
    // Another schema named: 42P15; IF NOT EXISTS with elements: 0A000; not an element: 42601.
    auto [s1, m1] = error_of(db, "CREATE SCHEMA se2 CREATE TABLE public.x (a int)");
    CHECK(s1 == "42P15");
    CHECK(has(m1, "CREATE specifies a schema (public) different from the one being created (se2)"));
    CHECK(one(db, "SELECT count(*) FROM pg_namespace WHERE nspname = 'se2'") == "0");
    auto [s2, m2] = error_of(db, "CREATE SCHEMA IF NOT EXISTS se3 CREATE TABLE x (a int)");
    CHECK(s2 == "0A000");
    CHECK(has(m2, "CREATE SCHEMA IF NOT EXISTS cannot include schema elements"));
    CHECK(error_of(db, "CREATE SCHEMA se4 DROP TRIGGER x ON y").first == "42601");
}
