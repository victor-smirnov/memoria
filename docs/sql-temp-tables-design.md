# Temporary tables

Status: done (TT1–TT3, 2026-12-11; the user's request: «сделай временные таблицы»).
Date: 2026-12-11.

## 1. What PostgreSQL does, what the engine does now

PostgreSQL: `CREATE TEMP[ORARY] TABLE` makes a relation in the session's own schema
`pg_temp_N`, which is searched before every other schema for relations (`pg_temp` in the
search path places it elsewhere; it is never searched for functions). The session's
temporary relations are dropped when it ends. Other sessions do not see them and cannot
read them by `pg_temp_N.t` (0A000 "cannot access temporary tables of other sessions"). `ON
COMMIT PRESERVE ROWS` (the default), `DELETE ROWS` (the rows removed at each commit) or `DROP`
(the table dropped at the commit of its transaction). A view reading a temporary relation is
temporary itself, with a NOTICE. Indexes of a temporary table are in its schema.
`relpersistence` is `t`; `pg_my_temp_schema()`, `pg_is_other_temp_schema(oid)`,
`DISCARD TEMP` (and `DISCARD ALL`) drop them.

The engine now: `TEMP` is parsed and ignored. The table is an ordinary one, every session
sees it, and it outlives its session. `ON COMMIT` is a syntax error.

## 2. The design

**TT-1. A session's schema.** A session (an embedded `Database`, or one of msqld's
connections) gets a temporary schema on its first temporary relation. It is an ordinary
schema object of the catalog named `pg_temp_N`, where `N` is a number of the engine unique
among its live sessions. The session's `Settings` keep it as a `TempSchema` (shared by
copies, as the cursors are): its name, and the `ON COMMIT` actions of its tables. Its
relations are ordinary tables, views and indexes of the store. Therefore:

- Transactions, savepoints and rollback act on them as on any relation: a `CREATE TEMP TABLE`
  rolled back is gone, and its rows are the transaction's.
- Indexes, constraints, GIN and the planner need nothing new.

**TT-2. Names.**
- `Storage` has the session's temporary schema beside its search path. `Database::set_settings`
  installs both.
- The schemas searched for a relation start with the temporary one, unless the path names
  `pg_temp`, which then stands at its place.
- `pg_temp` as a qualifier is the session's own schema. `pg_temp_M` of another session is
  refused with PostgreSQL's 0A000.
- `CREATE TEMP TABLE s.t` with `s` not `pg_temp` (nor the session's) is 42P16 "cannot create
  temporary relation in non-temporary schema". `CREATE TABLE pg_temp.t` makes a temporary
  table.
- `CREATE TEMP VIEW` makes a temporary view. A `CREATE VIEW` reading a temporary relation
  makes one too, with PostgreSQL's NOTICE `view "v" will be a temporary view` (PostgreSQL 19
  adds the DETAIL `It depends on temporary table t.`).

**TT-3. ON COMMIT.** The grammar takes `ON COMMIT PRESERVE ROWS | DELETE ROWS | DROP` after the
table's body (and after `AS query`). The action is the session's `TempSchema`'s, by the
table's key. At each commit, before the store's commit, inside the transaction:
- `DELETE ROWS` truncates the table;
- `DROP` drops it and forgets it.

A key whose table no longer exists is forgotten. `ON COMMIT` on a table that is not temporary
is 42P16 "ON COMMIT can only be used on temporary tables". An implicit transaction (one
statement) commits at its end, so `ON COMMIT DROP` outside `BEGIN` drops the table at once,
as PostgreSQL's.

**TT-4. The end of a session.** The session's temporary relations are dropped in a
transaction of their own: views first, then tables (their indexes with them), then the schema.
This happens at:
- msqld: the connection's end, after its open transaction is rolled back. The session waits
  for the lock as long as needed (no lock_timeout: a cleanup must not be lost).
- an embedded `Database`: `close()` (a file's database; one dropped without `close()` leaves
  them in its file, for its next open).
- `DISCARD TEMP` and `DISCARD ALL`.

A file database opened finds the `pg_temp_*` schemas a process left (it died before their
sessions ended) and drops them in the same way, before the first statement.

Later (decided 2026-12-11): the server's garbage collector, when there is one. A
`pg_temp_*` schema of no live session of the process is garbage. A session's end only
takes its schema off the live list, and the collector drops garbage schemas at a free
moment (between transactions). The open's cleanup is then the same rule.

**TT-5. The catalog.**
- `pg_class.relpersistence` is `t` for the relations of a `pg_temp_*` schema.
- `pg_namespace` lists the live sessions' temporary schemas.
- `pg_my_temp_schema()` gives the session's schema's OID (0 when none).
  `pg_is_other_temp_schema(oid)` is true for another session's.
- `pg_table_is_visible` and psql's `\d` show the session's own temporary relations (the
  search includes them) and not the others'.

**Costs, and what is not as PostgreSQL's.**
- PostgreSQL writes no WAL for temporary tables and keeps their buffers per backend. Here
  their blocks are the store's: a file database's checkpoint writes them while their session
  lives (they are dropped at its end and at the next open).
- msqld's one writer at a time applies to them as to any table (PostgreSQL lets sessions
  write their temporary tables concurrently; the engine's concurrency is one writer,
  docs/msql-design.md).
- Writes to temporary tables in a READ ONLY transaction: PostgreSQL allows them; the engine
  refuses them as any write.
- `DISCARD ALL` closes the cursors, deallocates the prepared statements (msqld: the
  protocol's too), resets the settings (`SET SESSION AUTHORIZATION DEFAULT`, `RESET ALL`,
  Q-R26), and drops the temporary relations.
- A NOTICE raised before an error now reaches the client before it (msqld sent neither; the
  temporary view's NOTICE is the first such).

## 3. Laws and tests

- **Isolation.** Two msqld sessions each make `pg_temp.t` with different rows. Each reads its
  own; neither sees the other's (`\dt`, `pg_class` through `pg_table_is_visible`); `pg_temp_M.t`
  of the other is 0A000. An ordinary table `public.t` is hidden by the temporary one, and seen
  again after `DROP TABLE t` (the temporary one dropped first).
- **Lifetime.** After a session ends, its schema and relations are gone: another session's
  `pg_namespace` and `pg_class` do not list them. A file database reopened after a session
  that never ended (a killed process) has none.
- **Transactions.** `CREATE TEMP TABLE` rolled back is gone; rows inserted and rolled back are
  gone; savepoints as for any table.
- **ON COMMIT.** `DELETE ROWS` empties the table at each commit, not at a rollback. `DROP`
  drops it at its transaction's commit (and at once outside one). A rollback of the creating
  transaction leaves no action behind.
- **Messages.** 42P16 for both refusals, the temporary view's NOTICE, as PostgreSQL's. The
  pgdiff corpus `tests/pgdiff/inputs/temp_tables.sql` is the single-session part, and
  PostgreSQL's `temp.sql` is run through pgdiff.

## 4. Stages

- **TT1**: the schema, names, creation (`CREATE TEMP TABLE`, `pg_temp.`, temporary views,
  42P16), the catalog's columns, the end of a session (embedded close, msqld's connection end,
  the open's cleanup).
- **TT2**: `ON COMMIT`, `DISCARD TEMP | ALL`, `pg_my_temp_schema`, `pg_is_other_temp_schema`.
- **TT3**: the tests above; pgdiff `temp.sql`.

## 5. Progress

- 2026-12-11, TT1–TT3: `TempSchema` (engine.hpp) kept by the session's `Settings`, `Storage`'s
  search through it, `pg_temp`, `CREATE TEMP TABLE | VIEW` (and a view made temporary by what
  it reads), the 42P16 refusals, 0A000 for another session's relation, `ON COMMIT` (also of
  `CREATE TABLE ... AS`), `DISCARD`, `relpersistence`, `pg_my_temp_schema`,
  `pg_is_other_temp_schema`; the end of a session in msqld and `Database::close`, the open's
  cleanup.
- Tests: tests/pgdiff/inputs/temp_tables.sql (68 of 68 equal), tests/msqld/msqld_test.py
  (`temp_tables`: two sessions; `temp_left_in_file`). PostgreSQL's temp.sql: 107 of 211 units
  equal. The rest uses what the engine does not have: functions, domains, operators, types
  and sequences in pg_temp, partitioned and inherited tables, foreign keys, DO, PREPARE
  TRANSACTION, and their aborted transactions after.
