# Series 11: adversarial review of foreign keys and user functions

Status: started 2026-12-15 (the user: «Потом, после всего, 10 раундов adversarial testing
по FK и функциям»). Rounds K-R1 to K-R10 over docs/sql-foreign-keys-design.md (FK1–FK4)
and docs/sql-functions-design.md (F1–F7). Each round tries to break what one part
promises, through its laws, its inputs, its failures and its stores; it fixes what
breaks, with a test, and logs what held.

## Plan

| round | focus |
|---|---|
| K-R1 | FK laws L1–L3 against hostile statements: self-references, cycles of CASCADE, a key changed twice in one statement, multi-row UPDATE swapping keys, MATCH FULL, NULLs, types compared across (int/bigint/numeric, text/varchar) |
| K-R2 | FK against transactions and stores: deferred checks with savepoints, ROLLBACK TO, EXCEPTION blocks, PL COMMIT, both stores' reopen, PREPARE, temp tables |
| K-R3 | FK DDL: ALTER TABLE (type change, drop column, rename), DROP ... CASCADE, TRUNCATE, partitions/inheritance refusals, NOT VALID/VALIDATE, the catalog (pg_constraint, information_schema) after each |
| K-R4 | function resolution: overloads, defaults, named args, VARIADIC, polymorphic families, implicit casts, unknown literals, search_path; against PostgreSQL by pgdiff |
| K-R5 | SQL functions: inlining semantics, SETOF, OUT records, volatility, STRICT, recursion depth, errors' CONTEXT, functions changed or dropped while cached |
| K-R6 | PL/pgSQL: control flow, exceptions (nested, rethrow, GET DIAGNOSTICS), records and rows, dynamic EXECUTE, cache invalidation on DDL |
| K-R7 | triggers: order, recursion, row changes in BEFORE, TG_* variables, triggers with FK actions, statement triggers with transition tables (refused?), INSTEAD OF |
| K-R8 | procedures and transactions: COMMIT/ROLLBACK in loops, cursors across commits, SECURITY DEFINER/SET, errors after a commit, msqld sessions |
| K-R9 | C++ functions (F3): registry misuse, types, NULLs, errors, sets; the server's threads under TSan |
| K-R10 | resources and limits: deep recursion, huge VARIADIC, many functions/triggers, memory under ASan, msqld cancel during functions |

## K-R1. The laws L1–L3 against hostile statements

Compared with PostgreSQL 19 by pgdiff: keys swapped in one statement (NO ACTION passes,
RESTRICT fails: L3), self-references with CASCADE (a row referencing itself, a chain of
four), a cycle of ON DELETE CASCADE between two tables, SET DEFAULT to a missing parent,
`SET NULL (cols)`, MATCH FULL, NULL in a parent's unique key, keys of other types (bigint
and numeric, -0 and NaN, arrays), five tables of CASCADE over 1,000 rows, an upsert
changing a parent's key; then the child's triggers in an action, a trigger's error, DML
from a trigger during a cascade. Input `foreign_keys_hostile.sql`, 209 units, all equal.

- **Defect 1:** an action (ON DELETE CASCADE, ON UPDATE CASCADE, SET NULL, SET DEFAULT)
  changed the child's rows without its triggers: a BEFORE ROW trigger could not change
  or keep a row, an AFTER trigger saw nothing, a BEFORE trigger making the cascaded row
  invalid went unchecked. PostgreSQL's action is a DELETE or UPDATE of the child (its RI
  query). **Fix:** `fk_check_parent` takes the statement (`Prepared`) and fires the
  child's triggers as PostgreSQL 19's batched RI query does: BEFORE and AFTER STATEMENT
  once an action, even when no child row matched (a parent's key was removed or
  changed); BEFORE ROW per row (NULL keeps the row; a changed row is written as
  changed, its constraints and foreign keys checked); AFTER ROW after the writes; a
  trigger's error with the action's CONTEXT; a row a trigger changed or removed is
  27000 (GetTupleForTrigger's).
- **Defect 2:** a text or varchar column referencing a character(n) key was refused
  (42804 "incompatible types"); PostgreSQL takes it (an implicit cast, bpchar's
  equality: trailing spaces not compared). **Fix:** taken; the child's value cast to
  character(n) without the check that it casts back; the child's rows of a parent's key
  found by a set of their values without trailing spaces (`ChildRefs::pad`), not an
  index.
- **Defect 3:** an action's CONTEXT lacked the cast PostgreSQL's ri_GenerateQual puts on
  a child column of another type than the equality's (`"k"::pg_catalog.text`), and an
  error casting the parent's new key to the child's type (CASCADE into varchar(3)) had
  no CONTEXT. **Fix:** both.
- **Defect 4 (not FK):** `INSERT INTO | UPDATE | DELETE FROM` a relation that does not
  exist gave 42P01 without the name's position. **Fix:** placed (parserOpenTable's).
- Held: L1–L3 in every case above; the cascades' counts and rows; RESTRICT against NO
  ACTION on a swap; MATCH FULL's mix; NaN and -0 keys (an image change cascades).
- Not FK, known: UNIQUE checked at the statement's end (`UPDATE p SET id = 3 - id`
  passes here); `UPDATE ... FROM` and data-modifying WITH are not in the grammar;
  stack depth's HINT.

## K-R2. Foreign keys against transactions

Compared with PostgreSQL 19 by pgdiff: deferred checks with savepoints (rolled back,
released), SET CONSTRAINTS by name and ALL, EXCEPTION blocks catching a key's error and
undoing a deferred key, a procedure's COMMIT and ROLLBACK, cascades under ROLLBACK TO,
temporary tables, ON COMMIT, PREPARE TRANSACTION. Input `foreign_keys_transactions.sql`,
122 units, all equal.

- **Defect 1:** outside a transaction block a deferred key was checked at once: a
  function inserting the child and then the parent failed (`SELECT f()`), a procedure
  failed at its first statement instead of its COMMIT, and the error had the
  statement's CONTEXT. PostgreSQL's statement runs in its own transaction, whose commit
  checks them. **Fix:** a key is deferred in any transaction; a statement outside a
  block checks its keys at its end (before its ON COMMIT actions); a procedure's COMMIT
  checks them (the error "at COMMIT", the transaction rolled back); its ROLLBACK
  forgets them.
- **Defect 2:** SET CONSTRAINTS in a function did nothing (run_ddl took it as no
  statement); outside a block it was refused with the top level's WARNING. **Fix:** run;
  the WARNING at the top level only (WarnNoTransactionBlock).
- **Defect 3:** SET TRANSACTION in a function did nothing. **Fix:** in a block, the
  modes after a query (25001 as check_transaction_isolation's); outside one, 25001 for a
  change, except in a procedure's transaction its COMMIT began with no query yet.
  (PostgreSQL's default isolation is read committed, the engine's serializable: the
  same statement fails for the other level.)
- **Defect 4:** a temporary table ON COMMIT DELETE ROWS referenced by one that is not
  was emptied at the commit, its children left referencing nothing (L1). **Fix:**
  0A000 "unsupported ON COMMIT and foreign key combination" with PostgreSQL's DETAIL
  (heap_truncate_check_FKs), the commit rolled back.
- **Defect 5:** PREPARE TRANSACTION was refused before its deferred checks; PostgreSQL
  checks them first. **Fix:** checked first.
- Held: savepoints' deferred keys (ROLLBACK TO drops them, RELEASE keeps them), EXCEPTION
  blocks (a key queued in a block rolled back is gone), cascades rolled back to a
  savepoint, temporary and permanent tables apart (42P16 both ways), a procedure's
  ROLLBACK.
- Costs: a single-row INSERT with a foreign key, release msql, per statement with its
  parse: 320,103 before, 304,499 after (noise; the statement's end adds an empty map's
  test).

## K-R3. DDL around foreign keys

Compared with PostgreSQL 19 by pgdiff: dropping a referenced or a referencing column
(with and without CASCADE), renaming a parent and its columns, TRUNCATE of a parent
(alone, with its child, CASCADE, a self-reference), NOT VALID and VALIDATE, DROP TABLE
of a parent, both in one DROP, keys on a unique index and on a unique constraint whose
columns are in another order, a column twice, a self-reference through UNIQUE, ADD
FOREIGN KEY over rows that violate it, ADD COLUMN ... DEFAULT ... REFERENCES,
information_schema, DROP SCHEMA of a parent. Input `foreign_keys_ddl.sql`, 98 units, 92
equal (the rest: ALTER TABLE DROP CONSTRAINT of a key, not in the engine; a NOT NULL
constraint's name after a rename).

- **Defect 1:** a foreign key on a unique index that is no constraint (CREATE UNIQUE
  INDEX) gave the index's name as information_schema.referential_constraints'
  unique_constraint_name, and pg_constraint.conindid 0. **Fix:** the view's columns
  of the unique constraint NULL (its LEFT JOIN); conindid the index's OID.
- **Defect 2:** DROP SCHEMA of a schema with objects gave no DETAIL and no HINT, and
  its CASCADE's NOTICE listed the objects in another order and named a function and a
  foreign key's parent without their schema. **Fix:** findDependentObjects' order
  (each object by its RID, then what outside depends on it, depth first: foreign keys
  of other tables, views), getObjectDescription's names (a schema when the search path
  does not find it), reportDependentObjects' DETAIL and HINT. A DROP TABLE's line of a
  foreign key names its tables the same way.
- Held: L5 (a parent's DROP 2BP01 with PostgreSQL's DETAIL, CASCADE drops the key only;
  TRUNCATE of a parent alone 0A000, with its child or CASCADE taken), NOT VALID rows not
  checked until VALIDATE (23503 then), ADD FOREIGN KEY over violating rows refused, a
  dropped column takes its key, renames reach pg_get_constraintdef.
- Not FK, known: ALTER COLUMN TYPE, RENAME CONSTRAINT, DROP NOT NULL, SET UNLOGGED,
  partial indexes are not in the grammar.

## K-R4. A call's resolution

Compared with PostgreSQL 19 by pgdiff: overloads over integer, numeric, float, text and
unknown literals, defaults against a shorter overload, named and mixed notation (a name
twice, a name and a position, a name not there), polymorphic against concrete, VARIADIC
against fixed, two schemas on the search path in both orders, a user function shadowing
a built-in, implicit casts, row types, ambiguity through casts, DROP FUNCTION's lookup.
Input `functions_resolution.sql`, 76 units, all equal.

- **Defect 1:** a search path naming pg_catalog after a schema (`SET search_path =
  public, pg_catalog`) did not let that schema's `abs(int)` win over the built-in.
  **Fix:** a function of the name in a schema before pg_catalog is tried first; the
  built-in after it.
- **Defect 2:** a failed lookup by names gave "No function of that name accepts the
  given argument names." where PostgreSQL 19 says why: "In the closest available
  match, an argument was specified both positionally and by name." or "... not all
  required arguments were supplied."; and a name found only in schemas off the path gave
  no DETAIL ("A function of that name exists, but it is not in the search_path.").
  **Fix:** both (polymorphism.sql: two more units equal).
- **Defect 3:** `o4('x')` with `o4(anyelement)` and `o4(int)` chose `o4(int)` and failed
  casting 'x'; PostgreSQL's polymorphic candidate stays one, and neither wins: 42725 "is
  not unique". **Fix:** so, unless a candidate has a string type at the unknown argument
  (func_select_candidate's string category).
- **Defect 4:** DROP FUNCTION IF EXISTS's NOTICE named the types as format_type does;
  PostgreSQL's names them as written (`nothere(pg_catalog.int4)`). **Fix:** so.
- Open: domains and a record argument to a row type's parameter (`orr(row(1, 'x'))`)
  are not in the engine (no cast to a table's row type).

## K-R5. SQL functions

Compared with PostgreSQL 19 by pgdiff: SETOF a table, OUT records, RETURNS TABLE, STRICT
with sets, volatility, the last statement's rows (none, several, DML RETURNING, void),
results of other types, recursion to the stack's limit, polymorphic SETOF, a function
replaced and dropped under a view, parameters shadowing columns, errors' CONTEXT, a
composite result, defaults calling functions, functions in a CHECK and a DEFAULT, LATERAL,
BEGIN ATOMIC bodies. Input `functions_sql_hostile.sql`, 95 units, 93 equal (PostgreSQL
inlines `SELECT 1 / x` at planning: its CONTEXT says "during inlining").

- **Defect 1 (L-dependency):** DROP FUNCTION dropped a function a view, a column's
  default, a CHECK constraint or another function's argument default calls; the view
  then failed, the table's inserts failed. PostgreSQL records these dependencies.
  **Fix:** DROP FUNCTION binds the views, defaults, checks and argument defaults (the
  binder records the functions it binds, `Binder::used_fns`): 2BP01 with
  reportDependentObjects' DETAIL and HINT; CASCADE drops the views (and theirs), the
  defaults, the checks and the functions, the NOTICE in PostgreSQL's order.
- **Defect 2:** a write in an IMMUTABLE or STABLE SQL function was refused at CREATE;
  PostgreSQL takes the CREATE and refuses the call (init_execution_state), with CONTEXT
  "SQL function "f" statement N". **Fix:** so.
- **Defect 3 (found by 1):** ALTER TABLE DROP CONSTRAINT of a CHECK was refused (0A000).
  **Fix:** taken (kept in the table's SQL: a reopen has it).
- Held: SETOF and TABLE functions in FROM and in the select list, STRICT's NULL and empty
  set, the last statement's rows, result types (bigint from int, 42P13 for text),
  recursion (54001), CREATE OR REPLACE's checks, CONTEXT lines nested.
- Open: `(f()).*`; BEGIN ATOMIC bodies' dependencies on what they call.

## K-R6. PL/pgSQL

Compared with PostgreSQL 19 by pgdiff. Input `plpgsql_hostile.sql` (76 units, 75 equal):
nested exception blocks (rethrow, GET STACKED DIAGNOSTICS), what a handler undoes, RAISE
and ASSERT forms, records and %ROWTYPE (unassigned, missing fields, STRICT), dynamic
EXECUTE (format with %I, a hostile table name, INTO STRICT), plans across ALTER TABLE
and DROP TABLE, labelled loops with CONTINUE and EXIT, FOREACH, RETURN NEXT and QUERY,
INOUT, scoping, constants and NOT NULL, CASE without ELSE, a missing RETURN, slices.
Input `plpgsql_errors_hostile.sql` (56 units, 54 equal): a loop over a table it changes,
handlers in loops, SQLSTATE and SQLERRM, a handler's own error, conditions by code,
unknown conditions, CONTEXT chains through PL/pgSQL and SQL functions, ASSERT caught,
dynamic SQL (quote_literal, quote_nullable, NULL, several commands, too few parameters),
RETURN QUERY's shape and types, OUT in SETOF, a long string, pg_context, STRICT with
print_strict_params.

- **Defect 1 (L-types):** RETURN QUERY cast the query's columns to the result's: a bigint
  column returned as integer, `'x'::text` failed as an integer's input. PostgreSQL's
  convert_tuples_by_position takes no casts: 42804 "structure of query does not match
  function result type", DETAIL "Returned type bigint does not match expected type
  integer in column "" (position 1).", with the query's CONTEXT line. **Fix:** so (an
  unknown literal's column as text, the parser's).
- **Defect 2:** GET DIAGNOSTICS pg_context gave only the function's own line; PostgreSQL's
  has its callers' (each at the statement it runs). **Fix:** the session keeps its
  PL/pgSQL calls running (`Session::pl_frames`), each at its statement.
- **Defect 3:** EXECUTE of several commands ('select 1; select 2') was refused ("cannot
  insert multiple commands into a prepared statement"); SPI_execute runs them, the last
  one's result the statement's. **Fix:** so, without USING.
- **Defect 4:** a slice's assignment (`a[1:2] := '{7,8}'`) did not parse. **Fix:**
  array_set_slice's for one dimension: NULLs to its end, "source array too small",
  "upper bound cannot be less than lower bound" (2202E), a NULL source leaves the array.
- **Defect 5:** an unknown exception condition had no CONTEXT "compilation of PL/pgSQL
  function "f" near line N". **Fix:** so.
- Held: handlers undo their block's writes only, variables keep their values in a handler,
  SQLSTATE in handlers, an error in a handler propagates, ASSERT with
  plpgsql.check_asserts, loops over changing tables, RETURN NEXT with OUT, recursion's
  limit, 200 kB strings.
- Open: the CONTEXT line "PL/pgSQL expression" for an error in an expression's callee
  (PostgreSQL's only while planning it); a dynamic statement's parameter error placed;
  "There is no function of that name." for a name no built-in has (the engine has no
  catalog of built-in names); multidimensional arrays and lower bounds other than 1
  (the engine's arrays, P1); CREATE TYPE ... AS (composite types).
- pgdiff: plpgsql_regress 4 units, plpgsql_array 2, plpgsql_record 1 equal now.

## K-R7. Triggers

Compared with PostgreSQL 19 by pgdiff. Input `triggers_hostile.sql`: the order of
triggers (by name, BEFORE and AFTER, ROW and STATEMENT, a statement of no rows), BEFORE
changing a row, skipping it, colliding a key, returning a row of another shape, recursion
bounded and unbounded, TG_ variables and arguments, WHEN conditions (OLD in INSERT's,
NEW in a statement's refused), UPDATE OF, a trigger on a dropped function, a trigger
function called directly, a non-trigger function as one, an AFTER trigger's error,
DISABLE and ENABLE, INSTEAD OF on views (RETURNING, refusals), FK actions firing the
child's triggers. Input `triggers_effects_hostile.sql`: what a row trigger's queries see,
BEFORE DELETE skipping, TRUNCATE triggers, ON CONFLICT's triggers, DDL in a trigger on its
own table, a trigger updating or deleting the row it fires for, COPY's triggers, names
(duplicate, CREATE OR REPLACE, rename), temporary tables, LANGUAGE sql refused.

- **Defect 1:** TG_ARGV of a trigger without arguments was an empty array; PostgreSQL's
  is NULL. **Fix:** so.
- **Defect 2:** a BEFORE ROW trigger's row of another shape had no CONTEXT; PostgreSQL's
  says "PL/pgSQL function f() during function exit". **Fix:** so.
- **Defect 3 (all of the engine):** "stack depth limit exceeded" had a DETAIL of the
  engine's ("The statement nests deeper than 2048 kB of stack."); PostgreSQL's has the
  HINT about max_stack_depth (the SQL functions' depth already had it). **Fix:** the
  HINT everywhere.
- Model: a row trigger's queries see the table as at the statement's start (the engine's
  statement writes its rows at its end, docs/sql-engine-design.md); PostgreSQL's BEFORE
  ROW trigger sees the rows the statement changed before it. AFTER triggers see the same.
- Open: transition tables (REFERENCING, F5's refusal); `pg_trigger.tgargs` is text, not
  bytea (no bytea in the engine's catalog); TG_ARGV's lower bound is 1, not 0 (the
  engine's arrays, P1; `tg_argv[i]` reads as PostgreSQL's); DROP TABLE in a trigger names
  the table, PostgreSQL its index first.

## K-R8. Procedures and transactions

Compared with PostgreSQL 19 by pgdiff (input `procedures_hostile.sql`): COMMIT and
ROLLBACK in loops, a FOR loop's query across commits, an error after a commit, COMMIT in
an exception block (2D000), in a function, in a transaction block, nested CALLs, SET
TRANSACTION before and after COMMIT, COMMIT AND CHAIN, a SET clause, INOUT and OUT of
CALL and DO, DO with COMMIT, a cursor across COMMIT, a deferred key checked at a
procedure's COMMIT, SAVEPOINT refused, SQL procedures. Over msqld by psycopg
(tests/drivers): a CALL with commits in autocommit, the same in the driver's transaction
(2D000, the transaction still the driver's), an error after a COMMIT.

- **Defect 1 (L-transaction):** a procedure's COMMIT left its "fresh transaction" mark
  for the client's next statement: SET TRANSACTION ISOLATION LEVEL first in another
  procedure was taken as nothing (PostgreSQL: 25001 "must be called before any query",
  the CALL its query). **Fix:** a client's statement clears the mark.
- **Defect 2:** COMMIT, ROLLBACK and the other transaction control in an SQL function or
  procedure was refused at CREATE; PostgreSQL's CREATE takes it and the call refuses it
  (functions.c), CONTEXT "SQL function "p" statement N". **Fix:** so.
- Model: the engine's isolation is serializable (current_setting gives it); PostgreSQL's
  default read committed.
- Open: PL/pgSQL's unnamed portals are numbered by the engine's own count ("<unnamed
  portal 1>" where PostgreSQL's counts its CALL's portal too).

## K-R9. C++ functions

Unit tests (`sql_cxx_functions_test.cpp`, "writes and queries against the laws") with
functions registered by the test: a C++ function writing through `query()` without
`sql::writes`, one declared STABLE writing, a query's errors (syntax, a runtime error
after a write, several commands), recursion through queries, a C++ function's writes in
an EXCEPTION block. Against PostgreSQL by pgdiff (PL/pgSQL in place of C++): a STABLE
SQL function and an IMMUTABLE PL/pgSQL function calling a VOLATILE one that writes, a
CHECK calling one (PostgreSQL takes all three; the engine the same). msqld `--threads 4`
built with TSan: 12 sessions calling C++ functions that write, read through queries,
return sets and notices, PL/pgSQL around them with EXCEPTION, transactions, and a cancel
of a long C++ set: no report, no error, the rows as written.

- **Defect 1 (L-routing, F-L10):** a C++ function not registered as writing could write
  through `FunctionContext::query`: the embedded library took it, and msqld, routing the
  statement as a read, ran it where reads run. And a C++ function declared STABLE or
  IMMUTABLE could write (F-L3). **Fix:** `query()` refuses a statement that writes in a
  non-volatile function ("INSERT is not allowed in a non-volatile function") and in one
  whose registration lacks `sql::writes` (0A000 with DETAIL and HINT). The statement's
  word comes from its preparation (`NestedStmt::writes`), no second parse.
- Held: STRICT and std::optional parameters, sets and the interrupt, a query's errors as
  the call's with the statement's writes undone, recursion bounded (54001), F-L5's undo
  of a C++ function's writes.

## K-R10. Resources and limits

Compared with PostgreSQL 19 by pgdiff (`functions_limits_hostile.sql`): VARIADIC of
200000 elements, NULL and empty; a function of 20 arguments; 200 overloads made by a
DO loop; 300 BEFORE triggers on one table over 2000 rows; a PL/pgSQL SETOF of 300000
rows and RETURN QUERY of 200000; recursion (fact, fib); a string doubled 22 times; 20000
EXCEPTION blocks (subtransactions) in a loop; statement_timeout in a PL/pgSQL loop and
in an SQL function's query; 5000 cursors opened and closed.

- **Defect 1 (L-stack, F-L9):** a PL/pgSQL recursion stopped at 108 calls (54001) where
  PostgreSQL's reaches 700 (`fact(200)` failed): eval's frame was 6464 bytes, 5000 of
  them a `std::random_device` of random()'s case (a local of the switch is a part of
  every eval's frame; a call passes two to three evals). **Fix:** random() out of eval
  (`random_unit`, noinline): eval's frame 2336 bytes; PL/pgSQL's recursion 194 calls.
  Cost (build/release msql, `perf stat -e instructions:u`, the median of 5, less
  `SELECT 1`'s): `SELECT sum(a * 2 + 1 - a % 7) FROM generate_series(1, 300000) a`
  581.42 M before, 583.46 M after (+0.35%, 6.8 instructions a row, about 1.5 an
  eval: the same prologue, other spills in the switch's cases); with 20000 calls of
  a PL/pgSQL function 691.68 M, 694.25 M. Eval's frame in build/release 6336 bytes
  before, 2208 after.
- **Defect 2:** user functions' depth had a second limit of its own, 400 calls, with a
  HINT written out ("currently 2048kB"). **Fix:** the stack's check is the limit
  (`stack_depth_error()`); a count of 4000 calls a net under it.
- Decided (2026-12-15): statements run on fibers, a deep stack is not an option; the
  stack's budget stays 2 MiB (MaxStackDepth). A deeper recursion of user functions, if
  wanted, runs the calls' frames in a structure of their own (heap), not on more stack.
- Open: recursion depth against PostgreSQL's (PL/pgSQL 194 calls, PostgreSQL's 700 to
  1000; SQL functions 150 to 200, PostgreSQL's more than 1000): an explicit call stack
  (above), or smaller frames on the path (eval 2.3 kB, the executor's run 1.7 kB, a
  statement's run 0.8 kB a call).
- **Defect 3:** every C++ function's registration (`MEMORIA_SQL_FUNCTION`) was made by
  `new` and never freed: LeakSanitizer's report at each exit of msql (28 objects).
  **Fix:** the registration is a member of its static Registrar.
- ASan (build/asan msql, detect_leaks): the series' eleven pgdiff inputs, no report.
- Held: the sizes above run in bounded memory, the timeout stops the loops, the
  subtransactions' undo, cursors closed.

## Series 11: the result

Ten rounds, 2026-12-15. Defects found and fixed: K-R1 3, K-R2 5, K-R3 4, K-R4 4, K-R5 3,
K-R6 5, K-R7 3, K-R8 2, K-R9 1, K-R10 3. The ones of a law: FK actions without the
child's triggers (K-R1), deferred keys outside a block checked at once (K-R2), DROP
FUNCTION under its dependents (K-R5), RETURN QUERY's casts (K-R6), a procedure's COMMIT
leaking its mark (K-R8), C++ functions writing without sql::writes (K-R9, routing in
msqld), PL/pgSQL recursion at 108 calls (K-R10). Eleven pgdiff inputs of the series run
in ctest (label pgdiff), their known differences in tests/pgdiff/expected with reasons.
Open, by area: transition tables; composite types (CREATE TYPE ... AS); domains;
multidimensional arrays and lower bounds; a catalog of built-in function names; the
recursion depth (an explicit call stack, decided against deeper stacks).
