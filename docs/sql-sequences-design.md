# Sequences, serial and identity columns

Status: accepted, 2026-12-13; revised 2026-12-13 (the state is the snapshot's). SQ1, SQ2, SQ2.1 done 2026-12-13, reviewed (series 6, S-R1..S-R15); SQ3, SQ4 done 2026-12-13.

PostgreSQL's sequences: a gap since the PG-compatibility plan (docs/sql-ctr-review.md,
docs/parallelism-review.md, P-R10). Clients use them everywhere: `serial` and identity
keys, `INSERT ... RETURNING id`, ORMs' `nextval`, pg_dump's `setval`. The reference is
PostgreSQL 19 (messages, catalogs); pgdiff (tests/pgdiff) compares the two.

## 1. What a sequence is

A sequence is a catalog object (a relation, `relkind = 'S'`) with a definition and a
state.

- **Definition**: data type (smallint, integer, bigint; bigint by default), increment,
  minvalue, maxvalue, start, cache, cycle, and an owner (a table's column, or none). It is
  the catalog's: transactional like a table's (CREATE, ALTER, DROP rolled back by ROLLBACK),
  published with the catalog's version (P2).
- **State**: `last_value` and `is_called`. It is the snapshot's, as every mutable state of
  the database is (rule of 2026-12-13): a transaction's nextval and setval are committed
  with it and rolled back with it. **This differs from PostgreSQL** on purpose (its state
  is not transactional): after a rollback the next writer starts from the state the last
  commit left, so the values a rolled-back transaction took are given again, and the
  values committed have no gaps. Revision 2026-12-13; SQ1-SQ2 as first built kept
  PostgreSQL's non-transactional state in memory.

Minimal complete definition (the engine's primitives; everything else is derived):

| primitive | meaning |
|---|---|
| `advance(s, n)` | the state moved by n steps under the definition (bounds, cycle); the values given |
| `assign(s, v, called)` | the state set (setval, ALTER ... RESTART) |
| `read(s)` | the state now |

Derived: `nextval = advance(s, 1)`, `setval`, `currval` and `lastval` (the session's
memory of what it got), `SELECT * FROM s`, `pg_sequence_last_value`, `pg_sequences`,
`TRUNCATE ... RESTART IDENTITY` (assign to start), serial and identity defaults.

### Laws

Each with a test (SQ4: a law suite over memory and OLTP stores, one thread and several).

- **S1 (distinct)**: the values nextval gives one sequence, across all sessions and
  threads, are distinct until it cycles. With a positive increment they increase in the
  order the calls take effect (linearizable); with a negative one they decrease.
- **S2 (transactional)**: the state is the snapshot's. A commit fixes the state its
  transaction left; a rollback (of the transaction, to a savepoint, a failed statement)
  restores the state as at its start (at the savepoint): the next nextval gives the values
  again. Committed values have no gaps (but setval, CYCLE, and values a committed
  transaction took and did not store).
- **S3 (session memory)**: `currval(s)` is the value the session's last `nextval(s)`
  returned (55000 before any); `lastval()` is the last value of any sequence the session
  got (55000 before any); setval sets them too (PostgreSQL's), DISCARD SEQUENCES and
  DISCARD ALL forget them.
- **S4 (assign)**: after `setval(s, v, true)` nextval gives `v + increment`; after
  `setval(s, v, false)` it gives `v`; v outside [minvalue, maxvalue] is 22003.
- **S5 (bounds)**: a nextval past maxvalue (below minvalue) without CYCLE fails 2200H and
  leaves the state; with CYCLE it gives minvalue (maxvalue for a descending one).
- **T1 (definitions)**: CREATE, ALTER (RESTART too), DROP SEQUENCE and TRUNCATE ...
  RESTART IDENTITY are rolled back with their transaction (or savepoint); another session
  sees them at its commit. (Follows from S2 here; PostgreSQL gets it from a new
  relfilenode.)
- **W (one writer)**: nextval and setval write the snapshot: a statement that calls them
  takes the writer (msqld runs it on the database's thread), and waits for another
  session's transaction that holds it (lock_timeout: 55P03; a session of the same thread
  or fiber: 40P01). Two transactions taking values of one sequence are serialized.
- **D1 (durability)**: a state committed is as durable as the commit (an OLTP store's
  commit returns durable; a memory store's after its file is written): a value of a
  committed transaction is never given again after a crash.
- **D2 (state on reopen)**: a database reopened after a clean close continues every
  sequence where it was (no gap, no repeat).

## 2. Where the state lives

**In the snapshot**: each sequence has a heap of one row (`last_value int8, is_called
bool`, RID 1), its object's container, made with it. Its state is that row in the
snapshot a statement reads or the writer's branch writes.

**A cache of the transaction**: the writer's transaction keeps the states it read or
changed (`Storage::Impl::seq_cache`: the sequence's RID to its state and whether it
changed): nextval reads the row once, then advances the cache. The changed states are
written to their rows before the commit (and before a SAVEPOINT's mark); a rollback, or a
rollback to a savepoint, drops the cache (the rows are as the branch is). A statement
outside a transaction is a transaction of its own. Nothing outside the snapshot outlives
a transaction.

**Why not the catalog**: a state in the object's document would change the catalog at
each nextval, publish a version and rebind every session's plans (P2).

## 3. The session's side

- `currval`/`lastval`: the session's map (sequence RID: value) and its last RID, in the
  session's storage (`Storage::Impl`); DISCARD clears them.
- A read-only transaction refuses nextval and setval (25006, "cannot execute nextval() in
  a read-only transaction"); a temporary sequence's are allowed, as PostgreSQL's.
- CACHE n is kept and shown; the values are not cached per session (as CACHE 1): the
  state is the snapshot's (S2).

## 4. Statements and functions (PostgreSQL 19's)

- `CREATE [TEMP] SEQUENCE [IF NOT EXISTS] name [AS type] [INCREMENT [BY] n] [MINVALUE n |
  NO MINVALUE] [MAXVALUE n | NO MAXVALUE] [START [WITH] n] [CACHE n] [[NO] CYCLE] [OWNED BY
  table.column | NONE]`; its checks and messages (22023: "MINVALUE (x) must be less than
  MAXVALUE (y)", "START value (x) cannot be less than MINVALUE (y)", "INCREMENT must not be
  zero", ...).
- `ALTER SEQUENCE [IF EXISTS] name` the same options, `RESTART [[WITH] n]`, `OWNED BY`,
  `RENAME TO`; `ALTER TABLE` of a sequence's name the same.
- `DROP SEQUENCE [IF EXISTS] names [CASCADE | RESTRICT]`: a default that names it holds it
  (2BP01 with its DETAIL, CASCADE drops the default).
- `SELECT * FROM s`: one row `last_value, log_cnt, is_called` (log_cnt 0).
- `nextval(regclass)`, `currval(regclass)`, `lastval()`, `setval(regclass, bigint [,
  boolean])`, `pg_sequence_last_value(regclass)`, `pg_get_serial_sequence(text, text)`.
  A text argument is a regclass (`nextval('s')`), resolved at the call.
- `TRUNCATE ... RESTART IDENTITY | CONTINUE IDENTITY`: the owned sequences assigned their
  start (RESTART), transactional as ALTER's (T1).
- Catalog: pg_class (relkind 'S'), pg_sequence, pg_sequences, information_schema.sequences,
  pg_attrdef and pg_get_expr of a nextval default, pg_attribute.attidentity, pg_depend
  (the owner and the defaults' references: psql's `\d` "Owned by"),
  information_schema.columns' identity columns.

## 5. serial and identity

- **serial** (smallserial, serial, bigserial): CREATE TABLE and ALTER TABLE ADD COLUMN make
  the sequence `<table>_<column>_seq` (PostgreSQL's ChooseRelationName: truncated to 63
  bytes, a number added on a clash), of the column's type, OWNED BY the column; the column
  is NOT NULL with `DEFAULT nextval('<seq>'::regclass)`.
- **identity**: `GENERATED ALWAYS | BY DEFAULT AS IDENTITY [(options)]`: an owned sequence
  (internal: dropped with the column, not droppable alone), `attidentity` 'a' or 'd', NOT
  NULL. INSERT of a value into an ALWAYS column fails 428C9 unless `OVERRIDING SYSTEM
  VALUE`; `OVERRIDING USER VALUE` takes the sequence's for a BY DEFAULT column; UPDATE of an
  ALWAYS column only to DEFAULT. `ALTER TABLE ... ALTER COLUMN c ADD GENERATED ... AS
  IDENTITY`, `SET GENERATED ...`, `SET <sequence option>`, `RESTART`, `DROP IDENTITY [IF
  EXISTS]`.
- Dropping the table or the column drops its owned sequences.

### 5.2. Identity as built (SQ3)

- **Where it lives.** The column's kind (`Column::identity`: 'a', 'd' or none) is the
  table's SQL: `GENERATED ... AS IDENTITY` in its CREATE TABLE or ADD COLUMN, and the
  ALTER COLUMN identity forms appended to it (T-h), replayed at a load. The sequence is an
  ordinary sequence object of the catalog with `owner` (the column) and `identity` set in
  its object; its options and state are the sequence's (section 2), so ALTER COLUMN SET
  <option> and RESTART change the sequence object, not the table's SQL (the options
  written in the CREATE TABLE are read only when the sequence is made). A load gives the
  column its nextval default from the sequence (as SQ2's `defaults`); the default is
  internal: not in pg_attrdef, information_schema's column_default, `\d`'s Default (which
  shows "generated always as identity" from attidentity), LIKE INCLUDING DEFAULTS.
- **Made.** CREATE TABLE and ADD COLUMN: `<table>_<column>_seq` (or `SEQUENCE NAME n` of
  the options), `AS` the column's type (an int2, int4 or int8; else 22023 "identity column
  type must be smallint, integer, or bigint"), the column NOT NULL; a DEFAULT with it is
  42601 "both default and identity specified for column ...", a serial 42601 too.
- **INSERT.** A value into an ALWAYS column: 428C9 "cannot insert a non-DEFAULT value
  into column ..." (DETAIL, HINT Use OVERRIDING SYSTEM VALUE) unless `OVERRIDING SYSTEM
  VALUE`; `OVERRIDING USER VALUE`: every identity column's value is its sequence's (the
  given one dropped). COPY FROM writes the given values (PostgreSQL's).
- **UPDATE** (and ON CONFLICT DO UPDATE) of an ALWAYS column to other than DEFAULT: 428C9
  "column ... can only be updated to DEFAULT".
- **ALTER TABLE ... ALTER COLUMN c**: `ADD GENERATED {ALWAYS | BY DEFAULT} AS IDENTITY
  [(options)]` (the column NOT NULL, no default, an integer: 55000 / 42601 / 22023 as
  PostgreSQL's), `SET GENERATED ...`, `SET <sequence option>`, `RESTART [[WITH] n]` (any
  of these together), `DROP IDENTITY [IF EXISTS]` (the sequence dropped, NOT NULL kept);
  on a column without identity 55000 "column ... is not an identity column". SET DEFAULT
  and DROP DEFAULT of an identity column: 42601 "column ... is an identity column".
- **The sequence.** Dropped with the column, the table or DROP IDENTITY; DROP SEQUENCE of
  it 2BP01 "cannot drop sequence s because column c of table t requires it" (HINT);
  OWNED BY of it 0A000 "cannot change ownership of identity sequence"; ALTER SEQUENCE of
  its options allowed. pg_depend 'i'; pg_attribute.attidentity; information_schema
  columns' is_identity, identity_generation and the options; pg_get_serial_sequence.
- **LIKE ... INCLUDING IDENTITY**: the column's kind and its sequence's options copied
  (a new sequence).
- **Costs**: an identity INSERT is a serial INSERT (one nextval default); sql_bench's
  identity-insert probe, 10 000 rows: 19 880 instructions a row before, 7 720 after the
  binder folds `nextval('name'::regclass)` (nextval_default's, a serial column's too: its
  name was looked up at each row) to the sequence's OID, as it folded `nextval('name')`;
  serial-insert (an explicit `DEFAULT nextval('qs')`) 7 742.
- **Known differences**: PREPARE does not bind an INSERT, so a value for an ALWAYS column
  fails at EXECUTE, PostgreSQL's at PREPARE (not identity's own; pgdiff
  expected/identity.sql.diffs); SEQUENCE NAME in another schema than the table's makes
  the sequence there (PostgreSQL's fails with "relation does not exist"); ADD COLUMN
  identity numbers the rows in the table's order, as serial's.

## 5.1. Known differences from PostgreSQL

Where PostgreSQL's model does not fit Memoria's (snapshots, one writer), Memoria differs
(rule of 2026-12-13); checked by pgdiff (expected/sequences.sql.diffs) and the series 6
review (docs/snapshot-state-review.md):

- the state is transactional: a rollback, a rollback to a savepoint and a failed
  statement give the values back; committed values have no gaps (S2);
- nextval and setval take the writer: two transactions taking values of one sequence run
  one after another; msqld runs such statements on the database's thread (W);
- a cursor takes its values at DECLARE (its rows are taken then);
- CACHE is kept and shown, values are not cached per session; `log_cnt` is 0;
- an owner is a table (PostgreSQL's view may own a sequence); no UNLOGGED sequences, no
  privileges on them;
- ADD COLUMN serial numbers the rows in the table's order.

## 6. Stages

- **SQ1**: the sequence object (catalog kind `sequence`, its SQL the canonical CREATE
  SEQUENCE, its heap), CREATE/ALTER/DROP SEQUENCE, the state (section 2) with its
  persistence, nextval, currval, lastval, setval, `SELECT * FROM s`, DISCARD, pg_class,
  pg_sequence, pg_sequences, information_schema.sequences, regclass. Laws S1-S5, T1, D2;
  pgdiff input `sequences.sql`.
- **SQ2**: serial, OWNED BY, the dependencies (DROP with defaults, owned sequences
  dropped), TRUNCATE RESTART IDENTITY, pg_get_serial_sequence, pg_depend, psql's `\d`.
  As built: a sequence's object keeps `owner` (table RID, attnum) and `defaults` (the
  columns whose default is nextval of it, by a literal name); a load makes those defaults
  again with the sequence's name then, so a rename of the sequence, the table or the
  column changes nothing. The table's SQL keeps `serial` (an integer NOT NULL when read
  again); ALTER TABLE ... ALTER COLUMN SET | DROP DEFAULT is added (a CASCADE drop of a
  sequence appends a DROP DEFAULT to the table's SQL). DROP TABLE and DROP COLUMN drop the
  owned sequences, and are refused (2BP01) when another table's default uses one.
  pg_depend has the owners ('a') and the defaults ('n'): psql's `\d` "Owned by". Known
  difference: ADD COLUMN serial numbers the rows in the table's order (a clustered table:
  its key's), PostgreSQL's in its heap's. pgdiff `serial.sql`.
- **SQ3**: identity columns, OVERRIDING, ALTER COLUMN's identity forms. Done (section
  5.2): pgdiff `identity.sql`, sql_sequences_test's "identity over a reopen" over both
  stores, sql_bench's identity-insert.
- **SQ2.1** (revision 2026-12-13): the state in the snapshot (sections 1-2): the shared
  in-memory states, the private states of SQ2, flush_sequences and msqld's tick flush
  removed; nextval and setval take the writer (the binder marks a SELECT that calls
  them); msqld runs at home a statement whose text names them, or any read while a view
  of the published catalog does (by its text). pgdiff's expected differences
  (expected/sequences.sql.diffs): the values a rollback gives back. Done.
- **SQ4**: the law suite over both stores and D1 under `kill -9` with threads are done
  (tests/unit/sql_sequences_test.cpp, msqld_test.py `sequences_across_threads`), costs
  too (S-R8: sql_bench's serial-insert, nextval-rows, nextval-one; SQ3's
  identity-insert). Done.
