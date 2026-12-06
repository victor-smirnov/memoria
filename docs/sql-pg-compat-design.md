# What PostgreSQL's drivers read: arrays, records, the catalog

Status: accepted 2026-12-05 (decided under the standing instruction to choose by
recommendation; docs/msql-design.md, M-e). Stages P-a..P-e below.

The stock drivers (docs/msql-design.md, M7) run their own SQL against the server:
pgjdbc's `DatabaseMetaData` (getTables, getColumns, getPrimaryKeys, getIndexInfo,
getImportedKeys, getTypeInfo, getUDTs, ...), psycopg's and node-postgres's lists bound as
arrays (`WHERE id = ANY($1)`), psql's `\d`. The queries are PostgreSQL's dialect over
PostgreSQL's catalog, and they are fixed text in the drivers. Captured from pgjdbc 42.7.15
against PostgreSQL 19 (`log_statement = all`), they need:

| need | where |
|---|---|
| `OPERATOR(pg_catalog.~~)` and the other operators so spelled | every query |
| `~~`, `!~~`, `~`, `!~`, `&` on integers | getTables, getSchemas, getIndexInfo |
| arrays: `conkey int2[]`, `indkey`, `current_schemas(true)[1]`, `x[i]`, `ARRAY[...]::oid[]`, `= ANY (array)` | getSchemas, getPrimaryKeys, getImportedKeys, getIndexInfo, getColumns |
| a set-returning function in the select list, twice in lockstep: `information_schema._pg_expandarray(con.conkey)` | getPrimaryKeys, getIndexInfo, getBestRowIdentifier |
| a record's field: `(information_schema._pg_expandarray(k)).n`, `(i.keys).x` | the same |
| types `oid`, `name`, `regclass`, `regproc`: `'pg_class'::regclass`, `'pg_catalog.array_in'::regproc` | getTables, the type cache |
| `current_database()`, `current_catalog`, `pg_get_expr`, `pg_get_indexdef`, `obj_description`, `pg_type_is_visible` | most |
| relations `pg_type`, `pg_constraint`, `pg_index`, `pg_am`, `pg_attrdef`, `pg_description`, `pg_database`, `pg_settings`, `pg_proc`, `pg_roles`; more columns of `pg_class` and `pg_attribute` | all |

The rule is PostgreSQL's: each of these is had as PostgreSQL has it (names, OIDs, results),
so the drivers' text runs unchanged, and the test is the driver's result against both
servers compared (P-e).

## P1. Arrays

**Type.** `T[]` (and `T ARRAY`) of every scalar type of the engine: one dimension, lower
bound 1. `SqlType` gains `elem`: `{id: array, elem: T, mod: T's mod}`. The name is
PostgreSQL's (`integer[]`, `character varying(10)[]`); the OID PostgreSQL's array type's
(`_bool` 1000, `_bytea` 1001, `_int2` 1005, `_int4` 1007, `_text` 1009, `_bpchar` 1014,
`_varchar` 1015, `_int8` 1016, `_float4` 1021, `_float8` 1022, `_oid` 1028, `_name` 1003,
`_date` 1182, `_time` 1183, `_timestamp` 1115, `_timestamptz` 1185, `_interval` 1187,
`_numeric` 1231). Several dimensions (`'{{1,2},{3,4}}'`) are an error in the user's terms
(0A000, "Memoria SQL's arrays have one dimension"). A table's array column
(since 2026-12-06, docs/sql-testing-plan.md F10) keeps the value's bytes as a string's in the
row; ORDER BY sorts it by `compare_arrays`. Not yet: a key or an index over an array column
(0A000 at CREATE TABLE / CREATE INDEX: an index key's bytes would order arrays by their
encoding, not as PostgreSQL's).

**Value.** `Value::s` holds the array's bytes, read in place:

    [u8 the element's TypeId][u32 n] then n elements: [u8 0 (null) | 1] and, when not
    null, the element's bytes: boolean 1 byte; integers, oid, dates, times, timestamps,
    floats 8 bytes (the int64 / double); numeric 20 (the 128-bit coefficient, the
    32-bit scale); interval 16; strings and bytea [u32 length][bytes]

(little-endian, unaligned: self-describing, so a value carries its element type where a
`Value`'s `TypeId` alone says only "array").

`ArrayView` reads them: `size()`, `operator[](i)` (a `Value`, strings as views into the
bytes), iteration; `ArrayBuilder` writes them. An array is made where a statement runs
(the `TextPool`).

**Order and equality** are PostgreSQL's `array_cmp`: element by element (NULL elements
after every value, equal to each other), then the shorter first. `hash` agrees with `=`.

**Text form** (`array_out` / `array_in`): `{1,2,NULL}`; an element quoted when empty, when
`NULL` in any case, or when it has `{`, `}`, `,`, `"`, `\` or white space (`"a b"`, `\"`
and `\\` escaped); input takes PostgreSQL's quoting and white space, `NULL` unquoted a
null.

**Binary form** (`array_send` / `array_recv`, msqld): ndim (0 for an empty array, else 1),
has-nulls flag, element OID, then for one dimension its length and lower bound 1, then
each element as a length (-1 null) and the element's binary form.

**Syntax and functions** (PostgreSQL's):

- `ARRAY[e, ...]` (the elements' common type; `ARRAY[]` needs a cast),
  `ARRAY(subquery)` (one column);
- `'{...}'::T[]`, `CAST(x AS T[])`, an array cast element by element;
- `a[i]` (NULL out of range), `a[i:j]`, `a[:j]`, `a[i:]`;
- `x op ANY (array)`, `x op ALL (array)`, `SOME` as `ANY` (PostgreSQL's NULL logic: a
  NULL element or `x` gives NULL unless an element decides);
- `a || b`, `a || e`, `e || a`; `=`, `<>`, `<`, `<=`, `>`, `>=`; `@>`, `<@`, `&&`;
- `array_length(a, 1)`, `cardinality(a)`, `array_lower`, `array_upper`, `array_ndims`,
  `array_position`, `array_append`, `array_prepend`, `array_cat`, `array_to_string`,
  `string_to_array`, `unnest(a)` (in FROM and in the select list, P3), `array_agg(x)`.

**Laws** (tests/unit/sql_array_test.cpp): built then read gives the elements, NULLs
included, for every element type; `array_in(array_out(a)) = a`; binary send then receive
gives `a`; `compare` is a total order and is `array_cmp`; `hash(a) = hash(b)` when
`a = b`; `x op ANY(a)` is `x op e1 OR ... OR x op en` (false for none) and `x op ALL(a)`
the AND (true for none), under SQL's three-valued logic.

## P2. Records

`ROW(a, b)` and a set-returning function's composite result are values of type `record`
(OID 2249): `SqlType{id: record}` with its fields' names and types kept in the bound
expression (not in `SqlType`: a record is not a column type of a table in this stage).
The value's bytes are the fields' as P1's elements (`[u32 n]` then each field null or not
and its bytes). `(e).name` selects a field (42703 "column "name" not found in data type
record" when there is none); `(e).*` is not in this stage. Text form PostgreSQL's
`record_out`: `(1,"a b",)`. Comparison is field by field (the existing `ROW(...) = ROW(...)`
keeps its meaning).

## P3. Set-returning functions in the select list

PostgreSQL 10's rule (ProjectSet): each set-returning function in the select list (not
nested in another, not in a CASE or an aggregate's argument: 0A000 as PostgreSQL) runs
for each input row; the row is repeated as many times as the longest result, the shorter
padded with NULL; a function's empty result for a row gives no row when every function's
result is empty. `generate_series`, `unnest` and `information_schema._pg_expandarray`
(record `(x, n)`: the element and its position) are the functions. The plan node is
`project_set` between the scan and the projection; ORDER BY, DISTINCT and LIMIT apply to
its rows.

## P4. Operators and OID types

- `OPERATOR(op)` and `OPERATOR(schema.op)` in binary and prefix positions: the operator
  `op` (the schema `pg_catalog` or none; another schema 42883 operator does not exist),
  binding as PostgreSQL's "any other operator" (other_expr) whatever `op` is.
- `~~`, `!~~`, `~~*`, `!~~*`: LIKE, NOT LIKE, ILIKE, NOT ILIKE.
- Integers: `&`, `|`, `#`, `~` (prefix), `<<`, `>>`.
- `oid` (OID 26): an unsigned 32-bit number held as int8; casts with the integers and
  text. `name` (19): text of at most 63 bytes. `regclass` (2205), `regproc` (24),
  `regtype` (2206), `regnamespace` (4089): an `oid` whose text is a name — the cast from
  text looks the name up (a relation on the search path or schema-qualified, a function
  of `pg_proc`, a type of `pg_type`; 42P01 / 42883 / 42704 when it is not there), the
  text form gives the name back; a number casts as is.
- Functions: `current_database()`, `current_catalog`, `current_schema()`,
  `current_schemas(bool)` (`name[]`), `current_user`/`session_user`,
  `pg_get_expr(text, oid)`, `pg_get_indexdef(oid[, column, pretty])`,
  `pg_get_constraintdef(oid)`, `obj_description(oid[, catalog])`,
  `col_description(oid, int)` (NULL: the engine keeps no comments), `format_type(oid,
  typmod)`, `pg_type_is_visible`, `pg_table_is_visible`, `has_table_privilege(...)`
  (true), `version()`, `pg_typeof(any)` (regtype), `current_setting(text[, bool])`,
  `set_config(text, text, bool)` (asyncpg's introspection turns `jit` off with them).

**OIDs** (decided 2026-12-05, on the user's questions). SQL's `oid` is PostgreSQL's:
unsigned 32 bits (`Value::i` holds it zero-extended). It cannot be wider: the protocol
carries type OIDs in 32 bits (RowDescription, ParameterDescription, Parse, the binary
forms of arrays and records), and a value of type `oid` or a reg type is 4 bytes in
binary, which the drivers decode as a uint32 (pgjdbc's `int`, asyncpg's uint32). Type
OIDs are the engine's own and few; a column's table OID in RowDescription may be 0. What
32 bits limit is the OIDs of the catalog's objects as values (`pg_class.oid`, regclass).

So an object's identity and its OID are two things, as in PostgreSQL:

- its RID (64 bits, monotone, never reused: T7) stays the catalog's key;
- its OID is a 32-bit name given when it is made: a counter from 16384 (PostgreSQL's
  FirstNormalObjectId) that wraps around and skips the OIDs in use (PostgreSQL's
  GetNewOidWithIndex), kept in the object's document and indexed. It is unique among the
  live objects; the limit is 2^32 - 16384 objects alive at once, not made in a
  database's life (temporary tables made per session do not exhaust it);
- the system's objects take fixed OIDs below 16384, PostgreSQL's where it has one
  (pg_catalog 11, public 2200, pg_class 1259, ...); the attached relations a table of them;
- a unique key (a clustered table's primary key too) gets an object of its own, so
  that `pg_index`, `pg_constraint` and regclass number it as PostgreSQL does.

P-d made it so; see "P-d as built" for where it differs.

## P5. The catalog's relations

PostgreSQL's columns that drivers read, with PostgreSQL's meanings (an OID is the
engine's object's, a system object's PostgreSQL's):

| relation | rows |
|---|---|
| `pg_type` | the engine's scalar types and their arrays (PostgreSQL's OIDs, `typname`, `typlen`, `typtype` 'b', `typcategory`, `typelem`, `typarray`, `typinput` regproc, `typbasetype` 0, `typtypmod` -1, `typnotnull` false, `typrelid` 0, `typnamespace` pg_catalog); `oid`, `name`, the reg types, `record`, `unknown`; a composite row (`typtype` 'c', `typrelid` the relation) of each table and view, as PostgreSQL has |
| `pg_class` | more columns: `relam` (2 heap for a table, 403 btree for an index), `reltuples` (-1), `relpages` (0), `relowner`, `relacl` NULL, `relhasindex`, `relpersistence` 'p', `reltype` (its composite type), `relispartition` false |
| `pg_attribute` | more columns: `atttypid`, `atttypmod`, `attlen`, `attisdropped` false, `attidentity` '', `attgenerated` '', `atthasdef`, `attndims`, `attcollation` |
| `pg_index` | an index each: `indexrelid`, `indrelid`, `indnatts`, `indisunique`, `indisprimary`, `indisclustered` false, `indisvalid` true, `indkey` int2[] (PostgreSQL's int2vector shown as int2[]: its text and its elements are the same), `indoption` int2[] (a DESC column 1, as PostgreSQL), `indpred` NULL, `indexprs` NULL |
| `pg_constraint` | a primary key, a UNIQUE and a CHECK constraint each (`contype` p, u, c; `conkey` int2[], `conindid`, `conrelid`, `connamespace`, `condeferrable` false, `condeferred` false, `convalidated` true; `confrelid` 0, `confkey` NULL: no foreign keys in the engine) |
| `pg_attrdef` | a column default each: `adrelid`, `adnum`, `adbin` (the expression's text: `pg_get_expr` gives it back) |
| `pg_am` | `heap` 2, `btree` 403, `hash` 405 |
| `pg_description` | none (`objoid`, `classoid`, `objsubid`, `description`) |
| `pg_database` | the database: `datname` (the file's name without its extension; `memory` in memory), `datallowconn` true, `encoding` 6, `datcollate` C |
| `pg_settings` | the settings (docs/msql-design.md, settings.cpp): `name`, `setting`, `unit`, `category`, `short_desc`, `context`, `vartype`; and PostgreSQL's fixed limits drivers ask: `max_index_keys` 32, `max_identifier_length` 63, `block_size` 8192 |
| `pg_proc` | the type input functions `pg_type.typinput` names (PostgreSQL's OIDs and names: `array_in` 750, `int4in` 42, ...), `prokind` 'f' |
| `pg_roles`, `pg_user` | the session's user, superuser |
| `information_schema.table_constraints`, `key_column_usage` | PostgreSQL's rows of the constraints above |

## P6. Stages

| stage | what | done when |
|---|---|---|
| P-a | arrays (P1) | the laws; psycopg's and node-postgres's `= ANY(list)`, pgjdbc's `createArrayOf` in the drivers' tests |
| P-b | operators, OID types, functions (P4) | unit tests; the captured queries parse and bind |
| P-c | records, set-returning functions in the select list (P2, P3) | unit tests; `SELECT generate_series(1, 3)`, `_pg_expandarray` |
| P-d | the catalog (P5) | the captured queries run; asyncpg's lists (asyncpg reads an array type's element from `pg_type` with a recursive query before it binds one) |
| P-e | pgjdbc's `DatabaseMetaData` | the driver's results on one schema the same from PostgreSQL and from msqld (OIDs aside) |

## P-a as built (2026-12-05)

- `include/memoria/sql/array.hpp`, `lib/array.cpp`: `ArrayView`, `ArrayBuilder`,
  `format_array` / `parse_array`, `compare_arrays`, `hash_array`, `cast_array`, the OIDs.
  `record.hpp` / `record.cpp`: the record's bytes (`[u32 n]`, then each field's
  `[u8 TypeId]` and the element encoding above), its output and order, for P-c.
- `SqlType` is `{id, elem, mod}`, 8 bytes, with a constructor keeping the positional
  `{id, mod, elem}` of the code before; at 12 bytes (`elem` after `mod`) sql_bench's
  scans and groups paid 1–2 instructions a row for it.
- The grammar: `T[]`, `T ARRAY`, `pg_catalog.T`, `ARRAY[...]`, `ARRAY(query)`, `a[i]`,
  `a[i:j]` (either bound may be left out), `op ANY|SOME|ALL (array)`, `@>`, `<@`, `&&`.
  `x op ANY (subquery)` keeps its meaning: the right side is a query.
- The binder: `BK::any_array`, `BK::array_sub` (`ARRAY(query)`, run once per outer row
  as a scalar subquery is), the functions of P1 and `array_agg` (NULLs kept). `unnest`
  in FROM is `PK::range` with `unnest` set: a FROM's earlier items are visible to it.
  JIT leaves every array expression to the interpreter (its `native` check knows none).
- `oid` and `name` (P4) came with it: `oid` is an integer in rows, dense rows, keys and
  the Writ cells; casts with the integers both ways, assignment included.
- msqld: arrays, `oid` and `name` in binary both ways (`array_send` / `array_recv`; an
  element received as another type is cast to the array's, as asyncpg sends `int4` for
  `int8[]` lists), result and parameter OIDs from the full `SqlType`.
- Costs (callgrind, `build/release`, `sql_bench 20000 Q`, instructions in `q_run`):

  | query | before | after | |
  |---|---|---|---|
  | scan | 26,604,612 | 26,644,385 | +0.15% |
  | group | 42,218,695 | 42,353,275 | +0.32% |
  | sort | 63,789,865 | 63,778,481 | -0.02% |
  | rows | 39,324,830 | 39,340,243 | +0.04% |
  | point | 48,892 | 49,240 | +0.71% (a constant: the binder's larger dispatch) |

  `accumulate`'s step pays ~3 instructions (a longer function); array_agg's own step is
  out of line (`array_agg_push`).
- Not as planned: asyncpg's lists moved to P-d. asyncpg binds an array only after reading
  its element type from `pg_type` with a recursive query (and, when that fails, retries
  with `current_setting('jit')` / `set_config`, P4). `pg_typeof` is P-b's (regtype).
- Found on the way: msqld kept an extended batch's ErrorResponse until Sync; a client
  that sends Flush after Parse (asyncpg's prepare) waited forever. It goes out at once
  now, as PostgreSQL's (tests/msqld/msqld_test.py).

## P-b as built (2026-12-05)

- The grammar: `OPERATOR([schema.]op)` as "any other operator" (binary and prefix),
  `~~ !~~ ~~* !~~*` (LIKE and ILIKE), `& | # << >>` and prefix `~`, `schema.f(...)`
  (`pg_catalog.` dropped; another schema kept in the name: 3F000 for a schema that is
  not there, else 42883). `current_catalog`, `current_schema`, `current_user`,
  `session_user`, `current_role`, `user` unquoted are calls.
- The session: `Ctx::session` (`Session`: show, set) reads and writes the settings where
  a statement runs: `current_setting(name[, missing_ok])`, `set_config(name, value,
  is_local)` (is_local's undoing at the transaction's end is not had: as SET).
  `current_database()` is the file's name without its extension, `memory` in memory.
- Reg types: `regclass`, `regproc`, `regtype`, `regnamespace` (OIDs 2205, 24, 2206,
  4089; arrays 2210, 1008, 2211, 4090). A value's bytes are the OID's 4 then the name;
  a cast to one (`Fn::reg_in`) looks the name or the OID up where the statement runs.
  regproc knows the types' input functions (`pg_procs()`, PostgreSQL's OIDs), the table
  P-d's `pg_proc` and `pg_type.typinput` read. A reg type is refused as a table's column.
- Functions: `format_type`, `pg_typeof` (a constant), `pg_get_expr` (its text),
  `pg_get_indexdef`, `pg_table_is_visible`, `pg_type_is_visible`, `obj_description`,
  `col_description`, `shobj_description` (NULL: no comments), `has_*_privilege` (true),
  `version()`. `pg_get_constraintdef` comes with P-d's `pg_constraint`.
- Tests: tests/unit/sql_pg_compat_test.cpp (PostgreSQL 19's answers). Of the captured
  pgjdbc queries, every one parses but the three with `(record).field` (P-c); the rest
  stop at the catalog's relations (P-d).
- Costs (callgrind, sql_bench 20000, against P-a): scan, sort, rows 0.00%, group +0.02%,
  point +0.02%. On the way: a reg case inlined into `hash` made its frame realign the
  stack (+12 instructions every hash) and `is_reg` as four comparisons cost `compare`'s
  default branch 4: the reg paths are out of line and `is_reg` is one range check.


## P-c as built (2026-12-05)

- Records: `ROW(a, b)` and `(a, b)` outside a comparison are values of type `record`
  (`Fn::record_ctor`; the bytes of `record.hpp`). A record's fields' names and types are
  its shape, interned for the process (`record_shape`): `SqlType{record, mod}` names it
  by `mod`, so that it goes with a column through projections, subqueries and views
  (pgjdbc's `(result.KEYS).x`), at no cost to `SqlType`'s 8 bytes. `ROW`'s fields are
  `f1, f2, ...`. `(e).name` (the grammar's postfix `.name`) is `Fn::record_field`:
  42809 on a value that is not a record, 42703 "could not identify column" on a name
  that is not its. The protocol sends a record's typmod as -1. Unlike PostgreSQL, an
  untyped literal in a record is text (PostgreSQL refuses to output one).
- Set-returning functions in the select list: `generate_series` (integers, numerics),
  `unnest`, `information_schema._pg_expandarray` (records `(x, n)`). The binder makes
  each a placeholder (`BK::srf`) and a `SrfCall`; `PK::project_set` above the
  aggregate and the window nodes runs them side by side per input row (the shorter
  padded with NULL; no row when every one is empty), the projection, DISTINCT, ORDER BY
  and LIMIT above it. Refused as PostgreSQL does: in CASE and COALESCE (0A000), in an
  aggregate's or a window function's arguments (42803), anywhere but the select list
  (0A000 "not allowed in WHERE", ...). One in another's arguments (PostgreSQL's nested
  ProjectSet nodes) is not had (0A000).
- Tests: tests/unit/sql_pg_compat_test.cpp ("records", "set-returning functions"),
  PostgreSQL 19's answers. Every captured pgjdbc query parses and binds up to the
  catalog's relations (P-d).
- Costs (callgrind, sql_bench 20000, against P-b): scan, group, sort, rows within
  0.03%; point -0.95% (code layout).

## P-d as built (2026-12-06)

- OIDs (P4's decision): an object's document keeps its OID (`pgoid`), given when it is
  made by `alloc_pg_oid` (from 16384, wrapping past 2^32 to 16384, the OIDs in use
  skipped; 54000 when none is free). A store made before keeps none: its objects get
  16384 + their RIDs when it is opened (the system's PostgreSQL's: the database 5,
  pg_default 1663, pg_catalog 11, public 2200, information_schema 13354), and the
  counter goes on after the largest. `Storage::pg_oid(rid)`, `rid_of_pg_oid(oid)`.
  Unlike P4's plan, a unique key without an index object, a constraint, a column's
  default and a relation's row type and its array have no catalog object: their OIDs
  are given on the first ask for the session (`key_pg_oid(rel, kind, name)`), unique
  among the OIDs in use, and may differ after a database is opened again.
- The catalog's relations have PostgreSQL's types: `oid`, `name`, `regproc`,
  `float4`, int2vector and oidvector as `int2[]` and `oid[]` (their elements are the
  same; their texts are `{1,2}`, not `1 2`, and their subscripts start at 1, not 0:
  a reader that splits `indkey`'s text at spaces does not read them), `"char"` as text.
  New: `pg_type` (the scalar types, their arrays, each table's and view's row type,
  `typtype` 'c', and its array), `pg_proc` (the types' input functions), `pg_index`,
  `pg_constraint` (keys and CHECKs; NOT NULL is not a constraint row, as PostgreSQL
  17's), `pg_attrdef`, `pg_am`, `pg_description` and `pg_range` (empty),
  `pg_database`, `pg_settings` (the session's values: `SessionScope` around a
  catalog relation's open), `pg_roles`, `pg_user` (one role, OID 10, the session's
  user), `information_schema.table_constraints`, `key_column_usage`; more columns
  in `pg_class`, `pg_attribute` (an index's columns too), `pg_namespace`,
  `pg_tables`, `pg_views`, `information_schema.columns` (`column_default`, `udt_name`).
  The catalog's name in information_schema is `current_database()`.
- `pg_get_expr` gives the default's or the CHECK's text as the engine writes the
  expression back (`expr_sql`: operators parenthesized; P-e added PostgreSQL's
  casts of constants, not those of implicit coercions inside an expression:
  `(n > 0)`, PostgreSQL's `(n > (0)::numeric)`); `pg_get_constraintdef`,
  `pg_get_function_result`.
- `CREATE OR REPLACE VIEW` with PostgreSQL's rule (the old columns stay, by name and
  type, new ones after them; 42P16), its object kept (`Storage::replace_view`: its
  OID, the views that read it). `REFERENCES` and `FOREIGN KEY` parse and are refused
  (0A000): the engine has no foreign keys yet. `x OPERATOR(op) ANY (...)`.
- A scalar subquery's column is named by its query's column, as PostgreSQL's.
- Done when: every captured pgjdbc query runs and gives PostgreSQL's rows but for
  PostgreSQL's own (its other types, template1, its roles); asyncpg's introspection
  gives PostgreSQL's rows; asyncpg binds lists (tests/drivers/asyncpg_test.py).
  Tests: tests/unit/sql_pg_compat_test.cpp ("OIDs", "OIDs stay over a database's
  reopening", "the catalog's relations", "CREATE OR REPLACE VIEW", "foreign keys
  are refused").
- Costs (callgrind, sql_bench 20000, against P-c): scan, group, sort, rows within
  0.02%, point +0.32%.

## P-e as built (2026-12-06)

- `tests/drivers/MetadataDump.java` (ctest `drivers.pgjdbc-meta`) makes one schema
  (keys of one and two columns, a UNIQUE, a CHECK, indexes, a view, twelve column
  types) and dumps pgjdbc's `DatabaseMetaData` on it: tables, columns, keys,
  indexes, best row identifier, version columns, privileges, schemas, table types,
  procedures and functions with their columns, UDTs, type info (the types both
  servers have), keywords, limits, and a query's `ResultSetMetaData`. `run.py` runs
  it against a fresh PostgreSQL and against msqld (a database file named `app`, as
  PostgreSQL's database) and compares the dumps line by line: they are the same
  (198 lines). Normalized: the user's name; the default isolation level (PostgreSQL's
  read committed, Memoria's serializable: one transaction at a time; the dump says
  "at least read committed").
- Found and fixed by it:
  - RowDescription's table OID and attribute number (pgjdbc's `getTableName`,
    `isNullable`, `isAutoIncrement` read them): `Statement::column_origin(i)`. A
    column of a table or a view named in the select list as it is, through
    subqueries and CTEs; a view's columns are the view's, not its tables' (as
    PostgreSQL's); none for an expression, an aggregate, a set operation's column,
    a RETURNING list's. The binder's `Rel::origins`, `Plan::origins` (the SELECT's
    root plan).
  - `pg_get_keywords()` in FROM: the grammar's keywords (`sql_keywords()`, a table
    regenerated from sql.peg's `KW_` tokens; 'U' the ones in its `kw_name`, 'R' the
    others; `barelabel` false: a bare label is an identifier only). The test
    "pg_get_keywords" checks each word's category against the parser.
  - `pg_is_other_temp_schema(oid)` (false), `pg_my_temp_schema()` (0).
  - `pg_proc.proallargtypes`, `proargmodes` (NULL: the functions have only IN
    arguments).
  - Defaults' texts as PostgreSQL's: a string constant cast to the column's type
    (`'x'::character varying`, `'ab'::bpchar`), a negative constant and one of
    bigint as text of their types (`'-1'::integer`, `'10000000000'::bigint`).
- msqld serves one database and takes any name a client gives; `current_database()`
  is its file's name (`memory` without one).
- Tests: tests/unit/sql_pg_compat_test.cpp ("pg_get_keywords", "defaults as
  pg_get_expr gives them", "a result column's table and attribute").
- Costs (callgrind, sql_bench 20000, against P-d): scan, group, sort, rows within
  0.03%; point +0.65% (+316 instructions, the binder's pass over the select list
  for the origins, once per statement's binding).


## Intended differences

The differences from PostgreSQL kept on purpose (the D findings of docs/sql-testing-plan.md):

- `numeric` holds 38 significant digits (a 128-bit coefficient and a scale): a value with
  more is out of range (22003). A numeric literal beyond them that a `float8` holds is a
  `float8` (`1e100`, `3.4028235e38::real`, `5e-324`), PostgreSQL's a `numeric`. No `NaN` or
  `±Infinity` of numeric.
- Intervals are finite: a difference with an infinite date or timestamp is an error (22008),
  PostgreSQL 17's an infinite interval; `generate_series` refuses an infinite bound at once.
- One time zone, UTC; serializable isolation, one writer at a time (docs/msql-design.md).
