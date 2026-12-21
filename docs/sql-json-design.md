# SQL json and jsonb (J1–J5)

Status: accepted 2026-12-11 (the user: «json своя реализация, jsonb в каноническом порядке
PG, упорядоченная мапа Writ от Logos», «парсер jsonpath в peg + Writ AST»; the details decided
under the standing instruction to choose by PostgreSQL's behaviour). J0, numeric of
PostgreSQL's range, is docs/sql-numeric-design.md (done). F50 of docs/sql-testing-plan.md.

## 1. What PostgreSQL has

- `json` (OID 114, array 199): the text as given, checked to be JSON (RFC 8259 by
  PostgreSQL's lexer, `src/common/jsonapi.c`); operators and functions parse it each time.
  Its keys keep their order and duplicates.
- `jsonb` (OID 3802, array 3807): a decomposed binary form. Objects keep no duplicate key
  (the last wins) and their keys sorted shorter first, then bytewise (`lengthCompareJsonbString`);
  numbers are `numeric`s (their display scale kept: `1.0` stays `1.0`); strings are text
  without `\u0000`. Output `{"a": 1, "b": [1, 2]}`: ", " and ": ".
- An order and a hash on jsonb (btree and hash opclasses): `Object > Array > Boolean > Number >
  String > Null`, with a top-level scalar array (`'1'::jsonb` is stored as a raw scalar) sorted
  as its scalar; arrays by their length first, objects by their number of pairs first, then
  pairwise in stored order (keys length-first, then bytes); numbers numerically (`1.0 = 1`).
- Operators `-> ->> #> #>> @> <@ ? ?| ?& || - #- @? @@`, about 60 functions, aggregates
  (`json_agg`, `jsonb_object_agg`, ...), set-returning ones (`jsonb_each`, `jsonb_array_elements`,
  `jsonb_to_recordset`, ...), casts to and from text, numeric, int, float, bool.
- `jsonpath` (OID 4072): a path language with its own grammar, filters, arithmetic, methods
  (`.size()`, `.type()`, `.double()`, `.keyvalue()`, `.datetime()`, ...), lax and strict modes.
- SQL/JSON (PostgreSQL 16–17): `IS JSON`, `JSON_OBJECT`, `JSON_ARRAY`, `JSON_OBJECTAGG`,
  `JSON_ARRAYAGG`, `JSON()`, `JSON_SCALAR`, `JSON_SERIALIZE`, `JSON_EXISTS`, `JSON_VALUE`,
  `JSON_QUERY`, `JSON_TABLE`.
- GIN indexes on jsonb (`jsonb_ops`, `jsonb_path_ops`) for `@>`, `?`, `@?`, `@@`.

## 2. Decisions

**R1. `json` is text.** A `json` value is its text, checked by a lexer that is PostgreSQL's
(`json_lex`: RFC 8259 tokens; its error messages and DETAILs, 22P02). Nothing is normalized:
output is the input. Functions over `json` parse it (into the same Writ form as jsonb, R2,
keeping its key order and duplicates in an ObjectArray of pairs where that matters).

**R2. `jsonb` is a Writ document's image.** The bytes of a jsonb `Value` (`Value::s`) are a
Writ document image (whole 8-byte words, `writ_image`), its root the JSON value. A value is
read in place (`writ_image_root`, no document made; an image not 8-aligned is copied into a
word buffer, `writ_image_aligned`); a value is made by building a document and taking its
compactified image. A tiny document costs its root word: `'1'::jsonb` is 8 bytes.

| JSON | Writ |
|---|---|
| null | null |
| true, false | bool |
| string | STRING (UTF-8; `\u0000` refused: 22P05, as jsonb's) |
| number | Numeric (Memoria's Writ user datatype, variable size: PostgreSQL's NumericVar) |
| array | ARRAY (ObjectArray) |
| object | ORDMAP with SORTED_PG (OrderedMap, Logos 0.192), built PG_CANONICAL |

- **Numbers are Numeric in Writ** (the user, 2026-12-11: «Добавь Numeric во Writ»): a Writ user
  datatype of Memoria's, of variable size, PostgreSQL's NumericVar (base-10000 digits, weight,
  display scale). Writ's user datatypes take any size; Logos is asked to describe a type
  whose values differ in size (a value's length, its hash by value: `1.0` and `1.00` are equal).
  One form for every number, its display scale kept; converted to and from the SQL engine's
  `Numeric` (docs/sql-numeric-design.md: the same digits) without text.
- **The ordered map and Numeric are required.** `LOGOS_WRIT_ORDERED_MAP` (Logos 0.192) and
  variable-size user datatypes are probed; without them `jsonb` is refused (0A000, "jsonb needs a
  newer Logos"); `json` stays. Memoria's minimum Logos is not raised (AGENTS.md).

**R3. Order and hash.** `compare_jsonb` is PostgreSQL's `compareJsonbContainers` (section 1),
with strings compared bytewise (the engine's collation is C). `hash_jsonb` agrees with it
(a number hashes as its numeric, so `1.0` and `1` hash equal). Equality is `compare == 0`.

**R4. Text.** Input is PostgreSQL's (`jsonb_in`: the json lexer, then duplicate keys dropped,
the last kept, keys sorted); output is `JsonbToCString`'s (", ", ": ", strings escaped as
`escape_json`: `\" \\ \b \f \n \r \t`, other controls `\u00XX`). Numbers print as numeric's
text.

**R5. Storage.** A jsonb is a string-like value: dense rows, intermediate rows, arrays and
moved-out large values as `bytea` (its bytes are an image's). Index keys: R3's order as
ordered bytes (docs/sql-gin-design.md, G1, J5.1). Sorts, DISTINCT, GROUP BY and joins use `compare_jsonb` /
`hash_jsonb` (no key).

**R6. The wire.** Text format is R4's text. Binary: jsonb is a version byte (1) and the text;
json is the text. OIDs 114, 199, 3802, 3807 (and 4072, 4073 for jsonpath, J3) in the catalog
and `pg_type`.

**R7. jsonpath's parser is a peg_gen grammar producing a Writ TOM AST** (the user's), as the
SQL and Datalog grammars: `dsl-engine/sql/grammars/jsonpath.peg`; a jsonpath value is its
AST's image; the evaluator walks the AST over a jsonb's Writ value.

## 3. Laws (tests/unit/sql_json_test.cpp)

1. `jsonb_out(jsonb_in(t))` is PostgreSQL's text for every `t` of the corpus (and
   `jsonb_in(jsonb_out(x)) == x` byte for byte: the image is canonical for a text).
2. `json_out(json_in(t)) == t`.
3. `compare_jsonb` is a total order, PostgreSQL's (pairs from the corpus checked against the
   oracle); `compare_jsonb(a, b) == 0` implies `hash_jsonb(a) == hash_jsonb(b)`.
4. Round trips through dense rows, intermediate rows, arrays, moved-out values, the wire (text
   and binary), each client of the values matrix.
5. Every image a jsonb `Value` holds passes `writ_check_image` with SORTED_PG objects.
6. The functions and operators are PostgreSQL's: `json.sql`, `jsonb.sql`, `jsonpath.sql`,
   `jsonb_jsonpath.sql`, `sqljson*.sql` of PostgreSQL 19's regression files through pgdiff.

## 4. Stages

- **J1** the types: `json` and `jsonb` input, output, casts (text, numeric, int, float, bool
  both ways as PostgreSQL's), order, hash, storage (R5), the wire and the catalog (R6), the
  bindings and the values matrix (F50's json and jsonb lines); laws 1–5.
- **J2** operators and functions: `-> ->> #> #>> @> <@ ? ?| ?& || - #-`, the constructors
  (`to_jsonb`, `jsonb_build_object`, `row_to_json`, ...), the aggregates, the set-returning
  functions, `jsonb_set` / `jsonb_insert` / `jsonb_strip_nulls` / `jsonb_pretty`, json's
  counterparts; law 6 for `json.sql` and `jsonb.sql`.
- **J3** `jsonpath` (R7): the type, `@?`, `@@`, `jsonb_path_*`; law 6 for the path files.
  - **J3.1** the type: `grammars/jsonpath.peg` (PostgreSQL's jsonpath_gram.y and jsonpath_scan.l:
    keywords case-sensitive and names too after `.`, `$name` / `$"name"` variables, numbers with
    underscores and 0x/0o/0b, `/* */` comments, a number followed by a name character an error);
    the reader (jsonpath.cpp) lowers the parse to the value: a Writ document whose root is the
    mode (lax or strict) and the expression, a node an ObjectArray `[code, operands...]`, strings
    decoded (escapes `\b \f \n \r \t \v \xNN \uNNNN \u{N...}`), numbers the Numeric user datatype.
    Output is PostgreSQL's printJsonPathItem (its priorities and parentheses, keys quoted). OIDs
    4072/4073; jsonpath has no order. Law 6 for `jsonpath.sql`.
  - **J3.2** execution: jsonpath_exec.c's executeItem over a jsonb's Writ value in place (lax
    mode's automatic wrapping and unwrapping, strict mode's errors, `silent`, `vars`), the methods
    (`.type() .size() .double() .ceiling() .floor() .abs() .keyvalue() .bigint() .boolean() .decimal()
    .integer() .number() .string()`, the string methods), filters, `like_regex`, `starts with`,
    `exists`, `is unknown`, `last`, slices, `.**{m to n}`; `@?`, `@@`, `jsonb_path_exists / _match /
    _query / _query_array / _query_first` (and `_tz`). Law 6 for `jsonb_jsonpath.sql`.
  - **J3.3** the datetime methods (`.datetime(template)`, `.date()`, `.time()`, `.timestamp_tz()`, ...):
    they need to_timestamp's templates first: formatting.c's DCH part (lib/formatting.cpp: parse_format,
    DCH_to_char, DCH_from_char, do_to_timestamp, parse_datetime) and with it `to_char` of the temporal
    types, `to_timestamp(text, text)`, `to_date`; the number part (`to_number`, `to_char` of numbers) is
    F31's. The `_tz` functions and to_char / to_timestamp need the session's zone: TimeZone parsed as
    check_timezone does (memoria/sql/timezone.hpp: the tz database's zones by std::chrono, an offset of
    hours or of an interval, a POSIX zone's standard part), PostgreSQL's DetermineTimeZoneOffset, its
    Default abbreviations (lib/tz_abbrevs.inc, generated from tznames/Default) for the TZ field. A
    datetime item is a string of the run's document (its JSON text, JsonEncodeDateTime's) with its
    value kept aside by its address: no new kind of Writ value. Not here: timestamptz shown and read in
    the session's zone (still UTC, msql-design M4): a stage of its own (TZ), with timetz as a SQL type.
- **J4** SQL/JSON: `IS JSON`, the constructors, `JSON_EXISTS` / `JSON_VALUE` / `JSON_QUERY`,
  `JSON_TABLE`; law 6 for `sqljson*.sql`.
  - **J4.1** the constructors and `IS JSON` (`sqljson.sql`). The grammar's forms (gram.y's
    json_* rules) are one node, JSON_CTOR (the form's keyword, its arguments with their
    `FORMAT JSON [ENCODING e]`, `NULL | ABSENT ON NULL`, `WITH | WITHOUT UNIQUE [KEYS]`,
    `RETURNING t [FORMAT JSON ...]`), lowered to ast::EK::json_ctor with an ast::JsonClause; the
    keywords are names too (PostgreSQL's col_name_keyword and unreserved ones), so `json_object(text[])`
    and a column `value` stay. The binder makes them what parse_expr.c's transformJson* make: the
    aggregates `json[b]_agg[_strict]`, `json[b]_object_agg[_unique][_strict]` (JSON_ARRAYAGG's default
    ABSENT ON NULL, JSON_OBJECTAGG's NULL ON NULL); `JSON_ARRAY(query)` the subquery's
    JSON_ARRAYAGG, `'[]'` when it has no rows; JSON_OBJECT and JSON_ARRAY json_build_object_worker's
    and json_build_array_worker's semantics (JsonFn::sql_object, sql_array: absent_on_null,
    unique_keys; a skipped key still checked for uniqueness); `JSON(x)` json_in with the uniqueness
    check; `JSON_SCALAR(x)` to_json of a scalar; `JSON_SERIALIZE` the text. A value with FORMAT JSON
    is its text parsed (a string type or bytea; else 42804 as PostgreSQL's); RETURNING a string type,
    bytea (UTF8 only) or json/jsonb, coerced as a cast. `IS [NOT] JSON [VALUE | SCALAR | ARRAY |
    OBJECT] [WITH UNIQUE KEYS]`: of text, bytea, json, jsonb (JsonIsPredicate's).
  - **J4.2** `JSON_EXISTS`, `JSON_VALUE`, `JSON_QUERY` (`sqljson_queryfuncs.sql`) over J3's
    executor: `PASSING`, `RETURNING`, wrappers, quotes, `ON EMPTY` / `ON ERROR`.
  - **J4.3** `JSON_TABLE` (`sqljson_jsontable.sql`): a function in FROM, its columns and NESTED
    PATHs a plan of J4.2's calls.
- **J5** jsonb in keys and indexes: R3's key encoding, then containment indexes (GIN's
  operators over Memoria's containers: a design of its own).

## 5. Progress

- **J1 done** 2026-12-11: `json` (R1), `jsonb` (R2–R6), laws 1–5 in tests/unit/sql_json_test.cpp; the values
  matrix's json and jsonb lines (F50) the same as PostgreSQL's for every client. Errors carry PostgreSQL's
  HINT and CONTEXT (msqld's ErrorResponse 'H' and 'W', msql's output). Numbers are the variable-size Writ
  user datatype `memoria::sql::Numeric` (numeric.hpp, NumericWritHeader); Memoria's user datatype
  callbacks take the value's length (writ_udt in writ_datatypes.hpp adapts them to an older Logos).
  Not yet: jsonb in keys and indexes (J5); an image is checked at each read in place (its cost: J2's
  measurements).
- **J2.1 done** 2026-12-11: the accessors and jsonb's operators: `->` `->>` `#>` `#>>` of json and jsonb,
  jsonb's `@>` `<@` `?` `?|` `?&` `||` `-` `#-` and subscripts (reading only), their functions
  (`jsonb_extract_path`, `jsonb_typeof`, `jsonb_array_length`, ...), the set-returning `json(b)_each(_text)`,
  `_object_keys`, `_array_elements(_text)` in the select list and in FROM (json_ops.cpp, Fn::json_fn). json is
  parsed into a tree of slices of its text (a result is its text as written); jsonb is read in place, a result
  a new image (jsonb_writ.hpp's Writer). `?|` and `?&` are `?` and `|` or `&` in the grammar, so that a
  parameter's `? || x` stays one. pgdiff: json.sql 58 → 176 of 475 equal, jsonb.sql 174 → 545 of 1121.
- **J2.2–J2.3 done** 2026-12-11: `jsonb_set`, `_set_lax`, `_insert`, `jsonb_delete`, `json(b)_strip_nulls`,
  `jsonb_pretty` (PostgreSQL's setPath with its operations); `to_json(b)`, `row_to_json`, `array_to_json`,
  `json(b)_build_object`, `_build_array`, `json(b)_object`, `json(b)_agg(_strict)`,
  `json(b)_object_agg(_strict, _unique)` (datum_to_json's texts; jsonb's parsed from them). With them: a FROM
  item's name as its row (PostgreSQL's whole-row reference), `$$...$$` strings, PostgreSQL 19's DETAIL of a
  function not found. pgdiff: json.sql 239 of 475 equal, jsonb.sql 687 of 1121. Not yet: J2.4 (CREATE TYPE
  composites and domains, `json(b)_populate_record(set)`, `json(b)_to_record(set)` with column definition
  lists), VARIADIC and named arguments, subscript assignment in UPDATE, json_object_agg as a window function,
  `$tag$` strings, text search over json.
- **J3.1 done** 2026-12-11: the `jsonpath` type (OIDs 4072/4073, input proc 4001): `grammars/jsonpath.peg`,
  read into a Writ document of `[code, operands...]` nodes (lib/jsonpath.hpp: PostgreSQL's item types, a
  `seq` node for its `next` chain; strings decoded, numbers the Numeric user datatype); output by
  printJsonPathItem's rules. Keywords in any case but `null`, `true`, `false` (checkKeyword's). Errors as
  PostgreSQL's: where the parse fails, jsonpath_scan.l is followed token by token to there (lib/jsonpath.cpp's
  `lex`), so the scanner's errors (junk after a number, escapes, surrogates, unterminated strings and
  comments) come first and a syntax error names flex's yytext (`"` for a string, the end for a name ended by
  a special); a predicate where an expression stands (and back) is the parser's error after it; `@` outside
  a filter and `last` outside a subscript after the parse; like_regex's pattern compiled at input (2201B with
  pg_regerror's texts, for `~` too). With it: `pg_input_is_valid`, `pg_input_error_info` (the type named by a
  constant, as parseTypeString's) and any function in FROM (a scalar one as a row, a composite's fields as
  columns). pgdiff: jsonpath.sql 259 of 259 equal; json.sql 242, jsonb.sql 693.
- **J3.2 done** 2026-12-11: execution (lib/jsonpath_exec.cpp), jsonpath_exec.c function by function: an
  item is a Writ value of the target's, the vars' or the run's own document (the numbers, strings and
  keyvalue()'s objects the path makes), read in place; RETURN_ERROR's errors the statement's unless `silent`.
  keyvalue()'s `id` is PostgreSQL's: the container's byte offset in binary jsonb (convertJsonbValue's layout
  replayed over the Writ value: JEntries, keys, 4-aligned numerics by make_result's size) plus 10^10 times
  its base object's number. like_regex runs as `~` does (ECMAScript). `jsonb_path_exists / _match / _query /
  _query_array / _query_first` and `_tz` (the same until J3.3), `jsonb_path_query` in FROM and in the select
  list, `@?` and `@@` (silent, no vars). The SQL around them: named arguments (`name => x`, `name := x`,
  parse_func.c's checks, the defaults of PostgreSQL's catalog) and `VARIADIC`; `SET LOCAL` (until the
  transaction's end; outside one a 25P01 warning); `SET TIME ZONE`; `WITH ORDINALITY` for any function in
  FROM (row_number over the function's rows); a one-column function's column named by its alias. pgdiff:
  jsonb_jsonpath.sql 641 of 918 equal, the rest the datetime methods (J3.3) and `SHOW timezone` of an offset
  zone (PostgreSQL's `<+10>-10`); jsonb.sql 776 of 1121.
- **J3.3 done** 2026-12-11: the datetime methods (jsonpath_exec.c's executeDateTimeMethod, compareDatetime,
  checkTimezoneIsUsedForCast; the precision's warnings, the statement's notices), lib/formatting.cpp
  (`to_char` of timestamp, timestamptz, interval, date and time; `to_timestamp(text, text)`, `to_date`),
  memoria/sql/timezone.hpp (SET TIME ZONE checked, SHOW's name PostgreSQL's: `<+10>-10`, `+02:00`,
  `America/New_York`; `SHOW TIME ZONE`, `RESET TIME ZONE`). A one-column function's column is its alias
  only without OUT parameters (`jsonb_path_query`'s; `json_array_elements`' is `value`), its whole-row
  reference its value (J3.2 named both by the alias). pgdiff: jsonb_jsonpath.sql 915 of 918 equal (the rest
  `SET datestyle = 'German'`: DateStyle's other styles are V-list work); jsonb.sql 777, json.sql 243.
- **J4.1 done** 2026-12-11: the constructors and IS JSON (JSON_CTOR, IS_JSON in sql.peg; ast::JsonClause;
  Binder::json_ctor, is_json; JsonFn::sql_object, sql_array, parse, is_json, to_bytes, from_bytes). The
  aggregates are PostgreSQL's own (`json[b]_agg[_strict]`, `json[b]_object_agg[_unique][_strict]`, a NULL's
  key still checked by the _unique_strict ones; jsonb's error names no key); `JSON_ARRAY(query)` is
  transformJsonArrayQueryConstructor's rewrite. `FORMAT JSON` after a select item is not its alias (gram.y's
  FORMAT_LA). pgdiff: sqljson.sql 192 of 281 equal (9 before). Open: JSON_OBJECTAGG as a window function
  (json_object_agg is not one yet); `JSON()`, `JSON_SCALAR()` without an argument a syntax error;
  `JSON_ARRAY(query RETURNING varchar(1))`'s `'[]'` not checked against the length; `SELECT FROM`;
  the views' text (`\sv`, pg_get_viewdef); domains and CREATE TYPE.
- **J4.2 done** 2026-12-11: JSON_EXISTS, JSON_VALUE, JSON_QUERY (JSON_FUNC, JSON_BEHAVIOR in sql.peg;
  Binder::json_func, transformJsonFuncExpr's checks and messages; BK::json_expr with JsonExprSpec, its
  DEFAULTs evaluated only when taken; json_expr_run, json_expr_coerce in json_ops). Semantics are
  ExecEvalJsonExprPath's: errors of the path soft unless ERROR ON ERROR, ERROR ON EMPTY always raised,
  a missing variable always an error; JSON_VALUE's item the RETURNING type's input (a boolean `t`/`f`,
  a datetime its SQL type's value); JSON_QUERY's wrappers, KEEP/OMIT QUOTES, arrays populated from a JSON
  array, EMPTY ARRAY/OBJECT and jsonb DEFAULTs coerced at run time ("could not coerce ... to the
  RETURNING type"). PASSING's datetimes are datetime items (jsonpath::Env::datetime_vars), other values
  their JSON. pgdiff: sqljson_queryfuncs.sql 219 of 381 equal (6 before). Open: bit, point, int4range,
  timetz, domains and composite RETURNING types; CREATE INDEX on an expression (and its immutability
  check); pg_get_expr / check_clause's text of the functions; set-returning DEFAULT's message;
  `random()`.
- **J4.3 done** 2026-12-11: JSON_TABLE (JSON_TABLE, JSON_TABLE_COL in sql.peg; ast::JsonTable; Binder::
  json_table, transformJsonTable's checks: the top-level ON ERROR, a string constant's path, distinct
  column and path names, one FOR ORDINALITY a level). A function in FROM, LATERAL as PostgreSQL's: a
  project_set over one row, a SrfCall a column sharing the rows (SrfCall::jtable). The columns are J4.2's
  BK::json_expr over the row [the item, PASSING's values] (JSON_VALUE's, JSON_QUERY's for json, jsonb,
  arrays, a wrapper or quotes, FORMAT JSON; EXISTS'), their messages naming the column; the rows
  json_table_rows' port of JsonTablePlanState (a NESTED plan an outer join, siblings a UNION, the
  parent's columns first). JSON_EXISTS' RETURNING other than boolean, int4 or a string: the input of
  "true"/"false" (int2's an error ON ERROR's coercion reports). pgdiff: sqljson_jsontable.sql 100 of 145
  equal (6 before). Open: domains, composite types, bit; EXPLAIN's and `\sv`'s text of JSON_TABLE;
  `SELECT JSON_TABLE(` reports its error at the first argument (PostgreSQL's at "(").

## 6. Costs

A jsonb read in place makes no document; an operator's result (a sub-value, `->`) is a new
image (a copy of the sub-tree). Stated per stage with instruction counts from `sql_bench`'s
json queries (build/release, callgrind), as docs/packed-performance.md asks.
