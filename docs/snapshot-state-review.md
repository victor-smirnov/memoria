# Snapshot-state review (series 6, S-R1..S-R15)

Status: done 2026-12-13 (started 2026-12-13).

Adversarial testing of the rule of 2026-12-13: all mutable state of a database is the
snapshot's (its catalog and containers); state outside it is only a cache, written into
the snapshot before a commit. Where PostgreSQL's model does not fit Memoria's (snapshots,
one writer), Memoria differs and the difference is recorded (pgdiff's expected
differences, the design documents). Subjects: the state kept outside the snapshot,
sequences and serial (docs/sql-sequences-design.md, SQ2.1), their interplay with
transactions, savepoints, DDL, reopen, crashes and msqld's threads. Method as
docs/sql-ctr-review.md: each candidate confirmed by a failing test (or named as found by
reading), fixed, the full suite and `kb check` green, a commit a round. Tests:
tests/unit/sql_snapshot_review_test.cpp.

## S-R1: state outside the snapshot (2026-12-13)

Audit of `Storage::Shared` and `Storage::Impl`: what a session or the store keeps that a
commit does not write.

1. **Keys' PostgreSQL OIDs were the process's** (`Shared::key_oids`: row types and their
   arrays, unique keys without an index object, constraints, NOT NULLs, defaults): given
   at the first catalog read that named them, never written. A reopen numbered them
   again (pg_constraint's, pg_type's OIDs changed: a client caching them, pgjdbc's type
   cache, saw other objects), a rollback did not take back the ones a transaction's
   reads gave. Now the catalog's (`Catalog::key_oids`): a commit that changed the catalog
   gives every relation's keys their OIDs (a key it had keeps its own), written to the
   relation's document (`keys`, `keynames`), read at load; a dropped relation's are
   forgotten. Only relations of a store made before have theirs given on the first read
   until a DDL commit. Test: OIDs of pg_constraint and pg_type equal after a reopen, on
   both stores (were renumbered).
2. Kept outside, not database state: the commits counter, the durable mark, branches'
   bookkeeping (runtime of the store), `next_temp` (a temporary schema's name, checked
   against the catalog's schemas), the attached external relations (a session's
   runtime), the heaps' next RIDs (a cache of their containers'), currval/lastval and
   settings (the session's), row estimates (statistics).

## S-R2: a sequence's cache against DDL of its transaction (2026-12-13)

1. **A sequence dropped after its nextval in the transaction failed the commit** (XX000):
   its state stayed in the transaction's cache and the commit wrote it to the dropped
   heap; a sequence dropped and made again under its name lost the new one's values the
   same way. `drop_sequence` forgets the cached state. Test: `BEGIN; nextval; DROP
   SEQUENCE; COMMIT`, then DROP and CREATE under the name in one transaction.
2. Checked, no defect: savepoints around DROP, ALTER ... RESTART and a failed statement
   (a SAVEPOINT writes the cache first, ROLLBACK TO drops it); RELEASE; a rename after a
   nextval; a read-only transaction (25006; a temporary sequence's allowed); a cursor
   takes its values at DECLARE (its rows are taken then, S3), committed or rolled back
   with its transaction. DECLARE is marked as writing like a SELECT that calls nextval.

## S-R3: serial, owned sequences, keys' OIDs under DDL (2026-12-13)

1. **A view's row type was renumbered at every DDL commit** (S-R1's own defect): the
   keys a view has were listed unsorted, so the commit's comparison with the catalog's
   (in its order) always differed and gave them new OIDs. Sorted. Test: a view's
   `reltype` the same after another table's CREATE, in another session too.
2. Checked, no defect: a table dropped after its inserts took serial values (its owned
   sequence's cached state goes with the sequence); TRUNCATE ... RESTART IDENTITY rolled
   back; DROP COLUMN of a serial column after an insert; ADD COLUMN bigserial rolled back
   and made again; a column added keeps the other keys' OIDs; no OID given twice across
   pg_class, pg_constraint, pg_type, pg_attrdef.

## S-R4: nextval on msqld's threads (2026-12-13)

Black box, msqld on four threads, eight sessions spread over them: nextval by a simple
query, by Parse/Bind/Execute (named, unnamed), by PREPARE/EXECUTE, by a column default,
by a view (its reads go home while such a view exists), a rollback's value given again to
another thread's session, then `kill -9` and a new server: every value once, no gaps, the
next value past every committed one. No defect. Test: msqld_test.py
`sequences_across_threads` (msqld.protocol, msqld.protocol_threads).

## S-R5: nextval waiting for the writer (2026-12-13)

Black box, msqld: a session's nextval while another's transaction holds the writer
waits (W); lock_timeout ends it with 55P03, statement_timeout and pg_cancel_backend with
57014; the holder's commit lets it go on with the next value. No defect. Test:
msqld_test.py `sequences_wait_writer`.

## S-R6: reads of a sequence in its transaction (2026-12-13)

The transaction's own state in every read (the relation, pg_sequences,
pg_sequence_last_value; another session sees the committed one), setval's is_called
rolled back, values taken by defaults through INSERT ... ON CONFLICT DO NOTHING (a
conflicting row's value is taken, PostgreSQL's) and a failed INSERT in a transaction
rolled back. No defect.

## S-R7: temporary sequences (2026-12-13)

DISCARD TEMP after a nextval (outside and inside a transaction), ON COMMIT DROP of a
table with a serial column after its inserts, ON COMMIT DELETE ROWS keeping the
sequence; msqld stopped with a session's temporary sequence and serial table: dropped
with its schema at the next open, the name free. No defect. Tests: R6, R7 in
sql_snapshot_review_test.cpp, msqld_test.py `temp_left_in_file`.

## S-R8: what a value costs (2026-12-13)

Probes in benchmarks/sql_bench.cpp (`build/release`, callgrind, `--toggle-collect=*q_run*`,
n = 100000, a memory store): `serial-insert` (n rows, the key a default nextval),
`keyed-insert` (the key given), `nextval-rows` (n values in one SELECT over a),
`nextval-one` (one value, a statement of its own).

1. **A nextval read `transaction_read_only` by its name at every call** (the session's
   settings looked up and lower-cased: 60% of its cost) and parsed lock_timeout and
   statement_timeout from the settings at every call though the writer was taken. The
   statement reads the setting once (`Ctx::read_only`); the timeouts are read only when
   the writer is not yet taken.

| probe | before | after |
|---|---|---|
| serial-insert, per row | 12,022 | 7,666 |
| keyed-insert, per row | 7,552 | 7,552 |
| nextval-rows, per row | 6,167 | 1,811 |
| nextval-one, per statement | 146,974 | 146,414 |

A value in an INSERT now costs ~115 instructions over a given key. A statement of its
own pays the writer and the commit (the memory store's branch, ~146k; an OLTP store's
also waits for durability, grouped, P4) as any write does: the price of S2.

## S-R9: the engine's and the server's state; the OID counter (2026-12-13)

Audit of `Engine` (database.cpp: settings, cursors, prepared statements, NOTIFYs,
savepoints' bookkeeping, COPY FREEZE's subtransactions: all the session's), `Core` and
msqld's (the registry, domains, the workers' loads: the server's runtime). Then the
catalog's counters:

1. **The OID counter was made again at each open** (`Catalog::next_pg`: the largest
   object OID + 1): the OIDs of objects dropped since (a table, its keys' OIDs) were
   given again to the next objects after a reopen, not without one; a client that caches
   types by OID (pgjdbc) saw another object under a known OID. The counter is now the
   database object's (`nextoid`), written by a commit that changed the catalog, read at
   the open. A rolled-back DDL's OIDs are given again (the counter is the snapshot's;
   PostgreSQL's is not transactional). Test: after DROP TABLE and a reopen, the next
   table's OID is the one it gets without a reopen, on both stores (was the dropped
   table's).

## S-R10: keys' OIDs read before the commit (2026-12-13)

1. **A transaction's reads after its DDL saw other keys' OIDs than its commit kept**
   (S-R1's: given only at the commit; before, a read took the process's fallback ones):
   `BEGIN; CREATE TABLE x(...); SELECT oid FROM pg_constraint ...; COMMIT` showed one OID,
   then another. A statement of a transaction block that changed the catalog gives its
   relations' keys their OIDs at its end (in the transaction's branch, rolled back with
   it). Test: pg_constraint's and pg_type's OIDs in the transaction, after another DDL in
   it, after the commit, in another session: the same.

## S-R11: the fallback keys' OIDs (2026-12-13)

1. **A catalog read changed the session's catalog** (found by reading; not reachable in
   a store made after S-R1, so no black-box test): the OID of a key with none yet (a
   store made before S-R1, until its first DDL commit) came from `alloc_pg_oid`, which
   advanced the counter in the session's draft catalog: a read (of another thread's
   session too) copied the catalog whole and marked it changed, and the session's next
   commit published that draft with a new version. Such OIDs are now the process's, from
   the top of the space down, skipping the catalog's, the catalog untouched.

## S-R12: PostgreSQL's regression sequence.sql (2026-12-13)

PostgreSQL 19's `src/test/regress/sql/sequence.sql` through pgdiff (`--safe`, its setup):
265 units, 197 equal, 7 refused, 61 different. Most differences are cascades of roles
and privileges (CREATE USER, GRANT, SET SESSION AUTHORIZATION: not in the engine),
`log_cnt` (0 here), UNLOGGED sequences, COMMENT ON, pg_sequence_parameters and
pg_get_sequence_data (not there). Fixed:

1. **A default of `nextval('name'::text)` was a dependency**: DROP SEQUENCE of it was
   refused (2BP01); PostgreSQL looks a text up at each call and records none. Only a
   literal and a `::regclass` one are bound.
2. **START TRANSACTION's tag was BEGIN.**
3. **OWNED BY an index (a view, a sequence) gave no DETAIL**: PostgreSQL's "This
   operation is not supported for indexes." Known difference: PostgreSQL lets a view
   own a sequence; an owner here is a table.

Tests: pgdiff serial.sql (the cases above).
4. A full run's msqld.protocol_threads failed once and not again (alone six times, under
   `-j16` three times; its log was overwritten before it was read). The likely cause is
   S-R5's own test: it cancelled a nextval after a fixed 0.3 s, and under load the
   cancel could come before the nextval began to wait, which then waited past the join.
   The test now waits until pg_stat_activity shows the nextval running.

## S-R13: random operations against S2's model (2026-12-13)

A seeded random walk (4 seeds x 400 operations, both stores): nextval, setval (called or
not), a failed statement after a nextval, BEGIN, SAVEPOINT (a memory store's), ROLLBACK TO
a random savepoint, ROLLBACK, COMMIT, another session's read of the committed state, a
close and reopen; each result against a model (a committed state, the transaction's, the
savepoints'). No defect. Mutation check: without the cache's drop at ROLLBACK TO it fails.

## S-R14: msqld's checkpoint of a memory store (2026-12-13)

1. **A SELECT nextval's commit was never written by msqld's interval** (a memory store,
   `--store memory`): the server marked the database changed by the statement's kind,
   and a SELECT is a read; SQ1's tick flush had covered it, SQ2.1 removed it. A
   `kill -9` lost the values (the next server gave 1 again after 1, 2). The interval
   also asks the store's own mark (`Database::dirty`: commits since its file was
   written). Test: msqld_test.py `checkpoint_interval`: nextval's values kept after the
   interval and a kill -9.

## S-R15: open items (2026-12-13)

The known differences from PostgreSQL collected in docs/sql-sequences-design.md 5.1;
SQ4's law suite, D1 with threads and costs marked done there (identity's with SQ3).
Left, by design: the keys' OIDs of a store made before S-R1 are the process's until its
first DDL commit (S-R11); a view that calls nextval sends every read of msqld's sessions
home while it exists (S-R4, by its text); OWNED BY a view refused (S-R12).

Series total: 11 defects fixed in 9 rounds (S-R1, S-R2, S-R3, S-R8, S-R9, S-R10, S-R11, S-R12 three,
S-R14), one test race (S-R12 4), rounds S-R4..S-R7 and S-R13 found none.
