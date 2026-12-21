# User-defined functions: SQL, PL/pgSQL and C++

Status: approved for building, 2026-12-15 (user: "PL/pgSQL with functions written in
C++, linked into msqld; no separate DLL"). F1 built 2026-12-15 (8.1), F2 built
2026-12-15 (8.2), F3 built 2026-12-15 (8.3), F4 built 2026-12-15 (8.4), F5 built
2026-12-15 (8.5), F6 built 2026-12-15 (8.6), F7 built 2026-12-15 (8.7): F1-F7 done.

PostgreSQL's model, with the changes our transactions make: CREATE FUNCTION and
CREATE PROCEDURE in LANGUAGE sql, plpgsql and c; a C++ function is compiled into the
server (a static registry), never loaded from a file; triggers; DO blocks. The OLTP
store gets savepoints (PL/pgSQL's EXCEPTION blocks need them) from an undo log kept by
the SQL layer, as docs/msqld-parallelism-design.md P0 planned.

## 1. What a function is

A function is a catalog object (kind "function", name class 'p', its OID the catalog's
RID, as foreign keys are). Like a table it is kept as the SQL text that makes it (a
canonical `CREATE FUNCTION`, names and types spelled out) and made again from it at a
load; its document has its schema, its signature's types (for lookups without a
parse), its kind ('f' function, 'p' procedure), and the tables whose row types its
signature names (dependencies: `DROP TABLE t` with a function `RETURNS SETOF t` is
2BP01, or CASCADE drops the function, PostgreSQL's).

Minimal complete definition (what a function has):

| part | values |
|---|---|
| name, schema | a schema of the search path when not given |
| arguments | each: mode IN, OUT, INOUT, VARIADIC; a name or none; a type; a DEFAULT |
| result | a type; `void`; `SETOF type`; `TABLE (cols)`; a record of the OUT arguments; a table's row type |
| language | `sql`, `plpgsql`, `c` (alias `internal`: a C++ function of the registry) |
| body | text (`AS '...'`, `$$...$$`); SQL's `BEGIN ATOMIC ... END`; for `c`, the registry's name |
| attributes | IMMUTABLE, STABLE, VOLATILE (default); STRICT or CALLED ON NULL INPUT (default); SECURITY INVOKER (default) or DEFINER; LEAKPROOF; PARALLEL; COST; ROWS; SET name = value |

What it derives: `pg_proc`'s row (and `pg_get_functiondef`, `pg_get_function_arguments`,
`pg_get_function_identity_arguments`, `pg_get_function_result`), `regproc` and
`regprocedure` (text to OID and back), `information_schema.routines` and `parameters`,
psql's `\df`, pgjdbc's `getFunctions`, `getProcedures`, `getFunctionColumns`.

Statements: `CREATE [OR REPLACE] FUNCTION | PROCEDURE`, `DROP FUNCTION | PROCEDURE |
ROUTINE [IF EXISTS] name [(args)], ... [CASCADE | RESTRICT]`, `ALTER FUNCTION ...
RENAME TO | SET SCHEMA | OWNER TO | attributes`, `CALL`, `DO`.

## 2. Laws

- **F-L1 (call).** `f(a1, ..., an)` is its body run with each argument coerced to its
  declared type (assignment), the result coerced to the result type; a DEFAULT fills a
  missing trailing argument; named arguments (`name => v`) are placed by name.
- **F-L2 (strict).** A STRICT function with a NULL argument is NULL (a set-returning
  one: no rows), its body not run.
- **F-L3 (volatility).** A STABLE or IMMUTABLE function's body does not write
  (PostgreSQL's 0A000 "INSERT is not allowed in a non-volatile function" at its run).
  So a statement that calls only such functions reads, and runs where reads run
  (msqld's read contexts).
- **F-L4 (visibility).** A function's statements see the transaction's changes so far,
  the calling statement's included (PostgreSQL's command counter); a STABLE one's see
  the calling statement's snapshot. Unique keys and foreign keys of a function's
  statement are checked at that statement's end (as PostgreSQL's AFTER triggers of a
  query in a function).
- **F-L5 (exception).** A PL/pgSQL block's EXCEPTION clause, catching an error, undoes
  exactly what the block did: rows, the deferred checks it queued, its cursors; not the
  sequences' values given (PostgreSQL's). Nothing before the block is undone.
- **F-L6 (replace).** CREATE OR REPLACE keeps the OID and the dependents; a changed
  result type, argument names of a position, or kind is refused (42P13, PostgreSQL's
  words); a same-signature function in the schema is the one replaced.
- **F-L7 (resolution).** A call resolves to one function: candidates by name in the
  schema given, else in the search path's order, pg_catalog's built-ins first (unless
  the path names pg_catalog later); among them the arity matching (with defaults and
  VARIADIC), then PostgreSQL's func_select_candidate (exact types, then implicit
  coercions, unknown literals preferring the string category); two left: 42725 "is not
  unique"; none: 42883 "does not exist" with PostgreSQL's hint.
- **F-L8 (C++).** A `LANGUAGE c` function's SQL signature is its C++ function's, as the
  registry deduced it from the C++ types: a CREATE that disagrees is 42P13 naming both. A
  C++ parameter that cannot hold NULL makes the function STRICT or the CREATE is refused
  (the message names the parameter).
- **F-L9 (recursion).** A call nested deeper than max_stack_depth is 54001, never a
  crash (the engine's StackAnchor).
- **F-L10 (writes are routed).** A statement that calls a function that may write takes
  the writer at its start (as one that calls nextval), in the embedded library and in
  msqld.

Each law has tests: unit tests per law (`[fn]`), pgdiff inputs from PostgreSQL's
regression suite (create_function_sql.sql, create_procedure.sql, plpgsql.sql,
triggers.sql: their parts without the features the engine has not), drivers' metadata.

## 3. Calls

`Binder::func` keeps the built-ins as they are. A name that is a user function's
(schema-qualified to a user schema, or not a built-in's, or a built-in's whose binding
found no candidate: 42883) goes to the user functions' resolution (F-L7). The call is
`BK::call` with `Fn::user` and a `UserCall` (the function's compiled form, its argument
coercions); a set-returning one in FROM is a function scan, in a select list a
`project_set` SRF, as the built-in SRFs.

Evaluation reaches the engine through the statement's `Session` (`Ctx::session`): a
virtual `call_function(fn, args, ctx)` runs the body. Bodies are compiled once per
catalog version (a function's CREATE OR REPLACE, or any DDL, is a new version) and kept
in the session (a session's plans, as prepared statements' are).

**SQL functions.** The body's statements are bound at CREATE (check_function_bodies,
PostgreSQL's) with `$n` and the arguments' names as parameters; a call runs them in
order, the last one's result is the function's (its first row; SETOF: all). A body of
one `SELECT expr` without FROM over IMMUTABLE or STABLE parts is inlined into the
caller's expression at bind (PostgreSQL's inline_function) when it is not STRICT or
its arguments cannot be NULL: no call at all.

**Nested statements.** A statement run by a function is not a statement of the store:
it neither begins nor ends one (`Storage::begin_statement`), it takes the writer if it
writes (the outer statement took it if the function may write, F-L10), its row count is
the function's (`GET DIAGNOSTICS`, `FOUND`), its notices go to the session as they are
raised. An error ends the outer statement, as PostgreSQL's.

**Routing (F-L10).** A function may write when it is VOLATILE and its body has a write
statement, `EXECUTE`, `CALL`, a call of a function that is not a built-in, or it is a C++
function registered as writing; computed at CREATE and kept. `Binder` marks the statement
(`Prepared::writes_functions`, beside `writes_sequences`); msqld routes by the text
before it binds: `Database::text_may_write(text)` is nextval, setval, or a writing
function's name in it (any case, a word), and a view's call of one marks the database
as `views_write_sequences` does.

## 4. PL/pgSQL

An interpreter of PostgreSQL's PL/pgSQL. A function's text is parsed at CREATE (syntax
errors there, with PostgreSQL's positions and words); its SQL parts are compiled at
their first run in a session (PostgreSQL's plan caching) and again after a catalog
change.

- Blocks: `<<label>> DECLARE ... BEGIN ... EXCEPTION WHEN ... THEN ... END`; variables
  with types, `%TYPE`, `%ROWTYPE`, `record`, `CONSTANT`, `NOT NULL`, `DEFAULT | :=`,
  `ALIAS FOR`; arguments by name and `$n`.
- Statements: assignment (`:=`, `=`, to a record's field or an array's element), `IF`,
  `CASE`, `LOOP`, `WHILE`, `FOR i IN [REVERSE] a..b [BY c]`, `FOR r IN query | EXECUTE`,
  `FOREACH x [SLICE n] IN ARRAY`, `EXIT | CONTINUE [label] [WHEN]`, `RETURN`, `RETURN NEXT`,
  `RETURN QUERY [EXECUTE]`, `PERFORM`, `SELECT | INSERT | UPDATE | DELETE ... INTO [STRICT]`,
  `EXECUTE ... [INTO] [USING]`, `GET [CURRENT | STACKED] DIAGNOSTICS`, `RAISE` (levels,
  `USING` options, SQLSTATE and condition names), `ASSERT`, `NULL`, `CALL`, cursors
  (`OPEN`, `FETCH`, `MOVE`, `CLOSE`, refcursor results), `COMMIT | ROLLBACK` in a
  procedure (F6).
- Expressions are the engine's: `x + 1` is `SELECT x + 1` with the variables as
  parameters, bound once; a simple expression (no table, no subquery, no SRF) runs as
  a bound expression without a plan (PostgreSQL's simple-expression path).
- Variables in SQL: a name the statement's scope does not resolve is looked up among
  the function's variables (Binder's outer resolver, PostgreSQL's
  post-columnref hook); one both a column and a variable is 42702 under
  `plpgsql.variable_conflict = error` (PostgreSQL's default), `use_variable`,
  `use_column` as its.
- Records: a `record` variable takes its row's shape at each assignment; `NEW`, `OLD`
  in triggers.
- `FOUND`, `SQLSTATE`, `SQLERRM`; `RAISE` messages with `%` placeholders.

## 5. C++ functions

A C++ function is registered in a static registry and declared in SQL like PostgreSQL's
C functions: `CREATE FUNCTION f(int, text) RETURNS text LANGUAGE c AS 'name'` (also
`AS 'file', 'name'`, the file ignored, and `LANGUAGE internal`). No library is loaded:
msqld is linked with the registry's sources.

```cpp
#include <memoria/sql/functions.hpp>

// int4, text -> text, STRICT (no std::optional parameter).
std::string repeat_upper(int32_t n, std::string_view s);
MEMORIA_SQL_FUNCTION("repeat_upper", repeat_upper);

// Called with NULLs: std::optional parameters; the context first: notices,
// queries (the session's, inside its statement), the statement's interrupt.
sql::Expected<std::optional<int64_t>> lookup(sql::FunctionContext& c, std::optional<std::string_view> key);
MEMORIA_SQL_FUNCTION("lookup", lookup, sql::writes);

// Set-returning: a sink of rows, PostgreSQL's SRF (RETURNS SETOF int8 | TABLE (...)).
sql::Expected<void> series(sql::FunctionContext& c, int64_t from, int64_t to, sql::RowSink<int64_t>& out);
MEMORIA_SQL_FUNCTION("cxx_series", series);
```

- The SQL types of the C++ types (a concept, `SqlMapped<T>`, with the mapping's table in
  the header): `bool`; `int16_t`, `int32_t`, `int64_t`; `float`, `double`; `Numeric`;
  `std::string_view` (in; text, varchar), `std::string` (out); `std::span<const
  uint8_t>` and `std::vector<uint8_t>` (bytea); `Date`, `Timestamp`, `TimestampTz`,
  `Interval`; `Json` (jsonb as text); `Value` (any type: the declaration decides);
  `std::optional<T>` of each (NULL); `Expected<T>` results (an error is the SQL error).
- A misuse is a compile error in the user's terms: an unmapped type
  (`static_assert` naming the parameter's position and type), a context not first, two
  sinks, a sink with a result.
- Options: `sql::writes` (F-L10), `sql::immutable`, `sql::stable` (the registry's say,
  checked against CREATE's: a C++ function declared IMMUTABLE that the registry calls
  writing is refused).
- `FunctionContext`: `notice(level, text)`, `query(sql, args)` (rows as `Value`s, the
  session's, run as a nested statement, F-L4), `check_interrupt()`, `keep(bytes)` for
  results' bytes (as built, 8.3).
- Linking: every `*.cpp` of `dsl-engine/sql/functions/` and of the CMake list
  `MEMORIA_SQL_FUNCTION_SOURCES` (a user's own) is an OBJECT library linked into msqld,
  msql and the unit tests (an OBJECT library: its registrars are not dropped by the
  linker). An application embedding the library links its own the same way. The
  registry is read-only after `main` starts.
- Tests' and examples' functions are in `dsl-engine/sql/functions/examples.cpp`.

## 6. Subtransactions (EXCEPTION blocks, SAVEPOINT on OLTP)

A PL/pgSQL block with an EXCEPTION clause is a subtransaction, as a SAVEPOINT is.

- Memory store: the store's savepoints (a snapshot mark and a branch, as now).
- OLTP store: an undo log kept by `Storage` while a subtransaction is open: for each
  write of a container (a table's row put or removed, an index's key, a GIN posting, a
  sequence's row) the inverse, appended to a log in the session store (spills there, as
  results do). ROLLBACK TO applies the inverses from the end back to the savepoint's
  mark; RELEASE keeps them for the enclosing one (none left: the log dropped). DDL
  inside a subtransaction on OLTP marks it; rolling it back is 0A000 "rolling back DDL
  to a savepoint is not supported by this database's store" (as temporary relations'
  ROLLBACK TO is now), the transaction then aborted.
- So OLTP gets SAVEPOINT, ROLLBACK TO and RELEASE for DML (P0's restriction lifted).
- Engine state at a subtransaction's start, put back by its rollback: settings (now),
  NOTIFYs (now), cursors (now), the deferred foreign key checks (FK3), the session's
  created/truncated maps (now).

Costs to state: a block without EXCEPTION enters for nothing; one with EXCEPTION: the
savepoint's cost on each store (memory: a snapshot commit; OLTP: a mark), and the undo
log's per row written inside it.

Decided at F4 (2026-12-15):

- The undo log is kept at `Storage::put`, `remove` and `append_rows` (the indexes,
  GIN postings and large values follow from them): an insert's inverse is the row's
  removal (its values read at the undo), an update's the old row put back, a
  deletion's the old row inserted again. A heap has no insertion at a given RID
  (its RIDs are sums of entries' weights), so a deleted heap row comes back under a
  new RID and the undo maps the old RID to it for the entries before; a clustered
  table's row comes back under its key. Order in a heap scan after ROLLBACK TO may
  so differ from PostgreSQL's (no order is promised).
- The old rows are kept in memory (their bytes in a pool) until the transaction's
  end; the log in the session store (spills there) is an open item.
- DDL inside a subtransaction on OLTP: noticed by the catalog's version at the
  savepoint; ROLLBACK TO it is 0A000 "rolling back DDL to a savepoint is not
  supported by this database's store (OLTP)". Sequences are not rolled back on
  OLTP (PostgreSQL's nextval is not either); the memory store's savepoint is its
  snapshot, sequences with it, as before.
- PL/pgSQL's subtransactions are savepoints with internal names, allowed outside a
  transaction block (in the statement's implicit transaction) too. Their rollback
  puts back what a ROLLBACK TO does in the engine: settings, NOTIFYs, cursors
  opened inside, deferred foreign key checks, temporary relations' bookkeeping.
- A handler catches errors with a SQLSTATE; OTHERS does not catch query_canceled
  (57014) and assert_failure (P0004), as PostgreSQL's; an error without a SQLSTATE
  (the store's own: I/O, corruption) is never caught.

## 7. Triggers

`CREATE [OR REPLACE] [CONSTRAINT] TRIGGER name {BEFORE | AFTER | INSTEAD OF} {INSERT |
UPDATE [OF cols] | DELETE | TRUNCATE} [OR ...] ON table [FROM ...] [NOT DEFERRABLE ...]
[REFERENCING ...] [FOR [EACH] {ROW | STATEMENT}] [WHEN (cond)] EXECUTE {FUNCTION |
PROCEDURE} f(args)`; `DROP TRIGGER`, `ALTER TABLE ... ENABLE | DISABLE TRIGGER`.

- BEFORE ROW triggers run as each row is written (their result the row written, NULL
  skips it); AFTER ROW and STATEMENT triggers at the statement's end in PostgreSQL's
  order (by name within a kind; the foreign keys' checks are AFTER triggers named
  `RI_ConstraintTrigger_...`, so they take their place by name, as PostgreSQL's).
- `NEW`, `OLD`, `TG_NAME`, `TG_WHEN`, `TG_LEVEL`, `TG_OP`, `TG_TABLE_NAME`,
  `TG_TABLE_SCHEMA`, `TG_RELID`, `TG_NARGS`, `TG_ARGV`; transition tables
  (`REFERENCING NEW TABLE AS`) as relations of the statement.
- pg_trigger's rows, the foreign keys' too (then FK5's open item done).

Decided at F5 (2026-12-15):

- A trigger is a catalog object (kind `trigger`, named "<table's RID>:<name>" in the
  constraints' name class), its references the table and the function (DROP FUNCTION
  of a trigger's is 2BP01, DROP TABLE takes its triggers), its document the
  canonical CREATE TRIGGER (read again at load) and its enabled state. `Table::triggers`
  holds them, by name.
- Firing, as PostgreSQL's ExecBR*/ExecAR* and statement triggers: BEFORE STATEMENT
  before the statement's rows are made; BEFORE ROW on each row before its CHECKs,
  keys and write (its result the row, NULL: skipped); then the writes and the
  foreign keys' checks; then AFTER ROW in the rows' order, each row's triggers by
  name; then AFTER STATEMENT. The engine makes a statement's rows before it writes
  them, so a BEFORE ROW trigger that reads the table sees none of the statement's
  rows (PostgreSQL's sees the ones written before); the foreign keys' checks run
  before the user's AFTER triggers (PostgreSQL's order by name puts
  `RI_ConstraintTrigger_...` first for lower-case names; other orders differ).
- `UPDATE OF cols`: the statement's SET names one of them. `WHEN (cond)` is
  evaluated as a nested statement with `NEW` and `OLD` as record parameters.
- Trigger functions: PL/pgSQL, `RETURNS trigger`, no arguments; called otherwise
  0A000. TG_* variables as PostgreSQL's (TG_ARGV text[]); NEW / OLD records of the
  table's row type, NULL when the operation has none.
- INSTEAD OF ROW triggers on views (their statement triggers too): a view's DML
  runs its query, gives each row WHERE hits to them, and the rows they return are
  the statement's (its count, RETURNING). A view without one for the event stays
  55000 (no view is updatable by itself here).
- Not in F5 (0A000 at CREATE): CONSTRAINT triggers, REFERENCING (transition
  tables), C++ trigger functions; SQL ones are 42P13, PostgreSQL's.

## 8. Stages

| stage | what | tests |
|---|---|---|
| F1 | catalog, CREATE/DROP/ALTER FUNCTION and PROCEDURE, LANGUAGE sql, resolution (F-L7), calls in expressions and FROM, CALL, pg_proc and the derived functions, routing (F-L10) | `[fn]` F-L1..L3, L6, L7, L9, L10; pgdiff create_function_sql, create_procedure parts |
| F2 | PL/pgSQL without EXCEPTION and cursors; DO | `[fn]`; pgdiff plpgsql parts |
| F3 | C++ functions, the registry, msqld's linking | `[fn]` F-L8, compile-fail tests of the diagnostics |
| F4 | subtransactions: EXCEPTION blocks; OLTP's undo log and SAVEPOINT | F-L5 on both stores; pgdiff plpgsql's exception parts |
| F5 | triggers | pgdiff triggers parts; FK order with triggers |
| F6 | cursors in PL/pgSQL, procedures' COMMIT/ROLLBACK, the costs | pgdiff; perf stat probes |
| F7 | polymorphic types (anyelement, anyarray, anycompatible...), VARIADIC "any" | pgdiff polymorphism parts |

Then ten adversarial rounds over foreign keys and functions (the user's plan).

### 8.1 F1 as built (2026-12-15)

- A function is a catalog object (kind `function`, name class `p`) named by its
  identity, `name(type ids...)` of its inputs (PostgreSQL's proargtypes: IN, INOUT,
  VARIADIC; a procedure's OUT arguments are not in it, a CALL matches them too and
  does not evaluate them). Its SQL is canonical CREATE text, read again at load after
  the tables (a row type's argument needs its table).
- The body is checked after the function is stored (ProcedureCreate's order: a
  recursive call finds it); the statement's error undoes it.
- An SQL-standard body (RETURN, BEGIN ATOMIC) and every function's defaults record
  their objects (relations, nextval's sequences, functions called): DROP of one says
  2BP01 with PostgreSQL's DETAIL, or CASCADE drops the function. A function of a
  temporary object is temporary itself, in the session's store (PostgreSQL's
  "effectively temporary"), dropped by DISCARD TEMP and with the session.
- Nested statements run without their own statement boundaries; a nested write makes
  the outer statement a writing one; msqld routes a statement calling a writing
  function to the writer (`Database::calls_writing_function`).
- pgdiff: `create_function_sql`, `create_procedure` (PostgreSQL 19's, the parts of
  SQL functions); their known differences in `tests/pgdiff/expected/*.diffs`.

Open after F1: pg_get_functiondef deparses no SQL-standard body (prints it as
written); EXPLAIN shows a function's scan, not its body inlined (no inlining);
information_schema's routine views; oidvector to regtype[]; a built-in function's
"does not exist" has no DETAIL; LEAKPROOF needs no superuser (one role).

### 8.2 F2 as built (2026-12-15)

- `plpgsql.hpp`, `plpgsql.cpp`: the body's parser (pl_gram.y's statements and
  words), at CREATE and at a catalog load (`Function::pl`). CREATE (and DO) check
  as pl_gram.y does, at PostgreSQL's positions: syntax, RETURN against the result
  (procedure, void, OUT parameters, SETOF, a missing expression), RETURN NEXT /
  QUERY outside SETOF, EXIT and CONTINUE against the labels around them, CONSTANT
  targets, RAISE's placeholders against its parameters, each SQL part's syntax
  (check_function_bodies), `plpgsql.extra_warnings / extra_errors =
  shadowed_variables` (a WARNING with its position, or the error).
- `plpgsql_exec.cpp`: the interpreter. Variables in slots (the arguments first,
  `$n` the n-th), visible to each SQL part as its parameters through
  `ParamScope::vars` (innermost first, qualified by their block's label or the
  function's name); `plpgsql.variable_conflict` or `#variable_conflict` decides a
  name both a column and a variable (42702 by default). Each SQL part is a nested
  statement of the session (`Session::nested_prepare`, `nested_run`; F1's
  run_fn_statement), prepared at its first run and kept by the function's code in
  the session (`Session::pl_caches`), bound again when a variable's type changes (a
  record's shape), the catalog's version or the search path does. A recursive call
  makes its own cache.
- A `SELECT` of expressions without FROM (PostgreSQL's simple expression) is
  evaluated from its bound expressions, no executor and no rows kept
  (`NestedRows::single`); its scope (the visible variables) is built once per part.
- Errors as PostgreSQL's: a statement's error placed in its text becomes the
  internal query and position (`with_query`; psql's `LINE`, `QUERY:`; msqld's `p`,
  `q` fields), else a CONTEXT line `SQL statement "..."`, `PL/pgSQL expression
  "..."` (a plan's error, or an expression PL/pgSQL does not run itself),
  `PL/pgSQL assignment "..."`; then `PL/pgSQL function f(integer) line N at KIND`,
  `during statement block local variable initialization`, `compilation of PL/pgSQL
  function "f" near line N` (a declared type not found, with pl_comp.c's words).
- Statements: all of section 4 but EXCEPTION blocks (0A000 until F4), cursors and
  COMMIT / ROLLBACK (F6), `FOREACH ... SLICE` and assignments to elements of
  multidimensional arrays. `CALL` writes the procedure's OUT and INOUT arguments back
  into the variables given for them, checked before it runs. INTO with STRICT,
  `print_strict_params` (its DETAIL), `extra_*` `too_many_rows` and
  `strict_multi_assignment`. RAISE's notices carry DETAIL, HINT and CONTEXT;
  msqld filters them by client_min_messages' levels (INFO always sent).
- Engine additions for it: `format()`, `quote_literal`, `quote_nullable`; SET and
  SHOW of a custom `class.name` setting's name, the `plpgsql.*` settings; SET inside
  a function (SET LOCAL lasting to the outer statement's end); a notice's position.
- Tests: `[plpgsql]` (5 cases, both stores' reopen); pgdiff over PostgreSQL 19's
  PL/pgSQL module tests (plpgsql_control, _simple, _varprops, _record, _call, _misc,
  _array, _cache) and the main regress file as `plpgsql_regress` (541 of 935 units
  equal; the rest listed with their causes: triggers, cursors, EXCEPTION, composite
  types and domains, polymorphism, multidimensional arrays).

Open after F2: composite types and domains (CREATE TYPE, CREATE DOMAIN: not in the
engine), array lower bounds and multidimensional arrays, `a := <query without
SELECT>` (PostgreSQL's assignment of a whole query), reserved words as record field
names (PostgreSQL refuses `r.foreach`), `GET DIAGNOSTICS` of a non-scalar target,
pg_language.

### 8.3 F3 as built (2026-12-15)

- `memoria/sql/functions.hpp`: `MEMORIA_SQL_FUNCTION("name", fn, options...)` at
  namespace scope; the options are template arguments, so `sql::writes` with
  `sql::immutable` (or `immutable` with `stable`) is a compile error. The signature
  is read from the function pointer's type: `FunctionContext&` first (optional),
  then the SQL parameters, then a `RowSink<Ts...>&` (optional, last); the result
  `T`, `std::optional<T>`, `Expected<...>` of them, or `void`. The mapping is
  `SqlMap<T>` (`type`, `cxx` its spelling, `in`, `out`); the concept `SqlMapped`.
  Temporal types are `sql::Date`, `Time`, `Timestamp`, `TimestampTz` (PostgreSQL's
  representations), `Interval`; `sql::Value` takes any type. jsonb as `Json` is
  not mapped (a `Value` of jsonb is its Writ image).
- Diagnostics (static_assert with messages computed by reflection: the position
  and the type's name), each with a compile-fail test
  (`tests/sql_functions`, `ctest -R sql_functions`).
- The registry (`lib/native_functions.cpp`): a map by name filled before main();
  a name registered twice aborts at the program's start.
- Linking: `dsl-engine/sql/functions/*.cpp` and the cache variable
  `MEMORIA_SQL_FUNCTION_SOURCES` make the OBJECT library `MemoriaSqlFunctions`,
  linked into msqld, msql, libmsql (the C API, so the Python, Node and Java
  packages) and the unit tests. `functions/examples.cpp` holds the examples the
  tests declare.
- CREATE (`native_check`, F-L8): `AS 'name'` or `AS 'file', 'name'` (the file
  ignored); 42883 when nothing is registered by that name; 42P13 when the arguments,
  the result, set or not, or the rows' columns disagree (the message names the
  argument or column, DETAIL both signatures with the C++ types); a parameter that
  cannot hold NULL requires STRICT; a registration with `sql::writes` cannot be
  declared IMMUTABLE or STABLE. Text parameters take text, varchar, bpchar and
  name; a result is cast to the declared type. A record result is a RowSink's row
  (RETURNS TABLE or SETOF); a C++ function with OUT parameters returning one row is
  not supported.
- At load the registration is looked up by name (`Function::native`); a function
  whose registration the program lacks loads, and its calls are 42883.
- A call: STRICT or a non-optional parameter given NULL: no call (NULL, no rows);
  a sink's rows cast to the columns' types, the statement's interrupt checked
  between rows; `FunctionContext::query` runs a nested statement of the session
  (F-L4: it sees the transaction's changes; its errors are the call's);
  `notice` adds the statement's notices; `keep` holds bytes to the statement's
  end. A call counts towards max_stack_depth as a PL/pgSQL one does.
- F-L10: a C++ function may write when its registration says `sql::writes` (or
  none is registered) and it is VOLATILE.

### 8.4 F4 as built (2026-12-15)

- Section 6's decisions as written there. `Storage::savepoint / rollback_to /
  release` take `internal` (PL/pgSQL's, in an implicit transaction too); on OLTP
  they keep `OltpSavepoint`s (the undo log's mark, the catalog's writes, the
  session store's writes, the sequences' states) and the log (`Impl::Undo`: logged
  before the write, `done` after; a write that failed half way is repaired key by
  key). `append_rows` under an OLTP savepoint goes a row at a time.
- The engine's part of SAVEPOINT, ROLLBACK TO, RELEASE is `engine_savepoint`,
  `engine_rollback_to`, `engine_release`; `Session::sub_begin / sub_end` make
  PL/pgSQL's subtransactions of them (names starting with a control character).
- PL/pgSQL: a block with EXCEPTION runs its statements (its declarations before,
  outside) in a subtransaction; a caught error has `SQLSTATE`, `SQLERRM`,
  `GET STACKED DIAGNOSTICS` (RETURNED_SQLSTATE, MESSAGE_TEXT, PG_EXCEPTION_DETAIL,
  PG_EXCEPTION_HINT, PG_EXCEPTION_CONTEXT; the column, constraint, type, table and
  schema names empty: the engine's errors do not carry them), `RAISE;` raises it
  again with its own CONTEXT. Unknown conditions are 42704 at CREATE.
- SAVEPOINT, ROLLBACK TO and RELEASE now work on OLTP stores (msqld's): the P0
  restriction is lifted but for DDL.
- Tests: `[exception]` (both stores: rows, indexes, nested blocks, settings,
  conditions, query_canceled, DDL refused); the stores' tests that skipped OLTP's
  savepoints run them; pgdiff plpgsql_regress 559 of 935 units equal (541 at F2).

### 8.5 F5 as built (2026-12-15)

- Section 7's decisions as written there. A view's triggers are kept as a table's
  (`View::triggers`, the same catalog objects, dropped with the view); pg_trigger
  has both, tgtype with INSTEAD 64; relhastriggers.
- Grammar: CREATE [OR REPLACE] [CONSTRAINT] TRIGGER (all of PostgreSQL's clauses,
  the unsupported refused after PostgreSQL's own checks), DROP TRIGGER [IF EXISTS]
  ... [CASCADE | RESTRICT], ALTER TRIGGER ... RENAME TO, ALTER TABLE [ONLY] ...
  {ENABLE [ALWAYS | REPLICA] | DISABLE} TRIGGER {name | ALL | USER}; the setting
  `session_replication_role` (origin, replica, local) picks the triggers that fire
  (PostgreSQL's tgenabled O, D, A, R).
- Dependencies: DROP FUNCTION of a trigger's function 2BP01 (CASCADE drops the
  triggers, in their order of creation); ALTER TABLE DROP COLUMN of a column of a
  trigger's UPDATE OF or WHEN 2BP01 (CASCADE drops it); DDL on a table whose
  statement's triggers run (CREATE INDEX, ALTER TABLE, CREATE/DROP/ALTER TRIGGER,
  TRUNCATE, DROP TABLE) 55006, PostgreSQL's CheckTableNotInUse.
- A row a BEFORE ROW trigger's statements changed before the statement wrote it
  is 27000 ("tuple to be updated / deleted was already modified by an operation
  triggered by the current command"): before each row's own triggers, and over the
  rows at the end. The rows are taken in the table's order, not PostgreSQL's heap
  order: which row is first found changed may differ.
- INSERT ... ON CONFLICT: each row's BEFORE INSERT triggers, its checks, then its
  conflict (DO UPDATE: the BEFORE UPDATE triggers on the old and new rows); the
  AFTER ROW events in the rows' order.
- PL/pgSQL for triggers: NEW, OLD and the TG_* variables; `TG_ARGV[i]` counts from
  0 (the function's text is read with `tg_argv[i]` as `tg_argv[(i)+1]`, the engine's
  arrays counting from 1); `INTO new.x`, CALL's OUT argument into `new.x`;
  pg_trigger_depth(). Whole rows: `x.*` in expressions, `ROW(x.*)`, `row(old.*) =
  row(new.*)`. A function ending without RETURN 2F005; RETURN of a non-record 42804;
  a record of another width 42804 with PostgreSQL's detail.
- COPY FROM fires the INSERT triggers, TRUNCATE its own (BEFORE for all the tables,
  then the truncation, then AFTER). The foreign keys' actions (CASCADE, SET NULL)
  do not fire the child's triggers: they are not triggers here (open).
- Tests: `[trigger]` (a reopen of both stores keeps triggers, WHEN, arguments,
  state, a view's; writes undone with their statement, an EXCEPTION block, a
  ROLLBACK; the errors' messages); pgdiff triggers (129 units, all equal), and
  triggers_regress, PostgreSQL 19's triggers.sql to its partitions: 358 of 401
  units equal (the 30 others: DROP CONSTRAINT of a key, COMMENT, rules, MERGE,
  system columns, C functions, UPDATE ... FROM, inheritance, transition tables).
  plpgsql_regress: 648 of 935 units equal (559 at F4).
- Open: transition tables; CONSTRAINT triggers (deferred AFTER ROW, as FK3's
  queue); C++ trigger functions (suppress_redundant_updates_trigger among them);
  DISABLE TRIGGER ALL does not disable the foreign keys (PostgreSQL's does, its
  RI triggers being triggers: pg_dump's data-only restore uses it); the foreign
  keys' actions firing the child's triggers; BEFORE ROW triggers see none of the
  statement's rows (7).

### 8.6 F6 as built (2026-12-15)

Decisions (PostgreSQL's model; what our transactions change is said):

- **A PL/pgSQL cursor is a cursor of the session** (SQL's DECLARE's, pg_cursors'):
  OPEN runs its query and keeps its rows (`Cursor::rows`); FETCH, MOVE and CLOSE are
  the session's (`Session::cursor_open`, `cursor_fetch`, `cursor_close`).
  PostgreSQL's portal reads lazily; ours is materialized at OPEN: the query sees the
  snapshot of its OPEN either way, but an error of a later row is given at OPEN, and
  a FOR loop's rows are all made before its body (an error in them is the loop's,
  not a later COMMIT's). A lazy PL cursor (a producer fiber, as SQL's DECLARE) is
  open.
- A cursor variable is a refcursor (`refcursor` is a name of text here) whose value
  is the portal's name: a bound cursor's is NULL until OPEN names it `<unnamed portal
  N>` (N counted by the session's PL/pgSQL cursors; PostgreSQL counts every portal),
  unless the variable was given a name before. A FOR loop over a bound cursor opens
  it, declares its record, closes it at the end and sets a variable it named back to
  NULL.
- Bound cursors' arguments are checked at CREATE as pl_gram.y's (has arguments, has
  none, too many, not enough, named twice, no argument of that name; at their
  places); a positional argument is the parameter at its place in the list. At OPEN
  they are one expression, `a AS p1, b AS p2` (its text the CONTEXT of its errors),
  then variables of the query's scope.
- A cursor opened by a function ends with its transaction: outside a transaction
  block at the statement's end, in one at its COMMIT or ROLLBACK.
- **COMMIT and ROLLBACK [AND [NO] CHAIN] in a procedure or DO** run where PostgreSQL
  lets them: a CALL or DO outside a transaction block, called by the client or by
  such a procedure (`Engine::pl_nonatomic`). A function's, a trigger's, an
  EXECUTE'd statement's, a procedure's with SET or SECURITY DEFINER are atomic:
  there 2D000 "invalid transaction termination"; in an EXCEPTION block 2D000 "cannot
  commit while a subtransaction is active"; in a FOR loop over an INSERT's, UPDATE's
  or DELETE's rows 2D000 "cannot perform transaction commands inside a cursor loop
  that is not read-only". Other transaction statements: 0A000 "unsupported
  transaction command in PL/pgSQL" (found at CREATE, given when run), "EXECUTE of
  transaction commands is not implemented".
- A COMMIT ends the statement's own transaction as the statement's end does (ON
  COMMIT's actions, its branch committed, NOTIFYs sent, SET LOCALs put back) and
  begins another (the writer taken again when the statement took it at its start).
  No deferred foreign keys are pending there: outside a transaction block every
  check is the statement's (FK3). The cursors not of a running FOR loop are closed
  (PostgreSQL holds its pinned portals; ours are kept). now() is the next
  transaction's; statement_timestamp() stays the CALL's (`Ctx::stmt_now`; a nested
  statement's first now() is now its caller's too, so two expressions of one DO
  read the same now(), which they did not before).
- AND CHAIN begins the next transaction with the session's defaults, its modes
  anyway (one isolation level here).

Tests: `[cursor]` (a procedure failing after COMMITs keeps them across a reopen of
a memory and an OLTP store; EXCEPTION blocks between COMMITs; a function's cursor
read by SQL's FETCH in a transaction block, gone after it and after a statement
outside one; the errors' messages); pgdiff plpgsql_cursors (35 units) and
plpgsql_commit (41), all equal; plpgsql_transaction, PostgreSQL 19's: 108 of 117
units equal (deferrable unique keys, SET STORAGE, isolation levels, the FOR loop's
rows made first). plpgsql_regress: 683 of 935 units equal (648 at F5);
plpgsql_call 78 of 83.

Open: WHERE CURRENT OF (a cursor's row by its RID); cursors read lazily;
`plpgsql.extra_warnings` for a cursor argument shadowing a variable.

### 8.7 F7: polymorphic arguments and VARIADIC (design and as built, 2026-12-15)

- **The types.** anyelement, anyarray, anynonarray (PostgreSQL's "family 1") and
  anycompatible, anycompatiblearray, anycompatiblenonarray ("family 2") as
  arguments, OUT arguments and results of SQL and PL/pgSQL functions; anyenum,
  anyrange, anymultirange and their compatible forms are 0A000 (no enums, no ranges
  in the engine). `"any"` only for C++ functions' VARIADIC (an SQL function's 42P13,
  PL/pgSQL's 0A000 "PL/pgSQL functions cannot accept type any", PostgreSQL's).
  An argument keeps its pseudo-type (`Function::Arg::poly`, its type_name, pg_proc's
  OIDs 2283, 2277, 2776, 5077, 5078, 5079, 2276); the function's identity has it.
- **CREATE** checks PostgreSQL's check_valid_polymorphic_signature: a polymorphic
  result (or OUT argument) needs an input of its family, else 42P13 "cannot
  determine result data type" with its DETAIL; an SQL-standard body cannot have
  polymorphic arguments (42P13, as now).
- **A call resolves** as func_select_candidate with enforce_generic_type_consistency:
  family 1's type is its arguments' one type (an anyarray's element type; unknown
  literals take it; none known: the candidate fails, a single one 42804 "could not
  determine polymorphic type because input has type unknown"); family 2's is their
  common type (select_common_type, unknowns text). A polymorphic match counts as
  inexact. The chosen function is **specialized**: a copy with the argument and
  result types made concrete (`Function::poly_key`, the plan holds it), so the
  executor, the result's decoding and PL/pgSQL's variables see ordinary types. A
  body's compiled statements are cached per specialization (`fn_bodies` by OID and
  key; PL/pgSQL's caches by the code and key); `DECLARE x anyelement` in PL/pgSQL is
  the specialization's type.
- **VARIADIC.** The last input may be VARIADIC of an array type (42P13 "VARIADIC
  parameter must be the last input parameter", "VARIADIC parameter must be an
  array"). A call without the VARIADIC keyword matches its expanded form (the fixed
  inputs, then one or more of the element type; VARIADIC anyarray's elements are
  anyelement's, anycompatiblearray's anycompatible's) and passes the trailing
  arguments as one array (ARRAY[...]); with VARIADIC its last argument is the array
  itself. A non-variadic candidate of the same expanded signature is preferred.
  VARIADIC "any" (C++): the arguments passed as they are.

As built (the design's decisions, with these):

- `"any"` is refused for C++ functions too (0A000; the registry has no argument of
  any type yet): VARIADIC "any" is open.
- A polymorphic SQL function's body is parsed at CREATE, not bound
  (fmgr_sql_validator's); its statements are bound at a call, of the call's types.
- PL/pgSQL: `DECLARE v anyelement` is 0A000 "variable "v" has pseudo-type
  anyelement" at CREATE (pl_comp.c's); `x%TYPE` of a polymorphic argument is the
  call's type. `$0` (the result's variable) is open.
- A VARIADIC array given by name without the keyword is not VARIADIC's (42883 with
  PostgreSQL 19's HINT "This call would be correct if the variadic array were
  labeled VARIADIC and placed last.").
- pg_type has the pseudo-types (void, trigger, "any", the polymorphic ones, cstring,
  internal): regtype and format_type name them; pg_proc's proargtypes, prorettype
  and provariadic give them.
- DROP FUNCTION and the other signatures name a polymorphic argument by its
  pseudo-type; "is not unique" has PostgreSQL 19's DETAIL "Could not choose a best
  candidate function." and HINT; a "Use DROP FUNCTION f(...)" HINT lists the types
  as format_procedure does (no modes, "," alone).
- Tests: `[poly]` (a reopen of both stores keeps the signatures; one statement
  calls a function at several types; the errors' messages); pgdiff
  functions_polymorphic (62 units, 60 equal: a default's text, a built-in name's
  DETAIL) and polymorphism, PostgreSQL 19's: 235 of 439 units equal (the rest:
  CREATE AGGREGATE, ranges and multiranges, geometric types, generate_subscripts,
  PostgreSQL 19's DETAILs of a named call's closest match). plpgsql_call 83 of 83.
- Open: VARIADIC "any"; `$0`; a user function named as a built-in one is found
  after the built-in (PostgreSQL resolves them together); `(f(...)).*`;
  `VARIADIC name => array`; polymorphic aggregates (no CREATE AGGREGATE).

## 9. Costs (to measure at each stage)

Instructions (release msql, perf stat) of `SELECT f(i) FROM generate_series(1, 100000)`
for: the expression written out; an inlined SQL function; a SQL function not inlined;
a PL/pgSQL `RETURN a + b`; a C++ function. And a PL/pgSQL loop of 1,000,000 assignments.

F1 (2026-12-15, build/release msql, `perf stat -e instructions:u`, the script's total
less `SELECT 1`'s 43.4 M):

| query over 100,000 rows | instructions | per row |
|---|---|---|
| `sum(i + 1)` | 84.4 M | 844 |
| `sum(f(i, 1))`, `f` LANGUAGE sql `SELECT a + b` | 549.9 M | 5,499 |
| `sum(g(i, 1))`, `g` `RETURN a + b` | 548.9 M | 5,489 |

A call costs about 4,650 instructions over the expression's: a nested statement's
run (its plan cached by the body, its row through the executor). Inlining a simple
body (PostgreSQL's inline_function) would remove it; not done in F1.

F2 (same probe):

| query | instructions | per row / iteration |
|---|---|---|
| `sum(p(i, 1))` over 100,000 rows, `p` PL/pgSQL `RETURN a + b` | 594.7 M | 5,947 |
| `DO`: `FOR i IN 1..1000000 LOOP x := x + 1; END LOOP` | 1,896.6 M | 1,897 |

F3 (same probe):

| query | instructions | per row |
|---|---|---|
| `sum(i + 1)` over 100,000 rows (the base) | 84.6 M | 846 |
| `sum(cxx_add(i, 1))`, `cxx_add` C++ `int64_t(int64_t, int64_t)` | 123.8 M | 1,238 (392 the call) |
| `sum(x) FROM cxx_series(1, 100000)`, a RowSink | 82.2 M | 822 |

A C++ call is the registration's invoke through a function pointer, its arguments
converted in place; the set's rows are collected before the scan reads them (as a
PL/pgSQL set's).

F4 (same probe; the loops of 10,000):

| what | memory store | OLTP store |
|---|---|---|
| a block with EXCEPTION entered and left, no error | 47,300 | 1,700 |
| an error caught (`1 / 0` in it) | 192,000 | 26,000 |
| a row written under a savepoint (its inverse logged; UPDATE of 100,000) | 0 | 1,600 (an UPDATE's row: 98,000) |
| a row's write undone (ROLLBACK TO after that UPDATE) | 0 (the snapshot dropped) | 130,000 |

F5 (same probe: `INSERT INTO t SELECT i, i FROM generate_series(1, 100000)`, a table
of two ints, the function `BEGIN RETURN new; END`):

| trigger | per row | the trigger's |
|---|---|---|
| none | 3,060 | 0 |
| BEFORE INSERT FOR EACH ROW | 12,200 | 9,140 |
| AFTER INSERT FOR EACH ROW | 11,130 | 8,070 |
| BEFORE INSERT FOR EACH STATEMENT | 3,060 | 0 (one call) |
| BEFORE ROW, `WHEN (new.a < 0)` false | 11,860 | 8,800 (the WHEN's call) |

A row trigger's call is a PL/pgSQL call (5,000 at F2) and its frame: NEW and OLD
as records, ten TG_* variables, the returned record decoded into the row. As first
written it took 16,700: each variable's value was copied into a pool of its own
(the TG_* values' bytes are now the call's, borrowed), TG_ARGV built per row (now
once a statement), the table's OID looked up per row. A WHEN costs a call of its
own (compiled once, a PL/pgSQL `RETURN (cond)`); evaluating it as an expression
over the two records, without the call's frame, is open.

F6 (same probe; HEAD before F6 against F6):

| what | before | F6 |
|---|---|---|
| `sum(p(i, 1))`, a PL/pgSQL call, per row | 6,071 | 6,130 |
| INSERT, no trigger, per row | 3,079 | 3,054 |
| INSERT, BEFORE ROW trigger, per row | 12,211 | 12,234 |
| `FOR r IN SELECT a FROM t LOOP s := s + r.a`, per row | | 5,029 |
| the same over a bound cursor (`FOR r IN c LOOP`) | | 7,972 |
| `OPEN c; LOOP FETCH c INTO x; ...`, per row | | 7,055 |
| `DO`: an `INSERT` of a row, per iteration (memory store) | | 33,782 |
| the same with `COMMIT` after each | | 116,306 |

A call costs about 60 more (1 %): each call's transaction-control setting saved and
put back, statement_timestamp()'s clock carried back from nested statements. A check
of each statement's first word for transaction commands (78 at first) is made at
CREATE now, an EXECUTE's at its run. A cursor's row costs a FOR query's plus its copy
into the cursor's rows and its fetch through the session (2,000-3,000 more). A COMMIT
on the memory store is a snapshot's commit and a statement's start: about 82,000.

F7 (same probe, `sum(f(i, 1))` over 100,000 rows, per row; F6's build against F7's):

| call | F6 | F7 |
|---|---|---|
| PL/pgSQL `p(int, int)` | 6,135 | 6,135 |
| SQL `s(int, int)` | 4,827 | 4,806 |
| PL/pgSQL `pp(anyelement, anyelement)` | | 6,192 |
| SQL `sp(anyelement, anyelement)` | | 4,946 |
| SQL `v(VARIADIC int[])` called `v(i, 1)` | | 6,161 |

A function's calls cost nothing more: its body found as before (the cache's plain
slot). A polymorphic one's costs its specialization's: the SQL body found by its
key (140), the PL/pgSQL caches' key kept in the specialization (57, a map's lookup
at its first call). A VARIADIC call builds its array (ARRAY[...]) and the body
reads its elements: 1,350 over a two-argument call.

The memory store's savepoint is a snapshot's commit and a branch: dear per block,
free per row. OLTP's is a mark: cheap per block, and a rollback writes each row
back (an update of the heap, about 1.3 times the UPDATE's own: the rows go back in
the reverse order). The undo log in the session store, and its rows in RID order,
are open.

As first written a call took 25,800 and an iteration 8,300: each run built the
variables' scope (their names copied), read the plpgsql.* settings by name, rendered
the search path to compare it, and took its row through the executor into Rows (a
Writ arena per run). Now the scope is kept per part, the settings are read from the
session's map (`Session::pl_settings`), the search path compared as it is, a simple
expression evaluated without the executor, and a variable without bytes (an integer)
kept without a pool. The rest: the call's frame (its variables, FOUND), a nested
statement's Ctx and parameters per expression.

## 10. Review (series 11, docs/fk-functions-review.md)

- K-R4 (2026-12-15): resolution: a schema before pg_catalog on the path wins over a
  built-in; PostgreSQL 19's DETAILs of a failed lookup; an unresolved polymorphic
  candidate makes a call ambiguous.
- K-R5 (2026-12-15): DROP FUNCTION refused or cascading over the views, defaults, checks
  and argument defaults that call it; a non-volatile function's write and an SQL
  function's transaction control refused at the call (functions.c's), not at CREATE.
- K-R6 (2026-12-15): RETURN QUERY takes no casts (convert_tuples_by_position);
  pg_context has the callers' lines (`Session::pl_frames`); EXECUTE of several commands;
  slices assigned.
- K-R7 (2026-12-15): TG_ARGV NULL without arguments; "during function exit"; the stack
  depth's HINT everywhere. A row trigger's queries see the table as at its statement's
  start (the engine's model).
- K-R8 (2026-12-15): a procedure's COMMIT leaves no fresh transaction for the client's
  next statement.
- K-R9 (2026-12-15): a C++ function's `query()` refuses a write in a non-volatile
  function and in one whose registration lacks `sql::writes` (F-L3, F-L10; the
  statement's word from its preparation, `NestedStmt::writes`).
- K-R10 (2026-12-15): random() out of eval (its frame 6.3 kB to 2.2 kB, PL/pgSQL's
  recursion 108 calls to 194); user functions' depth is the stack's check (MaxStackDepth
  stays 2 MiB: fibers; a deeper recursion wants an explicit call stack); a C++
  function's registration lives in its Registrar (no leak).
