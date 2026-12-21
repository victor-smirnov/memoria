# Foreign keys

Status: FK1-FK4 built, 2026-12-15 (FK5 open: see 10). Asked by the user («У нас еще функции и FK»). Today `REFERENCES`
and `FOREIGN KEY` parse and are refused (0A000, database.cpp `no_foreign_keys()`); an ORM's
schema that declares them does not load. PostgreSQL 19 is the reference: its behaviour,
its messages and codes, its catalog rows.

## 1. What a foreign key is

A constraint of a table (the referencing one, the child) over a list of its columns that
names a table (the referenced one, the parent) and a list of its columns, those of a
primary key or a UNIQUE constraint of it, of the same count and of comparable types.

Options (PostgreSQL's):

- `MATCH SIMPLE` (the default): a child row with a NULL in a referencing column is not
  checked. `MATCH FULL`: all of them NULL or none (23503 on a mix). `MATCH PARTIAL` is
  refused (0A000, as PostgreSQL).
- `ON DELETE`, `ON UPDATE`: `NO ACTION` (the default), `RESTRICT`, `CASCADE`, `SET NULL`,
  `SET DEFAULT`; `SET NULL (cols)` and `SET DEFAULT (cols)` for ON DELETE (PostgreSQL 15).
- `DEFERRABLE` / `NOT DEFERRABLE`, `INITIALLY DEFERRED` / `INITIALLY IMMEDIATE`;
  `SET CONSTRAINTS { ALL | names } { DEFERRED | IMMEDIATE }`.
- `NOT VALID` (ALTER TABLE ADD only): existing rows not checked until `VALIDATE CONSTRAINT`.

Where it is written: a column's `REFERENCES t [(c)]`, a table constraint
`[CONSTRAINT name] FOREIGN KEY (cols) REFERENCES t [(cols)]`, `ALTER TABLE ... ADD
[CONSTRAINT name] FOREIGN KEY ...`, and `DROP CONSTRAINT`, `VALIDATE CONSTRAINT`,
`ALTER CONSTRAINT name [NOT] DEFERRABLE ...`. The default name is PostgreSQL's
`<table>_<cols>_fkey` (choose_name, as the other constraints).

### Laws

- **L1 (integrity).** After every statement, for every immediate foreign key, and at the
  commit for every deferred one: every child row whose referencing values are all non-NULL
  (MATCH SIMPLE), or not all NULL (MATCH FULL, which refuses a mix), has a parent row with
  equal values (the parent key's equality: the types' `=`).
- **L2 (actions).** A statement that deletes or changes a parent key does, before L1 is
  checked, what each foreign key's action says for the child rows that referenced the old
  key: removes them (CASCADE), sets the columns NULL or to their defaults (SET NULL,
  SET DEFAULT), which are themselves changes (their own foreign keys' actions follow,
  recursively); NO ACTION and RESTRICT change nothing.
- **L3 (RESTRICT).** RESTRICT fails if a child row referenced an old key the statement
  removed or changed, even if another row with that key exists after the statement (it
  is checked at once, never deferred). NO ACTION fails only if L1 fails at the check.
- **L4 (serial equivalence).** As for every write (docs/msqld-parallelism-design.md P7):
  one writer a database; a check reads the writer's snapshot, which every committed write
  is in. No row locks are needed (PostgreSQL's FOR KEY SHARE answers a concurrency that
  the engine does not have).
- **L5 (dependencies).** A parent cannot be dropped while a foreign key references it
  (2BP01), except with CASCADE, which drops the foreign key (not the child). The
  referenced unique constraint or index cannot be dropped either (2BP01). TRUNCATE of a
  parent alone is refused (0A000) unless the child is truncated too or CASCADE is given.
  A permanent table's foreign key references only permanent tables, a temporary one's
  only the session's temporary tables (42P16).

## 2. Catalog

`Table` gets `std::vector<ForeignKey> fkeys` (engine.hpp):

```
struct ForeignKey {
    std::string name;
    uint64_t oid{};                      // its catalog object
    std::vector<int16_t> cols;           // the child's, by attnum
    uint64_t parent{};                   // the parent's RID
    std::vector<int16_t> parent_cols;    // the parent's, by attnum
    char match{'s'};                     // 's' SIMPLE, 'f' FULL
    char on_delete{'a'}, on_update{'a'}; // PostgreSQL's confdeltype letters: a r c n d
    std::vector<int16_t> delete_set_cols;
    bool deferrable{}, deferred{}, validated{true};
    std::string sql;                     // its ALTER TABLE ... ADD CONSTRAINT as made
};
```

As built (FK1): a foreign key is a catalog object of its own, kind `fkey`, named
`<child RID>:<name>` in the constraints' name class, its references (the child's schema,
the child, the parent) in the catalog's Depends, its definition a list of integers in its
document (`fk`: options, attnums). Not the table's SQL: tables are rebuilt from their SQL
by name, and a renamed parent or column would break a `REFERENCES p(id)` replayed later;
by RID and attnum a rename keeps the key, and a column dropped before its columns moves
them, not their attnums. A load attaches each to its child after the tables
(`attach_fkey`). A parent's referencing foreign keys are found by a walk of the tables
(`Storage::referencing`), not stored: a statement on a table pays a walk of the catalog's
tables (section 5).

Every catalog view shows them: `pg_constraint` (`contype` 'f', `confrelid`, `confkey`,
`conkey`, `confupdtype`, `confdeltype`, `confmatchtype`, `condeferrable`, `condeferred`,
`convalidated`, `conindid` the referenced key's index, `confdelsetcols`),
`pg_get_constraintdef()`, information_schema's `table_constraints`,
`referential_constraints`, `key_column_usage`, `constraint_column_usage`; pgjdbc's
`getImportedKeys`/`getExportedKeys`/`getCrossReference` read these.

## 3. Checks

All within the statement that writes, after its rows are computed, in the order
PostgreSQL's AFTER triggers would run them (rows' order is not observable but the first
error's row is; the first in the statement's row order is reported).

**Child side** (INSERT, UPDATE of a referencing column, COPY FROM, ON CONFLICT DO UPDATE):
for each new row whose key is to be checked (L1), look the key up in the parent:

- through the referenced unique key's index (`UniqueKey::ctr`) when it has one: a point
  lookup (`Storage::lookup`);
- a unique key of several columns has no index (C10): the parent is scanned once a
  statement into a key set (`RowSet`), then each row is a probe. Stated as a cost; an
  index for such keys is a follow-up (FK5).

Failure: 23503 `insert or update on table "c" violates foreign key constraint "c_p_fkey"`,
DETAIL `Key (p)=(5) is not present in table "p".` (MATCH FULL's mix: `MATCH FULL does not
allow mixing of null and nonnull key values.`).

An UPDATE that leaves the referencing columns unchanged (`IS NOT DISTINCT FROM`) checks
nothing (PostgreSQL's RI_FKey_fk_upd_check_required).

**Parent side** (DELETE, UPDATE of a referenced column, TRUNCATE with CASCADE, MERGE when
there is one): the old keys the statement removed or changed, for each referencing foreign
key:

- the child rows with that key: through an index of the child whose leading columns are
  the referencing ones (`choose_index`), else a scan of the child, once a statement, into a
  map key → RIDs;
- NO ACTION: for each such key, if the parent still has a row with it after the statement
  (an UPDATE that moved a key and another that took it), nothing; else 23503
  `update or delete on table "p" violates foreign key constraint "c_p_fkey" on table "c"`,
  DETAIL `Key (id)=(1) is still referenced from table "c".`;
- RESTRICT: the same error whenever a child row referenced the old key (L3);
- CASCADE, SET NULL, SET DEFAULT: the child rows changed through `Storage::remove`/`update`
  as a DELETE/UPDATE of the child would, with its own checks: NOT NULL and CHECK on the new
  rows, its unique keys, and its own foreign keys, both sides, recursively (a cascade
  through a chain, a self-referencing table). A row is changed once a statement (the
  cascade's set of done RIDs ends a cycle). SET DEFAULT's new key is itself checked (L1).

**Statement end.** Immediate NO ACTION checks run after the whole statement's writes, the
cascades included, so a self-referencing table's `DELETE FROM t` (every row) passes, and
an `INSERT` of a parent and its child in one statement passes.

**Deferred** (FK3): a deferred foreign key's child-side keys and parent-side old keys are
kept in the transaction (the session's, with the transaction's other state; spilled past
work_mem as a RowSet), checked at COMMIT (an error aborts the commit: 23503, the
transaction rolled back, PostgreSQL's), at `SET CONSTRAINTS ... IMMEDIATE`, and a
savepoint's ROLLBACK TO drops what was kept after it.

## 4. DDL

- CREATE TABLE: the parent exists (42P01), is a table (42809), the columns exist (42703),
  the counts agree (42830 `number of referencing and referenced columns for foreign key
  disagree`), the parent columns are a primary key or a UNIQUE key (42830 `there is no
  unique constraint matching given keys for referenced table "p"`; no list: the primary
  key, else 42704 `there is no primary key for referenced table "p"`), the types compare
  (42804 `foreign key constraint "c_p_fkey" cannot be implemented`, DETAIL `Key columns
  "p" of the referencing table and "id" of the referenced table are of incompatible types:
  text and integer.`). A table may reference itself.
- ALTER TABLE ADD FOREIGN KEY: the same, then every existing row checked (L1) unless NOT
  VALID; VALIDATE CONSTRAINT checks them later. DROP CONSTRAINT removes it. ALTER
  CONSTRAINT changes the deferrability.
- DROP TABLE, DROP INDEX, ALTER TABLE DROP CONSTRAINT of a referenced key, DROP COLUMN of a
  referenced or referencing column: 2BP01 with PostgreSQL's DETAIL and HINT, or CASCADE
  (the foreign key dropped, a NOTICE `drop cascades to constraint c_p_fkey on table c`).
- RENAME of a table or a column: the foreign key follows (by OID and attnum, not by name).
- TRUNCATE: 0A000 `cannot truncate a table referenced in a foreign key constraint` (DETAIL
  `Table "c" references "p".`, HINT `Truncate table "c" at the same time, or use TRUNCATE
  ... CASCADE.`); CASCADE truncates the children too (a NOTICE each).

## 5. Costs

A probe of each side, build/release, callgrind on a benchmark (docs/packed-performance.md):

- an INSERT of 100,000 child rows referencing an integer primary key: instructions a row
  with the foreign key and without (target: one point lookup a row, no more);
- a DELETE of 10,000 parent rows with NO ACTION, the child with an index on the key and
  without (the scan: once a statement, not once a row).

## 6. Stages

| stage | content |
|---|---|
| FK1 | catalog, syntax (column and table forms, names, MATCH, actions parsed, DEFERRABLE parsed), CREATE TABLE and ALTER TABLE ADD/DROP/VALIDATE, child-side checks (INSERT, UPDATE, COPY, ON CONFLICT), parent-side NO ACTION and RESTRICT (DELETE, UPDATE), TRUNCATE and DROP dependencies, catalog views |
| FK2 | actions: CASCADE, SET NULL, SET DEFAULT (with column lists), recursive, cycles |
| FK3 | DEFERRABLE, INITIALLY DEFERRED, SET CONSTRAINTS, ALTER CONSTRAINT, checks at COMMIT |
| FK4 | PostgreSQL's regress `foreign_key.sql` through pgdiff, pgjdbc's metadata, the costs (section 5) |
| FK5 | (if FK4's costs ask for it) an index container for unique keys of several columns |

Temporary tables (docs/session-store-design.md) are tables of the session store: a
foreign key among them is the same code, its checks read the session store's writer.

## 7. As built: FK1 (2026-12-15)

- Grammar: `references` with `fk_opt*` (ON DELETE/UPDATE actions with SET NULL/DEFAULT
  column lists, MATCH, [NOT] DEFERRABLE, INITIALLY); ALTER TABLE ADD [CONSTRAINT n]
  table_constraint [NOT VALID], DROP CONSTRAINT [IF EXISTS] n [CASCADE|RESTRICT], VALIDATE
  CONSTRAINT n; TRUNCATE ... CASCADE. processCASbits' 42601 errors at lowering.
- Checks run after the statement's writes (insert_rows, insert_on_conflict,
  run_update_delete): `fk_check_children` (the parent's key index, or the parent read once
  into a RowSet), `fk_check_parent` (the child's index whose leading columns are the
  foreign key's, or the child read once into a RowSet; NO ACTION asks the parent first).
  A child value of another type is cast to the parent's exactly (1.5 references no
  integer key; 3000000000 no int4 key).
- Refused until their stage, at the DDL: ON DELETE/UPDATE CASCADE, SET NULL, SET DEFAULT
  (0A000 "... is not supported yet (FK2)"), INITIALLY DEFERRED (FK3); MATCH PARTIAL as
  PostgreSQL. DEFERRABLE INITIALLY IMMEDIATE is taken: it behaves as immediate.
- ALTER TABLE ADD of a PRIMARY KEY, UNIQUE or CHECK, and DROP CONSTRAINT of one, are
  refused (0A000): those are the table's SQL; open.
- Tests: tests/unit/sql_foreign_keys_test.cpp (`[fk]`).
- PostgreSQL's differences: tests/pgdiff/inputs/foreign_keys.sql (99 units, all equal).
  Type rules as ATAddForeignKeyConstraint's: the parent key's operator family (integers,
  floats, date/timestamp/timestamptz, text/varchar), or an implicit cast of the child's
  type to the parent's (an integer references a numeric or float key; a numeric does not
  reference an integer one: 42804).
- Not FK: a UNIQUE key is checked at the statement's end here, row by row in PostgreSQL
  (`UPDATE p SET id = 3 - id` passes here, 23505 there); kept out of the pgdiff input.
- Found on the way: the engine has no `format()` (PostgreSQL's text formatting); open.

Costs (build/release msql, perf stat instructions:u, 3-5 runs; scripts in the commit's
message):

| workload | before | after |
|---|---|---|
| 100k rows into a table, no foreign key | 0.846-0.847G | 0.846-0.848G |
| 5000 single-row INSERT, UPDATE, DELETE each, 21 tables, no foreign key | min 5.277G (5.28-5.57) | min 5.266G (5.27-5.50) |
| 100k rows into a child of an int4 primary key | 0.543G (no FK) | 1.377G |

The child's 100k rows cost 8.3k instructions a row more: one point lookup of the parent's
key index a row (`Storage::lookup`, the multimap's find_key walk), as section 5's target;
a sorted batch probe is FK4's.

## 8. As built: FK2 (2026-12-15)

- `fk_check_parent` is a worklist: the statement's change (the parent's old rows, and
  new ones for an UPDATE) is the first item; each action of a foreign key that references
  the item's table changes the child's rows as an UPDATE or DELETE of it would (its NOT
  NULL and CHECK, its unique keys by `write_updates`, the UPDATE's own writer, its foreign
  keys over the new values), and the child's change is the next item. No recursion: a
  self-referencing chain 20,000 deep is 20,000 items.
- When the list is empty, every item's referencing foreign keys in the constraints' order
  (PostgreSQL's AFTER triggers, named by OID): RESTRICT (a child row referenced an old
  key; PostgreSQL 18's words "violates RESTRICT setting of foreign key constraint", "is
  referenced from table"), NO ACTION and SET DEFAULT (a key gone that a child row still
  references: ri_setdefault's lookup again when the default is the key removed).
- An error inside an action has PostgreSQL's CONTEXT: the statement ri_triggers runs
  (`DELETE FROM ONLY "s"."t" WHERE $1 OPERATOR(pg_catalog.=) "c"`, `UPDATE ONLY ... SET
  "c" = $1 | NULL | DEFAULT WHERE ...`), one line: a cascade's own actions run from the
  outer statement's queue, not nested (as PostgreSQL shows them).
- A row a cascade updated is changed again by the next action that finds it (three
  foreign keys of one row to one parent, each ON UPDATE CASCADE: PostgreSQL's; its 27000
  "already modified by an operation triggered by the current command" needs a BEFORE
  trigger, which the engine has not).
- `ON DELETE SET NULL | SET DEFAULT (cols)`: the columns must be the key's (42P10).
- The L3 wording above (RESTRICT "at once") is PostgreSQL's older behaviour; RESTRICT is
  checked at the statement's end, without asking whether the key is back.
- Tests: `[fk]` "L2, the actions"; pgdiff foreign_key_actions.sql (94 units equal).
- Costs (release msql, perf record): a DELETE of 10,000 parent rows cascading to 10,000
  child rows without an index on the key spends 457M instructions in `fk_check_parent`
  (one read of the child into a key set, a read of the rows by RID, their removal: 46k
  a row, the removal's cost of the parent's own rows).

## 9. As built: FK3, deferred checks (2026-12-15)

- A transaction's deferred checks are the session's (`FkDeferred`, in the engine's
  session state; outside a transaction block every check is the statement's, as
  PostgreSQL's). A deferred check keeps the key, not the row: (foreign key's RID,
  side, subtransaction) → the keys in the parent's key order. Side 'c': a child's new
  key; 'p': a parent's old key under NO ACTION (RESTRICT and the actions are never
  deferred, as PostgreSQL's).
- At COMMIT (before ON COMMIT's actions), and at SET CONSTRAINTS ... IMMEDIATE for the
  constraints named: a key a parent still has passes; else a child row still holding
  it fails ('c': "insert or update on table ... violates", 'p': "update or delete ...
  is still referenced"). A key no row holds any more passes: the state at the check,
  not the history. An error at COMMIT rolls the transaction back.
- ROLLBACK TO drops the checks of the savepoint's subtransaction and later ones; a
  foreign key dropped since takes its checks with it.
- SET CONSTRAINTS ALL | names DEFERRED | IMMEDIATE: a name by its schema or the search
  path; a name of a key or check constraint, or of a foreign key not DEFERRABLE, 55000;
  none, 42704. Outside a block: PostgreSQL's WARNING 25P01.
- ALTER TABLE ... ALTER CONSTRAINT name [NOT] DEFERRABLE [INITIALLY ...]: the fkey
  object made again with its new attributes; a key's or check's name 42809.
- The memory store's savepoints are the store's; the OLTP store has none yet (P0), so
  the savepoint rules are tested on the memory store.
- Tests: `[fk]` "FK3, deferred checks"; pgdiff foreign_key_deferred.sql (89 units equal).
- Costs (release msql, perf stat, instructions): inserting 100,000 child rows in a
  transaction, 1.378G with the check immediate, 1.419G deferred (+41M: the key's append
  at the statement, its decoding at COMMIT; the parent lookup moved, not added); the
  child's rows are read only for a key that fails.

## 10. As built: FK4, PostgreSQL's regression suite (2026-12-15)

pgdiff foreign_key_regress.sql: PostgreSQL 19's foreign_key.sql, its parts of foreign
keys of plain tables, 536 units equal (what is left out, and why, is the file's
header). What it brought:

- NOT ENFORCED | ENFORCED (PostgreSQL 18): a key not enforced is never checked and has
  no actions, is never valid (`conenforced`, `convalidated` false; pg_get_constraintdef's
  " NOT ENFORCED", information_schema's `enforced`); VALIDATE of it 55000; ALTER
  CONSTRAINT ... ENFORCED checks the rows (then valid). Kept in the fkey document's
  validity field (bit 1).
- ALTER CONSTRAINT changes the attributes given only (deferrability, enforceability);
  NOT VALID 0A000; NO INHERIT 42809; a key's or check's enforceability 42809 (a check's
  0A000: not supported). A table constraint's attributes are gram.y's
  ConstraintAttributeSpec ("conflicting constraint properties"), a column's
  transformConstraintAttrs ("multiple ... clauses not allowed").
- A validation (ADD CONSTRAINT, VALIDATE, ENFORCED) is never deferred.
- 55006 "cannot ALTER TABLE | TRUNCATE | DROP TABLE "t" because it has pending trigger
  events": a table a deferred check is kept on (DROP CONSTRAINT: the referenced table
  too).
- 25006 at a deferred check of a transaction made READ ONLY after its writes (the
  check's SELECT FOR KEY SHARE), unless the parent is temporary.
- A parent's key changed in its image only (-0 to 0, 1.0 to 1.00) cascades
  (ri_KeysEqual's datum_image_eq).
- A row changed by one cascade is changed by the next that finds it (FK2's 27000
  removed: PostgreSQL's needs a BEFORE trigger).
- A child's own foreign key failing after an action has no CONTEXT (its check is an
  AFTER trigger of the action's statement).
- System columns in a key: 0A000 "system columns cannot be used in foreign keys";
  a type's name in 42804's DETAIL without its modifier (format_type_be).
- ABORT [WORK | TRANSACTION].
- pgjdbc: getImportedKeys, getExportedKeys, getCrossReference of keys of both kinds,
  actions and deferrability equal to PostgreSQL's (tests/drivers, pgjdbc-meta).

Open (FK5, if a user needs it): pg_trigger's RI_ConstraintTrigger rows; partitions,
inheritance (none in the engine); ALTER COLUMN TYPE under a key; COMMENT ON
CONSTRAINT; the suite's function-, trigger- and cast-dependent parts wait for the
functions (then the deferred-check loop must take checks queued while it runs: a
function's DML at COMMIT).

## 11. Review (series 11, docs/fk-functions-review.md)

- K-R1 (2026-12-15): an action fires the child's triggers as PostgreSQL 19's batched RI
  query (STATEMENT once an action, BEFORE ROW keeps or changes a row, AFTER ROW); text
  and varchar reference character(n) (bpchar's equality); an action's CONTEXT casts a
  child column of another type than the equality's.
- K-R2 (2026-12-15): a deferred key outside a block is checked at its statement's end
  (a function's statements, a procedure's at its COMMIT); SET CONSTRAINTS and SET
  TRANSACTION in functions; ON COMMIT DELETE ROWS referenced by another setting 0A000;
  PREPARE TRANSACTION's deferred checks first.
- K-R3 (2026-12-15): a key on a unique index without a constraint has NULL
  unique_constraint_* in information_schema and the index's conindid; DROP SCHEMA's
  dependents (DETAIL, HINT, the CASCADE NOTICE) in findDependentObjects' order.

## 12. session_replication_role (2026-12-17)

PostgreSQL's RI triggers are ENABLE ORIGIN: with `session_replication_role = replica`
a statement's foreign keys are neither checked (the child's side, the parent's NO ACTION
and RESTRICT) nor acted on (CASCADE, SET NULL, SET DEFAULT). The engine does the same:
`fk_check_children` (not its validation of ADD CONSTRAINT and VALIDATE, `now`) and
`fk_check_parent` return at once when the session's `Session::replica_role()` is true. A
deferred check queued before the setting changed is still checked at COMMIT (the queue
is the trigger's event, made at the statement); TRUNCATE's refusal of a referenced table
is not a trigger and stays. Found by a CRM test harness whose reset deletes the written
tables in any order this way (a superuser's). Cost: one lookup of the setting in the
session's map per statement over a table with keys, none for another; no probe run.
Test: `tests/pgdiff/inputs/fk_replica.sql` (equal to PostgreSQL 19).
