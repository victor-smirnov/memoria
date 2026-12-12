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

// json and jsonb (docs/sql-json-design.md, section 3's laws). The expected
// texts are PostgreSQL 19's.

#include <memoria/sql/database.hpp>
#include <memoria/sql/json.hpp>
#include <memoria/sql/numeric.hpp>
#include <memoria/sql/value.hpp>

#include <memoria/core/tools/writ_documents.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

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

std::string all(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) {
        FAIL(std::string(text) + ": " + to_string(st.error()));
    }
    std::string out;
    while (true) {
        auto more = st->step();
        if (!more) {
            FAIL(std::string(text) + ": " + to_string(more.error()));
        }
        if (!*more) break;
        out += (out.empty() ? "" : ",") + format(st->column(0)).value_or("NULL");
    }
    return out;
}

// SQLSTATE|message|DETAIL|HINT|CONTEXT
std::string error_of(Database& db, std::string_view text)
{
    auto show = [](const Error& e) {
        return sqlstate(e) + "|" + sql_message(e) + "|" + sql_detail(e) + "|" + sql_hint(e) + "|" + sql_context(e);
    };
    auto st = db.prepare(text);
    if (!st) return show(st.error());
    while (true) {
        auto more = st->step();
        if (!more) return show(more.error());
        if (!*more) return "none";
    }
}

}

TEST_CASE("json: the text as given, checked (law 2)", "[sql][json]")
{
    auto db = Database::open();
    REQUIRE(db);
    CHECK(one(*db, "SELECT ' {\"b\":1, \"a\" : [1, 2.50,\"x\"]} '::json") == " {\"b\":1, \"a\" : [1, 2.50,\"x\"]} ");
    // json's input checks the syntax only: \u0000 is kept.
    CHECK(one(*db, "SELECT '\"\\u0000\"'::json, pg_typeof('1'::json)") == "\"\\u0000\"|json");
}

TEST_CASE("json: PostgreSQL's errors, DETAIL and CONTEXT", "[sql][json]")
{
    auto db = Database::open();
    REQUIRE(db);
    const std::string bad = "22P02|invalid input syntax for type json|";
    CHECK(error_of(*db, "SELECT '{\"a\":1'::json") == bad + "The input string ended unexpectedly.||JSON data, line 1: {\"a\":1");
    CHECK(error_of(*db, "SELECT '{\"a\" 1}'::json") == bad + "Expected \":\", but found \"1\".||JSON data, line 1: {\"a\" 1...");
    CHECK(error_of(*db, "SELECT 'tru'::json") == bad + "Token \"tru\" is invalid.||JSON data, line 1: tru");
    CHECK(error_of(*db, "SELECT E'\"a\\tb\"'::json") == bad + "Character with value 0x09 must be escaped.||JSON data, line 1: \"a...");
    CHECK(error_of(*db, "SELECT '\"\\x\"'::json") == bad + "Escape sequence \"\\x\" is invalid.||JSON data, line 1: \"\\x...");
    CHECK(error_of(*db, "SELECT '01'::json") == bad + "Token \"01\" is invalid.||JSON data, line 1: 01");
    CHECK(error_of(*db, "SELECT '{\"" + std::string(62, 'a') + "\": 1, \"x\":}'::json") ==
          bad + "Expected JSON value, but found \"}\".||JSON data, line 1: ..." + std::string(38, 'a') + "\": 1, \"x\":}");
    CHECK(error_of(*db, "SELECT E'[1,\\n2,\\n3 4]'::json") == bad + "Expected \",\" or \"]\", but found \"4\".||JSON data, line 3: 3 4...");
}

TEST_CASE("json: no equality and no order, as PostgreSQL's", "[sql][json]")
{
    auto db = Database::open();
    REQUIRE(db);
    CHECK(error_of(*db, "SELECT '{}'::json = '{}'::json").starts_with("42883|operator does not exist: json = json|"));
    CHECK(error_of(*db, "SELECT x FROM (VALUES ('1'::json)) t(x) ORDER BY x") ==
          "42883|could not identify an ordering operator for type json||Use an explicit ordering operator or modify the query.|");
    CHECK(error_of(*db, "SELECT x FROM (VALUES ('1'::json)) t(x) GROUP BY x") ==
          "42883|could not identify an equality operator for type json|||");
    REQUIRE(db->exec("CREATE TABLE tj(j json)"));
    CHECK(error_of(*db, "CREATE INDEX ON tj(j)").starts_with(
          "42704|data type json has no default operator class for access method \"btree\"||You must specify"));
}

TEST_CASE("jsonb: PostgreSQL's text, keys unique and in jsonb's order (law 1)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("jsonb needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    CHECK(one(*db, "SELECT '{\"b\":1, \"a\":[1, 2.50, \"x\"], \"b\":3, \"aa\":null, \"c\": {\"z\":true,\"y\":false}}'::jsonb") ==
          "{\"a\": [1, 2.50, \"x\"], \"b\": 3, \"c\": {\"y\": false, \"z\": true}, \"aa\": null}");
    CHECK(one(*db, "SELECT '1.0'::jsonb, '-0'::jsonb, '1e3'::jsonb, '\"a\\u00e9\\n\"'::jsonb, '[]'::jsonb, '{}'::jsonb, 'null'::jsonb") ==
          "1.0|0|1000|\"a\xc3\xa9\\n\"|[]|{}|null");
    CHECK(one(*db, "SELECT '\"\\ud83d\\ude00\"'::jsonb") == "\"\xf0\x9f\x98\x80\"");
    CHECK(one(*db, "SELECT '{\"a\":1}'::jsonb::json, '{\"b\":1,\"a\":2}'::json::jsonb, '{\"a\":1}'::jsonb::text, pg_typeof('1'::jsonb)") ==
          "{\"a\": 1}|{\"a\": 2, \"b\": 1}|{\"a\": 1}|jsonb");
    // Every text gives one image (the image is canonical for a text).
    for (const char* t: {"{\"b\":1,\"a\":2}", "[1, 2.50, {\"x\": null}]", "\"s\"", "1e-3", "true"}) {
        auto a = jsonb_in(t);
        REQUIRE(a);
        auto text = jsonb_out(*a);
        REQUIRE(text);
        auto b = jsonb_in(*text);
        REQUIRE(b);
        CHECK(*a == *b);
        // Law 5: the image is a checked Writ image.
        CHECK(writ_check_image(std::span(reinterpret_cast<const uint8_t*>(a->data()), a->size())));
    }
}

TEST_CASE("jsonb: casts to numbers and boolean, as PostgreSQL's", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("jsonb needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    CHECK(one(*db, "SELECT '1.5'::jsonb::numeric, '1.5'::jsonb::int, '2.5'::jsonb::int8, '1e2'::jsonb::float8, 'true'::jsonb::bool, "
                   "'1'::jsonb::int2, '1.5'::jsonb::float4, 'null'::jsonb::int") == "1.5|2|3|100|t|1|1.5|NULL");
    CHECK(one(*db, "SELECT '1'::jsonb::varchar(1), '\"a\"'::jsonb::text") == "1|\"a\"");
    CHECK(error_of(*db, "SELECT '\"1\"'::jsonb::int") == "22023|cannot cast jsonb string to type integer|||");
    CHECK(error_of(*db, "SELECT '[1]'::jsonb::numeric") == "22023|cannot cast jsonb array to type numeric|||");
    CHECK(error_of(*db, "SELECT '{}'::jsonb::bool") == "22023|cannot cast jsonb object to type boolean|||");
    CHECK(error_of(*db, "SELECT '1'::jsonb::bool") == "22023|cannot cast jsonb numeric to type boolean|||");
    CHECK(error_of(*db, "SELECT '70000'::jsonb::int2") == "22003|smallint out of range|||");
    CHECK(error_of(*db, "SELECT 1::jsonb") == "42846|cannot cast type integer to jsonb|||");
    CHECK(error_of(*db, "SELECT '1'::json::int") == "42846|cannot cast type json to integer|||");
}

TEST_CASE("jsonb: input errors", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("jsonb needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    CHECK(error_of(*db, "SELECT '[1,]'::jsonb") ==
          "22P02|invalid input syntax for type json|Expected JSON value, but found \"]\".||JSON data, line 1: [1,]");
    CHECK(error_of(*db, "SELECT '\"\\u0000\"'::jsonb") ==
          "22P05|unsupported Unicode escape sequence|\\u0000 cannot be converted to text.||JSON data, line 1: \"\\u0000...");
    CHECK(error_of(*db, "SELECT '\"\\ude00\"'::jsonb") ==
          "22P02|invalid input syntax for type json|Unicode low surrogate must follow a high surrogate.||JSON data, line 1: \"\\ude00...");
}

TEST_CASE("jsonb: PostgreSQL's order and equality; equal values hash equal (law 3)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("jsonb needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    CHECK(one(*db, "SELECT '1'::jsonb = '1.00'::jsonb, '[]'::jsonb < 'null'::jsonb, '{\"a\":1}'::jsonb > '[1,2,3]'::jsonb, "
                   "'\"b\"'::jsonb > '\"ab\"'::jsonb, '{\"b\":1}'::jsonb < '{\"aa\":1}'::jsonb") == "t|t|t|t|f");
    CHECK(all(*db, "SELECT x FROM (VALUES ('{\"a\":1}'::jsonb),('[1]'),('1'),('\"s\"'),('null'),('true'),('[]'),('{}'),('[1,2]'),('2.5')) t(x) "
                   "ORDER BY x") == "[],null,\"s\",1,2.5,true,[1],[1, 2],{},{\"a\": 1}");
    CHECK(all(*db, "SELECT DISTINCT x FROM (VALUES ('1'::jsonb),('1.0'),('1.00')) t(x)") == "1");
    const std::vector<std::string> xs = {"1", "1.0", "1.00", "[1, 1.0]", "[1.00, 1]", "{\"a\": 1.0}", "{\"a\": 1}", "\"1\"", "null", "[]", "{}"};
    for (const auto& x: xs) {
        for (const auto& y: xs) {
            auto a = jsonb_in(x), b = jsonb_in(y);
            REQUIRE(a);
            REQUIRE(b);
            const int c = jsonb_compare(*a, *b), r = jsonb_compare(*b, *a);
            CHECK(c == -r);
            if (c == 0) CHECK(jsonb_hash(*a) == jsonb_hash(*b));
        }
    }
}

TEST_CASE("jsonb: stored in rows, arrays and moved-out values (law 4)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("jsonb needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    const std::string big = "[" + std::string(20000, '1') + "]";
    REQUIRE(db->exec("CREATE TABLE t(id int PRIMARY KEY, j jsonb, js json, a jsonb[])"));
    REQUIRE(db->exec("INSERT INTO t VALUES (1, '{\"b\":[1,2],\"a\":null}', '{\"b\":[1,2]}', ARRAY['1'::jsonb, '{\"x\":2}']), "
                     "(2, '" + big + "', '" + big + "', NULL)"));
    CHECK(one(*db, "SELECT j, js, a FROM t WHERE id = 1") == "{\"a\": null, \"b\": [1, 2]}|{\"b\":[1,2]}|{1,\"{\\\"x\\\": 2}\"}");
    CHECK(one(*db, "SELECT j = '" + big + "'::jsonb, length(js::text) FROM t WHERE id = 2") == "t|20002");
    CHECK(one(*db, "SELECT count(*) FROM t GROUP BY j ORDER BY j LIMIT 1") == "1");
    // jsonb keys an index (docs/sql-gin-design.md, G1); a key longer than the
    // container's largest fails as PostgreSQL's index row size does.
    CHECK(error_of(*db, "CREATE INDEX ON t(j)").starts_with("54000|index row size exceeds the maximum"));
    REQUIRE(db->exec("DELETE FROM t WHERE id = 2"));
    REQUIRE(db->exec("CREATE INDEX ON t(j)"));
    CHECK(one(*db, "SELECT id FROM t WHERE j = '{\"a\": null, \"b\": [1.0, 2]}'") == "1");
}

TEST_CASE("json and jsonb: -> ->> #> #>> and subscripts, as PostgreSQL's (J2)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("jsonb needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    // json: the value's text as written, the last of equal keys.
    CHECK(one(*db, "SELECT '{\"a\":1,\"a\":2}'::json->'a', '{\"a\": [1, 2 ,3]}'::json->'a', '[1,2,3]'::json->-1, "
                   "'[1,2]'::json->5, '{\"a\":\"x\\ty\"}'::json->>'a', '{\"a\":null}'::json->>'a', '{\"a\":null}'::json->'a'") ==
          "2|[1, 2 ,3]|3|NULL|x\ty|NULL|null");
    CHECK(one(*db, "SELECT '{\"a\":{\"b\":[1,{\"c\":\"d\"}]}}'::jsonb #> '{a,b,1,c}', "
                   "'{\"a\":{\"b\":[1,{\"c\":\"d\"}]}}'::json #>> '{a,b,-1,c}', '\"x\"'::jsonb #>> '{}', "
                   "'[1,2]'::jsonb #> '{x}', '{\"a\":1}'::jsonb -> 1, '[1]'::jsonb -> 'a', '{\"a\":1}'::jsonb #> '{NULL}'") ==
          "\"d\"|d|x|NULL|NULL|NULL|NULL");
    CHECK(one(*db, "SELECT ('{\"a\":{\"b\":2}}'::jsonb)['a']['b'], ('[1,2]'::jsonb)[-1], ('{\"1\":3}'::jsonb)[1], "
                   "('[1]'::jsonb)['x'], pg_typeof(('[1]'::jsonb)[0])") == "2|2|3|NULL|jsonb");
    CHECK(error_of(*db, "SELECT ('[1]'::jsonb)[1.5]") ==
          "42804|subscript type numeric is not supported||jsonb subscript must be coercible to either integer or text.|");
    CHECK(error_of(*db, "SELECT ('[1]'::jsonb)[1:2]").starts_with("42804|jsonb subscript does not support slices|"));
    CHECK(error_of(*db, "SELECT ('[1]'::json)[1]").starts_with("42804|cannot subscript type json"));
    CHECK(one(*db, "SELECT jsonb_extract_path('{\"a\":{\"b\":2}}', 'a', 'b'), json_extract_path_text('{\"a\":{\"b\":\"x\"}}', 'a', 'b'), "
                   "jsonb_typeof('1'), json_typeof('null'), jsonb_array_length('[1,2]'), json_array_length('[1, 2]')") ==
          "2|x|number|null|2|2");
    CHECK(error_of(*db, "SELECT jsonb_array_length('{}')").starts_with("22023|cannot get array length of a non-array|"));
    CHECK(error_of(*db, "SELECT json_array_length('1')").starts_with("22023|cannot get array length of a scalar|"));
}

TEST_CASE("jsonb: @> <@ ? ?| ?& || - #-, as PostgreSQL's (J2)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("jsonb needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    CHECK(one(*db, "SELECT '[1,2]'::jsonb @> '1', '1'::jsonb @> '[1]', '{\"a\":[1,2,{\"b\":3}]}'::jsonb @> '{\"a\":[{\"b\":3}]}', "
                   "'{\"a\":1}'::jsonb @> '{\"a\":1.0}', '[[1]]'::jsonb @> '[1]', '[1]'::jsonb @> '[]', '{\"a\":1}' <@ '{\"a\":1,\"b\":2}'::jsonb") ==
          "t|f|t|t|f|t|t");
    CHECK(one(*db, "SELECT '[\"a\",\"b\"]'::jsonb ? 'a', '\"a\"'::jsonb ? 'a', '{\"a\":1}'::jsonb ?| array['x','a'], "
                   "'{\"a\":1}'::jsonb ?& array['x','a'], '{\"a\":1}'::jsonb ?& '{}'") == "t|t|t|f|t");
    CHECK(one(*db, "SELECT '{\"a\":1}'::jsonb || '{\"b\":2,\"a\":3}', '[1]'::jsonb || '2', '1'::jsonb || '2', "
                   "'{\"a\":1}'::jsonb || '[1]', '[1]'::jsonb || 'x'::text") == "{\"a\": 3, \"b\": 2}|[1, 2]|[1, 2]|[{\"a\": 1}, 1]|[1]x");
    CHECK(one(*db, "SELECT '[1,2,3]'::jsonb - 1, '[1,2,3]'::jsonb - -1, '{\"a\":1,\"b\":2}'::jsonb - 'a', "
                   "'[\"a\",\"b\"]'::jsonb - 'a', '{\"a\":1,\"b\":2}'::jsonb - array['a','b'], '{\"a\":[1,2]}'::jsonb #- '{a,0}'") ==
          "[1, 3]|[1, 2]|{\"b\": 2}|[\"b\"]|{}|{\"a\": [2]}");
    CHECK(error_of(*db, "SELECT '1'::jsonb - 1").starts_with("22023|cannot delete from scalar|"));
    CHECK(error_of(*db, "SELECT '{\"a\":1}'::jsonb - 1").starts_with("22023|cannot delete from object using integer index|"));
    CHECK(error_of(*db, "SELECT '{\"a\":[1,2]}'::jsonb #- '{a,x}'").starts_with(
          "22P02|path element at position 2 is not an integer: \"x\"|"));
    CHECK(error_of(*db, "SELECT '{\"a\":1}'::jsonb #- '{NULL}'").starts_with("22004|path element at position 1 is null|"));
    CHECK(error_of(*db, "SELECT '1'::jsonb #- '{a}'").starts_with("22023|cannot delete path in scalar|"));
}

TEST_CASE("json and jsonb: the set-returning functions, as PostgreSQL's (J2)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("jsonb needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    CHECK(all(*db, "SELECT key || '=' || value FROM jsonb_each('{\"b\":[2],\"a\":1}')") == "a=1,b=[2]");
    CHECK(all(*db, "SELECT jsonb_each_text('{\"a\":\"x\",\"b\":null}')") == "(a,x),(b,)");
    CHECK(all(*db, "SELECT json_object_keys('{\"b\":1,\"a\":2,\"b\":3}')") == "b,a,b");
    CHECK(all(*db, "SELECT k FROM jsonb_object_keys('{\"b\":1,\"a\":2}') AS k") == "a,b");
    CHECK(all(*db, "SELECT coalesce(value, 'NULL') FROM jsonb_array_elements_text('[1,\"x\",null]')") == "1,x,NULL");
    CHECK(all(*db, "SELECT json_array_elements('[1, {\"a\" : 2}]')") == "1,{\"a\" : 2}");
    CHECK(all(*db, "SELECT x.key FROM (VALUES ('{\"p\":1}'::jsonb), ('{\"q\":2,\"r\":3}')) t(j), jsonb_each(t.j) x") == "p,q,r");
    CHECK(error_of(*db, "SELECT * FROM json_each('[1]')").starts_with("22023|cannot deconstruct an array as an object|"));
    CHECK(error_of(*db, "SELECT jsonb_each('[1]')").starts_with("22023|cannot call jsonb_each on a non-object|"));
    CHECK(error_of(*db, "SELECT jsonb_object_keys('1')").starts_with("22023|cannot call jsonb_object_keys on a scalar|"));
    CHECK(error_of(*db, "SELECT jsonb_array_elements('{}')").starts_with("22023|cannot extract elements from an object|"));
    CHECK(error_of(*db, "SELECT json_array_elements('1')").starts_with("22023|cannot call json_array_elements on a scalar|"));
}

TEST_CASE("jsonb: jsonb_set, _set_lax, _insert, _delete, strip_nulls, jsonb_pretty, as PostgreSQL's (J2)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("jsonb needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    CHECK(one(*db, "SELECT jsonb_set('[1,2]', '{5}', '9'), jsonb_set('[1,2]', '{-5}', '9'), jsonb_set('{\"a\":1}', '{b}', '2', false), "
                   "jsonb_set('{}', '{a,b}', '1'), jsonb_set('{\"a\":{\"b\":[1,2]}}', '{a,b,1}', '\"x\"')") ==
          "[1, 2, 9]|[9, 1, 2]|{\"a\": 1}|{}|{\"a\": {\"b\": [1, \"x\"]}}");
    CHECK(one(*db, "SELECT jsonb_insert('[1,2]', '{0}', '9'), jsonb_insert('[1,2]', '{-1}', '9', true), jsonb_insert('{\"a\":1}', '{b}', '2'), "
                   "jsonb_insert('[1,2]', '{-9}', '9')") == "[9, 1, 2]|[1, 2, 9]|{\"a\": 1, \"b\": 2}|[9, 1, 2]");
    CHECK(one(*db, "SELECT jsonb_set_lax('{\"a\":1}', '{a}', NULL), jsonb_set_lax('{\"a\":1,\"b\":2}', '{a}', NULL, true, 'delete_key'), "
                   "jsonb_set_lax('{\"a\":1}', '{a}', NULL, true, 'return_target'), jsonb_set_lax(NULL, '{a}', '1')") ==
          "{\"a\": null}|{\"b\": 2}|{\"a\": 1}|NULL");
    CHECK(error_of(*db, "SELECT jsonb_set_lax('{\"a\":1}', '{a}', NULL, true, 'raise_exception')") ==
          "22004|JSON value must not be null|Exception was raised because null_value_treatment is \"raise_exception\".|"
          "To avoid, either change the null_value_treatment argument or ensure that an SQL NULL is not passed.|");
    CHECK(error_of(*db, "SELECT jsonb_insert('{\"a\":1}', '{a}', '2')") ==
          "22023|cannot replace existing key||Try using the function jsonb_set to replace key value.|");
    CHECK(error_of(*db, "SELECT jsonb_set('1', '{a}', '2')").starts_with("22023|cannot set path in scalar|"));
    CHECK(one(*db, "SELECT jsonb_delete('{\"a\":1,\"b\":2}', 'a'), jsonb_delete('[1,2]', 0), jsonb_delete('{\"a\":1,\"b\":2,\"c\":3}', 'a', 'b')") ==
          "{\"b\": 2}|[2]|{\"c\": 3}");
    CHECK(error_of(*db, "SELECT jsonb_set('{}'::jsonb)") ==
          "42883|function jsonb_set(jsonb) does not exist|No function of that name accepts the given number of arguments.||");
    CHECK(one(*db, "SELECT json_strip_nulls('{\"a\": 1, \"b\": null, \"c\":[2, null, {\"d\":null}], \"e\" : \"x\\u0041\"}'), "
                   "jsonb_strip_nulls('[null, {\"a\":null}]', true), jsonb_strip_nulls('null')") ==
          "{\"a\":1,\"c\":[2,null,{}],\"e\":\"xA\"}|[{}]|null");
    CHECK(one(*db, "SELECT jsonb_pretty('{\"a\":[],\"c\":[1,{\"x\":null}]}'), jsonb_pretty('[]')") ==
          "{\n    \"a\": [\n    ],\n    \"c\": [\n        1,\n        {\n            \"x\": null\n        }\n    ]\n}|[\n]");
}

TEST_CASE("json and jsonb: constructors and aggregates, as PostgreSQL's (J2)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("jsonb needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    CHECK(one(*db, "SELECT to_json(1.50), to_json('x\"y'::text), to_json('NaN'::numeric), to_json(1e20::float8), to_json(array[1,2]), "
                   "to_json('2014-05-28 12:22:35+03'::timestamptz), to_json('2014-05-28 12:22:35.5'::timestamp), to_json(NULL::int)") ==
          "1.50|\"x\\\"y\"|\"NaN\"|1e+20|[1,2]|\"2014-05-28T09:22:35+00:00\"|\"2014-05-28T12:22:35.5\"|NULL");
    CHECK(one(*db, "SELECT to_jsonb(array['a',null]), to_jsonb(row(1,'x')), to_json(row(1,'x')), pg_typeof(to_jsonb(1))") ==
          "[\"a\", null]|{\"f1\": 1, \"f2\": \"x\"}|{\"f1\":1,\"f2\":\"x\"}|jsonb");
    CHECK(one(*db, "SELECT json_build_object('a',1,'b',array[1,2],'c',null), jsonb_build_object('b',1,'a',2), "
                   "json_build_array(1,'x',null,true), jsonb_build_array(), json_build_object(1,2)") ==
          "{\"a\" : 1, \"b\" : [1,2], \"c\" : null}|{\"a\": 2, \"b\": 1}|[1, \"x\", null, true]|[]|{\"1\" : 2}");
    CHECK(error_of(*db, "SELECT json_build_object('a')") ==
          "22023|argument list must have even number of elements||The arguments of json_build_object() must consist of alternating keys and values.|");
    CHECK(error_of(*db, "SELECT json_build_object(NULL, 1)").starts_with("22004|null value not allowed for object key|"));
    CHECK(error_of(*db, "SELECT jsonb_build_object(NULL, 1)").starts_with("22023|argument 1: key must not be null|"));
    CHECK(error_of(*db, "SELECT json_build_object(array[1], 1)").starts_with("22023|key value must be scalar, not array, composite, or json|"));
    CHECK(one(*db, "SELECT json_object('{a,1,b,2}'), jsonb_object('{a,1,b,null}'), json_object('{a,b}','{1,2}')") ==
          "{\"a\" : \"1\", \"b\" : \"2\"}|{\"a\": \"1\", \"b\": null}|{\"a\" : \"1\", \"b\" : \"2\"}");
    // A FROM item's name is its row (a whole-row reference).
    CHECK(one(*db, "SELECT row_to_json(t), row_to_json(t, true), array_to_json(array[1,2], true) FROM (SELECT 1 AS a, 'x' AS b) t") ==
          "{\"a\":1,\"b\":\"x\"}|{\"a\":1,\n \"b\":\"x\"}|[1,\n 2]");
    CHECK(one(*db, "SELECT json_agg(x), jsonb_agg(x), json_object_agg(x, x*2), jsonb_object_agg(x::text, x) FROM generate_series(1,3) x") ==
          "[1, 2, 3]|[1, 2, 3]|{ \"1\" : 2, \"2\" : 4, \"3\" : 6 }|{\"1\": 1, \"2\": 2, \"3\": 3}");
    CHECK(one(*db, "SELECT json_agg(t) FROM (SELECT 1 a UNION ALL SELECT 2) t") == "[{\"a\":1}, \n {\"a\":2}]");
    CHECK(one(*db, "SELECT json_agg(x), json_agg_strict(x) FROM (VALUES (NULL::int)) t(x)") == "[null]|[]");
    CHECK(one(*db, "SELECT json_agg(x) FROM generate_series(1,0) x") == "NULL");
    CHECK(error_of(*db, "SELECT json_object_agg_unique(mod(i,2), i) FROM generate_series(0,3) i").starts_with(
          "22030|duplicate JSON object key value: \"0\"|"));
    CHECK(error_of(*db, "SELECT jsonb_object_agg(NULL, 1)").starts_with("22023|field name must not be null|"));
    // Dollar quoting, its tag empty.
    CHECK(one(*db, "SELECT $$''$$::text, $$a$$ || 'b', $$x$y$$") == "''|ab|x$y");
}

TEST_CASE("jsonpath: PostgreSQL's input and text (J3.1)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("jsonpath needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    // printJsonPathItem: keys quoted, lax dropped, operators by priority, the top in parentheses.
    CHECK(one(*db, "SELECT 'lax $.a.v'::jsonpath, 'strict $.*[*]'::jsonpath, '$-1'::jsonpath, '$ ? (@.a > 1 && (@.b < 2 || !(@.c == 3)))'::jsonpath") ==
          "$.\"a\".\"v\"|strict $.*[*]|($ - 1)|$?(@.\"a\" > 1 && (@.\"b\" < 2 || !(@.\"c\" == 3)))");
    CHECK(one(*db, "SELECT '1 * 2 + 3'::jsonpath, '1 * (2 + 3)'::jsonpath, '-(-1)'::jsonpath, '(1).a'::jsonpath, '-$.a'::jsonpath") ==
          "(1 * 2 + 3)|(1 * (2 + 3))|1|(1).\"a\"|(-$.\"a\")");
    CHECK(one(*db, "SELECT '$.**{2 to last}.a'::jsonpath, '$[1, 2 to last]'::jsonpath, '$.ABS().Type()'::jsonpath, "
                   "'$.decimal(4,-2)'::jsonpath, '$ ? (@ like_regex \"^a\" flag \"iq\")'::jsonpath") ==
          "$.**{2 to last}.\"a\"|$[1,2 to last]|$.abs().type()|$.decimal(4,-2)|$?(@ like_regex \"^a\" flag \"iq\")");
    CHECK(one(*db, "SELECT '$\"x y\" starts with \"a\\u0041\"'::jsonpath, '$.null.true'::jsonpath, '0x2A + 1_000'::jsonpath, "
                   "'$ /* c */ .a'::jsonpath") == "($\"x y\" starts with \"aA\")|$.\"null\".\"true\"|(42 + 1000)|$.\"a\"");
    // PostgreSQL's errors: the scanner's first, then the parser's at flex's token.
    CHECK(error_of(*db, "SELECT ''::jsonpath").starts_with("22P02|invalid input syntax for type jsonpath: \"\"|"));
    CHECK(error_of(*db, "SELECT '1.type()'::jsonpath").starts_with("42601|trailing junk after numeric literal at or near \"1.t\" of jsonpath input|"));
    CHECK(error_of(*db, "SELECT '0755'::jsonpath").starts_with("42601|syntax error at end of jsonpath input|"));
    CHECK(error_of(*db, "SELECT '$.split_part(\"~\", \"x\")'::jsonpath").starts_with("42601|syntax error at or near \"\"\" of jsonpath input|"));
    CHECK(error_of(*db, "SELECT '$ && 1'::jsonpath").starts_with("42601|syntax error at or near \"&&\" of jsonpath input|"));
    CHECK(error_of(*db, "SELECT '\"\\u12\"'::jsonpath").starts_with("42601|invalid Unicode escape sequence at or near \"\\u12\" of jsonpath input|"));
    CHECK(error_of(*db, "SELECT '\"\\ud800\"'::jsonpath") ==
          "22P02|invalid input syntax for type jsonpath|Unicode low surrogate must follow a high surrogate.||");
    CHECK(error_of(*db, "SELECT '@ + 1'::jsonpath").starts_with("42601|@ is not allowed in root expressions|"));
    CHECK(error_of(*db, "SELECT '$ ? (last > 0)'::jsonpath").starts_with("42601|LAST is allowed only in array subscripts|"));
    CHECK(error_of(*db, "SELECT '$ ? (@ like_regex \"(a\")'::jsonpath").starts_with("2201B|invalid regular expression: parentheses () not balanced|"));
    // pg_input_is_valid, pg_input_error_info: soft errors; a function in FROM, its record's fields its columns.
    CHECK(one(*db, "SELECT pg_input_is_valid('$.a', 'jsonpath'), pg_input_is_valid('1a', 'jsonpath'), pg_input_is_valid('abcd', 'varchar(3)')") ==
          "t|f|f");
    CHECK(one(*db, "SELECT e.sql_error_code, e.detail FROM pg_input_error_info('$ ? (@ like_regex \"p\" flag \"a\")', 'jsonpath') e") ==
          "42601|Unrecognized flag character \"a\" in LIKE_REGEX predicate.");
    CHECK(one(*db, "SELECT x, e.message IS NULL FROM unnest(array['$', '00']) x, LATERAL pg_input_error_info(x, 'jsonpath') e ORDER BY x") ==
          "$|t");
    CHECK(one(*db, "SELECT * FROM upper('ab') u") == "AB");
    // Q-R25: the parser's recursion bounded before the parse (2500 nested "!(" and
    // 20000 minuses overflowed the stack); 150 levels parse.
    auto nest = [](std::string_view open, int n, std::string_view mid, std::string_view close) {
        std::string r;
        for (int i = 0; i < n; i++) r += open;
        r += mid;
        for (int i = 0; i < n; i++) r += close;
        return r;
    };
    CHECK(one(*db, "SELECT length('" + nest("(", 150, "$.a == 1", ")") + "'::jsonpath::text) > 0") == "t");
    CHECK(error_of(*db, "SELECT '" + nest("!(", 2500, "$.a == 1", ")") + "'::jsonpath") ==
          "54001|stack depth limit exceeded|The jsonpath nests deeper than 200 levels.||");
    CHECK(error_of(*db, "SELECT '" + nest("-", 20000, "1", "") + "'::jsonpath") ==
          "54001|stack depth limit exceeded|The jsonpath nests deeper than 200 levels.||");
    std::string sum = "1";
    for (int i = 0; i < 5000; i++) sum += " + 1";
    CHECK(error_of(*db, "SELECT '" + sum + "'::jsonpath") == "54001|stack depth limit exceeded|The jsonpath has more than 4000 operators.||");
}

TEST_CASE("jsonpath: execution, jsonb_path_* and @? @@ as PostgreSQL's (J3.2)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("jsonpath needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    // Accessors, lax unwrapping, filters, arithmetic, methods.
    CHECK(all(*db, "SELECT jsonb_path_query('{\"a\": [1, 2, {\"b\": 3}]}', '$.a[*].b')") == "3");
    CHECK(all(*db, "SELECT jsonb_path_query('{\"a\": [1, 2, 3, 4]}', '$.a[*] ? (@ > 2)')") == "3,4");
    CHECK(all(*db, "SELECT jsonb_path_query('{\"a\": [1, 2, 3, 4]}', '$.a[3] * 10 + -$.a[0]')") == "39");
    CHECK(all(*db, "SELECT jsonb_path_query('[1, [2, [3]]]', '$.**{2}')") == "2,[3]");
    CHECK(all(*db, "SELECT jsonb_path_query('[0, 1, 2, 3]', '$[1, last - 1 to last]')") == "1,2,3");
    CHECK(all(*db, "SELECT jsonb_path_query('{\"a\": \"x\", \"b\": [1, 2]}', '$.*.type()')") == "\"string\",\"array\"");
    CHECK(one(*db, "SELECT jsonb_path_query_array('[1.7, -1.2]', '$[*].floor()'), jsonb_path_query_first('[\"10\", 2]', '$[*].integer()')") ==
          "[1, -2]|10");
    CHECK(one(*db, "SELECT jsonb_path_query_array('\"a-b-c\"', '$.split_part(\"-\", 2)'), "
                   "jsonb_path_query_array('\" Ab \"', '$.btrim().upper()')") == "[\"b\"]|[\"AB\"]");
    // keyvalue(): ids as PostgreSQL's binary jsonb's offsets.
    CHECK(all(*db, "SELECT jsonb_path_query('{\"a\": 1, \"b\": [1, 2], \"c\": {\"a\": \"bbb\"}}', '$.keyvalue()')") ==
          "{\"id\": 0, \"key\": \"a\", \"value\": 1},{\"id\": 0, \"key\": \"b\", \"value\": [1, 2]},"
          "{\"id\": 0, \"key\": \"c\", \"value\": {\"a\": \"bbb\"}}");
    CHECK(all(*db, "SELECT jsonb_path_query('[{\"a\": 1, \"b\": [1, 2]}, {\"c\": {\"a\": \"bbb\"}}]', '$[*].keyvalue().id')") ==
          "12,12,72");
    // Variables, named arguments, defaults.
    CHECK(one(*db, "SELECT jsonb_path_exists('[1, 5]', '$[*] ? (@ > $min)', '{\"min\": 4}'), "
                   "jsonb_path_exists('[1, 5]', '$[*] ? (@ > $min)', vars => '{\"min\": 6}')") == "t|f");
    CHECK(error_of(*db, "SELECT jsonb_path_query('1', '$ ? (@ > $x)')").starts_with("42704|could not find jsonpath variable \"x\"|"));
    CHECK(error_of(*db, "SELECT jsonb_path_query('1', '$', '[]')") ==
          "22023|\"vars\" argument is not an object|Jsonpath parameters should be encoded as key-value pairs of \"vars\" object.||");
    // Strict mode's structural errors; silent makes them none.
    CHECK(error_of(*db, "SELECT jsonb_path_query('{}', 'strict $.a')").starts_with("2203A|JSON object does not contain key \"a\"|"));
    CHECK(all(*db, "SELECT jsonb_path_query('{}', 'strict $.a', silent => true)").empty());
    CHECK(all(*db, "SELECT jsonb_path_query('{}', 'lax $.a')").empty());
    CHECK(error_of(*db, "SELECT jsonb_path_query('[1, 2]', '$[*] + 1')")
              .starts_with("22038|left operand of jsonpath operator + is not a single numeric value|"));
    CHECK(error_of(*db, "SELECT jsonb_path_query('[1]', 'strict $[5]')").starts_with("22033|jsonpath array subscript is out of bounds|"));
    CHECK(error_of(*db, "SELECT jsonb_path_query('\"x\"', '$.double()')")
              .starts_with("22036|argument \"x\" of jsonpath item method .double() is invalid for type double precision|"));
    CHECK(error_of(*db, "SELECT jsonb_path_query('1', '$ / 0')").starts_with("22012|division by zero|"));
    // jsonb_path_match: a single boolean, or null; else an error unless silent.
    CHECK(one(*db, "SELECT jsonb_path_match('[1]', '$[0] == 1'), jsonb_path_match('1', '$', silent => true) IS NULL, "
                   "jsonb_path_match('null', '$') IS NULL") == "t|t|t");
    CHECK(error_of(*db, "SELECT jsonb_path_match('1', '$')").starts_with("22038|single boolean result is expected|"));
    // Predicates: unknown for incomparable items, exists, starts with, like_regex.
    CHECK(one(*db, "SELECT jsonb_path_query_array('[1, \"a\", null]', '$[*] ? (@ == 1 || @ == null)'), "
                   "jsonb_path_query_first('1', '($ < \"a\") is unknown')") == "[1, null]|true");
    CHECK(one(*db, "SELECT jsonb_path_query_array('[\"abc\", \"ABd\", \"x\"]', '$[*] ? (@ starts with \"ab\" || @ like_regex \"^ab\" flag \"i\")')") ==
          "[\"abc\", \"ABd\"]");
    // The operators: silent, no variables.
    CHECK(one(*db, "SELECT '{\"a\": [1, 2]}'::jsonb @? '$.a[*] ? (@ > 1)', '{\"a\": [1, 2]}'::jsonb @@ '$.a[0] == 1', "
                   "'{}'::jsonb @? 'strict $.a' IS NULL, '1'::jsonb @@ '$' IS NULL") == "t|t|t|t");
    // jsonb_path_query in FROM and in the select list.
    CHECK(one(*db, "SELECT count(*), sum(x::int) FROM jsonb_path_query('[1, 2, 3]', '$[*]') x") == "3|6");
    CHECK(all(*db, "SELECT x FROM jsonb_array_elements_text('[1, 2]') x") == "1,2");
    CHECK(all(*db, "SELECT jsonb_path_query(j, '$.a') FROM (VALUES ('{\"a\": 1}'::jsonb), ('{\"a\": 2}')) v(j)") == "1,2");
    // Named arguments (name => x, name := x) and VARIADIC, PostgreSQL's checks.
    CHECK(one(*db, "SELECT jsonb_path_query_first(path := '$.a', target := '{\"a\": 7}'), "
                   "jsonb_extract_path('{\"a\": {\"b\": 1}}', VARIADIC ARRAY['a', 'b']), concat(VARIADIC ARRAY['x', 'y'])") == "7|1|xy");
    CHECK(error_of(*db, "SELECT jsonb_path_query_first(target => '{}', '$')").starts_with("42601|positional argument cannot follow named argument|"));
    CHECK(error_of(*db, "SELECT jsonb_path_query_first('{}', path => '$', path => '$')").starts_with("42601|argument name \"path\" used more than once|"));
    CHECK(error_of(*db, "SELECT jsonb_path_query_first('{}', nosuch => '$')").starts_with("42883|"));
    // A one-column function's whole-row reference is its value; its column is
    // `value` with OUT value, the alias without (PostgreSQL's).
    CHECK(one(*db, "SELECT x FROM jsonb_array_elements_text('[1]') x") == "1");
    {
        auto st = db->prepare("SELECT * FROM jsonb_array_elements_text('[1]') x, jsonb_path_query('[2]', '$[*]') y");
        REQUIRE(st);
        REQUIRE(st->column_count() == 2);
        CHECK(st->column_name(0) == "value");
        CHECK(st->column_name(1) == "y");
    }
}

TEST_CASE("jsonpath: the datetime methods, the session's time zone as PostgreSQL's (J3.3)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("jsonpath needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    // .datetime(template): the type the template's fields make; the text JsonEncodeDateTime's.
    CHECK(one(*db, "SELECT jsonb_path_query('\"10-03-2017\"', '$.datetime(\"dd-mm-yyyy\")'), "
                   "jsonb_path_query('\"10-03-2017\"', '$.datetime(\"dd-mm-yyyy\").type()')") == "\"2017-03-10\"|\"date\"");
    CHECK(one(*db, "SELECT jsonb_path_query('\"10-03-2017 12:34 +05:20\"', '$.datetime(\"dd-mm-yyyy HH24:MI TZH:TZM\")')") ==
          "\"2017-03-10T12:34:00+05:20\"");
    // Without one: the SQL standard's ISO formats, a zone's abbreviation too.
    CHECK(one(*db, "SELECT jsonb_path_query('\"12:34:56+3\"', '$.datetime()'), "
                   "jsonb_path_query('\"2017-03-10T12:34:56.789EST\"', '$.datetime()'), "
                   "jsonb_path_query('\"2017-03-10 12:34:56\"', '$.datetime().type()')") ==
          "\"12:34:56+03:00\"|\"2017-03-10T12:34:56.789-05:00\"|\"timestamp without time zone\"");
    CHECK(error_of(*db, "SELECT jsonb_path_query('\"aaaa\"', '$.datetime(\"HH24\")')") ==
          "22007|invalid value \"aa\" for \"HH24\"|Value must be an integer.||");
    CHECK(error_of(*db, "SELECT jsonb_path_query('\"12:34\"', '$.datetime(\"aaa\")')") ==
          "22007|invalid datetime format separator: \"a\"|||");
    CHECK(error_of(*db, "SELECT jsonb_path_query('\"bogus\"', '$.datetime()')") ==
          "22031|datetime format is not recognized: \"bogus\"||Use a datetime template argument to specify the input data format.|");
    CHECK(all(*db, "SELECT jsonb_path_query('\"bogus\"', '$.date()', silent => true)").empty());
    // Comparisons: of the values, across types; a date past the timestamps' an infinity.
    CHECK(all(*db, "SELECT jsonb_path_query('[\"2017-03-10\", \"2017-03-11\", \"12:34:56\"]', "
                   "'$[*].datetime() ? (@ > \"10.03.2017\".datetime(\"dd.mm.yyyy\"))')") == "\"2017-03-11\"");
    CHECK(one(*db, "SELECT jsonb_path_query('\"1000000-01-01\"', '$.datetime() > \"2020-01-01 12:00:00\".datetime()')") == "true");
    // A conversion that needs the zone: the *_tz functions only.
    CHECK(error_of(*db, "SELECT jsonb_path_query('\"2023-08-15 12:34:56\"', '$.timestamp_tz()')") ==
          "0A000|cannot convert value from timestamp to timestamptz without time zone usage||Use *_tz() function for time zone support.|");
    REQUIRE(all(*db, "SET TIME ZONE '+10'").empty());
    CHECK(one(*db, "SHOW TIME ZONE") == "<+10>-10");
    CHECK(one(*db, "SELECT jsonb_path_query_tz('\"2023-08-15 12:34:56\"', '$.timestamp_tz()'), "
                   "jsonb_path_query_tz('\"2023-08-15 12:34:56 +05:30\"', '$.timestamp()')") ==
          "\"2023-08-15T12:34:56+10:00\"|\"2023-08-15T17:04:56\"");
    // A precision above 6: PostgreSQL's warning.
    {
        auto st = db->prepare("SELECT jsonb_path_query('\"12:34:56.789\"', '$.time(10)')");
        REQUIRE(st);
        auto more = st->step();
        REQUIRE(more);
        REQUIRE(*more);
        CHECK(format(st->column(0)).value_or("") == "\"12:34:56.789\"");
        REQUIRE(st->notices().size() == 1);
        CHECK(st->notices()[0].severity == "WARNING");
        CHECK(st->notices()[0].message == "TIME(10) precision reduced to maximum allowed, 6");
    }
    // TimeZone's values: PostgreSQL's (hours, POSIX zones, the database's names).
    REQUIRE(all(*db, "SET timezone = '+02:00'").empty());
    CHECK(one(*db, "SHOW timezone") == "+02:00");
    REQUIRE(all(*db, "SET timezone = 'america/new_york'").empty());
    CHECK(one(*db, "SHOW timezone") == "America/New_York");
    CHECK(error_of(*db, "SET timezone = 'nowhere'") == "22023|invalid value for parameter \"TimeZone\": \"nowhere\"|||");
    REQUIRE(all(*db, "RESET TIME ZONE").empty());
    CHECK(one(*db, "SHOW TIME ZONE") == "UTC");
}

TEST_CASE("SQL/JSON: the constructors and IS JSON as PostgreSQL's (J4.1)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("SQL/JSON needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    // JSON(): the text checked, kept; WITH UNIQUE KEYS over every object.
    CHECK(one(*db, "SELECT JSON('{\"a\": 1, \"a\": 2}'), pg_typeof(JSON('1')), JSON('  1  '::jsonb)") == "{\"a\": 1, \"a\": 2}|json|1");
    CHECK(error_of(*db, "SELECT JSON('{\"a\": {\"b\": 1, \"b\": 2}}' WITH UNIQUE KEYS)") == "22030|duplicate JSON object key value|||");
    CHECK(error_of(*db, "SELECT JSON(123)").starts_with("42846|cannot cast type integer to json|"));
    // JSON_SCALAR, JSON_SERIALIZE.
    CHECK(one(*db, "SELECT JSON_SCALAR(123.45), JSON_SCALAR(' 1'), JSON_SCALAR('2020-06-07 01:02:03'::timestamp), JSON_SCALAR(NULL::int)") ==
          "123.45|\" 1\"|\"2020-06-07T01:02:03\"|NULL");
    CHECK(one(*db, "SELECT JSON_SERIALIZE('{ \"a\" : 1 } '), JSON_SERIALIZE('{}' RETURNING bytea), pg_typeof(JSON_SERIALIZE(NULL))") ==
          "{ \"a\" : 1 } |\\x7b7d|text");
    CHECK(error_of(*db, "SELECT JSON_SERIALIZE('1' RETURNING jsonb)") ==
          "42804|cannot use type jsonb in RETURNING clause of JSON_SERIALIZE()||Try returning a string type or bytea.|");
    // JSON_OBJECT: NULL ON NULL by default; a skipped key still unique; jsonb when an
    // argument is; FORMAT JSON parses a string.
    CHECK(one(*db, "SELECT JSON_OBJECT('a': '1', 'b': NULL), JSON_OBJECT('a': '1', 'b': NULL ABSENT ON NULL), "
                   "JSON_OBJECT('a' VALUE '[1]' FORMAT JSON), JSON_OBJECT('d': jsonb '{\"x\": 1}')") ==
          "{\"a\" : \"1\", \"b\" : null}|{\"a\" : \"1\"}|{\"a\" : [1]}|{\"d\": {\"x\": 1}}");
    CHECK(error_of(*db, "SELECT JSON_OBJECT(1: 1, '1': NULL ABSENT ON NULL WITH UNIQUE)") ==
          "22030|duplicate JSON object key value: \"1\"|||");
    CHECK(error_of(*db, "SELECT JSON_OBJECT(1: 1, '1': 2 WITH UNIQUE RETURNING jsonb)") == "22030|duplicate JSON object key value|||");
    CHECK(error_of(*db, "SELECT JSON_OBJECT(ARRAY[1]: 1)") == "22023|key value must be scalar, not array, composite, or json|||");
    CHECK(error_of(*db, "SELECT JSON_OBJECT('a': 1 FORMAT JSON)").starts_with("42804|cannot use non-string types with explicit FORMAT JSON clause|"));
    CHECK(one(*db, "SELECT JSON_OBJECT(RETURNING bytea), JSON_OBJECT('a': 1 RETURNING text)") == "\\x7b7d|{\"a\" : 1}");
    CHECK(error_of(*db, "SELECT JSON_OBJECT(RETURNING bytea FORMAT JSON ENCODING UTF16)") ==
          "0A000|unsupported JSON encoding||Only UTF8 JSON encoding is supported.|");
    // json_object(text[]) is still the function.
    CHECK(one(*db, "SELECT json_object('{a,1}')") == "{\"a\" : \"1\"}");
    // JSON_ARRAY: ABSENT ON NULL by default; of a query, its aggregate, '[]' when empty.
    CHECK(one(*db, "SELECT JSON_ARRAY('a', NULL, 1), JSON_ARRAY('a', NULL NULL ON NULL RETURNING jsonb), JSON_ARRAY()") ==
          "[\"a\", 1]|[\"a\", null]|[]");
    CHECK(one(*db, "SELECT JSON_ARRAY(SELECT i FROM (VALUES (3), (1), (NULL), (2)) foo(i) ORDER BY i), "
                   "JSON_ARRAY(SELECT 1 WHERE false), JSON_ARRAY(SELECT '{\"a\": 1}'::text FORMAT JSON)") ==
          "[1, 2, 3]|[]|[{\"a\": 1}]");
    CHECK(error_of(*db, "SELECT JSON_ARRAY(SELECT 1, 2)").starts_with("42601|subquery must return only one column|"));
    // The aggregates: JSON_ARRAYAGG ABSENT ON NULL, JSON_OBJECTAGG NULL ON NULL by default.
    CHECK(one(*db, "SELECT JSON_ARRAYAGG(i ORDER BY i DESC), JSON_ARRAYAGG(i NULL ON NULL RETURNING jsonb), JSON_OBJECTAGG(k: i) "
                   "FROM (VALUES (1, 'a'), (NULL, 'b'), (2, 'c')) t(i, k)") ==
          "[2, 1]|[1, null, 2]|{ \"a\" : 1, \"b\" : null, \"c\" : 2 }");
    CHECK(error_of(*db, "SELECT JSON_OBJECTAGG(k: v ABSENT ON NULL WITH UNIQUE KEYS) FROM (VALUES (1, 1), (1, NULL)) foo(k, v)") ==
          "22030|duplicate JSON object key value: \"1\"|||");
    // IS JSON: of text, json, jsonb; not JSON false.
    CHECK(one(*db, "SELECT '{}' IS JSON OBJECT, '[]' IS JSON SCALAR, 'x' IS JSON, '1'::jsonb IS JSON SCALAR, "
                   "'{\"a\": 1, \"a\": 2}' IS JSON WITH UNIQUE KEYS, '[]' IS NOT JSON ARRAY, NULL::text IS JSON") == "t|f|f|t|f|f|NULL");
    CHECK(error_of(*db, "SELECT 1 IS JSON").starts_with("42804|cannot use type integer in IS JSON predicate|"));
    // The keywords are still names.
    CHECK(one(*db, "SELECT value, format FROM (SELECT 1 AS value, 2 format) t") == "1|2");
}

TEST_CASE("SQL/JSON: JSON_EXISTS, JSON_VALUE, JSON_QUERY as PostgreSQL's (J4.2)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("SQL/JSON needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    // JSON_EXISTS: FALSE ON ERROR by default; PASSING's variables.
    CHECK(one(*db, "SELECT JSON_EXISTS(jsonb '{\"a\": 1}', '$.a'), JSON_EXISTS(jsonb '1', 'strict $.a'), "
                   "JSON_EXISTS(jsonb '1', 'strict $.a' UNKNOWN ON ERROR), JSON_EXISTS(NULL::jsonb, '$'), "
                   "JSON_EXISTS(jsonb '{\"a\": 1, \"b\": 2}', '$.* ? (@ > $x && @ < $y)' PASSING 0 AS x, 2 AS y)") == "t|f|NULL|NULL|t");
    CHECK(error_of(*db, "SELECT JSON_EXISTS(jsonb '1', 'strict $.a' ERROR ON ERROR)").starts_with("2203A|jsonpath member accessor can only be applied to an object|"));
    // JSON_VALUE: a scalar's text (a boolean's t, f), its RETURNING type's input; NULL ON
    // EMPTY and ON ERROR by default.
    CHECK(one(*db, "SELECT JSON_VALUE(jsonb '\"aaa\"', '$'), JSON_VALUE(jsonb 'true', '$'), JSON_VALUE(jsonb '123', '$' RETURNING int) + 1, "
                   "JSON_VALUE(jsonb 'null', '$'), JSON_VALUE(jsonb '\"2017-02-20\"', '$' RETURNING date) + 9") ==
          "aaa|t|124|NULL|2017-03-01");
    CHECK(one(*db, "SELECT JSON_VALUE(jsonb '\"aaa\"', '$' RETURNING int), JSON_VALUE(jsonb '\"aaa\"', '$' RETURNING int DEFAULT 111 ON ERROR), "
                   "JSON_VALUE(jsonb '[1, 2]', '$[*]' DEFAULT '0' ON ERROR), JSON_VALUE(jsonb '1', 'lax $.a' DEFAULT '2' ON EMPTY), "
                   "JSON_VALUE(jsonb '\"aaa\"', '$' RETURNING char(2))") == "NULL|111|0|2|NULL");
    CHECK(error_of(*db, "SELECT JSON_VALUE(jsonb '\"aaa\"', '$' RETURNING int ERROR ON ERROR)")
              .starts_with("22P02|invalid input syntax for type integer: \"aaa\"|"));
    CHECK(error_of(*db, "SELECT JSON_VALUE(jsonb '[1, 2]', '$[*]' ERROR ON ERROR)") ==
          "22034|JSON path expression in JSON_VALUE must return single scalar item|||");
    CHECK(error_of(*db, "SELECT JSON_VALUE(jsonb '{}', '$' ERROR ON ERROR)") ==
          "2203F|JSON path expression in JSON_VALUE must return single scalar item|||");
    CHECK(error_of(*db, "SELECT JSON_VALUE(jsonb '1', 'lax $.a' ERROR ON EMPTY ERROR ON ERROR)") ==
          "22035|no SQL/JSON item found for specified path|||");
    // A datetime variable is a datetime item; JSON_VALUE makes it its type's value.
    CHECK(one(*db, "SELECT JSON_VALUE(jsonb 'null', '$ts' PASSING timestamptz '2018-02-21 12:34:56+10' AS ts RETURNING timestamptz), "
                   "JSON_QUERY(jsonb 'null', '$ts' PASSING timestamptz '2018-02-21 12:34:56+10' AS ts)") ==
          "2018-02-21 02:34:56+00|\"2018-02-21T02:34:56+00:00\"");
    // JSON_QUERY: wrappers, quotes, EMPTY ARRAY / OBJECT.
    CHECK(one(*db, "SELECT JSON_QUERY(jsonb '[1, \"2\"]', '$[*]' WITH WRAPPER), JSON_QUERY(jsonb '[1]', '$[*]' WITH CONDITIONAL WRAPPER), "
                   "JSON_QUERY(jsonb '[1, 2]', '$[*]' WITH CONDITIONAL WRAPPER), JSON_QUERY(jsonb '\"aaa\"', '$' RETURNING text OMIT QUOTES), "
                   "JSON_QUERY(jsonb '\"aaa\"', '$' RETURNING text)") == "[1, \"2\"]|1|[1, 2]|aaa|\"aaa\"");
    CHECK(one(*db, "SELECT JSON_QUERY(jsonb '[]', '$[*]' EMPTY ON EMPTY), JSON_QUERY(jsonb '[]', '$[*]' EMPTY OBJECT ON EMPTY), "
                   "JSON_QUERY(jsonb '[1, 2]', '$[*]' DEFAULT '\"empty\"' ON ERROR), JSON_QUERY(jsonb '[1, 2]', '$' RETURNING bytea), "
                   "JSON_QUERY(jsonb '[1, 2, null, \"3\"]', '$[*]' RETURNING int[] WITH WRAPPER)") ==
          "[]|{}|\"empty\"|\\x5b312c20325d|{1,2,NULL,3}");
    CHECK(error_of(*db, "SELECT JSON_QUERY(jsonb '[1, 2]', '$[*]' ERROR ON ERROR)") ==
          "22034|JSON path expression in JSON_QUERY must return single item when no wrapper is requested||"
          "Use the WITH WRAPPER clause to wrap SQL/JSON items into an array.|");
    CHECK(error_of(*db, "SELECT JSON_QUERY(jsonb '[3, 4]', '$[*]' RETURNING bigint[] EMPTY OBJECT ON ERROR)") ==
          "42804|could not coerce ON ERROR expression (EMPTY OBJECT) to the RETURNING type|expected JSON array||");
    // The clauses' checks.
    CHECK(error_of(*db, "SELECT JSON_QUERY(jsonb '[1]', '$' WITH WRAPPER OMIT QUOTES)")
              .starts_with("42601|SQL/JSON QUOTES behavior must not be specified when WITH WRAPPER is used|"));
    CHECK(error_of(*db, "SELECT JSON_QUERY(jsonb '1', '$' TRUE ON ERROR)") ==
          "42601|invalid ON ERROR behavior|Only ERROR, NULL, EMPTY ARRAY, EMPTY OBJECT, or DEFAULT expression is allowed in ON ERROR for JSON_QUERY().||");
    CHECK(error_of(*db, "SELECT JSON_VALUE(jsonb '1', '$' RETURNING int FORMAT JSON)")
              .starts_with("42601|cannot specify FORMAT JSON in RETURNING clause of JSON_VALUE()|"));
    CHECK(error_of(*db, "SELECT JSON_VALUE(jsonb '1', '$' RETURNING record)") ==
          "0A000|returning pseudo-types is not supported in SQL/JSON functions|||");
    CHECK(error_of(*db, "SELECT JSON_QUERY(js, '$' RETURNING int DEFAULT (SELECT 1) ON ERROR) FROM (VALUES (jsonb '1')) t(js)")
              .starts_with("42804|can only specify a constant, non-aggregate function, or operator expression for DEFAULT|"));
    CHECK(error_of(*db, "SELECT JSON_QUERY(js, '$' RETURNING int DEFAULT b + 1 ON ERROR) FROM (VALUES (jsonb '1', 1)) t(js, b)")
              .starts_with("42804|DEFAULT expression must not contain column references|"));
    CHECK(error_of(*db, "SELECT JSON_QUERY(jsonb 'null', '$xy' PASSING 1 AS xyz)") == "42704|could not find jsonpath variable \"xy\"|||");
}

TEST_CASE("SQL/JSON: JSON_TABLE as PostgreSQL's (J4.3)", "[sql][json]")
{
    if (!jsonb_supported()) SKIP("SQL/JSON needs a newer Logos");
    auto db = Database::open();
    REQUIRE(db);
    // The rows: columns by '|', rows by ';'.
    auto rows = [&](std::string_view q) {
        auto st = db->prepare(q);
        if (!st) {
            FAIL(std::string(q) + ": " + to_string(st.error()));
        }
        std::string out;
        for (size_t n = 0;; n++) {
            auto more = st->step();
            if (!more) {
                FAIL(std::string(q) + ": " + to_string(more.error()));
            }
            if (!*more) break;
            if (n) out += ";";
            for (size_t c = 0; c < st->column_count(); c++) out += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        }
        return out;
    };
    // Columns: FOR ORDINALITY, JSON_VALUE's (a scalar's), JSON_QUERY's (FORMAT JSON, a
    // json type, a wrapper), EXISTS; a column's default path '$."name"'.
    CHECK(rows("SELECT * FROM JSON_TABLE(jsonb '[1, \"2\", {\"aaa\": 3}]', '$[*]' COLUMNS (id FOR ORDINALITY, i int PATH '$', "
               "t text FORMAT JSON PATH '$', aaa int, e bool EXISTS PATH '$.aaa', w jsonb PATH '$' WITH WRAPPER)) jt") ==
          "1|1|1|NULL|f|[1];2|2|\"2\"|NULL|f|[\"2\"];3|NULL|{\"aaa\": 3}|3|t|[{\"aaa\": 3}]");
    // NESTED PATH: an outer join of the parent's row and its nested rows; siblings a
    // UNION; the parent's columns first.
    CHECK(rows("SELECT * FROM JSON_TABLE(jsonb '[{\"a\": 1, \"b\": [1, 2], \"c\": [10]}, {\"a\": 2, \"b\": [], \"c\": []}]', '$[*]' "
               "COLUMNS (n FOR ORDINALITY, NESTED PATH '$.b[*]' COLUMNS (b int PATH '$'), a int PATH '$.a', "
               "NESTED PATH '$.c[*]' AS pc COLUMNS (c_id FOR ORDINALITY, c int PATH '$'))) jt") ==
          "1|1|1|NULL|NULL;1|1|2|NULL|NULL;1|1|NULL|1|10;2|2|NULL|NULL|NULL");
    // Lateral: the context item and PASSING's values of the FROM's items before it,
    // PASSING's values seen by every path.
    CHECK(rows("SELECT x, jt.* FROM generate_series(1, 2) x, JSON_TABLE(jsonb '[1, 2, 3]', '$[*] ? (@ > $x)' PASSING x AS x "
               "COLUMNS (v int PATH '$', d int PATH '$ ? (@ > $x + 1)')) jt") == "1|2|NULL;1|3|3;2|3|NULL");
    CHECK(rows("SELECT * FROM JSON_TABLE(NULL::jsonb, '$' COLUMNS (foo int))").empty());
    CHECK(rows("SELECT * FROM JSON_TABLE(jsonb '\"a\"', '$' COLUMNS (a int PATH 'strict $.a' DEFAULT 1 ON EMPTY DEFAULT 2 ON ERROR)) jt") == "2");
    CHECK(rows("SELECT * FROM JSON_TABLE(jsonb '\"a\"', '$' COLUMNS (a int4 EXISTS PATH '$', b text EXISTS PATH '$.x')) jt") == "1|false");
    // Errors: the top-level ON ERROR, names, the columns' messages naming them.
    CHECK(error_of(*db, "SELECT * FROM JSON_TABLE(jsonb '[]', 'strict $.a' COLUMNS (a int PATH '$') ERROR ON ERROR)") ==
          "2203A|jsonpath member accessor can only be applied to an object|||");
    CHECK(rows("SELECT * FROM JSON_TABLE(jsonb '[]', 'strict $.a' COLUMNS (a int PATH '$') EMPTY ON ERROR)").empty());
    CHECK(error_of(*db, "SELECT * FROM JSON_TABLE(jsonb '[]', '$' COLUMNS (a int PATH '$') NULL ON ERROR)") ==
          "42601|invalid ON ERROR behavior|Only EMPTY [ ARRAY ] or ERROR is allowed in the top-level ON ERROR clause.||");
    CHECK(error_of(*db, "SELECT * FROM JSON_TABLE(jsonb '1', '$.a' AS js2 COLUMNS (js2 int PATH '$'))") ==
          "42712|duplicate JSON_TABLE column or path name: js2|||");
    CHECK(error_of(*db, "SELECT * FROM JSON_TABLE(jsonb '1', '$' COLUMNS (id FOR ORDINALITY, id2 FOR ORDINALITY))") ==
          "42601|only one FOR ORDINALITY column is allowed|||");
    CHECK(error_of(*db, "SELECT * FROM JSON_TABLE(jsonb '1', '$' COLUMNS (a int PATH '$.a' ERROR ON EMPTY)) jt") ==
          "22035|no SQL/JSON item found for specified path of column \"a\"|||");
    CHECK(error_of(*db, "SELECT * FROM JSON_TABLE(jsonb '[1, 2]', '$' COLUMNS (a int PATH '$[*]' ERROR ON ERROR)) jt") ==
          "22034|JSON path expression for column \"a\" must return single scalar item|||");
    CHECK(error_of(*db, "SELECT * FROM JSON_TABLE(jsonb '1', '$' COLUMNS (a int PATH '$' EMPTY ON ERROR)) jt") ==
          "42601|invalid ON ERROR behavior for column \"a\"|Only ERROR, NULL, or DEFAULT expression is allowed in ON ERROR for scalar columns.||");
    CHECK(error_of(*db, "SELECT * FROM JSON_TABLE(jsonb '\"a\"', '$' COLUMNS (a char(3) EXISTS PATH '$.a'))") ==
          "42804|could not coerce ON ERROR expression (FALSE) to the RETURNING type|value too long for type character(3)||");
    CHECK(error_of(*db, "SELECT * FROM JSON_TABLE(jsonb '1', '$' || '.a' COLUMNS (a int))")
              .starts_with("0A000|only string constants are supported in JSON_TABLE path specification|"));
    CHECK(error_of(*db, "SELECT * FROM JSON_TABLE(jsonb '1', '$' COLUMNS (a int)) AS f (a, b)") ==
          "42P10|JSON_TABLE function has 1 columns available but 2 columns specified|||");
    CHECK(error_of(*db, "SELECT JSON_TABLE('[]', '$')").starts_with("42601|syntax error"));
}
