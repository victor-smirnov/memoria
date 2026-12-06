# Testing the SQL engine, msqld and the bindings

Status: accepted, 2026-12-06. The user's request: "Нужно хорошенько всё потестировать.
Составь план и следуй по нему" (each look at the engine so far turned into fixes: test it
systematically instead).

## Why

The engine's tests so far check what each stage built: the sqllogictest corpus
(tests/sql/slt), unit tests, the drivers' conformance on chosen programs. They do not say what
a user meets first. The psql demo (examples/sql/psql-demo) found five gaps in its first run,
in the most common things (`\dt`, `\d`, `PREPARE`). This plan looks for the differences
systematically, with PostgreSQL as the oracle, before more features are added.

## The oracle and the findings

**Oracle.** PostgreSQL 19 (the system's binaries; a temporary cluster for each run, never
the system's cluster). The same input goes to msqld (or the embedded engine) and to PostgreSQL;
the outputs are compared statement by statement.

**Findings.** Each difference is one of:

- **B**, a bug: the engine does something PostgreSQL does, wrongly (a wrong result, a crash,
  a hang, a wrong error). Fixed, with a regression test, in the stage that found it.
- **G**, a gap: a feature the engine does not have. Fixed in the stage when it is cheap or
  common (a psql command, a driver's query, a frequent function); otherwise listed here
  with its priority.
- **D**, an intended difference (UTC as the only zone, serializable isolation, one writer).
  Listed in docs/sql-pg-compat-design.md, and normalized by the harness.

A stage ends with its findings triaged, its B and chosen G fixed, the full ctest green, a
commit, and the table below updated.

## Stages

**V0. Finish what is open.** `COLLATE`, `pg_get_userbyid`, `generate_series` of timestamps
(found by the demo, half done) with unit tests; `PREPARE` / `EXECUTE` / `DEALLOCATE` at the
SQL level, in the engine and in msqld's session (one namespace with the protocol's named
statements, as PostgreSQL's), checked against PostgreSQL. The demo as a ctest.

**V1. The differential harness** (`tests/pgdiff`). A script runs a `.sql` file through psql
against msqld and against a temporary PostgreSQL cluster, splits both transcripts by
statement, and reports each statement as equal, different, or refused by Memoria with a
feature error (0A000, 42883 "does not exist" of a function or type). An expected-differences
file per input holds the known D. ctest (label `pgdiff`) runs the curated inputs and fails on
a new difference; a report mode runs large corpora and writes a table.

**V2. psql's commands.** `\d` and its family (`\dt \di \dv \dn \df \dT \du \l \d+ \dS`),
`\x`, `\conninfo`, `\copy` (when COPY exists), tab completion's queries, on a schema with
every kind of object the engine has. These are psql's catalog queries: they cover the
catalog emulation.

**V3. PostgreSQL's regression corpus.** `src/test/regress/sql` of PostgreSQL 19's source,
the files of the engine's scope (types: boolean, char, varchar, text, int2, int4, int8,
float4, float8, numeric, date, time, timestamp, timestamptz, interval, arrays; queries:
select, select_distinct, select_having, select_implicit, case, union, join, subselect, with,
aggregates, window, limit; changes: insert, update, delete, create_table, create_index,
create_view, alter_table, namespace; sessions: transactions, portals, prepare, errors), each
through the harness. The output is a table of files with their statements equal, different
and refused. Differences are triaged by root cause, most frequent first: one cause usually
explains many statements.

How V3 runs (PostgreSQL's source is not in the repository: its tarball, unpacked anywhere):

    R=postgresql-19.0/src/test/regress
    python3 -I tests/pgdiff/regress_setup.py $R > setup.sql   # test_setup.sql's tables, COPY as INSERTs
    python3 -I tests/pgdiff/pgdiff.py --safe --setup setup.sql --timeout 600 --report v3.md $R/sql/{boolean,...}.sql

V3's run (2026-12-06), 40 files, 12 264 statements: first 3676 equal, 3909 refused, 4679
different (with.sql hung msqld); after the fixes below 4351 equal, 2850 refused, 5063
different, no hang (EXPLAIN's statements now run and differ: the plans are the engine's). Most
of the rest are cascades of a few gaps: TEMP tables not shadowing (F30), `UPDATE ... FROM`
(F29), functions and types (F26), partitions and inheritance (F25), `ALTER TABLE` (F27).

`--safe` keeps psql's harmless meta-commands only (no `\!`, backticks, `\g file`) and runs
PostgreSQL as a role without superuser; `--setup` runs the script quietly on both sides first.

**V4. Values through every client.** A matrix of types and edge values (integer limits,
NaN and infinities, numeric precision and scale, dates BC and infinity, timestamps' range,
intervals, Unicode text, empty and large bytea, NULLs, arrays of each), written and read
through each client (psql, msql, pgjdbc, psycopg, asyncpg, node-postgres, and the embedded
C, Python, Node and Java packages), compared with PostgreSQL's.

How V4 runs (tests/values, ctest `values.matrix`, label `values`): matrix.tsv holds 132
values of 36 column types (a type and a SQL expression a line). Each client writes a value
as a literal into a table of its type, reads it back as the client's value (psql and msql:
as they print it), writes that value again as a parameter (psql and msql: through its text,
`x::text::type`) and asks the server whether the two are the same (`x::text`). The lines
of a client against msqld (psql, msql, psycopg in text, binary and raw text, asyncpg,
node-postgres, pgjdbc) or embedded (the C API through ctypes, the Python, Node and Java
packages, msql) are compared with the same client's against PostgreSQL, an embedded
package's with its stock driver's. expected.txt lists the differences known.

    python3 -I tests/values/run.py MSQLD BUILD WORKDIR --report report.md [--only CLIENT,...]

V4's run (2026-12-06): 13 clients; first 33 to 150 lines differed per client, the server's
part (F44, F45, F47, F51) in every one; after the fixes only the gaps listed in expected.txt
(F46, F48, F49, F50, F56), 33 to 54 lines a client.

**V5. The server under load and failure.** Many connections at once (lock waits,
`lock_timeout`), `CancelRequest`, clients dropped inside a transaction, `kill -9` and a
restart (the data of the last checkpoint, nothing else), a damaged database file (an error,
not a crash), large results (millions of rows) and large values (megabytes), msqld's tests
under ASan and TSan.

**V6. Random differential queries.** A generator of schemas, data and queries (joins,
subqueries, aggregates, windows, NULLs, expressions over every type), each query run by the
engine and by PostgreSQL and the results compared as multisets; and SQLancer's ternary logic
partitioning as a self-check (a query's rows = the rows of its WHERE p, NOT p and p IS NULL
parts). A short run in ctest, long runs on demand.

**V7. Datalog.** The 38 Soufflé tests left out (doc 5.2), random programs against Soufflé
(~/sandbox/souffle), the DBSP checks over random updates.

**V8. Claims.** Each claim of kb/embedded-sql.md and the design documents' "as built"
sections is shown by an example or a test, or corrected.

Order: V0, V1, V2, V3 (the largest yield), V4, V5, V6, V7, V8.

## Findings

| # | Stage | Kind | Finding | State |
|---|---|---|---|---|
| F1 | kb example | B | DML parameters bound before the statement's first run kept the type unknown: a date column refused them | fixed 561019026 |
| F2 | demo | G | `pg_get_userbyid` missing: psql's `\dt`, `\di`, `\dv` fail | fixed V0 |
| F3 | demo | G | `expr COLLATE name` not parsed: psql's `\d table` fails | fixed V0 (default, C, POSIX, ucs_basic; others 42704) |
| F4 | demo | G | `generate_series` of dates and timestamps with an interval step | fixed V0 |
| F5 | demo | G | SQL `PREPARE` / `EXECUTE` | fixed V0: the engine's, one namespace with msqld's protocol statements, `pg_prepared_statements` |
| F6 | demo | G | a unique or check violation has no DETAIL (PostgreSQL: "Key (id)=(1) already exists.", "Failing row contains (...)") | fixed V0: errors carry a DETAIL (`sql_detail`, ErrorResponse 'D') |
| F7 | demo | G | a lock wait past `lock_timeout` says "could not obtain the database ..."; PostgreSQL's 55P03 says "canceling statement due to lock timeout" | fixed V0: PostgreSQL's message, the reason in the DETAIL |
| F8 | V2 | G | `E'...'` strings not parsed (psql's `\dn+`, `\dp` send them) | fixed V2 |
| F9 | V2 | G | psql's describe queries: catalogs (pg_policy, pg_statistic_ext, pg_rewrite, pg_trigger, pg_inherits, pg_publication*, pg_opclass, pg_opfamily, `pg_database.datlocale`), functions (`pg_size_pretty`, `pg_get_function_arguments`, `pg_*_is_visible`, `pg_relation_is_publishable`, `pg_get_statisticsobjdef_columns` and the other definitions of absent objects, `pg_available_extensions()`), PostgreSQL 18's NOT NULL constraints in pg_constraint, `rolreplication`, the public schema's owner | fixed V2 |
| F10 | V2 | G | a table's column of an array type is refused | fixed V3: stored as the array's bytes; a key or an index over one is refused (0A000) |
| F11 | V2 | G | an index's `DESC` is not kept (`\d` shows `btree (amount)`) | open, low |
| F12 | V2 | D | a CHECK's and a view's text as written, not deparsed as PostgreSQL's ruleutils does (`CHECK ((amount > 0))` vs `CHECK (amount > 0::numeric)`) | listed |
| F13 | V0 | G | `EXPLAIN EXECUTE`, `CREATE TABLE ... AS EXECUTE` | open, low |
| F14 | V0 | G | errors have no SCHEMA/TABLE/COLUMN/CONSTRAINT NAME fields (psycopg's `diag`, pgjdbc's `ServerErrorMessage` read them) | open, medium |
| F15 | V0 | G | the C API (and the Python, Node, Java packages) give no error's DETAIL | fixed V4: `msql_errdetail`, `msql_stmt_errdetail`; psycopg's `diag.message_detail`, node-postgres's `detail`, pgjdbc's `Detail:` line |
| F16 | V3 | B | a recursive CTE whose recursive term does not read it looped forever (with.sql hung msqld) | fixed V3: bound as a plain UNION |
| F17 | V3 | B | `t.*` of a join `USING (k)` gave the merged columns, not t's own | fixed V3 |
| F18 | V3 | B | a CREATE TABLE AS of an array column made a table the catalog could not load again: the next containers' numbers were reused ("Container with name ... already exists") | fixed V3 with F10 |
| F19 | V3 | B | ORDER BY an array (and a record, a reg type) sorted by bytes, not by compare() | fixed V3 |
| F20 | V3 | B | an untyped literal assigned to an array column lost the elements' type (`ns[2]`: "a value of type unknown") | fixed V3 |
| F21 | V3 | B | a set operation of arrays lost the elements' type ("cannot cast type integer to unknown") | fixed V3 |
| F22 | V3 | B | a cast's column name: `(1+2)::int8` was `?column?`, `'{1}'::int[]` `unknown[]` (PostgreSQL's FigureColname: `int8`, `int4`) | fixed V3 |
| F23 | V3 | G | syntax PostgreSQL's tests use everywhere: `EXPLAIN (options)`, `EXPLAIN ANALYZE / VERBOSE`, `SET x TO on`, `SET SESSION`, `BEGIN` / `START TRANSACTION` / `SET TRANSACTION` modes, `SET SESSION CHARACTERISTICS`, `FOR UPDATE / SHARE ...`, `WITH ... [NOT] MATERIALIZED`, `CREATE INDEX ... USING btree / hash`, `ANALYZE` / `VACUUM` / `REINDEX`, reserved words as labels after AS, `DEFAULT` in VALUES and SET, `INSERT ... DEFAULT VALUES` | fixed V3: READ ONLY is kept and writes fail (25006); the other modes and the locks are had (one transaction at a time); `FORMAT` other than TEXT and access methods other than btree and hash are refused |
| F24 | V3 | G | the planner's settings (`enable_*`, costs, `work_mem`, parallelism, `jit_above_cost`, ...) unknown | fixed V3: kept and shown, not read |
| F25 | V3 | G | partitioned tables (`PARTITION BY`), inheritance | open, medium |
| F26 | V3 | G | `CREATE FUNCTION` / procedures, triggers, `CREATE TYPE`, domains, sequences and serial | open, high (sequences and serial: ORMs' schemas), the rest medium |
| F27 | V3 | G | `ALTER TABLE` beyond ADD / DROP / RENAME COLUMN: `ADD CONSTRAINT`, `ALTER COLUMN TYPE / SET DEFAULT / SET NOT NULL`, ... | open, high |
| F28 | V3 | G | window functions' `WINDOW` clause and frame `EXCLUDE` | open, medium |
| F29 | V3 | G | `UPDATE ... FROM`, `DELETE ... USING` | open, high |
| F30 | V3 | G | TEMP tables shadowing permanent ones (pg_temp): many files' later statements read the permanent table | open, high (a session-private schema in msqld needs a design) |
| F31 | V3 | G | `to_char` / `to_number`, `format()`, `random()`, `string_to_table`, `scale`, `min_scale`, `trim_scale`, `isfinite`, `pg_input_is_valid`, `pg_input_error_info` | open, medium |
| F32 | V3 | G | special inputs: `'today'`, `'now'`, `'epoch'`, `'infinity'` of dates and timestamps; `NaN` / `Infinity` of numeric; integer literals `0x`, `0o`, `0b`, `1_000` | open, medium |
| F33 | V3 | G | `AT TIME ZONE`, interval qualifiers (`INTERVAL '1' DAY TO SECOND`), the `"char"` type | open, medium |
| F34 | V3 | G | multidimensional arrays and arrays' lower bounds | open, low |
| F35 | V3 | G | `COMMENT ON`, `CREATE INDEX` on expressions and partial (WHERE), zero-column tables, `WITH (storage parameters)` | open, low |
| F36 | V3 | D | errors with other messages than PostgreSQL's (out-of-range inputs reported as "invalid input syntax", ...) | listed; the SQLSTATE is compared where it matters |
| F37 | V3 | B | the USING column of a RIGHT or FULL join was the left's copy (NULL for the right's unmatched rows) | fixed V3: the right's; COALESCE of both for FULL |
| F38 | V3 | B | a WITH RECURSIVE query reading itself outside a recursive UNION (no UNION, a LIMIT, ORDER BY, the non-recursive term) recursed in the binder until the stack overflowed: msqld crashed | fixed V3: PostgreSQL's errors (42P19, 0A000) |
| F39 | V3 | B | a recursive CTE's body's own WITH was not seen by its terms | fixed V3 |
| F40 | V3 | B | a CTE's or a subquery's untyped column (`'foo'`) stayed unknown, PostgreSQL's is text | fixed V3 |
| F41 | V3 | B | a recursive term with an aggregate over the work table, or reading it in a subquery, on an outer join's nullable side or twice, looped forever (msqld's with.sql timed out) | fixed V3: PostgreSQL's checks (42P19) |
| F42 | V3 | B | `FOR UPDATE` in a recursive query was dropped and the query looped | fixed V3: 0A000, PostgreSQL's |
| F43 | V3 | B | a CTE over an outer query's column, read in a subquery deeper than its WITH, crashed (the correlation frame was the subquery's) | fixed V3: refused (0A000); reading it there is a G, low |
| F44 | V4 | B | `''::bytea` into a bytea column: "cannot cast type bytea to bytea" (the assignment's cast of a bytea) | fixed V4 |
| F45 | V4 | G+B | infinite dates and timestamps refused (0A000); msqld read a binary date or timestamp outside the range as a value (asyncpg writes `date.min` as `-infinity`: stored as 5877612 BC) | fixed V4: PostgreSQL's values and rules (docs/sql-engine-design.md 6.5), binary range checked (22008) |
| F46 | V4 | G | infinite intervals (PostgreSQL 17); `age` and a difference with an infinite timestamp are errors here | open, low |
| F47 | V4 | B | `3.4028235e38::real`, `5e-324::float8`: the literal is numeric and past its 38 digits (22003); float8 to real refused `FLT_MAX` (its check before rounding) | fixed V4: such a literal is a float8 (a D, docs/sql-pg-compat-design.md), float84's checks |
| F48 | V4 | G | numeric past 38 significant digits, numeric `NaN` and `±Infinity` | open, medium |
| F49 | V4 | G | arrays of more than one dimension (`'{{1,2},{3,4}}'`) | open, medium |
| F50 | V4 | G | the types `uuid`, `json`, `jsonb` | open, high |
| F51 | V4 | B | a zone with seconds (`+00:00:00`), and a zone after the era: pgjdbc's BC dates (`0001-12-31 BC -05`) refused (22007) | fixed V4 |
| F52 | V4 | B | msql's aligned output printed a tab and control characters as they are (psql: a tab to the next 8 columns, `\r`, `\xNN`) | fixed V4 |
| F53 | V4 | B | Python package: a `real` as its float's double (0.10000000149011612); text where psycopg raises `DataError` (BC, after 9999, infinite dates, `24:00:00`, an interval past timedelta's range) | fixed V4 |
| F54 | V4 | B | Node package: an interval a plain object (written back: 22007), not postgres-interval's; a `real` as its float's double | fixed V4 |
| F55 | V4 | B | Java package: BC, after 9999 and infinite dates and timestamps refused (22007); a timestamptz before 1582 two days off (no Julian calendar); a `Time` parameter's milliseconds dropped; `24:00:00` refused; `Integer[]` for an `int2[]` | fixed V4: pgjdbc's readings |
| F56 | V4 | G | Java package: an interval's `getObject` is a `String` (pgjdbc's `PGInterval` is pgjdbc's class) | open, low |
| F57 | V4 | G | dollar-quoted strings (`$q$...$q$`) | open, medium |

D findings of V2 normalized by the expected-differences files (tests/pgdiff/expected): sizes
(the engine's pages), ACLs and comments, the catalog's relations being the engine's views
(`\dS pg_class`), one database (`\l`), pg_proc of the types' input functions only (`\df`),
no extensions (`\dx`), empty pg_cast (`\dC`), the server's settings (`\dconfig`),
`\conninfo`, `pg_prepared_statements.statement` without the query string's `;`.
