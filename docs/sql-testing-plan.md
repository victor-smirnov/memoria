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
    python3 -I tests/pgdiff/regress_setup.py $R > setup.sql   # test_setup.sql's tables, COPY FROM stdin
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

V6's harness (2026-12-11): tests/sqldiff/sqldiff.py, a seed's schema (2 to 4 tables of int2,
int4, int8, numeric, float8, text, varchar, bool, date, timestamp, interval columns and a key
`k`), its rows with NULLs, and queries: selections, joins (inner, outer, full, cross),
subqueries (EXISTS, IN, scalar, LATERAL), aggregates with FILTER and DISTINCT, GROUP BY with
HAVING, ROLLUP, CUBE, GROUPING SETS, windows (peers' and a total order's: frames, row_number,
lag, lead, ntile), set operations, CTEs, ORDER BY ... NULLS with LIMIT, OFFSET; results
compared as multisets (lists under a total order), numerics' scale ignored where a
deduplication picks a representative. Each WHERE's ternary logic partitioning runs on msqld
alone. A run: `sqldiff.py --seeds 1:100 --queries 80` (8000 queries, ~4 minutes); ctest's
`sqldiff` runs 10 seeds. First runs: 25 differences in 600 queries; after F61–F64, none in
8000 but F65's and F67's, F68's apart.

V7 (2026-12-11): the Soufflé tests left out, by features (docs/sql-engine-design.md 5.2.1):
components and `#define`, records, ADTs, eqrel, choice-domain; the corpus has 146 of Soufflé's
149 evaluation tests, the 3 left out each for a stated reason. Random programs:
tests/datalog/dldiff.py against Soufflé, with the DBSP law on each; 1500 programs, one
difference (float sums' order, F69).

V8 (2026-12-11): the claims and what shows each. kb/embedded-sql.md:

| Claim | Shown by |
|---|---|
| the example: file, table, index, prepared inserts, savepoint, 23505 with its DETAIL, aggregate and window, index lookup, checkpoint, reopen | `kb.example.embedded-sql.orders` (kb/examples/embedded-sql/orders.cpp) |
| PREPARE / EXECUTE / DEALLOCATE | unit `sql: prepare, bind and step`; tests/pgdiff/inputs/prepare_execute.sql; msqld_test.py |
| an unbound parameter reads NULL; `exec` and `require_no_params()` refuse `$n` with 42P02 | unit `claims: parameters, unbound and in a simple query`; slt review_q12.test |
| re-planned after DDL; `fix_result_shape()` and a named PREPARE fail with 0A000 when the result's types change | unit `claims: statements after DDL` |
| C, Python, Node, Java: one program embedded, against msqld and against PostgreSQL | tests/bindings (run.py), tests/drivers (pgjdbc, psycopg, asyncpg, node-postgres) |
| msqld: SCRAM, TLS | msqld_test.py `scram_and_tls`; unit pgwire_test.cpp |
| autocommit; a transaction is a branch; ROLLBACK TO undoes DDL | unit `sql: transactions are branches...`, `sql: savepoints and aborted transactions`; slt savepoints.test |
| a failed statement aborts the transaction (25P02); `fail_transaction()` | unit `sql: transactions' errors, modes and settings`, `claims: errors from outside the engine...` |
| SET undone by ROLLBACK and ROLLBACK TO | unit `sql: transactions' errors, modes and settings` |
| another session's statements neither see nor abort the open transaction (was `set_detached`; sessions since P1 step 3) | unit `claims: errors from outside the engine, detached statements`; msqld_test.py `locking` |
| temporary tables: the session's, dropped at its end and at the file's next open | tests/pgdiff/inputs/temp_tables.sql; msqld_test.py `temp_tables`, `temp_left_in_file` |
| LISTEN / NOTIFY between a Database's sessions | unit `sql session: LISTEN and NOTIFY`; tests/pgdiff/inputs/notify.sql; msqld_test.py `notify` |
| nesting past the stack or 200 parentheses: 54001 | slt review_q9.test; msqld_test.py `review_q9` |
| `interrupt()`, `set_budget`, `statement_timeout`: 57014 | unit `sql: a running statement is interrupted`; msqld_test.py |
| written at CHECKPOINT and close, not at a commit; a new file, fsynced, renamed; CHECKPOINT in a transaction writes at its end | unit `sql: a database in a file...`, `sql: CHECKPOINT in a transaction block writes at its end`; storage.cpp `Storage::save` (the fsyncs, the rename) |
| msqld writes every `--checkpoint-interval` s and when it stops, not at a commit | msqld_test.py `checkpoint_interval` |
| `attach`: a relation of the table model as a table | unit `sql: external relations by their access patterns (6.5, R3)`; datascope's tests |
| Datalog in Soufflé's syntax, incremental | the corpus (tests/datalog/souffle, 146 tests, each also `--dbsp-check`), `dldiff`, unit `datalog: incremental steps (8.2)` |
| the dialect's gaps (avoid_when) | corrected: GROUPING SETS (V6) and E'' strings are there now; COPY, foreign keys, triggers, functions are not (F58); dollar quotes with a tag since F57, PostgreSQL's regular expressions since F65 |

The design documents' "as built" sections (sql-tables T-b..T-f, msql M-a..M-e, sql-capi,
sql-pg-compat P-a..P-e, sql-session-messages S-a..S-c): about 130 claims shown by the tests
already. Contradicted and corrected in the documents: keys' OIDs, `pg_type`, the defaults'
texts and the indexes' attributes (T-c4: P-d made them); errors' positions (M-a: S-a);
`pg_type`, declared parameter types and `statement_timeout` (M-c's "not made"); NOT NULL
constraint rows (P-d); DETAIL and HINT (S-a); libmsql.so's size. Two were bugs, fixed
(F70, F71). The claims true by probe but with no test got theirs on 2026-12-11 (F72–F75
are what they found):

| claim | test |
|---|---|
| msql's command-line options `-v -1 -q -x -t -A -F --csv -P -o` print what psql's do | msql_remote_test.py `options_as_psql` (psql and msql, one script, one PostgreSQL: stdout, stderr, exit code) |
| msql: Unix sockets, `sslmode` allow and prefer (with and without TLS), md5 and cleartext, PGPASSFILE, PGAPPNAME, PGOPTIONS, `-W` on a terminal, Ctrl-C's CancelRequest | msql_remote_test.py (`against_msqld`, `auth_md5_cleartext`, `cancel`, `on_terminal`) |
| conninfo: quoted values, a URI's percent-decoding, a connection string in `dbname`, `[v6]` hosts | msql_remote_test.py `against_msqld` |
| msqld: the startup message's limit, GSSENCRequest refused, the startup `options`' `-c` pairs, EXECUTE of a Parse's statement, Describe of an SQL cursor's portal, no notices under `client_min_messages = error` | msqld_test.py `startup_and_session` |
| libmsql.so exports `msql_*` only | `capi.exports` (tests/capi/exports.py) |
| Java's `MemoriaSqlException.getDetail()` is pgjdbc's DETAIL | tests/bindings BindingTest.java (the same lines embedded, from msqld, from PostgreSQL) |
| T-c2: ALTER VIEW of a table 42809; a rename leaves the views' CTEs and aliases; T-c3: 3F000, 2BP01 of DROP SCHEMA, the search path restored by ROLLBACK TO | unit `claims: renames, ALTER VIEW and the views' texts`, `claims: schemas' errors and the search path's rollback` |
| S-b: every notice of S2's table; S-c: every direction, NO SCROLL, WITH HOLD, CLOSE, ROLLBACK TO | tests/pgdiff/inputs/notices.sql (44/44), cursors.sql (68/68); unit `claims: cursors and ROLLBACK TO` |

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
| F11 | V2 | G | an index's `DESC` is not kept (`\d` shows `btree (amount)`) | done (G10, 2026-12-16) |
| F12 | V2 | D | a CHECK's and a view's text as written, not deparsed as PostgreSQL's ruleutils does (`CHECK ((amount > 0))` vs `CHECK (amount > 0::numeric)`) | listed |
| F13 | V0 | G | `EXPLAIN EXECUTE`, `CREATE TABLE ... AS EXECUTE` | done (G13, 2026-12-16) |
| F14 | V0 | G | errors have no SCHEMA/TABLE/COLUMN/CONSTRAINT NAME fields (psycopg's `diag`, pgjdbc's `ServerErrorMessage` read them) | fixed (G5, docs/sql-pg-gaps-design.md): the constraint violations', as PostgreSQL's errtable* set them; msqld's ErrorResponse, GET STACKED DIAGNOSTICS, `msql_errfield` |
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
| F27 | V3 | G | `ALTER TABLE` beyond ADD / DROP / RENAME COLUMN: `ADD CONSTRAINT`, `ALTER COLUMN TYPE / SET DEFAULT / SET NOT NULL`, ... | fixed 2026-12-16 (docs/sql-pg-gaps-design.md, G2): several actions, SET / DROP NOT NULL, ADD / DROP / VALIDATE CONSTRAINT of keys and checks, ALTER COLUMN TYPE [USING]; pgdiff alter_table_g2, alter_constraints_g2, alter_type_g2 |
| F28 | V3 | G | window functions' `WINDOW` clause and frame `EXCLUDE` | done (G8, 2026-12-16) |
| F29 | V3 | G | `UPDATE ... FROM`, `DELETE ... USING` | fixed 2026-12-16 (docs/sql-pg-gaps-design.md, G1): the join a planned query; pgdiff update_from.sql equal |
| F30 | V3 | G | TEMP tables shadowing permanent ones (pg_temp): many files' later statements read the permanent table | open, high (a session-private schema in msqld needs a design) |
| F31 | V3 | G | `to_char` / `to_number`, `format()`, `random()`, `string_to_table`, `scale`, `min_scale`, `trim_scale`, `isfinite`, `pg_input_is_valid`, `pg_input_error_info` | open, medium; `scale`, `min_scale`, `trim_scale` done J0; `string_to_table` G12 |
| F32 | V3 | G | special inputs: `'today'`, `'now'`, `'epoch'`, `'infinity'` of dates and timestamps; `NaN` / `Infinity` of numeric; integer literals `0x`, `0o`, `0b`, `1_000` | open, medium; numeric's and the integer literals done J0 (`0x1F` was `0 AS x1F`, silently), `'infinity'` V4, `'epoch'`; `'today'`, `'now'` open |
| F33 | V3 | G | `AT TIME ZONE`, interval qualifiers (`INTERVAL '1' DAY TO SECOND`), the `"char"` type | done (G9, 2026-12-16; time AT TIME ZONE: no timetz) |
| F34 | V3 | G | multidimensional arrays and arrays' lower bounds | done (G12, 2026-12-16) |
| F35 | V3 | G | `COMMENT ON`, `CREATE INDEX` on expressions and partial (WHERE), zero-column tables, `WITH (storage parameters)` | done (G10, 2026-12-16) |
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
| F46 | V4 | G | infinite intervals (PostgreSQL 17); `age` and a difference with an infinite timestamp are errors here | done (G9, 2026-12-16; extract's numeric Infinity refused) |
| F47 | V4 | B | `3.4028235e38::real`, `5e-324::float8`: the literal is numeric and past its 38 digits (22003); float8 to real refused `FLT_MAX` (its check before rounding) | fixed V4: such a literal is a float8 (a D, docs/sql-pg-compat-design.md), float84's checks; J0 (2026-12-11): a numeric, as PostgreSQL's (F48), the D removed |
| F48 | V4 | G | numeric past 38 significant digits, numeric `NaN` and `±Infinity` | fixed J0 (2026-12-11, docs/sql-numeric-design.md): PostgreSQL's range and special values, its numeric.c ported |
| F49 | V4 | G | arrays of more than one dimension (`'{{1,2},{3,4}}'`) | done (G12, 2026-12-16) |
| F50 | V4 | G | the types `uuid`, `json`, `jsonb` | `json`, `jsonb` fixed (J1, docs/sql-json-design.md); `uuid` fixed (G5) |
| F51 | V4 | B | a zone with seconds (`+00:00:00`), and a zone after the era: pgjdbc's BC dates (`0001-12-31 BC -05`) refused (22007) | fixed V4 |
| F52 | V4 | B | msql's aligned output printed a tab and control characters as they are (psql: a tab to the next 8 columns, `\r`, `\xNN`) | fixed V4 |
| F53 | V4 | B | Python package: a `real` as its float's double (0.10000000149011612); text where psycopg raises `DataError` (BC, after 9999, infinite dates, `24:00:00`, an interval past timedelta's range) | fixed V4 |
| F54 | V4 | B | Node package: an interval a plain object (written back: 22007), not postgres-interval's; a `real` as its float's double | fixed V4 |
| F55 | V4 | B | Java package: BC, after 9999 and infinite dates and timestamps refused (22007); a timestamptz before 1582 two days off (no Julian calendar); a `Time` parameter's milliseconds dropped; `24:00:00` refused; `Integer[]` for an `int2[]` | fixed V4: pgjdbc's readings |
| F56 | V4 | G | Java package: an interval's `getObject` is a `String` (pgjdbc's `PGInterval` is pgjdbc's class); a uuid's, json's, jsonb's too (pgjdbc's `UUID`, `PGobject`; seen since G5's uuid) | open, low |
| F57 | V4 | G | dollar-quoted strings (`$q$...$q$`) | fixed 2026-12-11: a `$tag$` string is parsed masked as `$$xx..$$` of its length (the generated lexer has no back-references), its value from the original text; an identifier's `$` starts none; scan.l's unterminated string / identifier / dollar-quoted / comment errors (tests/pgdiff/inputs/dollar_quotes.sql, 16/16) |
| F58 | J0 | G | `COPY ... FROM stdin` / `TO stdout` (psql's `\copy`, pg_dump's output, the regression files' data) | fixed (docs/sql-copy-design.md): C1 COPY TO in text, CSV, json (copy_to.sql 66/66); C2 COPY FROM in text and CSV, msqld's CopyIn, msql's `\copy` (copy_from.sql 40/40); C3 FORMAT binary both ways, bytes as PostgreSQL's (copy_binary.sql 53/53); C4 server files, the regression files (F79–F84), the C API and the packages' COPY; C5 costs; done 2026-12-11 |
| F59 | J0 | G | an error's CONTEXT (SQL functions, COPY's line); "function ... does not exist" has no DETAIL / HINT | errors carry HINT and CONTEXT (J1: json's CONTEXT, "operator does not exist"'s DETAIL and HINT); G5: "function does not exist"'s DETAIL and HINT by PostgreSQL's pg_proc, an inlined SQL function's "during inlining" |
| F60 | J0 | G | `SET LOCAL` (a setting until the transaction ends) | open, medium |
| F61 | V6 | B | PostgreSQL's precedences: `x IS NULL <= y`, `x IS NULL NOT IN (...)`, `a = NOT b`, `x BETWEEN a < b AND c`, `x < ANY (...) >= y` refused; `a < b < c`, `a LIKE b NOT IN (...)`, `a IS DISTINCT FROM b IS NULL` accepted (PostgreSQL: syntax errors) | fixed V6: the grammar's levels as gram.y's, the non-associative checks in the lowering (tests/pgdiff/inputs/precedence.sql) |
| F62 | V6 | B | `x IN (SELECT 'a')`: a sublink's unknown column not resolved as text ("operator does not exist: text = unknown") | fixed V6 |
| F63 | V6 | B | `min`/`max` of boolean accepted (PostgreSQL: 42883); `array_agg('x')` resolved as text (PostgreSQL: 42725) | fixed V6 |
| F64 | V6 | G | ROLLUP, CUBE, GROUPING SETS, `()`, GROUPING(); `IS [NOT] UNKNOWN` | fixed V6 (tests/pgdiff/inputs/grouping_sets.sql) |
| F65 | V6 | G | the regular expression functions (`regexp_replace`, `regexp_match(es)`, `regexp_split_to_*`, `regexp_like`, `regexp_count`, `regexp_instr`, `regexp_substr`, `SIMILAR TO`, `substring(... FROM pattern)`); `~` is std::regex's ECMAScript | done 2026-12-11 (docs/sql-regex-design.md): R1 `~` on PostgreSQL's engine ported, test_regex's 669 cases equal; R2 the regexp_* functions and like_regex (regexp_functions.sql 45/45); R3 SIMILAR TO, similar_to_escape, substring by a pattern (similar_to.sql 18/18); R4 regex.sql 95/95, the costs |
| F66 | V6 | G | `extra_float_digits` <= 0 (15 significant digits) not applied: output is always the shortest | fixed 2026-12-11: the session's value set per thread when a statement runs and its rows are read; 0 and below `%.*g` of 15 (real: 6) plus it, as float8out; SET takes a signed number (tests/pgdiff/inputs/extra_float_digits.sql, 20/20) |
| F67 | V6 | G | columns functionally dependent on a primary key in GROUP BY (`SELECT t.* ... GROUP BY t.id`) | fixed 2026-12-11: a table's other columns join a plain GROUP BY that has its whole primary key (not a UNIQUE key, a subquery's, or grouping sets', as PostgreSQL's); 42803 placed at the column; RESET ALL with it (tests/pgdiff/inputs/functional_grouping.sql, 32/32) |
| F68 | V6 | D | a data exception (class 22) raised on one side only: PostgreSQL folds constant subexpressions at planning (`1/0` errs over no row) and evaluates a sublink's left side per subquery row; the engine evaluates when a row needs it | D; the harness counts these apart |
| F69 | V7 | D | a Datalog sum or mean of floats differs in the last bit from Soufflé's, and between the incremental and the batch runs: a naive sum depends on the rows' order | fixed V7: sums are exact (Shewchuk's partials, correctly rounded); against Soufflé floats compare to 1e-12 relative (tests/datalog/dldiff.py) |
| F70 | V8 | B | `"$user"` in the search path: `current_schema` read it as the user's schema, names and creation skipped it (a table made in `public` with `current_schema` another) | fixed V8 (unit `claims: "$user" in the search path`) |
| F71 | V8 | B | `set_config(name, value, true)` stayed after the transaction, as SET | fixed V8: as SET LOCAL; outside a transaction block the statement's (unit `claims: set_config with is_local`); within that statement `current_setting` reads the old value (PostgreSQL's the new) |
| F72 | V8 | P | msql against psql: `-1` printed its BEGIN and COMMIT (ROLLBACK) tags; `-t` gave a column of NULLs no width (psql counts the header's); `-P` printed `\pset`'s message; `-W -U u` asked `Password: ` (psql's `Password for user u: `) | fixed: as psql's (msql_remote_test.py `options_as_psql`, `on_terminal`) |
| F73 | V8 | P | `ROLLBACK TO SAVEPOINT` kept the cursors declared after the savepoint (PostgreSQL closes them) | fixed: each savepoint keeps its first cursor's number; ROLLBACK TO closes the later ones (cursors.sql, unit `claims: cursors and ROLLBACK TO`) |
| F74 | V8 | P | NO SCROLL's refusal had no HINT; `DECLARE ... BINARY` outside a transaction block said 0A000 before 25P01 | fixed: PostgreSQL's HINT and PerformCursorOpen's order (cursors.sql 68/68) |
| F75 | V8 | D | docs/msql-design.md: "no `\copy`" and "COPY refused with CopyFail" after F58 C2 | corrected |
| F76 | F58 C3 | P | the common type of a list (UNION, VALUES, CASE, COALESCE, IN) of oid or a reg type and an integer was int8, of regclass and oid oid; an integer or oid did not coerce to a reg type implicitly | fixed: `result_common_type` as select_common_type (the operators keep `common_type`), `coerce` to a reg type through `reg_in` (common_types.sql) |
| F77 | F58 C3 | B | a whole-row reference in a USING or NATURAL join lost the relation's USING columns (`wb::text` was `(p)` for `(1,p)`) | fixed: every column of the relation (common_types.sql) |
| F78 | F58 C3 | P | a whole-row reference on an outer join's nullable side was a row of NULLs for a null-extended row (PostgreSQL's NULL); `ORDER BY x is ambiguous` had no position | fixed: NULL when the relation's NOT NULL column is null, or with none every column (a table's own all-NULL row reads NULL there too: the one difference left); the position (common_types.sql) |
| F79 | F58 C3 | G | `CREATE TABLE t (LIKE s)` is not parsed | fixed C4: LIKE with INCLUDING/EXCLUDING, written out and parsed again (create_like.sql) |
| F80 | F58 C4 | B | COPY TO sent several rows in one CopyData (the protocol: one row a message); psycopg's `rows()` failed against msqld | fixed: one chunk a row, as copyto.c |
| F81 | F58 C4 | P | a date's or time's text with punctuation (`'2022-07-04'`, `(2022-07-04)`) was refused; ParseDateTime takes it as a separator | fixed (copy_more.sql) |
| F82 | F58 C4 | P | a default too long for its column's modifier failed CREATE TABLE, and COPY bound every column's default | fixed: the modifier when the default is used; COPY prepares the defaults copyfrom.c does |
| F83 | F58 C4 | G | `TABLE name` (SELECT * FROM name) was not parsed | fixed |
| F84 | F58 C4 | P | COPY FREEZE's rule (the table created or truncated in the current subtransaction) was not checked | fixed (copy_more.sql) |
| F85 | V4 | G | Python package: a `dict` parameter is passed as json, psycopg refuses it (needs `Json()`): more permissive, kept | open, by design |

D findings of V2 normalized by the expected-differences files (tests/pgdiff/expected): sizes
(the engine's pages), ACLs and comments, the catalog's relations being the engine's views
(`\dS pg_class`), one database (`\l`), pg_proc of the types' input functions only (`\df`),
no extensions (`\dx`), empty pg_cast (`\dC`), the server's settings (`\dconfig`),
`\conninfo`, `pg_prepared_statements.statement` without the query string's `;`.
